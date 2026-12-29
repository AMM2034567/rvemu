/* Pure-JS ISO 9660 reader (with Rock Ridge NM names) & Linux kernel unpacker.
 * Supports raw RISC-V Image, gzip-compressed kernels, and EFI zboot (gzip payload).
 */

(function (globalScope) {
  const SECTOR_SIZE = 2048;
  const textDecoder = new TextDecoder("utf-8", { fatal: false });
  const asciiDecoder = new TextDecoder("ascii", { fatal: false });

  function readU32LE(u8, off) {
    return (u8[off] | (u8[off + 1] << 8) | (u8[off + 2] << 16) | (u8[off + 3] << 24)) >>> 0;
  }

  function parseDirEntriesFromSlice(dirBytes, size) {
    const end = Math.min(dirBytes.byteLength, size);
    const entries = [];
    let off = 0;

    while (off < end) {
      const recLen = dirBytes[off];
      if (recLen === 0) {
        const nextRel = (Math.floor(off / SECTOR_SIZE) + 1) * SECTOR_SIZE;
        if (nextRel <= off) break;
        off = nextRel;
        continue;
      }
      if (off + recLen > end) break;
      const extLba = readU32LE(dirBytes, off + 2);
      const extLen = readU32LE(dirBytes, off + 10);
      const flags = dirBytes[off + 25];
      const nameLen = dirBytes[off + 32];
      const rawName = dirBytes.subarray(off + 33, off + 33 + nameLen);

      if ((nameLen === 1 && (rawName[0] === 0 || rawName[0] === 1)) || nameLen === 0) {
        off += recLen;
        continue;
      }

      // Check Rock Ridge System Use area for NM (alternate name) entries
      let suOff = off + 33 + nameLen + (nameLen % 2 === 0 ? 1 : 0);
      const rrChunks = [];
      const recEnd = off + recLen;
      while (suOff + 4 <= recEnd) {
        const s0 = dirBytes[suOff];
        const s1 = dirBytes[suOff + 1];
        const slen = dirBytes[suOff + 2];
        if (slen < 4 || suOff + slen > recEnd) break;
        if (s0 === 0x4e && s1 === 0x4d && slen > 5) { // "NM"
          rrChunks.push(dirBytes.subarray(suOff + 5, suOff + slen));
        }
        suOff += slen;
      }

      let name = "";
      if (rrChunks.length > 0) {
        let total = 0;
        for (const c of rrChunks) total += c.byteLength;
        const merged = new Uint8Array(total);
        let pos = 0;
        for (const c of rrChunks) {
          merged.set(c, pos);
          pos += c.byteLength;
        }
        name = textDecoder.decode(merged);
      } else {
        name = asciiDecoder.decode(rawName).split(";")[0];
      }

      entries.push({
        name,
        lba: extLba,
        size: extLen,
        isDir: (flags & 2) !== 0,
      });
      off += recLen;
    }
    return entries;
  }

  function parsePvd(pvdBytes) {
    if (pvdBytes.byteLength < SECTOR_SIZE) {
      throw new Error("File is too small to be an ISO 9660 image");
    }
    const magic = asciiDecoder.decode(pvdBytes.subarray(1, 6));
    if (magic !== "CD001") {
      throw new Error("Invalid ISO 9660 signature (expected CD001 at sector 16)");
    }
    return {
      volumeId: asciiDecoder.decode(pvdBytes.subarray(40, 72)).trim(),
      rootLba: readU32LE(pvdBytes, 156 + 2),
      rootLen: readU32LE(pvdBytes, 156 + 10),
    };
  }

  function findBootAssetsInEntries(entries) {
    let kernel = null;
    let initrd = null;
    let cfg = null;

    for (const e of entries) {
      if (e.isDir) continue;
      const low = e.path.toLowerCase();
      if (low.endsWith(".mod") || low.endsWith(".ko")) continue;
      if (
        !kernel &&
        (low.includes("/vmlinuz") ||
          low.endsWith("/vmlinux") ||
          low.endsWith("/image") ||
          low === "/linux" ||
          low.endsWith("/linux") ||
          low.endsWith("/kernel/kernel"))
      ) {
        kernel = e;
      } else if (!initrd && (low.includes("/initramfs") || low.includes("/initrd"))) {
        initrd = e;
      } else if (!cfg && (low.endsWith("grub.cfg") || low.endsWith("extlinux.conf"))) {
        // Prefer /boot/grub/grub.cfg over nested /boot/grub/riscv64-efi/grub.cfg
        cfg = e;
      }
    }
    return { kernel, initrd, cfg };
  }

  function openIso(isoArrayBuffer) {
    const u8 = isoArrayBuffer instanceof Uint8Array ? isoArrayBuffer : new Uint8Array(isoArrayBuffer);
    if (u8.byteLength < 17 * SECTOR_SIZE) {
      throw new Error("File is too small to be an ISO 9660 image");
    }
    const pvdOff = 16 * SECTOR_SIZE;
    const { volumeId, rootLba, rootLen } = parsePvd(u8.subarray(pvdOff, pvdOff + SECTOR_SIZE));

    function listRecursive(lba, size, prefix = "", depth = 0) {
      const start = lba * SECTOR_SIZE;
      if (start >= u8.byteLength || size <= 0) return [];
      const slice = u8.subarray(start, Math.min(u8.byteLength, start + size));
      const out = [];
      for (const e of parseDirEntriesFromSlice(slice, size)) {
        const full = `${prefix}/${e.name}`;
        out.push({ ...e, path: full });
        const lowPre = prefix.toLowerCase();
        if (e.isDir && depth < 3 && (prefix === "" || lowPre.startsWith("/boot") || lowPre.startsWith("/install") || lowPre.startsWith("/arch") || lowPre.startsWith("/live"))) {
          out.push(...listRecursive(e.lba, e.size, full, depth + 1));
        }
      }
      return out;
    }

    const entries = listRecursive(rootLba, rootLen);

    function readEntryBytes(entry) {
      const start = entry.lba * SECTOR_SIZE;
      const end = start + entry.size;
      if (end > u8.byteLength) {
        throw new Error(`ISO entry ${entry.path} extends past end of image`);
      }
      return u8.slice(start, end);
    }

    return {
      volumeId,
      entries,
      readEntryBytes,
      findBootAssets: () => findBootAssetsInEntries(entries),
    };
  }

  async function openIsoFromFile(file) {
    if (!file || file.size < 17 * SECTOR_SIZE) {
      throw new Error("File is too small to be an ISO 9660 image");
    }
    const pvdBuf = await file.slice(16 * SECTOR_SIZE, 17 * SECTOR_SIZE).arrayBuffer();
    const { volumeId, rootLba, rootLen } = parsePvd(new Uint8Array(pvdBuf));

    async function listRecursive(lba, size, prefix = "", depth = 0) {
      const start = lba * SECTOR_SIZE;
      if (start >= file.size || size <= 0) return [];
      const end = Math.min(file.size, start + size);
      const dirBuf = await file.slice(start, end).arrayBuffer();
      const out = [];
      for (const e of parseDirEntriesFromSlice(new Uint8Array(dirBuf), size)) {
        const full = `${prefix}/${e.name}`;
        out.push({ ...e, path: full });
        const lowPre = prefix.toLowerCase();
        if (e.isDir && depth < 3 && (prefix === "" || lowPre.startsWith("/boot") || lowPre.startsWith("/install") || lowPre.startsWith("/arch") || lowPre.startsWith("/live"))) {
          out.push(...(await listRecursive(e.lba, e.size, full, depth + 1)));
        }
      }
      return out;
    }

    const entries = await listRecursive(rootLba, rootLen);

    async function readEntryBytes(entry) {
      const start = entry.lba * SECTOR_SIZE;
      const end = start + entry.size;
      if (end > file.size) {
        throw new Error(`ISO entry ${entry.path} extends past end of image`);
      }
      const ab = await file.slice(start, end).arrayBuffer();
      return new Uint8Array(ab);
    }

    return {
      volumeId,
      entries,
      readEntryBytes,
      findBootAssets: () => findBootAssetsInEntries(entries),
    };
  }

  async function gunzipBytes(bytes) {
    if (typeof DecompressionStream === "undefined") {
      throw new Error("Browser does not support DecompressionStream('gzip')");
    }
    const ds = new DecompressionStream("gzip");
    const stream = new Blob([bytes]).stream().pipeThrough(ds);
    const ab = await new Response(stream).arrayBuffer();
    return new Uint8Array(ab);
  }

  function isRawRiscvImage(bytes) {
    if (bytes.byteLength < 64) return false;
    // RISC-V Image magic "RSC\x05" at offset 0x38 or "RISCV\0\0\0" at offset 0x30
    return (
      (bytes[56] === 0x52 && bytes[57] === 0x53 && bytes[58] === 0x43 && bytes[59] === 0x05) ||
      (bytes[48] === 0x52 && bytes[49] === 0x49 && bytes[50] === 0x53 && bytes[51] === 0x43 && bytes[52] === 0x56)
    );
  }

  function flattenElf64Riscv(u8) {
    if (u8.byteLength < 64) return null;
    if (u8[0] !== 0x7f || u8[1] !== 0x45 || u8[2] !== 0x4c || u8[3] !== 0x46) return null;
    if (u8[4] !== 2 || u8[5] !== 1) return null; // ELF64, little-endian
    const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
    const eMachine = dv.getUint16(18, true);
    if (eMachine !== 243) {
      throw new Error(`ELF64 e_machine=${eMachine} is not RISC-V (243)`);
    }
    const ePhoff = Number(dv.getBigUint64(32, true));
    const ePhentsize = dv.getUint16(54, true);
    const ePhnum = dv.getUint16(56, true);
    const basePa = 0x80200000n;
    let maxEnd = basePa;
    const segs = [];
    for (let i = 0; i < ePhnum; i++) {
      const o = ePhoff + i * ePhentsize;
      if (o + 56 > u8.byteLength) break;
      if (dv.getUint32(o, true) !== 1) continue; // PT_LOAD
      const pOffset = Number(dv.getBigUint64(o + 8, true));
      const pPaddr = dv.getBigUint64(o + 24, true);
      const pFilesz = Number(dv.getBigUint64(o + 32, true));
      const pMemsz = Number(dv.getBigUint64(o + 40, true));
      if (pPaddr < basePa) {
        throw new Error(`ELF64 PT_LOAD paddr 0x${pPaddr.toString(16)} is below 0x80200000`);
      }
      if (pOffset + pFilesz > u8.byteLength) {
        throw new Error("ELF64 PT_LOAD segment extends past end of file");
      }
      const end = pPaddr + BigInt(pMemsz);
      if (end > maxEnd) maxEnd = end;
      segs.push({ pOffset, pPaddr, pFilesz });
    }
    if (segs.length === 0) {
      throw new Error("ELF64 file has no PT_LOAD segments");
    }
    const flatLen = Number(maxEnd - basePa);
    if (flatLen <= 0 || flatLen > 256 * 1024 * 1024) {
      throw new Error(`ELF64 flattened kernel size out of range: ${flatLen} B`);
    }
    const flat = new Uint8Array(flatLen);
    for (const s of segs) {
      if (s.pFilesz > 0) {
        flat.set(u8.subarray(s.pOffset, s.pOffset + s.pFilesz), Number(s.pPaddr - basePa));
      }
    }
    return flat;
  }

  function unzstdBytes(bytes) {
    if (typeof globalScope.fzstd === "undefined" || !globalScope.fzstd.decompress) {
      throw new Error("zstd decoder (fzstd.js) is not loaded");
    }
    return globalScope.fzstd.decompress(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
  }

  function isZstd(u8) {
    return u8.byteLength >= 4 && u8[0] === 0x28 && u8[1] === 0xb5 && u8[2] === 0x2f && u8[3] === 0xfd;
  }

  async function unpackKernel(rawBytes) {
    const u8 = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
    if (isRawRiscvImage(u8)) {
      return { bytes: u8, format: "raw RISC-V Image" };
    }
    if (u8.byteLength >= 4 && u8[0] === 0x7f && u8[1] === 0x45 && u8[2] === 0x4c && u8[3] === 0x46) {
      const flat = flattenElf64Riscv(u8);
      return { bytes: flat, format: "ELF64 riscv64 -> flat Image" };
    }
    if (u8.byteLength >= 2 && u8[0] === 0x1f && u8[1] === 0x8b) {
      const dec = await gunzipBytes(u8);
      return { bytes: dec, format: "gzip -> RISC-V Image" };
    }
    if (isZstd(u8)) {
      const dec = unzstdBytes(u8);
      return { bytes: dec, format: "zstd -> RISC-V Image" };
    }
    // Linux EFI zboot format ("zimg" at offset 4)
    if (
      u8.byteLength >= 32 &&
      u8[4] === 0x7a && u8[5] === 0x69 && u8[6] === 0x6d && u8[7] === 0x67
    ) {
      const payloadOff = readU32LE(u8, 8);
      const payloadSize = readU32LE(u8, 12);
      const compName = asciiDecoder.decode(u8.subarray(24, 32)).replace(/\0+$/, "");
      if (payloadOff + payloadSize > u8.byteLength) {
        throw new Error("EFI zboot payload extends past end of kernel file");
      }
      const payload = u8.subarray(payloadOff, payloadOff + payloadSize);
      if (compName === "gzip") {
        const dec = await gunzipBytes(payload);
        return { bytes: dec, format: "EFI zboot (gzip) -> RISC-V Image" };
      }
      if (compName === "zstd") {
        const dec = unzstdBytes(payload);
        return { bytes: dec, format: "EFI zboot (zstd) -> RISC-V Image" };
      }
      throw new Error(`EFI zboot compression '${compName}' is not supported natively in browser yet`);
    }
    throw new Error("Unrecognized kernel image format (expected raw RISC-V Image, ELF64, gzip, zstd, or EFI zboot gzip/zstd)");
  }

  function extractBootargsFromCfg(cfgText) {
    // Match GRUB "linux ... <args>" or extlinux "append <args>"
    for (const rawLine of cfgText.split(/\r?\n/)) {
      const line = rawLine.trim();
      const grub = line.match(/^linux\S*\s+\S+\s+(.+)$/);
      if (grub) return grub[1].trim();
      const ext = line.match(/^append\s+(.+)$/i);
      if (ext) return ext[1].trim();
    }
    return "";
  }

  async function unpackInitrd(rawBytes) {
    const u8 = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
    if (u8.byteLength >= 2 && u8[0] === 0x1f && u8[1] === 0x8b && typeof DecompressionStream !== "undefined") {
      try {
        const dec = await gunzipBytes(u8);
        return { bytes: dec, format: "gzip -> cpio" };
      } catch {
        // Fallback: pass compressed initrd to Linux kernel
      }
    }
    if (isZstd(u8) && typeof globalScope.fzstd !== "undefined") {
      try {
        const dec = unzstdBytes(u8);
        return { bytes: dec, format: "zstd -> cpio" };
      } catch {
        // Fallback: pass compressed initrd to Linux kernel
      }
    }
    return { bytes: u8, format: "raw initrd" };
  }

  globalScope.rvemuIso = { openIso, openIsoFromFile, unpackKernel, unpackInitrd, isRawRiscvImage, extractBootargsFromCfg };
})(typeof self !== "undefined" ? self : globalThis);
