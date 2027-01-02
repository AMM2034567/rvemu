/* Web Worker hosting either rv32emu.wasm (RV32IMA) or rv64emu.wasm (RV64GC + Sv39 + 2x virtio-blk + virtio-net). */

if (typeof importScripts === "function") {
  importScripts("net.js?v=10", "extfs.js?v=1", "jit_arena.js?v=1");
}

const RV32_RAM_BASE = 0x80000000;
const RV64_RAM_BASE = 0x80000000;
const RV64_KERNEL_OFFSET = 0x200000;
const SECTOR_SIZE = 512;

const STATUS_OK = 0;
const STATUS_WFI = 1;
const STATUS_POWEROFF = 2;
const STATUS_REBOOT = 3;
const STATUS_FAULT = 4;
const STATUS_JIT_REQ = 5;

let arch = "rv32"; // "rv32" | "rv64"
let wasm32 = null;
let wasm64 = null;
let wasm = null;
let jit64 = null;
let jitEnabled = false;

let savedFbWidth = 800;
let savedFbHeight = 600;
let running = false;
let runToken = 0;
let loopTimer = null;
let tickScheduled = false;
let lastTimeMs = 0;
let lastStatsMs = 0;
let lastInstret = 0;

const tickChannel = typeof MessageChannel !== "undefined" ? new MessageChannel() : null;
if (tickChannel) {
  tickChannel.port1.onmessage = () => {
    tickScheduled = false;
    tick();
  };
}

function stopLoop() {
  running = false;
  runToken++;
  if (loopTimer) {
    clearTimeout(loopTimer);
    loopTimer = null;
  }
  tickScheduled = false;
}

function scheduleNextTick(isWfi) {
  if (!running) return;
  if (isWfi) {
    if (!loopTimer) {
      const tok = runToken;
      loopTimer = setTimeout(() => {
        loopTimer = null;
        if (running && tok === runToken) tick();
      }, 8);
    }
    return;
  }
  if (tickChannel) {
    if (!tickScheduled) {
      tickScheduled = true;
      tickChannel.port2.postMessage(null);
    }
  } else if (!loopTimer) {
    const tok = runToken;
    loopTimer = setTimeout(() => {
      loopTimer = null;
      if (running && tok === runToken) tick();
    }, 0);
  }
}

let savedImage = null;
let savedDtb = null;
let savedBios = null;
let savedInitrd = null;
let savedInitrdAddr = 0;
let savedRamMb = 64;
let isoLazyMode = false;

/* In-memory Uint8Array OR lazy File/Blob (via FileReaderSync + LRU chunk cache)
 * + Copy-on-Write 512-byte sector overlay backed by IndexedDB. */
const CHUNK_SIZE = 128 * 1024; // 128 KiB (256 x 512B sectors)
const MAX_CACHED_CHUNKS = 32;  // 4 MiB max read cache

let baseDisk = null;
let baseDiskFile = null;
let baseDiskSize = 0; // Padded to multiple of SECTOR_SIZE
let vdaReadOnly = false;
let diskReader = null;
let diskChunkCache = new Map();
let diskReadErrorLogged = false;
let diskKey = null;
let cowSectors = new Map();
let pendingFlush = new Set();
let flushTimer = null;
let idbPromise = null;
let persistState = "off"; // "off" | "saving" | "saved" | "error"

/* Slot 1 (/dev/vdb): sparse writable virtual disk backed by IndexedDB (0 RAM for unwritten sectors) */
let vdbSizeBytes = 0;
let vdbKey = null;
let vdbSectors = new Map();
let vdbPendingFlush = new Set();
let vdbPendingDelete = new Set();
let vdbFlushTimer = null;
let vdbPersistState = "off"; // "off" | "saving" | "saved" | "error"

const IDB_NAME = "rvemu-cow-v1";
const IDB_STORE = "sectors";

function openCowDb() {
  if (idbPromise) return idbPromise;
  idbPromise = new Promise((resolve, reject) => {
    if (typeof indexedDB === "undefined") {
      reject(new Error("IndexedDB unavailable"));
      return;
    }
    const req = indexedDB.open(IDB_NAME, 1);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains(IDB_STORE)) {
        db.createObjectStore(IDB_STORE, { keyPath: ["disk", "sector"] });
      }
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error || new Error("IndexedDB open failed"));
  });
  return idbPromise;
}

function computeDiskKey(name, bytes) {
  let h = 0x811c9dc5 >>> 0;
  const mix = (start, len) => {
    const end = Math.min(bytes.byteLength, start + len);
    for (let i = start; i < end; i++) {
      h ^= bytes[i];
      h = Math.imul(h, 0x01000193) >>> 0;
    }
  };
  mix(0, 4096);
  if (bytes.byteLength > 4096) {
    mix(bytes.byteLength - 4096, 4096);
  }
  return `${name || "disk"}:${bytes.byteLength}:${h.toString(16).padStart(8, "0")}`;
}

function computeDiskKeyFromFile(name, file) {
  let h = 0x811c9dc5 >>> 0;
  const mixBytes = (bytes) => {
    for (let i = 0; i < bytes.byteLength; i++) {
      h ^= bytes[i];
      h = Math.imul(h, 0x01000193) >>> 0;
    }
  };
  const headEnd = Math.min(file.size, 4096);
  if (headEnd > 0) {
    mixBytes(new Uint8Array(diskReader.readAsArrayBuffer(file.slice(0, headEnd))));
  }
  if (file.size > 4096) {
    const tailStart = file.size - 4096;
    mixBytes(new Uint8Array(diskReader.readAsArrayBuffer(file.slice(tailStart, file.size))));
  }
  return `${name || "disk"}:${file.size}:${h.toString(16).padStart(8, "0")}`;
}

function readDiskChunk(chunkIndex) {
  let chunk = diskChunkCache.get(chunkIndex);
  if (chunk) {
    // Promote to most-recently-used
    diskChunkCache.delete(chunkIndex);
    diskChunkCache.set(chunkIndex, chunk);
    return chunk;
  }
  const start = chunkIndex * CHUNK_SIZE;
  const end = Math.min(baseDiskFile.size, start + CHUNK_SIZE);
  const readLen = Math.max(0, end - start);
  const raw = new Uint8Array(diskReader.readAsArrayBuffer(baseDiskFile.slice(start, end)));
  const paddedLen = Math.min(CHUNK_SIZE, Math.ceil(readLen / SECTOR_SIZE) * SECTOR_SIZE);
  if (raw.byteLength === paddedLen) {
    chunk = raw;
  } else {
    chunk = new Uint8Array(paddedLen);
    chunk.set(raw, 0);
  }
  if (diskChunkCache.size >= MAX_CACHED_CHUNKS) {
    const oldestKey = diskChunkCache.keys().next().value;
    diskChunkCache.delete(oldestKey);
  }
  diskChunkCache.set(chunkIndex, chunk);
  return chunk;
}

async function loadCowFromDb(key) {
  cowSectors.clear();
  pendingFlush.clear();
  if (flushTimer) { clearTimeout(flushTimer); flushTimer = null; }
  if (!key) {
    persistState = "off";
    return;
  }
  try {
    const db = await openCowDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, "readonly");
      const store = tx.objectStore(IDB_STORE);
      const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
      const req = store.openCursor(range);
      req.onsuccess = () => {
        const cur = req.result;
        if (cur) {
          const rec = cur.value;
          cowSectors.set(rec.sector, new Uint8Array(rec.data));
          cur.continue();
        }
      };
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    persistState = "saved";
  } catch (err) {
    persistState = "error";
    self.postMessage({ type: "tx", text: `\x1b[33m[cow] IndexedDB unavailable (${err.message}); using memory only\x1b[0m\r\n` });
  }
}

async function flushCowToDb() {
  if (flushTimer) { clearTimeout(flushTimer); flushTimer = null; }
  if (!diskKey || pendingFlush.size === 0 || persistState === "error") return;

  const batch = Array.from(pendingFlush);
  pendingFlush.clear();
  persistState = "saving";
  const key = diskKey;

  try {
    const db = await openCowDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, "readwrite");
      const store = tx.objectStore(IDB_STORE);
      for (const sec of batch) {
        const data = cowSectors.get(sec);
        if (data) {
          store.put({ disk: key, sector: sec, data: data.slice(0) });
        }
      }
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    persistState = pendingFlush.size > 0 ? "saving" : "saved";
  } catch {
    persistState = "error";
  }
  sendStats(running ? "running" : "halted");
}

function scheduleCowFlush() {
  if (!diskKey || persistState === "error") return;
  persistState = "saving";
  if (flushTimer) return;
  flushTimer = setTimeout(() => { flushCowToDb(); }, 120);
}

async function clearCowOverlay() {
  if (flushTimer) { clearTimeout(flushTimer); flushTimer = null; }
  pendingFlush.clear();
  cowSectors.clear();
  if (diskKey && persistState !== "error") {
    const key = diskKey;
    try {
      const db = await openCowDb();
      await new Promise((resolve, reject) => {
        const tx = db.transaction(IDB_STORE, "readwrite");
        const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
        tx.objectStore(IDB_STORE).delete(range);
        tx.oncomplete = () => resolve();
        tx.onerror = () => reject(tx.error);
      });
      persistState = "saved";
    } catch {
      persistState = "error";
    }
  }
  sendStats(running ? "running" : "halted");
}

function isAllZeroSector(bytes) {
  for (let i = 0; i < bytes.byteLength; i++) {
    if (bytes[i] !== 0) return false;
  }
  return true;
}

async function loadVdbFromDb(key) {
  vdbSectors.clear();
  vdbPendingFlush.clear();
  vdbPendingDelete.clear();
  if (vdbFlushTimer) { clearTimeout(vdbFlushTimer); vdbFlushTimer = null; }
  if (!key) {
    vdbPersistState = "off";
    return;
  }
  try {
    const db = await openCowDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, "readonly");
      const store = tx.objectStore(IDB_STORE);
      const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
      const req = store.openCursor(range);
      req.onsuccess = () => {
        const cur = req.result;
        if (cur) {
          const rec = cur.value;
          vdbSectors.set(rec.sector, new Uint8Array(rec.data));
          cur.continue();
        }
      };
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    vdbPersistState = "saved";
  } catch (err) {
    vdbPersistState = "error";
    self.postMessage({ type: "tx", text: `\x1b[33m[vdb] IndexedDB unavailable (${err.message}); using memory only\x1b[0m\r\n` });
  }
}

async function flushVdbToDb() {
  if (vdbFlushTimer) { clearTimeout(vdbFlushTimer); vdbFlushTimer = null; }
  if (!vdbKey || (vdbPendingFlush.size === 0 && vdbPendingDelete.size === 0) || vdbPersistState === "error") return;

  const writes = Array.from(vdbPendingFlush);
  const deletes = Array.from(vdbPendingDelete);
  vdbPendingFlush.clear();
  vdbPendingDelete.clear();
  vdbPersistState = "saving";
  const key = vdbKey;

  try {
    const db = await openCowDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(IDB_STORE, "readwrite");
      const store = tx.objectStore(IDB_STORE);
      for (const sec of deletes) {
        if (!vdbSectors.has(sec)) {
          store.delete([key, sec]);
        }
      }
      for (const sec of writes) {
        const data = vdbSectors.get(sec);
        if (data) {
          store.put({ disk: key, sector: sec, data: data.slice(0) });
        }
      }
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    vdbPersistState = (vdbPendingFlush.size > 0 || vdbPendingDelete.size > 0) ? "saving" : "saved";
  } catch {
    vdbPersistState = "error";
  }
  sendStats(running ? "running" : "halted");
}

function scheduleVdbFlush() {
  if (!vdbKey || vdbPersistState === "error") return;
  vdbPersistState = "saving";
  if (vdbFlushTimer) return;
  vdbFlushTimer = setTimeout(() => { flushVdbToDb(); }, 120);
}

function vdbKeyForMb(mb) {
  return `vdb:default:${mb}m`;
}

async function readSectorsFromDb(key) {
  const map = new Map();
  const db = await openCowDb();
  await new Promise((resolve, reject) => {
    const tx = db.transaction(IDB_STORE, "readonly");
    const store = tx.objectStore(IDB_STORE);
    const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
    const req = store.getAll(range);
    req.onsuccess = () => {
      const list = req.result || [];
      for (let i = 0; i < list.length; i++) {
        const rec = list[i];
        map.set(rec.sector, new Uint8Array(rec.data));
      }
    };
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
  return map;
}

async function wipeVdbOverlay(targetMb) {
  const mb = targetMb > 0 ? targetMb : (vdbSizeBytes > 0 ? Math.round(vdbSizeBytes / (1024 * 1024)) : 0);
  const key = mb > 0 ? vdbKeyForMb(mb) : vdbKey;
  const affectsActive = key && key === vdbKey;

  if (affectsActive) {
    if (vdbFlushTimer) { clearTimeout(vdbFlushTimer); vdbFlushTimer = null; }
    vdbPendingFlush.clear();
    vdbPendingDelete.clear();
    vdbSectors.clear();
  }
  let ok = false;
  if (key && (!affectsActive || vdbPersistState !== "error")) {
    try {
      const db = await openCowDb();
      await new Promise((resolve, reject) => {
        const tx = db.transaction(IDB_STORE, "readwrite");
        const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
        tx.objectStore(IDB_STORE).delete(range);
        tx.oncomplete = () => resolve();
        tx.onerror = () => reject(tx.error);
      });
      if (affectsActive) vdbPersistState = "saved";
      ok = true;
    } catch {
      if (affectsActive) vdbPersistState = "error";
    }
  }
  sendStats(running ? "running" : "halted");
  return { mb, ok };
}

/* Build a sparse raw .img Blob using a single shared 1 MiB zero chunk for gaps. */
const ZERO_GAP_CHUNK = new Uint8Array(1024 * 1024);

function buildSparseImageBlob(sectorMap, totalBytes) {
  const totalSectors = Math.floor(totalBytes / SECTOR_SIZE);
  const sorted = Array.from(sectorMap.keys())
    .filter((s) => s >= 0 && s < totalSectors)
    .sort((a, b) => a - b);

  const parts = [];
  const pushZeros = (byteCount) => {
    let rem = byteCount;
    while (rem > 0) {
      const n = Math.min(rem, ZERO_GAP_CHUNK.byteLength);
      parts.push(n === ZERO_GAP_CHUNK.byteLength ? ZERO_GAP_CHUNK : ZERO_GAP_CHUNK.subarray(0, n));
      rem -= n;
    }
  };

  let cursor = 0;
  let i = 0;
  while (i < sorted.length) {
    const runStart = sorted[i];
    if (runStart > cursor) {
      pushZeros((runStart - cursor) * SECTOR_SIZE);
    }
    let runEnd = runStart;
    while (i + 1 < sorted.length && sorted[i + 1] === runEnd + 1) {
      i++;
      runEnd = sorted[i];
    }
    const runLen = runEnd - runStart + 1;
    if (runLen === 1) {
      parts.push(sectorMap.get(runStart));
    } else {
      const merged = new Uint8Array(runLen * SECTOR_SIZE);
      for (let k = 0; k < runLen; k++) {
        merged.set(sectorMap.get(runStart + k), k * SECTOR_SIZE);
      }
      parts.push(merged);
    }
    cursor = runEnd + 1;
    i++;
  }
  if (cursor < totalSectors) {
    pushZeros((totalSectors - cursor) * SECTOR_SIZE);
  }
  return { blob: new Blob(parts, { type: "application/octet-stream" }), writtenSectors: sorted.length };
}

async function exportVdb(targetMb) {
  const mb = targetMb > 0 ? targetMb : (vdbSizeBytes > 0 ? Math.round(vdbSizeBytes / (1024 * 1024)) : 0);
  if (mb <= 0) {
    self.postMessage({ type: "tx", text: "\r\n\x1b[33m[vdb] Select a vdb size before exporting.\x1b[0m\r\n" });
    return;
  }
  const key = vdbKeyForMb(mb);
  let sectorMap;
  if (key === vdbKey) {
    await flushVdbToDb();
    sectorMap = vdbSectors;
  } else {
    try {
      sectorMap = await readSectorsFromDb(key);
    } catch (err) {
      self.postMessage({ type: "tx", text: `\r\n\x1b[31m[vdb] Export failed (IndexedDB): ${err.message}\x1b[0m\r\n` });
      return;
    }
  }
  const { blob, writtenSectors } = buildSparseImageBlob(sectorMap, mb * 1024 * 1024);
  self.postMessage({
    type: "vdb_exported",
    mb,
    blob,
    filename: `rv64-vdb-${mb}m.img`,
    writtenSectors,
  });
}

async function importVdb(file, targetMb) {
  const mb = targetMb > 0 ? targetMb : 64;
  const maxBytes = mb * 1024 * 1024;
  if (!file || file.size === 0) {
    self.postMessage({ type: "tx", text: "\r\n\x1b[33m[vdb] Import skipped: empty file.\x1b[0m\r\n" });
    return;
  }
  if (file.size > maxBytes) {
    self.postMessage({ type: "tx", text: `\r\n\x1b[31m[vdb] Import failed: file (${(file.size / (1024 * 1024)).toFixed(1)} MiB) exceeds vdb ${mb} MiB.\x1b[0m\r\n` });
    return;
  }
  const key = vdbKeyForMb(mb);
  const affectsActive = key === vdbKey;
  const totalSectors = Math.ceil(file.size / SECTOR_SIZE);
  const nextMap = new Map();

  const db = await openCowDb();
  // Clear existing sectors for this vdb slot first.
  await new Promise((resolve, reject) => {
    const tx = db.transaction(IDB_STORE, "readwrite");
    const range = IDBKeyRange.bound([key, 0], [key, Number.MAX_SAFE_INTEGER]);
    tx.objectStore(IDB_STORE).delete(range);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });

  const SCAN_CHUNK = 1024 * 1024; // 1 MiB (2048 sectors)
  const reader = typeof FileReaderSync !== "undefined" ? new FileReaderSync() : null;
  let written = 0;

  for (let off = 0; off < file.size; off += SCAN_CHUNK) {
    const end = Math.min(file.size, off + SCAN_CHUNK);
    const slice = file.slice(off, end);
    const raw = new Uint8Array(reader ? reader.readAsArrayBuffer(slice) : await slice.arrayBuffer());
    const batch = [];
    for (let pos = 0; pos < raw.byteLength; pos += SECTOR_SIZE) {
      const secIndex = Math.floor((off + pos) / SECTOR_SIZE);
      if (secIndex >= totalSectors) break;
      const chunkLen = Math.min(SECTOR_SIZE, raw.byteLength - pos);
      const view = raw.subarray(pos, pos + chunkLen);
      if (isAllZeroSector(view)) continue;
      const copy = new Uint8Array(SECTOR_SIZE);
      copy.set(view, 0);
      nextMap.set(secIndex, copy);
      batch.push({ disk: key, sector: secIndex, data: copy });
      written++;
    }
    if (batch.length > 0) {
      await new Promise((resolve, reject) => {
        const tx = db.transaction(IDB_STORE, "readwrite");
        const store = tx.objectStore(IDB_STORE);
        for (const item of batch) {
          store.put({ disk: item.disk, sector: item.sector, data: item.data.slice(0) });
        }
        tx.oncomplete = () => resolve();
        tx.onerror = () => reject(tx.error);
      });
    }
  }

  if (affectsActive) {
    if (vdbFlushTimer) { clearTimeout(vdbFlushTimer); vdbFlushTimer = null; }
    vdbPendingFlush.clear();
    vdbPendingDelete.clear();
    vdbSectors = nextMap;
    vdbPersistState = "saved";
  }
  sendStats(running ? "running" : "halted");
  self.postMessage({
    type: "vdb_imported",
    mb,
    writtenSectors: written,
    filename: file.name || "vdb.img",
    active: affectsActive,
  });
}

const decoder = new TextDecoder("utf-8", { fatal: false });

function hostBlkRead(slot, secLo, secHi, dstPtr, count) {
  if (!wasm64) return 0;
  const startSector = secHi * 4294967296 + (secLo >>> 0);
  const mem = new Uint8Array(wasm64.memory.buffer, dstPtr, count * SECTOR_SIZE);

  if (slot === 1) {
    if (vdbSizeBytes === 0) return 0;
    for (let i = 0; i < count; i++) {
      const s = startSector + i;
      if ((s + 1) * SECTOR_SIZE > vdbSizeBytes) return 0;
      const stored = vdbSectors.get(s);
      if (stored) {
        mem.set(stored, i * SECTOR_SIZE);
      } else {
        mem.fill(0, i * SECTOR_SIZE, (i + 1) * SECTOR_SIZE);
      }
    }
    return 1;
  }

  if (slot !== 0 || baseDiskSize === 0) return 0;
  for (let i = 0; i < count; i++) {
    const s = startSector + i;
    const dirty = cowSectors.get(s);
    if (dirty) {
      mem.set(dirty, i * SECTOR_SIZE);
    } else {
      const off = s * SECTOR_SIZE;
      if (off + SECTOR_SIZE > baseDiskSize) return 0;
      if (baseDisk) {
        mem.set(baseDisk.subarray(off, off + SECTOR_SIZE), i * SECTOR_SIZE);
      } else if (baseDiskFile) {
        const chunkIndex = Math.floor(off / CHUNK_SIZE);
        const chunkOff = off - chunkIndex * CHUNK_SIZE;
        try {
          const chunk = readDiskChunk(chunkIndex);
          if (chunkOff + SECTOR_SIZE > chunk.byteLength) return 0;
          mem.set(chunk.subarray(chunkOff, chunkOff + SECTOR_SIZE), i * SECTOR_SIZE);
        } catch (err) {
          if (!diskReadErrorLogged) {
            diskReadErrorLogged = true;
            const msg = err && err.message ? err.message : String(err);
            self.postMessage({ type: "tx", text: `\r\n\x1b[31m[disk] Lazy read failed at sector ${s}: ${msg}\x1b[0m\r\n` });
          }
          return 0;
        }
      } else {
        return 0;
      }
    }
  }
  return 1;
}

function hostBlkWrite(slot, secLo, secHi, srcPtr, count) {
  if (!wasm64) return 0;
  const startSector = secHi * 4294967296 + (secLo >>> 0);
  const mem = new Uint8Array(wasm64.memory.buffer, srcPtr, count * SECTOR_SIZE);

  if (slot === 1) {
    if (vdbSizeBytes === 0) return 0;
    for (let i = 0; i < count; i++) {
      const s = startSector + i;
      if ((s + 1) * SECTOR_SIZE > vdbSizeBytes) return 0;
      const slice = mem.subarray(i * SECTOR_SIZE, (i + 1) * SECTOR_SIZE);
      if (isAllZeroSector(slice)) {
        if (vdbSectors.has(s)) {
          vdbSectors.delete(s);
          vdbPendingFlush.delete(s);
          vdbPendingDelete.add(s);
        }
      } else {
        let copy = vdbSectors.get(s);
        if (!copy) {
          copy = new Uint8Array(SECTOR_SIZE);
          vdbSectors.set(s, copy);
        }
        copy.set(slice);
        vdbPendingDelete.delete(s);
        vdbPendingFlush.add(s);
      }
    }
    scheduleVdbFlush();
    return 1;
  }

  if (slot !== 0 || baseDiskSize === 0 || vdaReadOnly) return 0;
  for (let i = 0; i < count; i++) {
    const s = startSector + i;
    if ((s + 1) * SECTOR_SIZE > baseDiskSize) return 0;
    let copy = cowSectors.get(s);
    if (!copy) {
      copy = new Uint8Array(SECTOR_SIZE);
      cowSectors.set(s, copy);
    }
    copy.set(mem.subarray(i * SECTOR_SIZE, (i + 1) * SECTOR_SIZE));
    pendingFlush.add(s);
  }
  scheduleCowFlush();
  return 1;
}

/* --- Virtual networking (virtio-net <-> pure-JS TCP/IP stack <-> WS relay) --- */
const NET_RX_QUEUE_MAX = 256;
let netRxQueue = [];
let netState = "off";
let netDetail = "";
let vnet = null;

function flushNetRx() {
  if (arch !== "rv64" || !wasm64 || netRxQueue.length === 0) return;
  const rxPtr = wasm64.emu_net_rx_ptr();
  while (netRxQueue.length > 0) {
    const frame = netRxQueue[0];
    if (frame.byteLength > 1600) {
      netRxQueue.shift();
      continue;
    }
    const view = new Uint8Array(wasm64.memory.buffer, rxPtr, frame.byteLength);
    view.set(frame);
    if (!wasm64.emu_net_push_rx(frame.byteLength)) {
      break; // Guest has no free RX descriptors yet; retry later
    }
    netRxQueue.shift();
  }
}

/* --- Pure-JS ext2/ext4 filesystem browser bridge over /dev/vdb --- */
async function openVdbFsAdapter(vdbMb) {
  const mb = vdbMb > 0 ? vdbMb : (vdbSizeBytes > 0 ? Math.round(vdbSizeBytes / (1024 * 1024)) : 0);
  if (mb <= 0) throw new Error("No /dev/vdb slot selected (choose 64 MiB or larger first)");
  const key = vdbKeyForMb(mb);
  const isActive = key === vdbKey && vdbSizeBytes === mb * 1024 * 1024;
  if (isActive) {
    await flushVdbToDb();
  }
  const map = isActive ? vdbSectors : await readSectorsFromDb(key);
  const dirtyWrite = new Set();
  const dirtyDel = new Set();
  const adapter = {
    mb,
    key,
    isActive,
    totalSectors: mb * 2048,
    readSector(sec) {
      return map.get(sec) || null;
    },
    writeSector(sec, data) {
      if (isAllZeroSector(data)) {
        map.delete(sec);
        if (isActive) {
          vdbPendingFlush.delete(sec);
          vdbPendingDelete.add(sec);
        } else {
          dirtyWrite.delete(sec);
          dirtyDel.add(sec);
        }
      } else {
        const copy = data.slice(0);
        map.set(sec, copy);
        if (isActive) {
          vdbPendingDelete.delete(sec);
          vdbPendingFlush.add(sec);
        } else {
          dirtyDel.delete(sec);
          dirtyWrite.add(sec);
        }
      }
    },
    async flush() {
      if (isActive) {
        await flushVdbToDb();
        return;
      }
      if (dirtyWrite.size === 0 && dirtyDel.size === 0) return;
      const db = await openCowDb();
      await new Promise((resolve, reject) => {
        const tx = db.transaction(IDB_STORE, "readwrite");
        const store = tx.objectStore(IDB_STORE);
        for (const sec of dirtyDel) store.delete([key, sec]);
        for (const sec of dirtyWrite) {
          const data = map.get(sec);
          if (data) store.put({ disk: key, sector: sec, data: data.slice(0) });
        }
        tx.oncomplete = () => resolve();
        tx.onerror = () => reject(tx.error);
      });
      dirtyWrite.clear();
      dirtyDel.clear();
    },
  };
  return adapter;
}

function buildFsListPayload(fs, path, mb, runningNow, message = "") {
  if (!fs) {
    return {
      ok: true,
      fsType: "none",
      writable: false,
      running: runningNow,
      mb,
      path: "/",
      info: null,
      items: [],
      message,
    };
  }
  const res = fs.listPath(path || "/");
  return {
    ok: true,
    fsType: fs.info.fsType,
    writable: fs.info.writable,
    running: runningNow,
    mb,
    path: res.path,
    info: fs.info,
    items: res.items,
    message,
  };
}

let fsOpQueue = Promise.resolve();

function handleFsMessage(msg) {
  fsOpQueue = fsOpQueue.then(() => handleFsMessageImpl(msg), () => handleFsMessageImpl(msg));
  return fsOpQueue;
}

async function handleFsMessageImpl(msg) {
  const reqId = msg.reqId || 0;
  try {
    if (typeof rvemuExtFs === "undefined") {
      throw new Error("extfs.js is not loaded");
    }
    const mb = msg.vdbMb || 0;
    if (msg.type === "fs_list") {
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.openExtFs(adapter);
      const payload = buildFsListPayload(fs, msg.path || "/", adapter.mb, running && adapter.isActive);
      self.postMessage({ type: "fs_result", reqId, action: msg.type, ...payload });
      return;
    }
    if (msg.type === "fs_read") {
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.openExtFs(adapter);
      if (!fs) throw new Error("No ext2/ext4 filesystem found on /dev/vdb");
      const maxBytes = msg.preview ? 65536 : 64 * 1024 * 1024;
      const f = fs.readFileAt(msg.path, maxBytes);
      const ab = f.bytes.buffer.byteLength === f.bytes.byteLength
        ? f.bytes.buffer
        : f.bytes.slice(0).buffer;
      self.postMessage({
        type: "fs_result",
        reqId,
        action: msg.type,
        ok: true,
        path: f.path,
        name: f.name,
        size: f.size,
        preview: Boolean(msg.preview),
        truncated: f.size > f.bytes.byteLength,
        buf: ab,
      }, [ab]);
      return;
    }
    if (msg.type === "fs_write") {
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.openExtFs(adapter);
      if (!fs) throw new Error("No ext2 filesystem found on /dev/vdb (format as ext2 first)");
      fs.writeFileAt(msg.dirPath || "/", msg.name, new Uint8Array(msg.buf));
      await adapter.flush();
      const payload = buildFsListPayload(fs, msg.dirPath || "/", adapter.mb, running && adapter.isActive, `Uploaded ${msg.name}`);
      self.postMessage({ type: "fs_result", reqId, action: msg.type, ...payload });
      return;
    }
    if (msg.type === "fs_mkdir") {
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.openExtFs(adapter);
      if (!fs) throw new Error("No ext2 filesystem found on /dev/vdb");
      fs.mkdirAt(msg.dirPath || "/", msg.name);
      await adapter.flush();
      const payload = buildFsListPayload(fs, msg.dirPath || "/", adapter.mb, running && adapter.isActive, `Created folder ${msg.name}`);
      self.postMessage({ type: "fs_result", reqId, action: msg.type, ...payload });
      return;
    }
    if (msg.type === "fs_delete") {
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.openExtFs(adapter);
      if (!fs) throw new Error("No ext2 filesystem found on /dev/vdb");
      fs.removeAt(msg.dirPath || "/", msg.name);
      await adapter.flush();
      const payload = buildFsListPayload(fs, msg.dirPath || "/", adapter.mb, running && adapter.isActive, `Deleted ${msg.name}`);
      self.postMessage({ type: "fs_result", reqId, action: msg.type, ...payload });
      return;
    }
    if (msg.type === "fs_format_ext2") {
      await wipeVdbOverlay(mb);
      const adapter = await openVdbFsAdapter(mb);
      const fs = rvemuExtFs.formatExt2(adapter, { label: msg.label || "vdb" });
      await adapter.flush();
      const payload = buildFsListPayload(fs, "/", adapter.mb, running && adapter.isActive, `Formatted /dev/vdb (${adapter.mb} MiB) as ext2`);
      self.postMessage({ type: "fs_result", reqId, action: msg.type, ...payload });
      return;
    }
  } catch (err) {
    self.postMessage({ type: "fs_result", reqId, action: msg.type, ok: false, error: err.message || String(err) });
  }
}

function initVnet() {
  if (vnet || typeof rvemuNet === "undefined") return;
  vnet = rvemuNet.createVirtualNet({
    emitRxFrame: (frame) => {
      if (netRxQueue.length >= NET_RX_QUEUE_MAX) netRxQueue.shift();
      netRxQueue.push(frame);
      flushNetRx();
      if (running && !tickScheduled && !loopTimer) {
        scheduleNextTick(false);
      }
    },
    onStatusChange: (st, detail) => {
      netState = st;
      netDetail = detail || "";
      self.postMessage({ type: "net_status", state: netState, detail: netDetail });
    },
  });
}

function hostNetTx(ptr, len) {
  if (!wasm64 || !vnet || len === 0 || len > 1600) return;
  const view = new Uint8Array(wasm64.memory.buffer, ptr, len);
  const copy = new Uint8Array(len);
  copy.set(view);
  vnet.onGuestTxFrame(copy);
  flushNetRx();
}

let fbActive = false;
let fbReadyNotified = false;
let fbLastSendMs = 0;

/* --- Virtual input (dual virtio-input: slot 0 = keyboard, slot 1 = tablet) --- */
const INPUT_QUEUE_MAX = 512;
let inputQueue = [];

function flushInputEvents() {
  if (arch !== "rv64" || !wasm64 || !wasm64.emu_input_push || inputQueue.length === 0) return;
  while (inputQueue.length > 0) {
    const ev = inputQueue[0];
    if (!wasm64.emu_input_push(ev[0], ev[1], ev[2], ev[3])) {
      break; // Guest eventq not ready or full; preserve order and retry later
    }
    inputQueue.shift();
  }
}

function maybeSendGpuCursor(force = false) {
  if (arch !== "rv64" || !wasm64 || !wasm64.emu_gpu_cursor_ptr) return;
  const imgDirty = Boolean(wasm64.emu_gpu_cursor_take_img_dirty());
  const posDirty = Boolean(wasm64.emu_gpu_cursor_take_pos_dirty());
  if (!force && !imgDirty && !posDirty) return;
  if (!fbActive) return;

  const visible = Boolean(wasm64.emu_gpu_cursor_visible());
  const w = wasm64.emu_gpu_cursor_w();
  const h = wasm64.emu_gpu_cursor_h();
  const hotX = wasm64.emu_gpu_cursor_hot_x();
  const hotY = wasm64.emu_gpu_cursor_hot_y();
  const x = wasm64.emu_gpu_cursor_x();
  const y = wasm64.emu_gpu_cursor_y();

  if (force || imgDirty) {
    if (visible && w > 0 && h > 0) {
      const byteLen = w * h * 4;
      const ptr = wasm64.emu_gpu_cursor_ptr();
      const copy = new Uint8Array(byteLen);
      copy.set(new Uint8Array(wasm64.memory.buffer, ptr, byteLen));
      self.postMessage({
        type: "gpu_cursor_img",
        visible: true, width: w, height: h, hotX, hotY, x, y,
        buf: copy.buffer,
      }, [copy.buffer]);
      return;
    }
    self.postMessage({ type: "gpu_cursor_img", visible: false, width: 0, height: 0, hotX: 0, hotY: 0, x: 0, y: 0, buf: null });
    return;
  }

  self.postMessage({ type: "gpu_cursor_pos", visible, x, y, hotX, hotY });
}

function maybeSendFbFrame(force = false) {
  maybeSendGpuCursor(force);
  if (arch !== "rv64" || !wasm64 || !wasm64.emu_fb_ptr) return;
  const now = performance.now();
  if (!force && now - fbLastSendMs < 33) return;
  const dirty = wasm64.emu_fb_take_dirty();
  if (!force && !dirty) return;
  if (!fbActive) {
    if (dirty && !fbReadyNotified) {
      fbReadyNotified = true;
      self.postMessage({ type: "fb_ready" });
    }
    return;
  }
  const width = wasm64.emu_fb_width();
  const height = wasm64.emu_fb_height();
  const byteLen = width * height * 4;
  if (byteLen === 0) return;
  const ptr = wasm64.emu_fb_ptr();
  const copy = new Uint8Array(byteLen);
  copy.set(new Uint8Array(wasm64.memory.buffer, ptr, byteLen));
  fbLastSendMs = now;
  if (!fbReadyNotified) {
    fbReadyNotified = true;
    self.postMessage({ type: "fb_ready" });
  }
  const gpuActive = Boolean(wasm64.emu_gpu_active && wasm64.emu_gpu_active());
  self.postMessage({ type: "fb_frame", width, height, gpuActive, buf: copy.buffer }, [copy.buffer]);
}

async function ensureWasm(targetArch) {
  if (targetArch === "rv64") {
    if (!wasm64) {
      const resp = await fetch("rv64emu.wasm?v=24");
      if (!resp.ok) throw new Error(`Failed to fetch rv64emu.wasm: HTTP ${resp.status}`);
      const bytes = await resp.arrayBuffer();
      const { instance } = await WebAssembly.instantiate(bytes, {
        env: { host_blk_read: hostBlkRead, host_blk_write: hostBlkWrite, host_net_tx: hostNetTx },
      });
      wasm64 = instance.exports;
      if (typeof rvemuJitArena !== "undefined" && wasm64.emu_jit_abi_ptr) {
        jit64 = rvemuJitArena.createArenaJit(wasm64, {
          arenaSize: 256,
          maxArenas: 48,
          hotThreshold: 16,
          batchSeeds: 32,
          fallbackSlice: 256,
        });
      }
      if (wasm64.emu_jit_set_enabled) wasm64.emu_jit_set_enabled(0); // Stage 4B uses zero SW_BACK_EDGE probe tax
    }
    return wasm64;
  }
  if (!wasm32) {
    const resp = await fetch("rv32emu.wasm");
    if (!resp.ok) throw new Error(`Failed to fetch rv32emu.wasm: HTTP ${resp.status}`);
    const bytes = await resp.arrayBuffer();
    const { instance } = await WebAssembly.instantiate(bytes, {});
    wasm32 = instance.exports;
  }
  return wasm32;
}

function getInstret() {
  const lo = wasm.emu_get_instret_lo() >>> 0;
  const hi = wasm.emu_get_instret_hi() >>> 0;
  return hi * 4294967296 + lo;
}

function alignUp4k(n) {
  return (n + 4095) & ~4095;
}

function flushTx() {
  const count = wasm.emu_uart_drain_tx(4096);
  if (count > 0) {
    const ptr = wasm.emu_tx_ptr();
    const view = new Uint8Array(wasm.memory.buffer, ptr, count);
    const copy = new Uint8Array(count);
    copy.set(view);
    self.postMessage({ type: "tx", text: decoder.decode(copy, { stream: true }) });
  }
}

function loadAndReset() {
  if (jit64) jit64.flush();
  const ramSize = savedRamMb * 1024 * 1024;
  if (!wasm.emu_init(ramSize)) {
    throw new Error(`Failed to allocate ${savedRamMb} MiB guest RAM in Wasm`);
  }
  if (arch === "rv64" && wasm.emu_jit_set_enabled) {
    wasm.emu_jit_set_enabled(0); // Stage 4B $hub keeps C interpreter probe-free
  }
  const ramPtr = wasm.emu_ram_ptr();
  const mem = new Uint8Array(wasm.memory.buffer, ramPtr, ramSize);

  if (arch === "rv32") {
    if (savedImage.byteLength > ramSize) {
      throw new Error(`Image (${savedImage.byteLength} B) exceeds RAM (${ramSize} B)`);
    }
    mem.set(savedImage, 0);
    let dtbAddr = 0;
    if (savedDtb && savedDtb.byteLength > 0) {
      const aligned = alignUp4k(savedDtb.byteLength);
      if (aligned >= ramSize || savedImage.byteLength > ramSize - aligned) {
        throw new Error("Image + DTB do not fit in configured RAM");
      }
      const offset = ramSize - aligned;
      mem.set(savedDtb, offset);
      dtbAddr = (RV32_RAM_BASE + offset) >>> 0;
    }
    wasm.emu_reset(RV32_RAM_BASE >>> 0, dtbAddr);
  } else {
    if (savedBios && savedBios.byteLength > 0) {
      if (savedBios.byteLength > RV64_KERNEL_OFFSET) {
        throw new Error("BIOS exceeds 2 MiB offset before kernel");
      }
      mem.set(savedBios, 0);
    }
    if (RV64_KERNEL_OFFSET + savedImage.byteLength > ramSize) {
      throw new Error("RV64 kernel does not fit in configured RAM");
    }
    mem.set(savedImage, RV64_KERNEL_OFFSET);

    let dtbOffset = ramSize;
    if (savedDtb && savedDtb.byteLength > 0) {
      const aligned = alignUp4k(savedDtb.byteLength);
      dtbOffset = ramSize - aligned;
      if (RV64_KERNEL_OFFSET + savedImage.byteLength > dtbOffset) {
        throw new Error("Kernel + DTB do not fit in configured RAM");
      }
      mem.set(savedDtb, dtbOffset);
    }

    if (savedInitrd && savedInitrd.byteLength > 0) {
      const initrdOff = savedInitrdAddr ? (savedInitrdAddr - RV64_RAM_BASE) : 0x04000000;
      if (initrdOff < RV64_KERNEL_OFFSET + savedImage.byteLength || initrdOff + savedInitrd.byteLength > dtbOffset) {
        throw new Error(`Initrd does not fit in RAM at 0x${(RV64_RAM_BASE + initrdOff).toString(16)}`);
      }
      mem.set(savedInitrd, initrdOff);
    }

    let dtbAddr = 0;
    if (savedDtb && savedDtb.byteLength > 0) {
      dtbAddr = (RV64_RAM_BASE + dtbOffset) >>> 0;
    }

    if (baseDiskSize > 0) {
      const sectors = baseDiskSize / SECTOR_SIZE;
      wasm.emu_disk_attach_slot(0, sectors >>> 0, Math.floor(sectors / 4294967296) >>> 0, vdaReadOnly ? 1 : 0);
    } else {
      wasm.emu_disk_attach_slot(0, 0, 0, 0);
    }

    if (vdbSizeBytes > 0) {
      const sectors2 = vdbSizeBytes / SECTOR_SIZE;
      wasm.emu_disk_attach_slot(1, sectors2 >>> 0, Math.floor(sectors2 / 4294967296) >>> 0, 0);
    } else {
      wasm.emu_disk_attach_slot(1, 0, 0, 0);
    }

    initVnet();
    netRxQueue = [];
    inputQueue = [];
    fbReadyNotified = false;
    fbLastSendMs = 0;
    if (vnet) vnet.reset();
    if (wasm.emu_net_attach) {
      wasm.emu_net_attach(vnet ? 1 : 0);
    }
    if (wasm.emu_fb_set_mode) {
      wasm.emu_fb_set_mode(savedFbWidth, savedFbHeight);
    }
    if (wasm.emu_input_attach) {
      wasm.emu_input_attach(1);
    }
    if (wasm.emu_gpu_attach) {
      wasm.emu_gpu_attach(1);
    }
    self.postMessage({ type: "gpu_cursor_img", visible: false, width: 0, height: 0, hotX: 0, hotY: 0, x: 0, y: 0, buf: null });
    if (wasm.emu_rtc_set_ns) {
      const ns = BigInt(Date.now()) * 1000000n;
      wasm.emu_rtc_set_ns(Number(ns & 0xffffffffn) >>> 0, Number(ns >> 32n) >>> 0);
    }

    const startPc = (savedBios && savedBios.byteLength > 0)
      ? RV64_RAM_BASE
      : (RV64_RAM_BASE + RV64_KERNEL_OFFSET);
    const useBuiltinSbi = (savedBios && savedBios.byteLength > 0) ? 0 : 1;
    wasm.emu_reset(startPc >>> 0, 0, dtbAddr >>> 0, 0, useBuiltinSbi);
  }

  lastTimeMs = performance.now();
  lastStatsMs = lastTimeMs;
  lastInstret = 0;
}

function sendStats(statusLabel) {
  const now = performance.now();
  const dtSec = Math.max((now - lastStatsMs) / 1000, 0.001);
  const instret = getInstret();
  const mips = ((instret - lastInstret) / dtSec) / 1e6;
  lastStatsMs = now;
  lastInstret = instret;

  const pcLo = wasm.emu_get_pc() >>> 0;
  const pcHi = (arch === "rv64" && wasm.emu_get_pc_hi) ? (wasm.emu_get_pc_hi() >>> 0) : 0;

  self.postMessage({
    type: "stats",
    arch,
    status: statusLabel,
    pcLo,
    pcHi,
    instret,
    mips,
    cowDirty: cowSectors.size,
    cowPersist: persistState,
    vdbDirty: vdbSectors.size,
    vdbPersist: vdbPersistState,
    vdbEnabled: vdbSizeBytes > 0,
    vdbMb: vdbSizeBytes > 0 ? Math.round(vdbSizeBytes / (1024 * 1024)) : 0,
    jitStats: jit64 && arch === "rv64" ? jit64.getStats() : null,
  });
}

function tick() {
  if (!running) return;

  const now = performance.now();
  const elapsedUs = Math.max(0, Math.floor((now - lastTimeMs) * 1000));
  lastTimeMs = now;

  // RV32 mini-rv32ima DTB = 1 MHz; RV64 QEMU virt DTB = 10 MHz
  const timerTicks = arch === "rv64" ? elapsedUs * 10 : elapsedUs;
  wasm.emu_advance_timer(timerTicks >>> 0);

  const sliceStart = performance.now();
  let status = STATUS_OK;
  for (let i = 0; i < 16; i++) {
    flushNetRx();
    flushInputEvents();
    if (arch === "rv64" && jitEnabled && jit64 && jit64.hubRun) {
      status = jit64.hubRun(200000);
    } else {
      status = wasm.emu_run(200000);
    }
    flushTx();
    flushNetRx();
    flushInputEvents();
    if (status !== STATUS_OK) break;
    if (performance.now() - sliceStart >= 28) break;
  }

  if (status === STATUS_POWEROFF) {
    stopLoop();
    flushCowToDb();
    flushVdbToDb();
    self.postMessage({ type: "tx", text: `\r\n\x1b[33m[${arch}emu] guest requested poweroff\x1b[0m\r\n` });
    sendStats("halted");
    return;
  }

  if (status === STATUS_REBOOT) {
    flushCowToDb();
    flushVdbToDb();
    self.postMessage({ type: "tx", text: `\r\n\x1b[36m[${arch}emu] guest requested reboot\x1b[0m\r\n` });
    if (isoLazyMode) {
      stopLoop();
      self.postMessage({ type: "reboot_iso" });
      return;
    }
    loadAndReset();
    sendStats("running");
    scheduleNextTick(false);
    return;
  }

  if (status === STATUS_FAULT) {
    stopLoop();
    const pc = (wasm.emu_get_pc() >>> 0).toString(16).padStart(8, "0");
    const cause = (wasm.emu_get_fault_cause() >>> 0).toString(16);
    const tval = (wasm.emu_get_fault_tval() >>> 0).toString(16).padStart(8, "0");
    self.postMessage({
      type: "tx",
      text: `\r\n\x1b[31m[${arch}emu] FAULT pc=0x${pc} cause=0x${cause} tval=0x${tval}\x1b[0m\r\n`,
    });
    sendStats("fault");
    return;
  }

  if (now - lastStatsMs >= 250) {
    sendStats(status === STATUS_WFI ? "wfi" : "running");
  }

  maybeSendFbFrame(false);
  scheduleNextTick(status === STATUS_WFI);
}

self.onmessage = async (ev) => {
  const msg = ev.data;
  try {
    if (msg.type === "boot") {
      stopLoop();

      arch = msg.arch === "rv64" ? "rv64" : "rv32";
      wasm = await ensureWasm(arch);

      savedImage = new Uint8Array(msg.image);
      savedDtb = msg.dtb ? new Uint8Array(msg.dtb) : null;
      savedBios = msg.bios ? new Uint8Array(msg.bios) : null;
      savedInitrd = msg.initrd ? new Uint8Array(msg.initrd) : null;
      savedInitrdAddr = msg.initrdAddr || 0;
      savedRamMb = msg.ramMb || (arch === "rv64" ? 128 : 64);
      savedFbWidth = msg.fbWidth || 800;
      savedFbHeight = msg.fbHeight || 600;

      if (msg.diskFile) {
        if (typeof FileReaderSync === "undefined") {
          throw new Error("FileReaderSync is not supported in this browser worker");
        }
        diskReader = new FileReaderSync();
        baseDisk = null;
        baseDiskFile = msg.diskFile;
        baseDiskSize = Math.ceil(msg.diskFile.size / SECTOR_SIZE) * SECTOR_SIZE;
        vdaReadOnly = Boolean(msg.diskReadOnly);
        diskChunkCache.clear();
        diskReadErrorLogged = false;
        diskKey = computeDiskKeyFromFile(msg.diskName || msg.diskFile.name, msg.diskFile);
        await loadCowFromDb(diskKey);
        if (cowSectors.size > 0) {
          self.postMessage({
            type: "tx",
            text: `\x1b[32m[cow] Restored ${cowSectors.size} persisted sectors from IndexedDB\x1b[0m\r\n`,
          });
        }
      } else if (msg.disk) {
        const rawDisk = new Uint8Array(msg.disk);
        baseDiskFile = null;
        vdaReadOnly = Boolean(msg.diskReadOnly);
        diskChunkCache.clear();
        diskReadErrorLogged = false;
        diskKey = computeDiskKey(msg.diskName, rawDisk);
        const rem = rawDisk.byteLength % SECTOR_SIZE;
        if (rem !== 0) {
          baseDisk = new Uint8Array(rawDisk.byteLength + (SECTOR_SIZE - rem));
          baseDisk.set(rawDisk, 0);
        } else {
          baseDisk = rawDisk;
        }
        baseDiskSize = baseDisk.byteLength;
        await loadCowFromDb(diskKey);
        if (cowSectors.size > 0) {
          self.postMessage({
            type: "tx",
            text: `\x1b[32m[cow] Restored ${cowSectors.size} persisted sectors from IndexedDB\x1b[0m\r\n`,
          });
        }
      } else if (msg.clearDisk) {
        baseDisk = null;
        baseDiskFile = null;
        baseDiskSize = 0;
        vdaReadOnly = false;
        diskChunkCache.clear();
        diskReadErrorLogged = false;
        diskKey = null;
        cowSectors.clear();
        pendingFlush.clear();
        persistState = "off";
      }

      if (arch === "rv64" && msg.vdbMb > 0) {
        const nextBytes = msg.vdbMb * 1024 * 1024;
        const nextKey = `vdb:default:${msg.vdbMb}m`;
        if (nextKey !== vdbKey || nextBytes !== vdbSizeBytes) {
          await flushVdbToDb();
          vdbSizeBytes = nextBytes;
          vdbKey = nextKey;
          await loadVdbFromDb(vdbKey);
        }
        if (vdbSectors.size > 0) {
          self.postMessage({
            type: "tx",
            text: `\x1b[32m[vdb] Restored ${vdbSectors.size} sparse sectors (${(vdbSectors.size * 512 / 1024).toFixed(1)} KiB) from IndexedDB\x1b[0m\r\n`,
          });
        }
      } else {
        await flushVdbToDb();
        vdbSizeBytes = 0;
        vdbKey = null;
        vdbSectors.clear();
        vdbPendingFlush.clear();
        vdbPendingDelete.clear();
        vdbPersistState = "off";
      }

      loadAndReset();
      isoLazyMode = Boolean(msg.diskFile);
      if (isoLazyMode) {
        // Release ~100 MiB+ of duplicate JS boot buffers; Reset/reboot re-reads from File handle.
        savedImage = null;
        savedInitrd = null;
        savedDtb = null;
        savedBios = null;
      }
      running = true;
      sendStats("running");
      scheduleNextTick(false);
    } else if (msg.type === "reset") {
      if (isoLazyMode) {
        stopLoop();
        await flushCowToDb();
        await flushVdbToDb();
        self.postMessage({ type: "reboot_iso" });
        return;
      }
      if (!wasm || !savedImage) return;
      stopLoop();
      await flushCowToDb();
      await flushVdbToDb();
      loadAndReset();
      running = true;
      sendStats("running");
      scheduleNextTick(false);
    } else if (msg.type === "clear_cow") {
      await clearCowOverlay();
      self.postMessage({ type: "tx", text: "\r\n\x1b[33m[cow] Cleared persisted vda overlay\x1b[0m\r\n" });
    } else if (msg.type === "wipe_vdb") {
      const res = await wipeVdbOverlay(msg.vdbMb || 0);
      self.postMessage({
        type: "tx",
        text: `\r\n\x1b[33m[vdb] Wiped sparse virtual disk${res.mb > 0 ? ` (${res.mb} MiB)` : ""}\x1b[0m\r\n`,
      });
    } else if (msg.type === "export_vdb") {
      await exportVdb(msg.vdbMb || 0);
    } else if (msg.type === "import_vdb") {
      await importVdb(msg.file, msg.vdbMb || 0);
    } else if (
      msg.type === "fs_list" ||
      msg.type === "fs_read" ||
      msg.type === "fs_write" ||
      msg.type === "fs_mkdir" ||
      msg.type === "fs_delete" ||
      msg.type === "fs_format_ext2"
    ) {
      await handleFsMessage(msg);
    } else if (msg.type === "net_connect") {
      initVnet();
      if (vnet) vnet.connectRelay(msg.url || "");
    } else if (msg.type === "net_disconnect") {
      if (vnet) vnet.disconnectRelay();
    } else if (msg.type === "set_jit") {
      jitEnabled = Boolean(msg.enabled);
      if (wasm64 && wasm64.emu_jit_set_enabled) {
        wasm64.emu_jit_set_enabled(0); // Stage 4B $hub keeps C probe-free
      }
      if (!jitEnabled && jit64) jit64.flush();
    } else if (msg.type === "fb_active") {
      fbActive = Boolean(msg.active);
      if (fbActive) maybeSendFbFrame(true);
    } else if (msg.type === "input_events") {
      if (arch !== "rv64" || !wasm64) return;
      const list = msg.events;
      if (!Array.isArray(list) || list.length === 0) return;
      for (let i = 0; i < list.length; i++) {
        if (inputQueue.length >= INPUT_QUEUE_MAX) {
          inputQueue.shift();
        }
        inputQueue.push(list[i]);
      }
      flushInputEvents();
      if (running && !loopTimer && !tickScheduled) {
        scheduleNextTick(false);
      }
    } else if (msg.type === "rx") {
      if (!wasm) return;
      const bytes = msg.bytes;
      for (let i = 0; i < bytes.length; i++) {
        wasm.emu_uart_push(bytes[i]);
      }
      if (running && !loopTimer && !tickScheduled) {
        scheduleNextTick(false);
      }
    }
  } catch (err) {
    stopLoop();
    self.postMessage({ type: "error", message: String(err && err.message ? err.message : err) });
  }
};
