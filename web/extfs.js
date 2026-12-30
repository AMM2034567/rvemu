/* Pure-JS ext2 (read/write + format) and ext3/ext4 (read-only) filesystem driver.
 * Zero dependencies; runs in both Web Worker (importScripts) and Node.js (require).
 */
(function (globalScope) {
  "use strict";

  const SECTOR_SIZE = 512;
  const EXT_MAGIC = 0xef53;
  const EXT_ROOT_INO = 2;

  /* Inode modes */
  const S_IFMT = 0xf000;
  const S_IFIFO = 0x1000;
  const S_IFCHR = 0x2000;
  const S_IFDIR = 0x4000;
  const S_IFBLK = 0x6000;
  const S_IFREG = 0x8000;
  const S_IFLNK = 0xa000;
  const S_IFSOCK = 0xc000;

  /* Inode flags */
  const EXT4_EXTENTS_FL = 0x00080000;

  /* Feature flags */
  const COMPAT_HAS_JOURNAL = 0x0004;
  const INCOMPAT_FILETYPE = 0x0002;
  const INCOMPAT_EXTENTS = 0x0040;
  const INCOMPAT_64BIT = 0x0080;
  const INCOMPAT_FLEX_BG = 0x0200;
  const ROCOMPAT_SPARSE_SUPER = 0x0001;
  const ROCOMPAT_LARGE_FILE = 0x0002;
  const ROCOMPAT_METADATA_CSUM = 0x0400;

  /* Directory entry file types */
  const FT_UNKNOWN = 0;
  const FT_REG_FILE = 1;
  const FT_DIR = 2;
  const FT_CHRDEV = 3;
  const FT_BLKDEV = 4;
  const FT_FIFO = 5;
  const FT_SOCK = 6;
  const FT_SYMLINK = 7;

  const textEncoder = new TextEncoder();
  const textDecoder = new TextDecoder("utf-8", { fatal: false });

  function dvOf(u8) {
    return new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
  }
  function u16(u8, off) {
    return (u8[off] | (u8[off + 1] << 8)) >>> 0;
  }
  function u32(u8, off) {
    return (u8[off] | (u8[off + 1] << 8) | (u8[off + 2] << 16) | (u8[off + 3] << 24)) >>> 0;
  }
  function w16(u8, off, v) {
    u8[off] = v & 0xff;
    u8[off + 1] = (v >>> 8) & 0xff;
  }
  function w32(u8, off, v) {
    u8[off] = v & 0xff;
    u8[off + 1] = (v >>> 8) & 0xff;
    u8[off + 2] = (v >>> 16) & 0xff;
    u8[off + 3] = (v >>> 24) & 0xff;
  }
  function readCString(u8, off, maxLen) {
    let end = off;
    while (end < off + maxLen && u8[end] !== 0) end++;
    return textDecoder.decode(u8.subarray(off, end));
  }
  function writeCString(u8, off, maxLen, str) {
    const enc = textEncoder.encode(str || "");
    const n = Math.min(enc.length, maxLen);
    u8.fill(0, off, off + maxLen);
    u8.set(enc.subarray(0, n), off);
  }
  function align4(n) {
    return (n + 3) & ~3;
  }
  function readBytes(adapter, byteOffset, length) {
    const out = new Uint8Array(length);
    if (length === 0) return out;
    const firstSec = Math.floor(byteOffset / SECTOR_SIZE);
    const lastSec = Math.floor((byteOffset + length - 1) / SECTOR_SIZE);
    for (let s = firstSec; s <= lastSec; s++) {
      const sec = adapter.readSector(s);
      const secByte = s * SECTOR_SIZE;
      const copyStart = Math.max(byteOffset, secByte);
      const copyEnd = Math.min(byteOffset + length, secByte + SECTOR_SIZE);
      if (sec) {
        out.set(sec.subarray(copyStart - secByte, copyEnd - secByte), copyStart - byteOffset);
      }
    }
    return out;
  }
  function writeBytes(adapter, byteOffset, data) {
    const length = data.byteLength;
    if (length === 0) return;
    const firstSec = Math.floor(byteOffset / SECTOR_SIZE);
    const lastSec = Math.floor((byteOffset + length - 1) / SECTOR_SIZE);
    for (let s = firstSec; s <= lastSec; s++) {
      const secByte = s * SECTOR_SIZE;
      const copyStart = Math.max(byteOffset, secByte);
      const copyEnd = Math.min(byteOffset + length, secByte + SECTOR_SIZE);
      const dstOff = copyStart - secByte;
      const count = copyEnd - copyStart;
      if (count === SECTOR_SIZE) {
        adapter.writeSector(s, data.slice(copyStart - byteOffset, copyEnd - byteOffset));
      } else {
        const cur = adapter.readSector(s);
        const buf = cur ? cur.slice(0) : new Uint8Array(SECTOR_SIZE);
        buf.set(data.subarray(copyStart - byteOffset, copyEnd - byteOffset), dstOff);
        adapter.writeSector(s, buf);
      }
    }
  }

  function isBackupSuperblockGroup(g) {
    if (g === 0 || g === 1) return true;
    for (const base of [3, 5, 7]) {
      let n = base;
      while (n < g) n *= base;
      if (n === g) return true;
    }
    return false;
  }

  function openExtFs(adapter) {
    const totalBytes = adapter.totalSectors * SECTOR_SIZE;
    if (totalBytes < 2048) return null;

    const sb = readBytes(adapter, 1024, 1024);
    const magic = u16(sb, 0x38);
    if (magic !== EXT_MAGIC) return null;

    const inodesCount = u32(sb, 0x00);
    let blocksCountLo = u32(sb, 0x04);
    let freeBlocksLo = u32(sb, 0x0c);
    let freeInodesCount = u32(sb, 0x10);
    const firstDataBlock = u32(sb, 0x14);
    const logBlockSize = u32(sb, 0x18);
    const blockSize = 1024 << logBlockSize;
    if (blockSize < 1024 || blockSize > 65536 || (blockSize & (blockSize - 1)) !== 0) return null;

    const blocksPerGroup = u32(sb, 0x20);
    const inodesPerGroup = u32(sb, 0x28);
    if (!blocksPerGroup || !inodesPerGroup) return null;

    const revLevel = u32(sb, 0x4c);
    const firstIno = revLevel >= 1 ? u32(sb, 0x54) : 11;
    const inodeSize = revLevel >= 1 ? u16(sb, 0x58) : 128;
    const featCompat = revLevel >= 1 ? u32(sb, 0x5c) : 0;
    const featIncompat = revLevel >= 1 ? u32(sb, 0x60) : 0;
    const featRoCompat = revLevel >= 1 ? u32(sb, 0x64) : 0;
    const label = revLevel >= 1 ? readCString(sb, 0x78, 16) : "";
    const rawDescSize = (revLevel >= 1 && (featIncompat & INCOMPAT_64BIT)) ? u16(sb, 0xfe) : 32;
    const descSize = rawDescSize >= 32 ? rawDescSize : 32;

    const blocksCountHi = (featIncompat & INCOMPAT_64BIT) ? u32(sb, 0x150) : 0;
    const freeBlocksHi = (featIncompat & INCOMPAT_64BIT) ? u32(sb, 0x158) : 0;
    const blocksCount = blocksCountLo + blocksCountHi * 4294967296;
    let freeBlocksCount = freeBlocksLo + freeBlocksHi * 4294967296;
    const numGroups = Math.ceil((blocksCount - firstDataBlock) / blocksPerGroup);
    if (numGroups <= 0 || numGroups > 100000) return null;

    const hasJournal = (featCompat & COMPAT_HAS_JOURNAL) !== 0;
    const hasExtents = (featIncompat & INCOMPAT_EXTENTS) !== 0;
    const has64bit = (featIncompat & INCOMPAT_64BIT) !== 0;
    const hasMetaCsum = (featRoCompat & ROCOMPAT_METADATA_CSUM) !== 0;
    const hasFileType = (featIncompat & INCOMPAT_FILETYPE) !== 0;

    let fsType = "ext2";
    if (hasExtents || has64bit || hasMetaCsum || (featIncompat & INCOMPAT_FLEX_BG)) {
      fsType = "ext4";
    } else if (hasJournal) {
      fsType = "ext3";
    }
    const writable = fsType === "ext2" && !hasJournal && !hasExtents && !has64bit && !hasMetaCsum && descSize === 32;

    const gdtByteOff = (firstDataBlock + 1) * blockSize;

    function readBlock(blk) {
      if (blk === 0) return new Uint8Array(blockSize);
      return readBytes(adapter, blk * blockSize, blockSize);
    }
    function writeBlock(blk, data) {
      if (blk === 0) throw new Error("Refusing to write block 0");
      writeBytes(adapter, blk * blockSize, data);
    }

    function readGroupDesc(g) {
      const off = gdtByteOff + g * descSize;
      const buf = readBytes(adapter, off, descSize);
      const hi = descSize >= 64;
      return {
        blockBitmap: u32(buf, 0) + (hi ? u32(buf, 32) * 4294967296 : 0),
        inodeBitmap: u32(buf, 4) + (hi ? u32(buf, 36) * 4294967296 : 0),
        inodeTable: u32(buf, 8) + (hi ? u32(buf, 40) * 4294967296 : 0),
        freeBlocks: u16(buf, 12) + (hi ? u16(buf, 44) * 65536 : 0),
        freeInodes: u16(buf, 14) + (hi ? u16(buf, 46) * 65536 : 0),
        usedDirs: u16(buf, 16) + (hi ? u16(buf, 48) * 65536 : 0),
        raw: buf,
        byteOff: off,
      };
    }

    function writeGroupDesc(g, gd) {
      const buf = gd.raw.slice(0);
      w32(buf, 0, gd.blockBitmap >>> 0);
      w32(buf, 4, gd.inodeBitmap >>> 0);
      w32(buf, 8, gd.inodeTable >>> 0);
      w16(buf, 12, gd.freeBlocks & 0xffff);
      w16(buf, 14, gd.freeInodes & 0xffff);
      w16(buf, 16, gd.usedDirs & 0xffff);
      writeBytes(adapter, gd.byteOff, buf);
    }

    function flushSuperblockCounts() {
      w32(sb, 0x0c, freeBlocksCount >>> 0);
      w32(sb, 0x10, freeInodesCount >>> 0);
      const now = Math.floor(Date.now() / 1000) >>> 0;
      w32(sb, 0x30, now); // s_wtime
      writeBytes(adapter, 1024, sb);
    }

    function inodeLocation(ino) {
      if (ino < 1 || ino > inodesCount) throw new Error(`Invalid inode number ${ino}`);
      const idx = ino - 1;
      const g = Math.floor(idx / inodesPerGroup);
      const local = idx % inodesPerGroup;
      const gd = readGroupDesc(g);
      return { g, local, gd, byteOff: gd.inodeTable * blockSize + local * inodeSize };
    }

    function readInode(ino) {
      const { byteOff } = inodeLocation(ino);
      const raw = readBytes(adapter, byteOff, inodeSize);
      const mode = u16(raw, 0x00);
      const uid = u16(raw, 0x02) | (u16(raw, 0x78) << 16);
      const sizeLo = u32(raw, 0x04);
      const atime = u32(raw, 0x08);
      const ctime = u32(raw, 0x0c);
      const mtime = u32(raw, 0x10);
      const dtime = u32(raw, 0x14);
      const gid = u16(raw, 0x18) | (u16(raw, 0x7a) << 16);
      const linksCount = u16(raw, 0x1a);
      const blocks512 = u32(raw, 0x1c);
      const flags = u32(raw, 0x20);
      const isDir = (mode & S_IFMT) === S_IFDIR;
      const isReg = (mode & S_IFMT) === S_IFREG;
      const isLnk = (mode & S_IFMT) === S_IFLNK;
      const sizeHi = isReg ? u32(raw, 0x6c) : 0;
      const size = sizeLo + sizeHi * 4294967296;
      const block = new Uint32Array(15);
      for (let i = 0; i < 15; i++) block[i] = u32(raw, 0x28 + i * 4);
      return {
        ino, mode, uid, gid, size, atime, ctime, mtime, dtime,
        linksCount, blocks512, flags, block, raw, byteOff,
        isDir, isReg, isLnk,
      };
    }

    function writeInode(inoObj) {
      const raw = inoObj.raw.slice(0);
      w16(raw, 0x00, inoObj.mode & 0xffff);
      w16(raw, 0x02, inoObj.uid & 0xffff);
      w32(raw, 0x04, inoObj.size >>> 0);
      w32(raw, 0x08, inoObj.atime >>> 0);
      w32(raw, 0x0c, inoObj.ctime >>> 0);
      w32(raw, 0x10, inoObj.mtime >>> 0);
      w32(raw, 0x14, inoObj.dtime >>> 0);
      w16(raw, 0x18, inoObj.gid & 0xffff);
      w16(raw, 0x1a, inoObj.linksCount & 0xffff);
      w32(raw, 0x1c, inoObj.blocks512 >>> 0);
      w32(raw, 0x20, inoObj.flags >>> 0);
      for (let i = 0; i < 15; i++) w32(raw, 0x28 + i * 4, inoObj.block[i] >>> 0);
      w32(raw, 0x6c, inoObj.isReg ? Math.floor(inoObj.size / 4294967296) >>> 0 : 0);
      w16(raw, 0x78, (inoObj.uid >>> 16) & 0xffff);
      w16(raw, 0x7a, (inoObj.gid >>> 16) & 0xffff);
      writeBytes(adapter, inoObj.byteOff, raw);
    }

    /* Read logical block `lbn` from an inode using extent tree (ext4) or direct/indirect blocks (ext2/3/4) */
    function collectExtentLeafs(nodeBytes, out) {
      const ehMagic = u16(nodeBytes, 0);
      if (ehMagic !== 0xf30a) throw new Error(`Invalid extent header magic 0x${ehMagic.toString(16)}`);
      const ehEntries = u16(nodeBytes, 2);
      const ehDepth = u16(nodeBytes, 6);
      for (let i = 0; i < ehEntries; i++) {
        const o = 12 + i * 12;
        if (ehDepth === 0) {
          const eeBlock = u32(nodeBytes, o);
          const rawLen = u16(nodeBytes, o + 4);
          const uninit = rawLen > 32768;
          const eeLen = uninit ? rawLen - 32768 : rawLen;
          const startHi = u16(nodeBytes, o + 6);
          const startLo = u32(nodeBytes, o + 8);
          const eeStart = uninit ? 0 : (startLo + startHi * 4294967296);
          out.push({ logical: eeBlock, len: eeLen, phys: eeStart });
        } else {
          const leafLo = u32(nodeBytes, o + 4);
          const leafHi = u16(nodeBytes, o + 8);
          const leafBlk = leafLo + leafHi * 4294967296;
          collectExtentLeafs(readBlock(leafBlk), out);
        }
      }
    }

    function readInodeData(inoObj, maxBytes = Infinity) {
      const targetLen = Math.min(inoObj.size, maxBytes);
      if (targetLen === 0) return new Uint8Array(0);

      // Fast symlink (target stored inline in i_block[0..14])
      if (inoObj.isLnk && (inoObj.flags & EXT4_EXTENTS_FL) === 0 && inoObj.blocks512 === 0 && inoObj.size <= 60) {
        return inoObj.raw.slice(0x28, 0x28 + targetLen);
      }

      const out = new Uint8Array(targetLen);
      const numLogical = Math.ceil(targetLen / blockSize);

      if ((inoObj.flags & EXT4_EXTENTS_FL) !== 0) {
        const extents = [];
        collectExtentLeafs(inoObj.raw.subarray(0x28, 0x28 + 60), extents);
        for (const ext of extents) {
          if (ext.logical >= numLogical) break;
          if (ext.phys === 0) continue; // sparse / uninitialized hole stays zero
          for (let j = 0; j < ext.len; j++) {
            const lbn = ext.logical + j;
            if (lbn >= numLogical) break;
            const blkData = readBlock(ext.phys + j);
            const dstOff = lbn * blockSize;
            const n = Math.min(blockSize, targetLen - dstOff);
            out.set(blkData.subarray(0, n), dstOff);
          }
        }
        return out;
      }

      // Classic direct + indirect block mapping
      const ptrsPerBlk = blockSize >>> 2;
      const indCache = new Map();
      function getInd(blk) {
        if (!blk) return null;
        let arr = indCache.get(blk);
        if (!arr) {
          const b = readBlock(blk);
          arr = new Uint32Array(ptrsPerBlk);
          for (let i = 0; i < ptrsPerBlk; i++) arr[i] = u32(b, i * 4);
          indCache.set(blk, arr);
        }
        return arr;
      }

      function mapBlock(lbn) {
        if (lbn < 12) return inoObj.block[lbn];
        lbn -= 12;
        if (lbn < ptrsPerBlk) {
          const ind1 = getInd(inoObj.block[12]);
          return ind1 ? ind1[lbn] : 0;
        }
        lbn -= ptrsPerBlk;
        if (lbn < ptrsPerBlk * ptrsPerBlk) {
          const ind2 = getInd(inoObj.block[13]);
          if (!ind2) return 0;
          const ind1 = getInd(ind2[Math.floor(lbn / ptrsPerBlk)]);
          return ind1 ? ind1[lbn % ptrsPerBlk] : 0;
        }
        lbn -= ptrsPerBlk * ptrsPerBlk;
        const ind3 = getInd(inoObj.block[14]);
        if (!ind3) return 0;
        const p2 = ptrsPerBlk * ptrsPerBlk;
        const ind2 = getInd(ind3[Math.floor(lbn / p2)]);
        if (!ind2) return 0;
        const rem = lbn % p2;
        const ind1 = getInd(ind2[Math.floor(rem / ptrsPerBlk)]);
        return ind1 ? ind1[rem % ptrsPerBlk] : 0;
      }

      for (let lbn = 0; lbn < numLogical; lbn++) {
        const phys = mapBlock(lbn);
        if (!phys) continue;
        const blkData = readBlock(phys);
        const dstOff = lbn * blockSize;
        const n = Math.min(blockSize, targetLen - dstOff);
        out.set(blkData.subarray(0, n), dstOff);
      }
      return out;
    }

    function fileTypeFromMode(mode) {
      switch (mode & S_IFMT) {
        case S_IFDIR: return "dir";
        case S_IFREG: return "file";
        case S_IFLNK: return "symlink";
        case S_IFCHR: return "char";
        case S_IFBLK: return "block";
        case S_IFIFO: return "fifo";
        case S_IFSOCK: return "socket";
        default: return "other";
      }
    }
    function fileTypeFromDt(ft) {
      switch (ft) {
        case FT_DIR: return "dir";
        case FT_REG_FILE: return "file";
        case FT_SYMLINK: return "symlink";
        case FT_CHRDEV: return "char";
        case FT_BLKDEV: return "block";
        case FT_FIFO: return "fifo";
        case FT_SOCK: return "socket";
        default: return "";
      }
    }
    function formatMode(mode) {
      const m = mode & 0xffff;
      const typeChar =
        (m & S_IFMT) === S_IFDIR ? "d" :
        (m & S_IFMT) === S_IFLNK ? "l" :
        (m & S_IFMT) === S_IFCHR ? "c" :
        (m & S_IFMT) === S_IFBLK ? "b" :
        (m & S_IFMT) === S_IFIFO ? "p" :
        (m & S_IFMT) === S_IFSOCK ? "s" : "-";
      const bits = "rwxrwxrwx";
      let out = typeChar;
      for (let i = 0; i < 9; i++) {
        out += (m & (1 << (8 - i))) ? bits[i] : "-";
      }
      return out;
    }

    function listDirRaw(dirInoObj) {
      if (!dirInoObj.isDir) throw new Error("Not a directory");
      const data = readInodeData(dirInoObj);
      const entries = [];
      let off = 0;
      while (off + 8 <= data.byteLength) {
        const blkOff = off % blockSize;
        const ino = u32(data, off);
        const recLen = u16(data, off + 4);
        const nameLen = data[off + 6];
        const ft = hasFileType ? data[off + 7] : FT_UNKNOWN;
        if (recLen < 8 || blkOff + recLen > blockSize || off + recLen > data.byteLength) {
          break;
        }
        if (ino !== 0 && nameLen > 0 && 8 + nameLen <= recLen) {
          const name = textDecoder.decode(data.subarray(off + 8, off + 8 + nameLen));
          entries.push({ ino, name, fileType: ft, off, recLen });
        }
        off += recLen;
      }
      return { entries, data };
    }

    function resolvePath(rawPath) {
      const parts = String(rawPath || "/").split("/").filter((p) => p && p !== ".");
      let cur = readInode(EXT_ROOT_INO);
      const norm = [];
      for (const part of parts) {
        if (part === "..") {
          if (norm.length > 0) norm.pop();
          const { entries } = listDirRaw(cur);
          const up = entries.find((e) => e.name === "..");
          cur = readInode(up ? up.ino : EXT_ROOT_INO);
          continue;
        }
        const { entries } = listDirRaw(cur);
        const hit = entries.find((e) => e.name === part);
        if (!hit) throw new Error(`Path not found: /${[...norm, part].join("/")}`);
        cur = readInode(hit.ino);
        norm.push(part);
      }
      return { inode: cur, path: "/" + norm.join("/") };
    }

    function listPath(rawPath) {
      const { inode: dir, path } = resolvePath(rawPath);
      if (!dir.isDir) throw new Error(`${path} is not a directory`);
      const { entries } = listDirRaw(dir);
      const items = [];
      for (const e of entries) {
        if (e.name === "." || e.name === "..") continue;
        let child;
        try {
          child = readInode(e.ino);
        } catch {
          continue;
        }
        const type = fileTypeFromDt(e.fileType) || fileTypeFromMode(child.mode);
        let linkTarget = "";
        if (type === "symlink") {
          try {
            linkTarget = textDecoder.decode(readInodeData(child, 512));
          } catch {}
        }
        items.push({
          name: e.name,
          ino: e.ino,
          type,
          size: child.size,
          mode: child.mode,
          modeStr: formatMode(child.mode),
          mtime: child.mtime,
          linkTarget,
        });
      }
      items.sort((a, b) => {
        if ((a.type === "dir") !== (b.type === "dir")) return a.type === "dir" ? -1 : 1;
        return a.name.localeCompare(b.name);
      });
      return { path, items };
    }

    function readFileAt(rawPath, maxBytes = Infinity) {
      const { inode, path } = resolvePath(rawPath);
      if (inode.isDir) throw new Error(`${path} is a directory`);
      return {
        path,
        name: path.split("/").pop() || "",
        size: inode.size,
        bytes: readInodeData(inode, maxBytes),
      };
    }

    /* --- ext2 Write Operations --- */
    function assertWritable() {
      if (!writable) {
        throw new Error(`${fsType} filesystem is read-only in browser (use ext2 for writes)`);
      }
    }

    function assertValidName(name) {
      if (!name || name === "." || name === ".." || name.includes("/") || name.includes("\0")) {
        throw new Error(`Invalid file name: "${name}"`);
      }
      if (textEncoder.encode(name).byteLength > 255) {
        throw new Error("File name exceeds 255 bytes");
      }
    }

    function allocBlock(preferGroup = 0) {
      assertWritable();
      for (let step = 0; step < numGroups; step++) {
        const g = (preferGroup + step) % numGroups;
        const gd = readGroupDesc(g);
        if (gd.freeBlocks <= 0) continue;
        const bm = readBlock(gd.blockBitmap);
        const groupBlocks = Math.min(blocksPerGroup, blocksCount - firstDataBlock - g * blocksPerGroup);
        for (let i = 0; i < groupBlocks; i++) {
          const byte = bm[i >> 3];
          const mask = 1 << (i & 7);
          if ((byte & mask) === 0) {
            bm[i >> 3] = byte | mask;
            writeBlock(gd.blockBitmap, bm);
            gd.freeBlocks--;
            writeGroupDesc(g, gd);
            freeBlocksCount--;
            const blk = firstDataBlock + g * blocksPerGroup + i;
            writeBlock(blk, new Uint8Array(blockSize));
            return blk;
          }
        }
      }
      throw new Error("No free space left on ext2 filesystem");
    }

    function freeBlock(blk) {
      if (!blk) return;
      const rel = blk - firstDataBlock;
      if (rel < 0 || rel >= blocksCount - firstDataBlock) return;
      const g = Math.floor(rel / blocksPerGroup);
      const i = rel % blocksPerGroup;
      const gd = readGroupDesc(g);
      const bm = readBlock(gd.blockBitmap);
      const mask = 1 << (i & 7);
      if ((bm[i >> 3] & mask) !== 0) {
        bm[i >> 3] &= ~mask;
        writeBlock(gd.blockBitmap, bm);
        gd.freeBlocks++;
        writeGroupDesc(g, gd);
        freeBlocksCount++;
      }
    }

    function allocInode(isDir, preferGroup = 0) {
      assertWritable();
      for (let step = 0; step < numGroups; step++) {
        const g = (preferGroup + step) % numGroups;
        const gd = readGroupDesc(g);
        if (gd.freeInodes <= 0) continue;
        const bm = readBlock(gd.inodeBitmap);
        for (let i = 0; i < inodesPerGroup; i++) {
          const ino = g * inodesPerGroup + i + 1;
          if (ino < firstIno) continue;
          const byte = bm[i >> 3];
          const mask = 1 << (i & 7);
          if ((byte & mask) === 0) {
            bm[i >> 3] = byte | mask;
            writeBlock(gd.inodeBitmap, bm);
            gd.freeInodes--;
            if (isDir) gd.usedDirs++;
            writeGroupDesc(g, gd);
            freeInodesCount--;
            return ino;
          }
        }
      }
      throw new Error("No free inodes left on ext2 filesystem");
    }

    function freeInode(ino, isDir) {
      const idx = ino - 1;
      const g = Math.floor(idx / inodesPerGroup);
      const i = idx % inodesPerGroup;
      const gd = readGroupDesc(g);
      const bm = readBlock(gd.inodeBitmap);
      const mask = 1 << (i & 7);
      if ((bm[i >> 3] & mask) !== 0) {
        bm[i >> 3] &= ~mask;
        writeBlock(gd.inodeBitmap, bm);
        gd.freeInodes++;
        if (isDir && gd.usedDirs > 0) gd.usedDirs--;
        writeGroupDesc(g, gd);
        freeInodesCount++;
      }
    }

    function freeInodeBlocks(inoObj) {
      if ((inoObj.flags & EXT4_EXTENTS_FL) !== 0) {
        throw new Error("Cannot free extent-based inode");
      }
      const isInlineSymlink = inoObj.isLnk && inoObj.blocks512 === 0 && inoObj.size <= 60;
      if (!isInlineSymlink) {
        const ptrsPerBlk = blockSize >>> 2;
        for (let i = 0; i < 12; i++) {
          if (inoObj.block[i]) {
            freeBlock(inoObj.block[i]);
            inoObj.block[i] = 0;
          }
        }
        if (inoObj.block[12]) {
          const b1 = readBlock(inoObj.block[12]);
          for (let i = 0; i < ptrsPerBlk; i++) {
            const p = u32(b1, i * 4);
            if (p) freeBlock(p);
          }
          freeBlock(inoObj.block[12]);
          inoObj.block[12] = 0;
        }
        if (inoObj.block[13]) {
          const b2 = readBlock(inoObj.block[13]);
          for (let i = 0; i < ptrsPerBlk; i++) {
            const p1 = u32(b2, i * 4);
            if (!p1) continue;
            const b1 = readBlock(p1);
            for (let j = 0; j < ptrsPerBlk; j++) {
              const p = u32(b1, j * 4);
              if (p) freeBlock(p);
            }
            freeBlock(p1);
          }
          freeBlock(inoObj.block[13]);
          inoObj.block[13] = 0;
        }
      }
      inoObj.size = 0;
      inoObj.blocks512 = 0;
    }

    function writeInodeBlocks(inoObj, bytes, preferGroup = 0) {
      assertWritable();
      freeInodeBlocks(inoObj);
      const total = bytes.byteLength;
      if (total === 0) {
        inoObj.size = 0;
        inoObj.blocks512 = 0;
        return;
      }
      const ptrsPerBlk = blockSize >>> 2;
      const numData = Math.ceil(total / blockSize);
      const maxSupported = 12 + ptrsPerBlk + ptrsPerBlk * ptrsPerBlk;
      if (numData > maxSupported) {
        throw new Error(`File too large for ext2 writer (${total} B)`);
      }

      const secPerBlk = blockSize >>> 9;
      let allocatedMeta = 0;
      const dataBlks = [];
      for (let i = 0; i < numData; i++) {
        const blk = allocBlock(preferGroup);
        const start = i * blockSize;
        const end = Math.min(total, start + blockSize);
        if (end - start === blockSize) {
          writeBlock(blk, bytes.subarray(start, end));
        } else {
          const padded = new Uint8Array(blockSize);
          padded.set(bytes.subarray(start, end), 0);
          writeBlock(blk, padded);
        }
        dataBlks.push(blk);
      }

      // Direct blocks
      for (let i = 0; i < Math.min(12, numData); i++) {
        inoObj.block[i] = dataBlks[i];
      }
      let idx = 12;
      // Single indirect
      if (idx < numData) {
        const ind1Blk = allocBlock(preferGroup);
        allocatedMeta++;
        const ind1 = new Uint8Array(blockSize);
        for (let i = 0; i < ptrsPerBlk && idx < numData; i++, idx++) {
          w32(ind1, i * 4, dataBlks[idx]);
        }
        writeBlock(ind1Blk, ind1);
        inoObj.block[12] = ind1Blk;
      }
      // Double indirect
      if (idx < numData) {
        const ind2Blk = allocBlock(preferGroup);
        allocatedMeta++;
        const ind2 = new Uint8Array(blockSize);
        for (let i = 0; i < ptrsPerBlk && idx < numData; i++) {
          const ind1Blk = allocBlock(preferGroup);
          allocatedMeta++;
          const ind1 = new Uint8Array(blockSize);
          for (let j = 0; j < ptrsPerBlk && idx < numData; j++, idx++) {
            w32(ind1, j * 4, dataBlks[idx]);
          }
          writeBlock(ind1Blk, ind1);
          w32(ind2, i * 4, ind1Blk);
        }
        writeBlock(ind2Blk, ind2);
        inoObj.block[13] = ind2Blk;
      }

      inoObj.size = total;
      inoObj.blocks512 = (numData + allocatedMeta) * secPerBlk;
    }

    function addDirEntry(dirInoObj, name, childIno, fileType) {
      const nameBytes = textEncoder.encode(name);
      const needed = align4(8 + nameBytes.byteLength);
      const { data } = listDirRaw(dirInoObj);

      let off = 0;
      while (off + 8 <= data.byteLength) {
        const blkOff = off % blockSize;
        const ino = u32(data, off);
        const recLen = u16(data, off + 4);
        const nameLen = data[off + 6];
        if (recLen < 8 || blkOff + recLen > blockSize) break;
        const actual = ino === 0 ? 0 : align4(8 + nameLen);
        const slack = recLen - actual;
        if (slack >= needed) {
          if (ino === 0) {
            w32(data, off, childIno);
            w16(data, off + 4, recLen);
            data[off + 6] = nameBytes.byteLength;
            data[off + 7] = hasFileType ? fileType : 0;
            data.set(nameBytes, off + 8);
          } else {
            w16(data, off + 4, actual);
            const noff = off + actual;
            w32(data, noff, childIno);
            w16(data, noff + 4, slack);
            data[noff + 6] = nameBytes.byteLength;
            data[noff + 7] = hasFileType ? fileType : 0;
            data.set(nameBytes, noff + 8);
          }
          writeInodeBlocks(dirInoObj, data, Math.floor((dirInoObj.ino - 1) / inodesPerGroup));
          const now = Math.floor(Date.now() / 1000) >>> 0;
          dirInoObj.mtime = now;
          dirInoObj.ctime = now;
          writeInode(dirInoObj);
          return;
        }
        off += recLen;
      }

      // Need a new directory block
      const grown = new Uint8Array(data.byteLength + blockSize);
      grown.set(data, 0);
      const noff = data.byteLength;
      w32(grown, noff, childIno);
      w16(grown, noff + 4, blockSize);
      grown[noff + 6] = nameBytes.byteLength;
      grown[noff + 7] = hasFileType ? fileType : 0;
      grown.set(nameBytes, noff + 8);
      writeInodeBlocks(dirInoObj, grown, Math.floor((dirInoObj.ino - 1) / inodesPerGroup));
      const now = Math.floor(Date.now() / 1000) >>> 0;
      dirInoObj.mtime = now;
      dirInoObj.ctime = now;
      writeInode(dirInoObj);
    }

    function removeDirEntry(dirInoObj, name) {
      const { data } = listDirRaw(dirInoObj);
      let off = 0;
      let prevOff = -1;
      let prevBlk = -1;
      while (off + 8 <= data.byteLength) {
        const blkIdx = Math.floor(off / blockSize);
        const blkOff = off % blockSize;
        const ino = u32(data, off);
        const recLen = u16(data, off + 4);
        const nameLen = data[off + 6];
        if (recLen < 8 || blkOff + recLen > blockSize) break;
        const entryName = ino !== 0 ? textDecoder.decode(data.subarray(off + 8, off + 8 + nameLen)) : "";
        if (ino !== 0 && entryName === name) {
          if (prevOff >= 0 && prevBlk === blkIdx) {
            w16(data, prevOff + 4, u16(data, prevOff + 4) + recLen);
          } else {
            w32(data, off, 0);
            data[off + 6] = 0;
            data[off + 7] = 0;
          }
          writeInodeBlocks(dirInoObj, data, Math.floor((dirInoObj.ino - 1) / inodesPerGroup));
          const now = Math.floor(Date.now() / 1000) >>> 0;
          dirInoObj.mtime = now;
          dirInoObj.ctime = now;
          writeInode(dirInoObj);
          return ino;
        }
        prevOff = off;
        prevBlk = blkIdx;
        off += recLen;
      }
      throw new Error(`Entry not found: ${name}`);
    }

    function writeFileAt(dirPath, name, rawBytes) {
      assertWritable();
      assertValidName(name);
      const bytes = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
      const { inode: dir } = resolvePath(dirPath);
      if (!dir.isDir) throw new Error(`${dirPath} is not a directory`);
      const { entries } = listDirRaw(dir);
      const existing = entries.find((e) => e.name === name);
      const now = Math.floor(Date.now() / 1000) >>> 0;

      if (existing) {
        const child = readInode(existing.ino);
        if (child.isDir) throw new Error(`Cannot overwrite directory "${name}"`);
        writeInodeBlocks(child, bytes, Math.floor((child.ino - 1) / inodesPerGroup));
        child.mtime = now;
        child.ctime = now;
        writeInode(child);
        flushSuperblockCounts();
        return child.ino;
      }

      const preferGroup = Math.floor((dir.ino - 1) / inodesPerGroup);
      const newIno = allocInode(false, preferGroup);
      const loc = inodeLocation(newIno);
      const raw = new Uint8Array(inodeSize);
      const child = {
        ino: newIno, mode: S_IFREG | 0o644, uid: 0, gid: 0, size: 0,
        atime: now, ctime: now, mtime: now, dtime: 0,
        linksCount: 1, blocks512: 0, flags: 0, block: new Uint32Array(15),
        raw, byteOff: loc.byteOff, isDir: false, isReg: true, isLnk: false,
      };
      writeInodeBlocks(child, bytes, loc.g);
      writeInode(child);
      addDirEntry(dir, name, newIno, FT_REG_FILE);
      flushSuperblockCounts();
      return newIno;
    }

    function mkdirAt(dirPath, name) {
      assertWritable();
      assertValidName(name);
      const { inode: dir } = resolvePath(dirPath);
      if (!dir.isDir) throw new Error(`${dirPath} is not a directory`);
      const { entries } = listDirRaw(dir);
      if (entries.some((e) => e.name === name)) {
        throw new Error(`"${name}" already exists`);
      }
      const now = Math.floor(Date.now() / 1000) >>> 0;
      const preferGroup = Math.floor((dir.ino - 1) / inodesPerGroup);
      const newIno = allocInode(true, preferGroup);
      const loc = inodeLocation(newIno);
      const raw = new Uint8Array(inodeSize);
      const child = {
        ino: newIno, mode: S_IFDIR | 0o755, uid: 0, gid: 0, size: 0,
        atime: now, ctime: now, mtime: now, dtime: 0,
        linksCount: 2, blocks512: 0, flags: 0, block: new Uint32Array(15),
        raw, byteOff: loc.byteOff, isDir: true, isReg: false, isLnk: false,
      };
      const blk = new Uint8Array(blockSize);
      // "."
      w32(blk, 0, newIno);
      w16(blk, 4, 12);
      blk[6] = 1;
      blk[7] = hasFileType ? FT_DIR : 0;
      blk[8] = 0x2e;
      // ".."
      w32(blk, 12, dir.ino);
      w16(blk, 16, blockSize - 12);
      blk[18] = 2;
      blk[19] = hasFileType ? FT_DIR : 0;
      blk[20] = 0x2e;
      blk[21] = 0x2e;
      writeInodeBlocks(child, blk, loc.g);
      writeInode(child);

      addDirEntry(dir, name, newIno, FT_DIR);
      const freshDir = readInode(dir.ino);
      freshDir.linksCount++;
      freshDir.mtime = now;
      freshDir.ctime = now;
      writeInode(freshDir);
      flushSuperblockCounts();
      return newIno;
    }

    function removeAt(dirPath, name) {
      assertWritable();
      assertValidName(name);
      const { inode: dir } = resolvePath(dirPath);
      if (!dir.isDir) throw new Error(`${dirPath} is not a directory`);
      const { entries } = listDirRaw(dir);
      const hit = entries.find((e) => e.name === name);
      if (!hit) throw new Error(`Entry not found: "${name}"`);
      const child = readInode(hit.ino);
      if (child.isDir) {
        const sub = listDirRaw(child).entries;
        if (sub.some((e) => e.name !== "." && e.name !== "..")) {
          throw new Error(`Directory "${name}" is not empty`);
        }
      }
      removeDirEntry(dir, name);
      freeInodeBlocks(child);
      const now = Math.floor(Date.now() / 1000) >>> 0;
      child.linksCount = 0;
      child.dtime = now;
      writeInode(child);
      freeInode(child.ino, child.isDir);
      if (child.isDir) {
        const freshDir = readInode(dir.ino);
        if (freshDir.linksCount > 2) freshDir.linksCount--;
        writeInode(freshDir);
      }
      flushSuperblockCounts();
    }

    return {
      info: {
        fsType,
        writable,
        label,
        blockSize,
        inodeSize,
        blocksCount,
        freeBlocksCount,
        inodesCount,
        freeInodesCount,
        totalBytes: blocksCount * blockSize,
        freeBytes: freeBlocksCount * blockSize,
        usedBytes: Math.max(0, (blocksCount - freeBlocksCount) * blockSize),
        hasJournal,
        hasExtents,
      },
      listPath,
      readFileAt,
      writeFileAt,
      mkdirAt,
      removeAt,
    };
  }

  /* Create a clean, Linux-mountable ext2 rev 1 filesystem across the entire adapter */
  function formatExt2(adapter, { label = "vdb" } = {}) {
    const totalBytes = adapter.totalSectors * SECTOR_SIZE;
    if (totalBytes < 1024 * 1024) {
      throw new Error("Disk must be at least 1 MiB to format ext2");
    }
    const blockSize = totalBytes >= 16 * 1024 * 1024 ? 4096 : 1024;
    const logBlockSize = blockSize === 4096 ? 2 : 0;
    const firstDataBlock = blockSize === 1024 ? 1 : 0;
    const blocksCount = Math.floor(totalBytes / blockSize);
    const blocksPerGroup = blockSize * 8;
    const numGroups = Math.ceil((blocksCount - firstDataBlock) / blocksPerGroup);
    const inodeSize = 128;
    const inodesPerGroupRaw = Math.min(
      Math.max(128, Math.floor((blocksPerGroup * blockSize) / 16384)),
      Math.floor((blockSize * 8) / 1)
    );
    const inodesPerBlock = blockSize / inodeSize;
    const inodeTableBlocks = Math.max(1, Math.ceil(inodesPerGroupRaw / inodesPerBlock));
    const inodesPerGroup = inodeTableBlocks * inodesPerBlock;
    const inodesCount = inodesPerGroup * numGroups;
    const firstIno = 11;
    const gdtBlocks = Math.ceil((numGroups * 32) / blockSize);
    const now = Math.floor(Date.now() / 1000) >>> 0;
    const sbOff = 1024;
    const gdtByteOff = (firstDataBlock + 1) * blockSize;

    // Clear first metadata region (we assume caller already wiped or we overwrite every metadata block)
    const zeroBlk = new Uint8Array(blockSize);
    const gdtBuf = new Uint8Array(gdtBlocks * blockSize);
    let totalFreeBlocks = 0;
    let totalFreeInodes = 0;
    let rootBlock = 0;

    // Compute layout per block group
    const groupLayouts = [];
    for (let g = 0; g < numGroups; g++) {
      const grpStart = firstDataBlock + g * blocksPerGroup;
      const grpBlocks = Math.min(blocksPerGroup, blocksCount - grpStart);
      const hasSb = isBackupSuperblockGroup(g);
      const metaHead = hasSb ? (1 + gdtBlocks) : 0;
      const blockBitmap = grpStart + metaHead;
      const inodeBitmap = blockBitmap + 1;
      const inodeTable = inodeBitmap + 1;
      const reserved = metaHead + 2 + inodeTableBlocks;
      if (reserved + (g === 0 ? 1 : 0) >= grpBlocks) {
        throw new Error(`Block group ${g} too small for ext2 metadata`);
      }
      groupLayouts.push({ grpStart, grpBlocks, hasSb, blockBitmap, inodeBitmap, inodeTable, reserved });
    }

    // Write group metadata, bitmaps, and zeroed inode tables
    for (let g = 0; g < numGroups; g++) {
      const gl = groupLayouts[g];
      const bbm = new Uint8Array(blockSize);
      const ibm = new Uint8Array(blockSize);

      // Mark metadata blocks used
      for (let b = 0; b < gl.reserved; b++) bbm[b >> 3] |= 1 << (b & 7);
      // Mark out-of-range tail bits used in block bitmap
      for (let b = gl.grpBlocks; b < blockSize * 8; b++) bbm[b >> 3] |= 1 << (b & 7);

      let freeBlks = gl.grpBlocks - gl.reserved;
      let freeInos = inodesPerGroup;
      let usedDirs = 0;

      if (g === 0) {
        // Reserve inodes 1..10 (root is inode 2)
        for (let i = 0; i < firstIno - 1; i++) ibm[i >> 3] |= 1 << (i & 7);
        freeInos -= (firstIno - 1);
        usedDirs = 1;
        // Allocate root dir data block
        rootBlock = gl.grpStart + gl.reserved;
        bbm[gl.reserved >> 3] |= 1 << (gl.reserved & 7);
        freeBlks -= 1;
      }

      // Mark out-of-range tail bits used in inode bitmap
      for (let i = inodesPerGroup; i < blockSize * 8; i++) ibm[i >> 3] |= 1 << (i & 7);

      writeBytes(adapter, gl.blockBitmap * blockSize, bbm);
      writeBytes(adapter, gl.inodeBitmap * blockSize, ibm);
      for (let t = 0; t < inodeTableBlocks; t++) {
        writeBytes(adapter, (gl.inodeTable + t) * blockSize, zeroBlk);
      }

      const goff = g * 32;
      w32(gdtBuf, goff + 0, gl.blockBitmap);
      w32(gdtBuf, goff + 4, gl.inodeBitmap);
      w32(gdtBuf, goff + 8, gl.inodeTable);
      w16(gdtBuf, goff + 12, freeBlks);
      w16(gdtBuf, goff + 14, freeInos);
      w16(gdtBuf, goff + 16, usedDirs);

      totalFreeBlocks += freeBlks;
      totalFreeInodes += freeInos;
    }

    // Write root directory block ("." and "..")
    const rootDirBlk = new Uint8Array(blockSize);
    w32(rootDirBlk, 0, EXT_ROOT_INO);
    w16(rootDirBlk, 4, 12);
    rootDirBlk[6] = 1;
    rootDirBlk[7] = FT_DIR;
    rootDirBlk[8] = 0x2e; // "."
    w32(rootDirBlk, 12, EXT_ROOT_INO);
    w16(rootDirBlk, 16, blockSize - 12);
    rootDirBlk[18] = 2;
    rootDirBlk[19] = FT_DIR;
    rootDirBlk[20] = 0x2e;
    rootDirBlk[21] = 0x2e; // ".."
    writeBytes(adapter, rootBlock * blockSize, rootDirBlk);

    // Write root inode (inode 2)
    const rootInode = new Uint8Array(inodeSize);
    w16(rootInode, 0x00, S_IFDIR | 0o755);
    w32(rootInode, 0x04, blockSize);
    w32(rootInode, 0x08, now);
    w32(rootInode, 0x0c, now);
    w32(rootInode, 0x10, now);
    w16(rootInode, 0x1a, 2); // "." and parent
    w32(rootInode, 0x1c, blockSize >>> 9);
    w32(rootInode, 0x28, rootBlock);
    writeBytes(adapter, groupLayouts[0].inodeTable * blockSize + (EXT_ROOT_INO - 1) * inodeSize, rootInode);

    // Build superblock (rev 1)
    const sb = new Uint8Array(1024);
    w32(sb, 0x00, inodesCount);
    w32(sb, 0x04, blocksCount);
    w32(sb, 0x08, 0); // r_blocks_count
    w32(sb, 0x0c, totalFreeBlocks);
    w32(sb, 0x10, totalFreeInodes);
    w32(sb, 0x14, firstDataBlock);
    w32(sb, 0x18, logBlockSize);
    w32(sb, 0x1c, logBlockSize); // s_log_frag_size
    w32(sb, 0x20, blocksPerGroup);
    w32(sb, 0x24, blocksPerGroup); // s_frags_per_group
    w32(sb, 0x28, inodesPerGroup);
    w32(sb, 0x30, now); // s_wtime
    w16(sb, 0x34, 0);   // s_mnt_count
    w16(sb, 0x36, 0xffff); // s_max_mnt_count
    w16(sb, 0x38, EXT_MAGIC);
    w16(sb, 0x3a, 1); // EXT2_VALID_FS
    w16(sb, 0x3c, 1); // EXT2_ERRORS_CONTINUE
    w32(sb, 0x48, 0); // s_creator_os = Linux
    w32(sb, 0x4c, 1); // s_rev_level = EXT2_DYNAMIC_REV
    w32(sb, 0x54, firstIno);
    w16(sb, 0x58, inodeSize);
    w32(sb, 0x5c, 0); // compat
    w32(sb, 0x60, INCOMPAT_FILETYPE);
    w32(sb, 0x64, ROCOMPAT_SPARSE_SUPER | ROCOMPAT_LARGE_FILE);
    // Random-ish 16-byte UUID
    if (globalScope.crypto && globalScope.crypto.getRandomValues) {
      const uuid = new Uint8Array(16);
      globalScope.crypto.getRandomValues(uuid);
      uuid[6] = (uuid[6] & 0x0f) | 0x40;
      uuid[8] = (uuid[8] & 0x3f) | 0x80;
      sb.set(uuid, 0x68);
    }
    writeCString(sb, 0x78, 16, label);

    // Clear boot sector/first block up to superblock? Leave 0..1023 zeroed cleanly.
    writeBytes(adapter, 0, new Uint8Array(1024));
    writeBytes(adapter, sbOff, sb);
    writeBytes(adapter, gdtByteOff, gdtBuf);

    // Write backup superblocks & GDTs
    for (let g = 1; g < numGroups; g++) {
      if (!groupLayouts[g].hasSb) continue;
      const bsb = sb.slice(0);
      w16(bsb, 0x5a, g); // s_block_group_nr
      const bgOff = groupLayouts[g].grpStart * blockSize;
      writeBytes(adapter, bgOff, bsb);
      writeBytes(adapter, bgOff + blockSize, gdtBuf);
    }

    return openExtFs(adapter);
  }

  const api = { openExtFs, formatExt2, SECTOR_SIZE };
  if (typeof module !== "undefined" && module.exports) {
    module.exports = api;
  }
  globalScope.rvemuExtFs = api;
})(typeof self !== "undefined" ? self : globalThis);
