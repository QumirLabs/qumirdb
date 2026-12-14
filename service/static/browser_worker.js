import { openOpfsFile } from './browser_storage.js';
import { readParquetWasmColumnBatches } from './browser_parquet.js';
import { executeBrowserPipelineScheduled } from './browser_runtime.js';
import { parquetReaderFor, parquetReaderUnavailable } from './parquet_reader.js';

self.onmessage = async event => {
  const message = event.data || {};
  if (message.type === 'probe') {
    self.postMessage({ type: 'reader-status', reason: await parquetReaderUnavailable(message.bits === 32 ? 4 : 8) });
    return;
  }
  if (message.type !== 'run') {
    return;
  }

  try {
    const progress = createProgressTracker(message.exec, message.dataset);
    const files = new Map();
    // Columns hyparquet read instead of the module, by cause.
    const fallbacks = new Map();
    let result;
    try {
      result = await executeBrowserPipelineScheduled(
        message.exec,
        (stage, onProgress, runtime) => readBrowserSourceBatches(
          message.dataset, files, fallbacks, stage, progress.wrap(stage, onProgress), runtime),
        {
          onProgress(update) {
            self.postMessage({ type: 'progress', progress: update });
          }
        });
    } finally {
      await closeFiles(files);
    }
    self.postMessage({
      type: 'result',
      result,
      parquetFallbacks: [...fallbacks].map(([cause, columns]) => ({ cause, columns: [...columns] })),
    });
  } catch (error) {
    self.postMessage({
      type: 'error',
      error: {
        message: error.message || String(error),
        stack: error.stack || '',
      },
    });
  }
};

function createProgressTracker(exec, dataset) {
  if (!Array.isArray(exec.nodes)) {
    throw new Error('exec plan is missing graph nodes');
  }
  const sources = exec.nodes.filter(node => node.kind === 'source');
  const items = sources.map((stage, index) => {
    const key = String(stage.id ?? `${stage.table}:${index}`);
    return {
      key,
      total: sourceTotalUnits(dataset, stage),
      processed: 0,
    };
  });
  const byKey = new Map(items.map(item => [item.key, item]));

  const sourceKey = stage => String(stage.id ?? `${stage.table}:0`);

  const publish = (onProgress) => {
    const completedUnits = items.reduce(
      (sum, item) => sum + Math.min(item.processed, item.total), 0);
    const totalUnits = Math.max(
      items.reduce((sum, item) => sum + item.total, 0),
      1);
    onProgress({
      phase: 'read',
      completedUnits,
      totalUnits,
      sourceCount: items.length,
    });
  };

  return {
    wrap(stage, onProgress) {
      const key = sourceKey(stage);
      const item = byKey.get(key);
      if (!item) {
        return update => onProgress(update);
      }
      publish(onProgress);
      return update => {
        if (update?.totalUnits) {
          item.total = Number(update.totalUnits);
        }
        if (update?.completedUnits != null) {
          item.processed = Number(update.completedUnits);
        }
        publish(onProgress);
      };
    }
  };
}

function sourceTotalUnits(dataset, stage) {
  const table = (dataset.tables || []).find(item => item.name === stage.table);
  const rows = Number(table?.stats?.rows || 0);
  const columns = Math.max((stage.columns || []).length, 1);
  return Math.max(rows * columns, 1);
}

// Dataset files stay open for the whole query, one reader per file.
async function closeFiles(files) {
  for (const opened of files.values()) {
    try {
      (await opened).close();
    } catch {
      // A file that failed to open has already failed the query.
    }
  }
}

async function* readBrowserSourceBatches(dataset, files, fallbacks, stage, onProgress, runtime) {
  if (!runtime?.shared?.arena || !runtime?.layout) {
    throw new Error('browser source needs shared wasm runtime context');
  }
  const table = (dataset.tables || []).find(item => item.name === stage.table);
  if (!table) {
    throw new Error(`table not found in dataset: ${stage.table}`);
  }
  const fileName = table.sourceFile || `${table.name}.parquet`;
  if (!files.has(fileName)) {
    files.set(fileName, openOpfsFile(dataset.id, fileName));
  }
  const file = await files.get(fileName);
  const onFallback = (column, cause) => {
    fallbacks.set(cause, (fallbacks.get(cause) || new Set()).add(column));
  };
  if (file.busy) {
    onFallback(fileName, 'file is open for writing');
  }
  // The reader module needs reads into wasm memory (readInto).
  const reader = file.readInto ? await parquetReaderFor(runtime) : null;
  for await (const batch of readParquetWasmColumnBatches(file, stage.columns, {
    onProgress,
    arena: runtime.shared.arena,
    layout: runtime.layout,
    reader,
    onFallback,
  })) {
    yield batch;
  }
}
