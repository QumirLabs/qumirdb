import { asyncBufferFromBlob } from './browser_parquet.js';

const DB_NAME = 'qumirdb-browser-storage';
const DB_VERSION = 2;
const DATASET_STORE = 'datasets';
const WORKSPACE_STORE = 'workspaceState';

let dbPromise = null;

function openDb() {
  if (dbPromise) {
    return dbPromise;
  }
  dbPromise = new Promise((resolve, reject) => {
    const request = indexedDB.open(DB_NAME, DB_VERSION);
    request.onupgradeneeded = () => {
      const db = request.result;
      if (!db.objectStoreNames.contains(DATASET_STORE)) {
        db.createObjectStore(DATASET_STORE, { keyPath: 'id' });
      }
      // Out-of-line keys: value is the workspace slot, key is `${query}:${dataset}`.
      if (!db.objectStoreNames.contains(WORKSPACE_STORE)) {
        db.createObjectStore(WORKSPACE_STORE);
      }
    };
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
  return dbPromise;
}

function withNamedStore(storeName, mode, fn) {
  return openDb().then(db => new Promise((resolve, reject) => {
    const tx = db.transaction(storeName, mode);
    const store = tx.objectStore(storeName);
    const result = fn(store);
    tx.oncomplete = () => resolve(result);
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error);
  }));
}

export async function getWorkspaceState(key) {
  return withNamedStore(WORKSPACE_STORE, 'readonly',
    store => requestResult(store.get(key)));
}

export async function putWorkspaceState(key, value) {
  await withNamedStore(WORKSPACE_STORE, 'readwrite',
    store => store.put(value, key));
}

export async function deleteWorkspaceState(key) {
  await withNamedStore(WORKSPACE_STORE, 'readwrite',
    store => store.delete(key));
}

async function withStore(mode, fn) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(DATASET_STORE, mode);
    const store = tx.objectStore(DATASET_STORE);
    const result = fn(store);
    tx.oncomplete = () => resolve(result);
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error);
  });
}

function requestResult(request) {
  return new Promise((resolve, reject) => {
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}

async function datasetsDir(create = true) {
  if (!navigator.storage?.getDirectory) {
    throw new Error('OPFS is not available in this browser');
  }
  const root = await navigator.storage.getDirectory();
  return root.getDirectoryHandle('datasets', { create });
}

async function writeOpfsFile(datasetId, file) {
  const root = await datasetsDir(true);
  const dir = await root.getDirectoryHandle(datasetId, { create: true });
  const handle = await dir.getFileHandle(file.name, { create: true });
  const writable = await retryWhileLocked(() => handle.createWritable());
  await writable.write(file);
  await writable.close();
  return `datasets/${datasetId}/${file.name}`;
}

export async function writeOpfsStoredFile(datasetId, file) {
  return {
    name: file.name,
    size: file.size,
    type: file.type || 'application/octet-stream',
    opfsPath: await writeOpfsFile(datasetId, file)
  };
}

export async function writeOpfsFileStream(datasetId, fileName, stream, options = {}) {
  const root = await datasetsDir(true);
  const dir = await root.getDirectoryHandle(datasetId, { create: true });
  const handle = await dir.getFileHandle(fileName, { create: true });
  const writable = await retryWhileLocked(() => handle.createWritable());
  const reader = stream.getReader();
  let size = 0;
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) {
        break;
      }
      await writable.write(value);
      size += value.byteLength;
      options.onProgress?.(size);
    }
    await writable.close();
  } catch (error) {
    try {
      await writable.abort?.();
    } catch {
      // The original error is more useful.
    }
    throw error;
  }
  return {
    name: fileName,
    size,
    type: options.type || 'application/octet-stream',
    opfsPath: `datasets/${datasetId}/${fileName}`
  };
}

// A dataset file as a hyparquet AsyncBuffer for one query; close() ends it.
// Every file has readInto(view, at), which reads straight into a view of wasm
// memory. Where the browser has read-only sync access handles (Chrome) it goes
// through one, zero-copy; the handle blocks writes and removal of the file until
// it is closed. Otherwise (Safari, or the file is open for writing) it is a copy
// out of the File.
export async function openOpfsFile(datasetId, fileName) {
  const root = await datasetsDir(false);
  const dir = await root.getDirectoryHandle(datasetId, { create: false });
  const handle = await dir.getFileHandle(fileName, { create: false });
  const access = await openReadOnlyAccessHandle(handle);
  if (!access) {
    return openFileCopy(await handle.getFile(), fileName);
  }
  const byteLength = access.getSize();
  const readInto = (view, at) => {
    if (access.read(view, { at }) !== view.length) {
      throw new Error(`short read of ${fileName} at ${at}`);
    }
  };
  return {
    byteLength,
    readInto,
    slice(start, end = byteLength) {
      const bytes = new Uint8Array(end - start);
      readInto(bytes, start);
      return bytes.buffer;
    },
    close() {
      access.close();
    }
  };
}

// Synchronous, so the decoder needs no async reads; FileReaderSync is in dedicated workers.
function openFileCopy(file, fileName) {
  const reader = new FileReaderSync();
  const readInto = (view, at) => {
    const bytes = reader.readAsArrayBuffer(file.slice(at, at + view.length));
    if (bytes.byteLength !== view.length) {
      throw new Error(`short read of ${fileName} at ${at}`);
    }
    view.set(new Uint8Array(bytes));
  };
  return {
    ...asyncBufferFromBlob(file),
    readInto,
    close() {}
  };
}

// False without access modes: the handle would be exclusive (Safari, Firefox).
function readOnlySyncAccessSupported() {
  return typeof FileSystemFileHandle !== 'undefined'
    && typeof FileSystemFileHandle.prototype.createSyncAccessHandle === 'function'
    && typeof FileSystemSyncAccessHandle !== 'undefined'
    && 'mode' in FileSystemSyncAccessHandle.prototype;
}

// Null where the read-only handle is unavailable: no access modes or another
// context has the file open for writing.
async function openReadOnlyAccessHandle(handle) {
  if (!readOnlySyncAccessSupported()) {
    return null;
  }
  try {
    return await handle.createSyncAccessHandle({ mode: 'read-only' });
  } catch (error) {
    if (error?.name === 'NoModificationAllowedError') {
      return null;
    }
    throw error;
  }
}

// A cancelled query's worker keeps its sync access handles until Chrome has
// terminated it, about 2 s when it is busy; until then OPFS refuses to write
// or remove the file.
async function retryWhileLocked(fn) {
  for (let attempt = 1; ; ++attempt) {
    try {
      return await fn();
    } catch (error) {
      if (error?.name !== 'NoModificationAllowedError' || attempt === 100) {
        throw error;
      }
      await new Promise(resolve => setTimeout(resolve, 50));
    }
  }
}

async function removeOpfsFile(datasetId, fileName) {
  try {
    const root = await datasetsDir(false);
    const dir = await root.getDirectoryHandle(datasetId, { create: false });
    await retryWhileLocked(() => dir.removeEntry(fileName));
  } catch {
    // Metadata deletion is authoritative; OPFS cleanup is best effort.
  }
}

function tableNameFromFile(fileName) {
  return fileName
    .replace(/[.]parquet$/i, '')
    .replace(/[^A-Za-z0-9_]+/g, '_')
    .replace(/^_+|_+$/g, '') || 'table';
}

export async function listBrowserDatasets() {
  return withStore('readonly', store =>
    requestResult(store.getAll())
  );
}

export async function saveBrowserDataset(dataset) {
  await withStore('readwrite', store => {
    store.put(dataset);
  });
}

export async function deleteBrowserDataset(datasetId) {
  await withStore('readwrite', store => {
    store.delete(datasetId);
  });

  try {
    const root = await datasetsDir(false);
    await retryWhileLocked(() => root.removeEntry(datasetId, { recursive: true }));
  } catch {
    // Metadata deletion is authoritative; OPFS cleanup is best effort.
  }
}

// A download writes its files before it saves the metadata, so its directory
// looks orphaned meanwhile. It holds this lock (shared) for that time, and the
// sweep skips the page load while any tab holds it.
const DOWNLOAD_LOCK = 'qumirdb-dataset-download';

export function withDownloadLock(fn) {
  return navigator.locks ? navigator.locks.request(DOWNLOAD_LOCK, { mode: 'shared' }, fn) : fn();
}

// Removes OPFS dataset directories that have no metadata, left by a delete
// that gave up on a locked file. A directory locked by another tab is skipped.
export async function sweepOrphanOpfsDatasets() {
  if (!navigator.locks) {
    return;
  }
  await navigator.locks.request(DOWNLOAD_LOCK, { ifAvailable: true }, async lock => {
    if (lock) {
      await sweepUnlocked();
    }
  });
}

async function sweepUnlocked() {
  // Read inside the lock: a snapshot taken earlier could miss a new dataset.
  const knownIds = new Set((await listBrowserDatasets()).map(item => item.id));
  const root = await datasetsDir(false).catch(() => null);
  if (!root) {
    return;
  }
  const names = [];
  for await (const [name, entry] of root.entries()) {
    if (entry.kind === 'directory' && !knownIds.has(name)) {
      names.push(name);
    }
  }
  for (const name of names) {
    try {
      await root.removeEntry(name, { recursive: true });
    } catch {
      // Locked by another tab, or already gone; the next page load retries.
    }
  }
}

export async function createBrowserDataset(name) {
  const id = crypto.randomUUID();
  const dataset = {
    id,
    name,
    source: {
      kind: 'browser',
      storage: 'opfs',
      files: []
    },
    tables: []
  };
  await saveBrowserDataset(dataset);
  return dataset;
}

export async function renameBrowserDataset(dataset, name) {
  const updated = {
    ...dataset,
    name
  };
  await saveBrowserDataset(updated);
  return updated;
}

export async function addFilesToBrowserDataset(dataset, files, tables) {
  const storedFiles = [];
  for (const file of files) {
    storedFiles.push(await writeOpfsStoredFile(dataset.id, file));
  }
  return addStoredFilesToBrowserDataset(dataset, storedFiles, tables);
}

export async function addStoredFilesToBrowserDataset(dataset, storedFiles, tables) {
  const fileNames = new Set(storedFiles.map(file => file.name));
  const tableItems = tables.map(table => ({
    ...table,
    sourceFile: table.sourceFile || `${table.name}.parquet`
  }));
  const tableSourceFiles = new Set(tableItems.map(table => table.sourceFile));
  const tableNames = new Set(tableItems.map(table => table.name));
  const source = dataset.source || {};
  const updated = {
    ...dataset,
    source: {
      ...source,
      kind: 'browser',
      storage: 'opfs',
      files: [
        ...(source.files || []).filter(file => !fileNames.has(file.name)),
        ...storedFiles
      ]
    },
    tables: [
      ...(dataset.tables || []).filter(table => {
        const sourceFile = table.sourceFile || `${table.name}.parquet`;
        return !tableSourceFiles.has(sourceFile) && !tableNames.has(table.name);
      }),
      ...tableItems
    ]
  };
  await saveBrowserDataset(updated);
  return updated;
}

export async function removeFileFromBrowserDataset(dataset, fileName) {
  await removeOpfsFile(dataset.id, fileName);

  const tableName = tableNameFromFile(fileName);
  const source = dataset.source || {};
  const updated = {
    ...dataset,
    source: {
      ...source,
      files: (source.files || []).filter(file => file.name !== fileName)
    },
    tables: (dataset.tables || []).filter(table => {
      const sourceFile = table.sourceFile || `${table.name}.parquet`;
      return sourceFile !== fileName && table.name !== tableName;
    })
  };
  await saveBrowserDataset(updated);
  return updated;
}
