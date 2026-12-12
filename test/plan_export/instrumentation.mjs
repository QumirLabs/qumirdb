// Browser operator instrumentation follows the native exporter contract:
// per-stage rows, logical payload bytes and memory, without changing results.

import assert from 'node:assert/strict';

import {
  SCHEDULER_PRESETS,
  browserExec,
  checkCase,
  exportCase,
  sharedCase,
} from '../regtest_lib.mjs';

const INSTRUMENTED = { operatorInstrumentation: true };

async function run(context, base, preset = SCHEDULER_PRESETS.single) {
  const test = sharedCase(context.regtest, base);
  const exported = await exportCase(test, context.qdb, { options: { ...preset, ...INSTRUMENTED } });
  const result = await checkCase(test, exported, context.runtime, INSTRUMENTED);
  return {
    test,
    rows: result.rows.length,
    stages: result.operator_instrumentation.stages,
    nodes: browserExec(exported.bundle).nodes,
    instrumentation: result.operator_instrumentation,
  };
}

const stageOf = (stages, kind) => stages.find(stage => stage.kind === kind);

// Every kernel ABI stage has kind "kernel": the exported label names its operator.
function kernelOf(stages, nodes, operator) {
  const kernels = nodes.filter(node => node.kind === 'kernel' && node.label.split(' ')[0] === operator);
  assert.equal(kernels.length, 1, `${operator} kernel stages`);
  return stages.find(stage => stage.stage_id === (kernels[0].stageId ?? kernels[0].id));
}

// NULL and empty strings carry no payload; a two-byte UTF-8 letter counts twice.
async function stringPayload(context) {
  const { stages, nodes } = await run(context, 'operators/filter_strings');
  assert.equal(stageOf(stages, 'source').rows_out, 4);
  assert.equal(stageOf(stages, 'source').bytes_out, 37);
  assert.equal(kernelOf(stages, nodes, 'filter').rows_out, 3);
  assert.equal(kernelOf(stages, nodes, 'filter').bytes_out, 28);
}

async function residualSemiJoin(context) {
  const { stages, nodes } = await run(context, 'operators/semi_join_residual');
  const join = kernelOf(stages, nodes, 'join');
  assert.equal(join.rows_out, 2);
  assert.ok(join.hash_memory_peak_bytes > 0);
  assert.equal(join.retained_input_bytes, 0);
  assert.ok(join.retained_input_peak_bytes > 0);
}

// A window keeps its whole input up to its output, which it materializes.
async function windowRetention(context) {
  const { stages, nodes } = await run(context, 'null_order_default/window_rank_partition');
  const window = kernelOf(stages, nodes, 'window');
  assert.ok(window.bytes_in > 0);
  assert.equal(window.retained_input_peak_bytes, window.bytes_in);
  assert.equal(window.retained_input_bytes, 0);
  assert.equal(window.materialized_bytes, window.bytes_out);
}

// Unmatched preserved rows are counted as join output; retained inputs are
// released once the join has drained.
async function outerJoin(context, name, mode) {
  const { rows, stages, nodes } = await run(context, `operators/${name}`, SCHEDULER_PRESETS[mode]);
  const ids = new Set(nodes.filter(node => node.kind === 'kernel' && node.label.startsWith('join '))
    .map(node => node.stageId ?? node.id));
  const joins = stages.filter(stage => ids.has(stage.stage_id));
  assert.ok(joins.length > 0);
  assert.equal(joins.reduce((sum, stage) => sum + stage.rows_out, 0), rows);
  assert.ok(joins.some(stage => stage.hash_memory_peak_bytes > 0));
  assert.ok(joins.some(stage => stage.retained_input_peak_bytes > 0));
  assert.ok(joins.every(stage => stage.retained_input_bytes === 0));
}

const OUTER_JOINS = ['left_outer_join', 'left_outer_residual', 'right_outer_join', 'right_outer_residual', 'full_outer_residual'];

const OPERATORS = {
  // The kept rows are the top-sort's retained input; it gives them back after the last output.
  top_sort(stages, nodes) {
    const top = kernelOf(stages, nodes, 'top-sort');
    assert.equal(top.rows_in, 8);
    assert.equal(top.rows_out, 3);
    assert.equal(top.materialized_bytes, 48);
    assert.equal(top.retained_input_bytes, 0);
    assert.ok(top.retained_input_peak_bytes > 0);
    return 8;
  },
  regexp_replace(stages, nodes) {
    const sort = kernelOf(stages, nodes, 'sort');
    assert.equal(sort.rows_out, 3);
    assert.equal(sort.materialized_bytes, sort.bytes_out);
    assert.equal(sort.retained_input_bytes, 0);
    assert.ok(sort.retained_input_peak_bytes > 0);
    return 3;
  },
  filter_project(stages, nodes) {
    const filter = kernelOf(stages, nodes, 'filter');
    assert.equal(filter.rows_in, 4);
    assert.equal(filter.rows_out, 3);
    assert.equal(filter.bytes_in, 64);
    assert.equal(filter.bytes_out, 48);
    assert.equal(filter.materialized_bytes, null);
    return 4;
  },
  aggregate(stages, nodes) {
    // The table counters come from the kernel's qdb_observe_hash calls.
    const aggregate = kernelOf(stages, nodes, 'aggregate');
    assert.equal(aggregate.rows_in, 5);
    assert.equal(aggregate.rows_out, 4);
    assert.equal(aggregate.groups, 4);
    assert.equal(aggregate.hash_capacity, 8);
    assert.equal(aggregate.rehashes, 0);
    // 8 slots of 33 bytes for the i64 key and the sum, and the sum's buffer pointer.
    assert.equal(aggregate.hash_memory_peak_bytes, 8 * 33 + 8);
    assert.equal(aggregate.build_memory_peak_bytes, aggregate.hash_memory_peak_bytes);
    assert.equal(aggregate.materialized_bytes, 64);
    return 5;
  },
  join(stages, nodes) {
    const join = kernelOf(stages, nodes, 'join');
    assert.equal(join.rows_in, 7);
    assert.equal(join.rows_out, 2);
    assert.equal(join.retained_input_bytes, 0);
    assert.ok(join.retained_input_peak_bytes > 0);
    assert.ok(join.build_memory_peak_bytes >= join.hash_memory_peak_bytes);
    return 7;
  },
};

async function operator(context, name) {
  const { test, stages, nodes, instrumentation } = await run(context, `operators/${name}`);
  assert.equal(instrumentation.schema_version, 1);
  assert.equal(instrumentation.bytes, 'logical_nonnull_payload');
  for (const stage of stages) {
    assert.equal(stage.execution_cpu_seconds, null);
    assert.ok(stage.task_elapsed_seconds >= 0);
    assert.ok(stage.bytes_out >= 0);
  }
  const sourceRows = OPERATORS[name](stages, nodes);
  assert.equal(stages.filter(stage => stage.kind === 'source')
    .reduce((sum, stage) => sum + stage.rows_out, 0), sourceRows);
  // Without the option the plan carries no instrumentation fields.
  const ordinary = browserExec((await exportCase(test, context.qdb, { options: { embedWasm: false } })).bundle);
  assert.equal(ordinary.operatorInstrumentation, undefined);
  assert.ok(ordinary.nodes.every(stage => stage.instrumentationWidths === undefined));
}

export function tests(context) {
  return [
    { name: 'instrumentation/string-payload', run: () => stringPayload(context) },
    { name: 'instrumentation/residual-semi-join', run: () => residualSemiJoin(context) },
    { name: 'instrumentation/window-retention', run: () => windowRetention(context) },
    ...OUTER_JOINS.flatMap(name => Object.keys(SCHEDULER_PRESETS).map(mode => ({
      name: `instrumentation/${name}.${mode}`,
      run: () => outerJoin(context, name, mode),
    }))),
    ...Object.keys(OPERATORS).map(name => ({
      name: `instrumentation/${name}`,
      run: () => operator(context, name),
    })),
  ];
}
