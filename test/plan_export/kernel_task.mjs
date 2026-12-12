// The browser KernelTask through the status loop of #298. As the C++ tests put
// a test function into the kernel slot, these wrap the execute export of a real
// filter in a JS test kernel.

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

import {
  browserExec,
  checkResult,
  compareResults,
  exportCase,
  fixtureSource,
  sharedCase,
  typedResult,
} from '../regtest_lib.mjs';

// The plan of operators/filter_project.
async function filterProject(context) {
  const test = sharedCase(context.regtest, 'operators/filter_project');
  const { tables, bundle } = await exportCase(test, context.qdb);
  return { test, tables, exec: browserExec(bundle) };
}

// Runs operators/filter_project with the filter's execute replaced by
// kernel(execute, { statuses, memory, rowsetSize }).
async function runWithKernel(context, kernel) {
  const { test, tables, exec } = await filterProject(context);
  const result = await runExecWithKernel(context, exec, tables, kernel);
  checkResult(test, exec, result);
  return result;
}

// Runs `exec` with the filter's execute replaced as runWithKernel does.
async function runExecWithKernel(context, exec, tables, kernel) {
  const entry = exec.nodes.find(stage => stage.kind === 'kernel' && stage.label.startsWith('filter '))
    .entrypoints.execute;
  const instantiate = WebAssembly.instantiate;
  WebAssembly.instantiate = async (module, imports) => {
    const instance = await instantiate(module, imports);
    const execute = kernel(instance.exports[entry], {
      statuses: exec.layout.kernelStatus,
      memory: imports.env.memory,
      rowsetSize: exec.layout.rowset.size,
    });
    return { exports: { ...instance.exports, [entry]: execute } };
  };
  try {
    return await context.runtime.executeBrowserPipelineScheduled(exec, fixtureSource(tables));
  } finally {
    WebAssembly.instantiate = instantiate;
  }
}

// HAS_OUTPUT after each batch: the one-slot output is full, so the task blocks
// before the call without input, and resumes with port -1 once it drains. The
// first call has no input either: the kernel names the port it reads.
async function hasOutput(context) {
  const ports = [];
  const result = await runWithKernel(context, (execute, { statuses }) => (state, port, input, output) => {
    ports.push(Number(port));
    const status = execute(state, port, input, output);
    return Number(input) !== 0 ? BigInt(statuses.hasOutput) : status;
  });
  const batches = (ports.length - 2) / 2;
  assert.ok(batches >= 1);
  assert.deepEqual(ports, [-1, ...Array(batches).fill([0, -1]).flat(), 0]);
  assert.ok(result.scheduler.blockedOutput >= batches);
}

// Each output comes one call late, so the last batch comes out with FINISHED.
async function finishedWithOutput(context) {
  let lastWithFinished = false;
  await runWithKernel(context, (execute, { statuses, memory, rowsetSize }) => {
    let held = null;
    return (state, port, input, output) => {
      const status = execute(state, port, input, output);
      const descriptor = new Uint8Array(memory.buffer, Number(output), rowsetSize);
      const current = descriptor.slice();
      descriptor.fill(0);
      if (held) {
        descriptor.set(held);
      }
      if (Number(status) === statuses.finished) {
        lastWithFinished = held !== null;
      }
      held = Number(input) !== 0 ? current : null;
      return status;
    };
  });
  assert.ok(lastWithFinished);
}

// A status outside the loop fails the task.
async function rejectsStatus(context) {
  await assert.rejects(
    runWithKernel(context, (execute, { statuses }) => (state, port, input, output) => {
      const status = execute(state, port, input, output);
      return Number(input) !== 0 ? status : BigInt(statuses.needInput);
    }),
    /the kernel asks for input 0 after its end/);
  for (const [status, error] of [
    [-1, 'unsupported kernel status -1'],
    [-4, 'unsupported kernel status -4'],
    [1, 'the kernel asks for input 1 of 1'],
  ]) {
    await assert.rejects(
      runWithKernel(context, execute => (state, port, input, output) => {
        execute(state, port, input, output);
        return BigInt(status);
      }),
      new RegExp(error));
  }
}

// Two input ports: a second source feeds the filter's port 1. The kernel reads
// port 1 to its end, then port 0, and filters every batch with the real
// execute; the task feeds each port only when asked and ends it with null.
async function twoPorts(context) {
  const { test, tables, exec } = await filterProject(context);
  const filter = exec.nodes.find(stage => stage.kind === 'kernel');
  const edge = exec.edges.find(item => item.to === filter.id);
  const second = {
    ...exec.nodes.find(stage => stage.id === edge.from),
    id: Math.max(...exec.nodes.map(stage => stage.id)) + 1,
  };
  exec.nodes = [...exec.nodes, second];
  exec.edges = [...exec.edges, { ...edge, from: second.id, input: 1 }];
  const calls = [];
  const result = await runExecWithKernel(context, exec, tables, (execute, { statuses }) =>
    (state, port, input, output) => {
      calls.push([Number(port), Number(input) !== 0]);
      if (Number(port) === statuses.noInput) {
        return 1n;
      }
      if (Number(input) !== 0) {
        execute(state, 0n, input, output);
        return port;
      }
      return Number(port) === 1 ? BigInt(statuses.needInput) : execute(state, 0n, input, output);
    });
  const batches = (calls.length - 3) / 2;
  assert.ok(batches >= 1);
  assert.deepEqual(calls, [
    [-1, false],
    ...Array(batches).fill([1, true]), [1, false],
    ...Array(batches).fill([0, true]), [0, false],
  ]);
  const golden = JSON.parse(readFileSync(test.golden, 'utf8'));
  compareResults(typedResult(exec, result), { ...golden, rows: [...golden.rows, ...golden.rows] }, {
    ordered: false,
  });
  assert.equal(result.memory.liveMB, '0.0');
}

export function tests(context) {
  return [
    { name: 'kernel-task/has-output', run: () => hasOutput(context) },
    { name: 'kernel-task/finished-with-output', run: () => finishedWithOutput(context) },
    { name: 'kernel-task/rejects-status', run: () => rejectsStatus(context) },
    { name: 'kernel-task/two-ports', run: () => twoPorts(context) },
  ];
}
