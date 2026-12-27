// What the exporter promises the browser beyond a runnable plan: schema type
// syntax, compile diagnostics, and plans without the native-only runtime
// filters and partial aggregates.

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

import {
  SCHEDULER_PRESETS,
  browserExec,
  caseTables,
  checkResult,
  exportRequest,
  fixtureSource,
  runExporter,
  sharedCase,
} from '../regtest_lib.mjs';

function singleColumnRequest(sql, type) {
  return {
    sql,
    dataset: {
      tables: [{
        name: 't',
        columns: [{ name: 'amount', type }],
        stats: { rows: 1, bytes: 16, rowGroups: 1 },
      }],
    },
    options: { scheduler: 'single', scanTasks: 1, shufflePartitions: 1, format: 'runtime-bundle' },
  };
}

async function schemaTypes({ qdb, ozType }) {
  const { Type, printType, prettifyType } = ozType;
  const decimal = Type.named('Decimal', [18, 2]);
  const printed = printType(Type.named('Nullable', [decimal]));
  assert.equal(printed, '<named Nullable [<named Decimal [18 2]>]>');
  assert.equal(prettifyType(printed), 'Nullable[Decimal[18 2]]');
  assert.equal(prettifyType('i32'), 'i32');

  const bundle = await runExporter(qdb, singleColumnRequest('SELECT amount FROM t', printed));
  assert.equal(bundle.ok, true, bundle.error?.message);
  const source = bundle.exec?.nodes?.find(node => node.kind === 'source');
  assert.ok(source, 'schema type contract did not produce a source node');
  assert.deepEqual(source.columns[0], {
    name: 'amount',
    nullable: true,
    precision: 18,
    scale: 2,
    // DECIMAL with precision <= 18 is stored in i64.
    storageType: 'i64',
    type: 'decimal',
    width: 8,
  });

  const legacy = await runExporter(
    qdb, singleColumnRequest('SELECT amount FROM t', 'Nullable<DECIMAL(18,2)>'));
  assert.equal(legacy.ok, false, 'legacy schema type syntax is still accepted');
  assert.match(legacy.error?.message || '', /Nullable expects one type argument/);
}

// The nested columns of a Parquet file, whose leaves have the names of flat ones: a query that reads
// none of them runs, any other is refused as in native qdb.
async function nestedColumns({ qdb, parquet }) {
  const leaf = name => ({ name, type: 'INT64', repetition_type: 'REQUIRED' });
  const group = (name, num_children, converted_type) => ({ name, num_children, converted_type });
  const request = singleColumnRequest('SELECT key FROM t WHERE value > 1', 'i64');
  const [table] = request.dataset.tables;
  table.columns = parquet.schemaFields({ schema: [
    group('schema', 8),
    group('st', 2), leaf('key'), group('inner', 1), leaf('value'),
    leaf('key'),
    group('m', 1, 'MAP'), group('key_value', 2), leaf('key'), leaf('value'),
    leaf('value'),
    group('empty', 0), leaf(''),
    { ...leaf('repeated'), repetition_type: 'REPEATED' },
    group('l', 1, 'LIST'), group('list', 1), leaf('element'),
  ] });
  assert.deepEqual(table.columns.map(({ name, type }) => `${name} ${type}`),
    ['st STRUCT', 'key i64', 'm MAP', 'value i64', 'empty STRUCT', ' i64', 'repeated LIST', 'l LIST']);

  const bundle = await runExporter(qdb, request);
  assert.equal(bundle.ok, true, bundle.error?.message);
  const source = bundle.exec.nodes.find(node => node.kind === 'source');
  assert.deepEqual(source.columns.map(({ name }) => name), ['key', 'value']);
  for (const sql of ['SELECT st FROM t', 'SELECT * FROM t']) {
    const refused = await runExporter(qdb, { ...request, sql });
    assert.match(refused.error?.message ?? '', /column "st" has unsupported type STRUCT/, sql);
  }
}

async function typeErrorDiagnostics({ qdb }) {
  const request = singleColumnRequest("SELECT amount + amount AS bad FROM t", 'string');
  request.options.embedWasm = true;
  const bundle = await runExporter(qdb, request);
  assert.equal(bundle.ok, true, 'type-error bundle was not formed');
  assert.equal(bundle.exec?.supported, false, 'invalid expression compiled');
  const diagnostic = bundle.diagnostics?.find(
    item => item.stage === 'wasm-fusion' && item.message);
  assert.ok(diagnostic, 'type error is missing from bundle diagnostics');
  assert.match(diagnostic.message, /оператор \+/);
  assert.equal(bundle.exec.reason, diagnostic.message);
  assert.deepEqual(bundle.exec.error, diagnostic);
  assert.doesNotMatch(bundle.exec.reason, /kernel failed to compile to wasm/);
}

// graphsOnly drops exec, artifacts and the physical text, keeps the graphs, and
// reports errors as the full bundle does.
async function graphsOnly({ qdb }) {
  const request = singleColumnRequest('SELECT amount FROM t ORDER BY amount', 'i64');
  const full = await runExporter(qdb, request);
  assert.equal(full.ok, true, full.error?.message);
  assert.ok(full.exec && full.artifacts && full.plans.physicalText, 'the default bundle lost a field');

  request.options.graphsOnly = true;
  const slim = await runExporter(qdb, request);
  assert.equal(slim.ok, true, slim.error?.message);
  for (const field of ['exec', 'artifacts']) {
    assert.equal(field in slim, false, `${field} is left in`);
  }
  assert.equal('physicalText' in slim.plans, false);
  assert.deepEqual(slim.plans.logicalText, full.plans.logicalText);
  for (const graph of [slim.graphs.logical, slim.graphs.physical, slim.graph]) {
    assert.ok(graph.nodes.length > 0);
    assert.ok(graph.nodes.every(node => !('artifacts' in node)));
  }
  assert.deepEqual(slim.graphs.logical.edges, full.graphs.logical.edges);
  assert.deepEqual(slim.graphs.physical.edges, full.graphs.physical.edges);
  assert.deepEqual(slim.diagnostics, full.diagnostics);

  // A type error is found by wasm finalization, a bind error before the graphs.
  for (const sql of ['SELECT amount + amount FROM t', 'SELECT missing FROM t']) {
    const bad = singleColumnRequest(sql, 'string');
    const fullBad = await runExporter(qdb, bad);
    bad.options.graphsOnly = true;
    const slimBad = await runExporter(qdb, bad);
    assert.deepEqual(slimBad.error, fullBad.error);
    assert.deepEqual(slimBad.diagnostics, fullBad.diagnostics);
    assert.equal(slimBad.ok, fullBad.ok);
  }
}

// Statistics that make the native planner add a runtime filter to the join;
// the browser bundle must run without one.
async function runtimeFiltersStayNative({ qdb, regtest, runtime }) {
  const test = sharedCase(regtest, 'operators/join');
  const tables = caseTables(test);
  const request = exportRequest(readFileSync(test.sql, 'utf8'), tables);
  const stats = {
    l: { rows: 1_000_000, columns: [{ name: 'k', ndv: 1_000_000, ndv_exact: true }] },
    r: { rows: 100_000, columns: [{ name: 'rk', ndv: 10_000, ndv_exact: true }] },
  };
  for (const table of request.dataset.tables) {
    table.stats = stats[table.name];
  }
  const bundle = await runExporter(qdb, request);
  const exec = browserExec(bundle);
  assert.ok(bundle.graphs?.physical?.nodes?.length > 0);
  assert.ok(!exec.nodes.some(node => node.kind === 'runtime-filter'));
  checkResult(test, exec, await runtime.executeBrowserPipelineScheduled(exec, fixtureSource(tables)));
}

// Statistics that make the native planner aggregate in two phases; the browser
// runs every aggregate in one stage.
async function partialAggregatesStayNative({ qdb, regtest, runtime }) {
  const test = sharedCase(regtest, 'operators/aggregate');
  const tables = caseTables(test);
  const request = exportRequest(readFileSync(test.sql, 'utf8'), tables, SCHEDULER_PRESETS.threaded);
  for (const table of request.dataset.tables) {
    table.stats = {
      rows: 10_000_000,
      rowGroups: 4,
      columns: table.columns.map(({ name }) => ({ name, ndv: 3, ndv_exact: true })),
    };
  }
  const exec = browserExec(await runExporter(qdb, request));
  checkResult(test, exec, await runtime.executeBrowserPipelineScheduled(exec, fixtureSource(tables)));
}

export function tests(context) {
  return [
    { name: 'exporter/schema-types', run: () => schemaTypes(context) },
    { name: 'exporter/nested-columns', run: () => nestedColumns(context) },
    { name: 'exporter/graphs-only', run: () => graphsOnly(context) },
    { name: 'exporter/type-error-diagnostics', run: () => typeErrorDiagnostics(context) },
    { name: 'exporter/runtime-filters-stay-native', run: () => runtimeFiltersStayNative(context) },
    { name: 'exporter/partial-aggregates-stay-native', run: () => partialAggregatesStayNative(context) },
  ];
}
