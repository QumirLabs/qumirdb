// The browser KernelTask through the status loop of #298. As the C++ tests put
// a test function into the kernel slot, these wrap the execute export of a real
// filter in a JS test kernel.

import assert from 'node:assert/strict';

import {
  browserExec,
  checkResult,
  exportCase,
  fixtureSource,
  sharedCase,
} from '../regtest_lib.mjs';

// Runs operators/filter_project with the filter's execute replaced by
// kernel(execute, { statuses, memory, rowsetSize }).
async function runWithKernel(context, kernel) {
  const test = sharedCase(context.regtest, 'operators/filter_project');
  const { tables, bundle } = await exportCase(test, context.qdb);
  const exec = browserExec(bundle);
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
    const result = await context.runtime.executeBrowserPipelineScheduled(exec, fixtureSource(tables));
    checkResult(test, exec, result);
    return result;
  } finally {
    WebAssembly.instantiate = instantiate;
  }
}

// HAS_OUTPUT after each batch: the one-slot output is full, so the task blocks
// before the call without input, and resumes with port -1 once it drains.
async function hasOutput(context) {
  const ports = [];
  const result = await runWithKernel(context, (execute, { statuses }) => (state, port, input, output) => {
    ports.push(Number(port));
    if (Number(port) === statuses.noInput) {
      return BigInt(statuses.needInput);
    }
    const status = execute(state, port, input, output);
    return Number(input) !== 0 ? BigInt(statuses.hasOutput) : status;
  });
  const batches = (ports.length - 1) / 2;
  assert.ok(batches >= 1);
  assert.deepEqual(ports, [...Array(batches).fill([0, -1]).flat(), 0]);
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
  for (const status of [-1, 1]) {
    await assert.rejects(
      runWithKernel(context, execute => (state, port, input, output) => {
        execute(state, port, input, output);
        return BigInt(status);
      }),
      new RegExp(`unsupported kernel status ${status}`));
  }
}

export function tests(context) {
  return [
    { name: 'kernel-task/has-output', run: () => hasOutput(context) },
    { name: 'kernel-task/finished-with-output', run: () => finishedWithOutput(context) },
    { name: 'kernel-task/rejects-status', run: () => rejectsStatus(context) },
  ];
}
