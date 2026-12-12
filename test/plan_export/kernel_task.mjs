// The browser KernelTask through the status loop of #298. As the C++ tests put
// a test function into the kernel slot, these wrap the execute export of a real
// filter in a JS test kernel.

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

import {
  browserExec,
  caseTables,
  checkResult,
  compareResults,
  exportCase,
  exportRequest,
  fixtureSource,
  runExporter,
  sharedCase,
  typedResult,
} from '../regtest_lib.mjs';

// The plan of operators/filter_project.
async function filterProject(context, options = {}) {
  const test = sharedCase(context.regtest, 'operators/filter_project');
  const { tables, bundle } = await exportCase(test, context.qdb, { options });
  return { test, tables, exec: browserExec(bundle) };
}

// fixtureSource that records the batches it yields: a batch's wasm handle is
// marked released once its last owner lets it go.
function recordingSource(tables, batches) {
  const source = fixtureSource(tables);
  return async function* (stage) {
    for await (const batch of source(stage)) {
      batches.push(batch);
      yield batch;
    }
  };
}

const releasedCount = batches => batches.filter(batch => batch.wasm?.released).length;

// Runs operators/filter_project with the filter's execute replaced by
// kernel(execute, { statuses, memory, rowsetSize }).
async function runWithKernel(context, kernel) {
  const { test, tables, exec } = await filterProject(context);
  const result = await runExecWithKernel(context, exec, tables, kernel);
  checkResult(test, exec, result);
  return result;
}

// Runs `exec` with the filter's execute replaced as runWithKernel does; the
// kernel also gets the env imports and the query module's exports.
async function runExecWithKernel(
    context, exec, tables, kernel, { source = fixtureSource(tables), options = {} } = {}) {
  const entry = exec.nodes.find(stage => stage.kind === 'kernel' && stage.label.startsWith('filter '))
    .entrypoints.execute;
  const instantiate = WebAssembly.instantiate;
  WebAssembly.instantiate = async (module, imports) => {
    const instance = await instantiate(module, imports);
    const execute = kernel(instance.exports[entry], {
      statuses: exec.layout.kernelStatus,
      memory: imports.env.memory,
      rowsetSize: exec.layout.rowset.size,
      env: imports.env,
      exports: instance.exports,
    });
    return { exports: { ...instance.exports, [entry]: execute } };
  };
  try {
    return await context.runtime.executeBrowserPipelineScheduled(exec, source, options);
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
    [-1, 'the kernel failed with status ERROR'],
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

// The kernel keeps every batch past its call and gives them all back at the end
// of its input: each batch is released then, not before.
async function keepAndGiveBack(context) {
  const { tables, exec } = await filterProject(context);
  const batches = [];
  let releasedWhileKept = 0;
  const result = await runExecWithKernel(context, exec, tables, (execute, { statuses, env }) => {
    const kept = [];
    return (state, port, input, output) => {
      if (Number(input) !== 0) {
        kept.push(env.qdb_kernel_keep(input));
        releasedWhileKept += releasedCount(batches);
        return BigInt(statuses.needInput);
      }
      if (Number(port) === statuses.noInput) {
        return BigInt(statuses.needInput);
      }
      for (const batch of kept) {
        env.qdb_kernel_release(batch);
      }
      assert.equal(releasedCount(batches), batches.length);
      return BigInt(statuses.finished);
    };
  }, { source: recordingSource(tables, batches) });
  assert.ok(batches.length >= 1);
  assert.equal(releasedWhileKept, 0);
  assert.equal(result.rows.length, 0);
}

// The kernel keeps every batch and filters them one per call after its input
// ends: the filter takes each into its output, and the kernel forgets it. The
// output releases the batch, once.
async function keepAndTake(context) {
  const { test, tables, exec } = await filterProject(context);
  const batches = [];
  let releasedWhileKept = 0;
  const result = await runExecWithKernel(context, exec, tables, (execute, { statuses, env }) => {
    const kept = [];
    let ended = false;
    return (state, port, input, output) => {
      if (Number(input) !== 0) {
        kept.push(env.qdb_kernel_keep(input));
        releasedWhileKept += releasedCount(batches);
        return BigInt(statuses.needInput);
      }
      ended ||= Number(port) === 0;
      if (!ended) {
        return BigInt(statuses.needInput);
      }
      const batch = kept.shift();
      execute(state, 0n, batch, output);
      env.qdb_kernel_forget(batch);
      return BigInt(kept.length > 0 ? statuses.hasOutput : statuses.finished);
    };
  }, { source: recordingSource(tables, batches) });
  checkResult(test, exec, result);
  assert.ok(batches.length >= 1);
  assert.equal(releasedWhileKept, 0);
  assert.equal(releasedCount(batches), batches.length);
}

// A task that fails while its kernel keeps batches releases them as it is torn
// down.
async function keepAndFail(context) {
  const { tables, exec } = await filterProject(context);
  const batches = [];
  await assert.rejects(runExecWithKernel(context, exec, tables, (execute, { statuses, env }) =>
    (state, port, input, output) => {
      if (Number(input) !== 0) {
        env.qdb_kernel_keep(input);
        return BigInt(statuses.needInput);
      }
      return Number(port) === statuses.noInput ? BigInt(statuses.needInput) : -4n;
    }, { source: recordingSource(tables, batches) }), /unsupported kernel status -4/);
  assert.ok(batches.length >= 1);
  assert.equal(releasedCount(batches), batches.length);
}

// A call that fails after a take releases the taken batch through the output it
// was building; the task's teardown releases the batches still kept.
async function takeAndThrow(context) {
  const { tables, exec } = await filterProject(context);
  const batches = [];
  await assert.rejects(runExecWithKernel(context, exec, tables, (execute, { statuses, env }) => {
    const kept = [];
    return (state, port, input, output) => {
      if (Number(input) !== 0) {
        kept.push(env.qdb_kernel_keep(input));
        return BigInt(statuses.needInput);
      }
      if (Number(port) === statuses.noInput) {
        return BigInt(statuses.needInput);
      }
      const batch = kept.shift();
      execute(state, 0n, batch, output);
      env.qdb_kernel_forget(batch);
      throw new Error('the kernel fails after a take');
    };
  }, { source: recordingSource(tables, batches) }), /the kernel fails after a take/);
  assert.ok(batches.length >= 1);
  assert.equal(releasedCount(batches), batches.length);
}

// A second keep of a batch fails instead of returning a copy that owns nothing.
async function keepTwice(context) {
  const { tables, exec } = await filterProject(context);
  const batches = [];
  await assert.rejects(runExecWithKernel(context, exec, tables, (execute, { statuses, env }) =>
    (state, port, input, output) => {
      if (Number(input) !== 0) {
        env.qdb_kernel_keep(input);
        env.qdb_kernel_keep(input);
      }
      return BigInt(statuses.needInput);
    }, { source: recordingSource(tables, batches) }),
    /qdb_kernel_keep: the batch is not the call's input, or is kept already/);
  assert.ok(batches.length >= 1);
  assert.equal(releasedCount(batches), batches.length);
}

// A filter feeding operators/aggregate's GROUP BY. Its kernel groups every
// input batch in a table of the aggregate's own kernel and reports it through
// qdb_observe_hash, as an aggregate kernel does: the filter stage's counters
// show the table the aggregate stage shows.
async function observesHash(context) {
  const test = sharedCase(context.regtest, 'operators/aggregate');
  const tables = caseTables(test);
  const options = { operatorInstrumentation: true };
  const exec = browserExec(await runExporter(context.qdb, exportRequest(
    'SELECT k AS k, sum(v) AS s FROM t WHERE v >= 0 GROUP BY k;', tables, options)));
  const aggregate = exec.nodes.find(stage => stage.kind === 'aggregate');
  const table = exec.layout.hashTable.size;
  const result = await runExecWithKernel(context, exec, tables, (execute, { memory, env, exports }) => {
    const dispatch = exports[aggregate.entrypoints.agg_dispatch];
    let ht = null;
    return (state, port, input, output) => {
      if (ht === null) {
        // A wasm pointer, a BigInt under wasm64.
        ht = env.qdb_alloc(BigInt(table));
        new Uint8Array(memory.buffer, Number(ht), table).fill(0);
        assert.notEqual(dispatch(ht, typeof ht === 'bigint' ? 0n : 0, 8n, 0n), 0n);
        env.qdb_observe_hash(ht, 0n, 0n, 0, 0n);
      }
      if (Number(input) !== 0) {
        assert.ok(dispatch(ht, input, 0n, 1n) >= 0n);
        env.qdb_observe_hash(ht, 0n, 0n, 0, 0n);
      } else if (Number(port) === 0) {
        env.qdb_observe_hash_released(0n);
      }
      return execute(state, port, input, output);
    };
  }, { options });
  checkResult(test, exec, result);
  const stageOf = node => result.operator_instrumentation.stages.find(
    stage => stage.stage_id === (node.stageId ?? node.id));
  const filter = stageOf(
    exec.nodes.find(stage => stage.kind === 'kernel' && stage.label.startsWith('filter ')));
  const grouped = stageOf(aggregate);
  assert.equal(filter.groups, 4);
  assert.equal(filter.hash_capacity, grouped.hash_capacity);
  assert.equal(filter.rehashes, 0);
  assert.equal(filter.hash_memory_peak_bytes, grouped.hash_memory_peak_bytes);
  assert.equal(filter.build_memory_peak_bytes, filter.hash_memory_peak_bytes);
}

// The kernel reports what it keeps and the table it builds through the env; the
// filter stage's counters show them.
async function observes(context) {
  const instrumented = { operatorInstrumentation: true };
  const { test, tables, exec } = await filterProject(context, instrumented);
  const result = await runExecWithKernel(context, exec, tables, (execute, { env }) =>
    (state, port, input, output) => {
      if (Number(input) === 0) {
        if (Number(port) === 0) {
          env.qdb_observe_hash_released(0n);
        }
        return execute(state, port, input, output);
      }
      const kept = env.qdb_kernel_keep(input);
      env.qdb_observe_retained(kept, 0n);
      env.qdb_observe_build_table(0n, 3n, 8n, 100n);
      const status = execute(state, port, kept, output);
      env.qdb_observe_released(kept, 0n);
      env.qdb_kernel_forget(kept);
      return status;
    }, { options: instrumented });
  checkResult(test, exec, result);
  const node = exec.nodes.find(stage => stage.kind === 'kernel' && stage.label.startsWith('filter '));
  const filter = result.operator_instrumentation.stages.find(
    stage => stage.stage_id === (node.stageId ?? node.id));
  assert.equal(filter.groups, 3);
  assert.equal(filter.hash_capacity, 8);
  assert.equal(filter.hash_memory_peak_bytes, 100);
  assert.equal(filter.retained_input_bytes, 0);
  assert.ok(filter.retained_input_peak_bytes > 0);
  assert.equal(filter.build_memory_peak_bytes, filter.retained_input_peak_bytes + 100);
}

export function tests(context) {
  return [
    { name: 'kernel-task/has-output', run: () => hasOutput(context) },
    { name: 'kernel-task/finished-with-output', run: () => finishedWithOutput(context) },
    { name: 'kernel-task/rejects-status', run: () => rejectsStatus(context) },
    { name: 'kernel-task/two-ports', run: () => twoPorts(context) },
    { name: 'kernel-task/keep-give-back', run: () => keepAndGiveBack(context) },
    { name: 'kernel-task/keep-take', run: () => keepAndTake(context) },
    { name: 'kernel-task/keep-fail', run: () => keepAndFail(context) },
    { name: 'kernel-task/take-throw', run: () => takeAndThrow(context) },
    { name: 'kernel-task/keep-twice', run: () => keepTwice(context) },
    { name: 'kernel-task/observes', run: () => observes(context) },
    { name: 'kernel-task/observes-hash', run: () => observesHash(context) },
  ];
}
