// Pins the exec plan that the exporter hands to the browser runtime, per
// scheduler preset, for one shared case of each browser stage kind. The
// presets share one golden: the exec plan does not depend on them. Kernel
// words are not pinned. Results are test_reg.mjs's job: it runs these cases
// with the single preset that the workbench uses for browser execution.

import assert from 'node:assert/strict';
import { mkdirSync, readFileSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { isDeepStrictEqual } from 'node:util';

import { SCHEDULER_PRESETS, browserExec, exportCase, sharedCase } from '../regtest_lib.mjs';

const CASES = [
  'filter_project',
  'aggregate',
  'join',
  'cross_join',
  'left_outer_join',
  'left_outer_residual',
  'right_outer_join',
  'right_outer_residual',
  'full_outer_residual',
  'semi_join',
  'nested_limit',
  'nested_limit_zero',
  'source_limit',
  'top_sort',
];

// A LEFT or RIGHT join builds its preserved side when that side is estimated
// no larger than the other input, and always with a residual predicate. The
// join stage words are [kind, build side (1 left, 2 right), keys...].
const BUILD_SIDES = {
  left_outer_join: 1,
  left_outer_residual: 1,
  right_outer_join: 2,
  right_outer_residual: 2,
};

function snapshotOf(exec) {
  const snapshot = {
    supported: exec.supported,
    embedWasm: exec.embedWasm,
    nodes: exec.nodes.map(({ words, ...node }) => node),
    edges: exec.edges,
    root: exec.root,
    output: exec.output,
  };
  if (exec.limit !== undefined) {
    snapshot.limit = exec.limit;
  }
  return snapshot;
}

function assertStablePhysicalGroups(bundle) {
  const physical = bundle.graphs?.physical;
  assert.ok(physical, 'physical graph is missing');
  for (const node of physical.nodes) {
    assert.match(node.taskGroup, /^(exec|task):[1-9][0-9]*$/,
      `unstable physical task group ${node.taskGroup}`);
  }
  assert.deepEqual(bundle.graph, physical, 'legacy physical graph mirror drifted');
}

// Graph labels show an internal name as $name: its marker byte is for bindings only.
function assertPrintableLabels(bundle) {
  for (const graph of Object.values(bundle.graphs)) {
    for (const node of graph.nodes) {
      for (const label of [node.label, node.details?.label]) {
        assert.ok(!label?.includes('\u0001'), `raw internal name in label ${JSON.stringify(label)}`);
      }
    }
  }
}

// The physical text is for people too: no control byte but newline and tab.
function assertPrintableText(bundle) {
  const text = bundle.plans.physicalText;
  const at = text.search(/[\x00-\x08\x0b-\x1f\x7f]/);
  assert.equal(at, -1, `control byte in plans.physicalText: ${JSON.stringify(text.slice(Math.max(0, at - 40), at + 40))}`);
}

// The temporary-file rename keeps a golden replacement atomic if the run is
// interrupted.
function writeGolden(file, snapshot) {
  mkdirSync(path.dirname(file), { recursive: true });
  const temporary = `${file}.tmp-${process.pid}`;
  try {
    writeFileSync(temporary, `${JSON.stringify(snapshot, null, 2)}\n`, 'utf8');
    renameSync(temporary, file);
  } finally {
    rmSync(temporary, { force: true });
  }
}

async function checkSnapshot(context, name, mode) {
  const test = sharedCase(context.regtest, `operators/${name}`);
  const options = { ...SCHEDULER_PRESETS[mode], embedWasm: false };
  const exported = await exportCase(test, context.qdb, { options });
  const exec = browserExec(exported.bundle);
  assertStablePhysicalGroups(exported.bundle);
  assertPrintableLabels(exported.bundle);
  assertPrintableText(exported.bundle);
  if (BUILD_SIDES[name]) {
    const joins = exec.nodes.filter(node => node.kind === 'kernel' && node.label.startsWith('join '));
    assert.ok(joins.length > 0, 'join stage is missing');
    for (const join of joins) {
      assert.equal(join.words[1], BUILD_SIDES[name], 'preserved build side changed');
    }
  }
  const snapshot = snapshotOf(exec);
  const golden = path.join(context.goldens, `${name}.json`);
  if (context.printGoldens) {
    console.log(`=== ${path.basename(golden)} ===\n${JSON.stringify(snapshot, null, 2)}`);
    return;
  }
  if (!context.canonize) {
    assert.deepEqual(snapshot, JSON.parse(readFileSync(golden, 'utf8')),
      `exported exec JSON differs from ${golden}`);
  }
  if (name === 'join' && mode === 'threaded') {
    const repeated = await exportCase(test, context.qdb, { options });
    assert.deepEqual(exported.bundle.graphs.physical, repeated.bundle.graphs.physical,
      'physical graph changed across exporter processes');
  }
  // Canonize only a snapshot that passed the same checks as the normal run.
  if (context.canonize) {
    let current = null;
    try {
      current = JSON.parse(readFileSync(golden, 'utf8'));
    } catch (error) {
      if (error?.code !== 'ENOENT') throw error;
    }
    if (!isDeepStrictEqual(snapshot, current)) {
      writeGolden(golden, snapshot);
      console.log(`updated ${golden}`);
    }
  }
}

export function tests(context) {
  return CASES.flatMap(name => Object.keys(SCHEDULER_PRESETS).map(mode => ({
    name: `exec-snapshot/${name}.${mode}`,
    run: () => checkSnapshot(context, name, mode),
  })));
}
