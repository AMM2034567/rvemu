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

  function parseDirEntries(isoBytes, lba, size) {
    const start = lba * SECTOR_SIZE;
    const end = Math.min(isoBytes.byteLength, start + size);
    const entries = [];
    let off = start;

    while (off < end) {
      const recLen = isoBytes[off];
      if (recLen === 0) {
        const rel = off - start;
        const nextRel = (Math.floor(rel / SECTOR_SIZE) + 1) * SECTOR_SIZE;
        if (start + nextRel <= off) break;
        off = start + nextRel;
        continue;
      }
      if (off + recLen > end) break;
      const extLba = readU32LE(isoBytes, off + 2);
      const extLen = readU32LE(isoBytes, off + 10);
      const flags = isoBytes[off + 25];
      const nameLen = isoBytes[off + 32];
      const rawName = isoBytes.subarray(off + 33, off + 33 + nameLen);

      if ((nameLen === 1 && (rawName[0] === 0 || rawName[0] === 1)) || nameLen === 0) {
        off += recLen;
        continue;
      }

      // Check Rock Ridge System Use area for NM (alternate name) entries
      let suOff = off + 33 + nameLen + (nameLen % 2 === 0 ? 1 : 0);
      const rrChunks = [];
      const recEnd = off + recLen;
      while (suOff + 4 <= recEnd) {
        const s0 = isoBytes[suOff];
        const s1 = isoBytes[suOff + 1];
        const slen = isoBytes[suOff + 2];
        if (slen < 4 || suOff + slen > recEnd) break;
        if (s0 === 0x4e && s1 === 0x4d && slen > 5) { // "NM"
          rrChunks.push(isoBytes.subarray(suOff + 5, suOff + slen));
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

  function openIso(isoArrayBuffer) {
    const u8 = isoArrayBuffer instanceof Uint8Array ? isoArrayBuffer : new Uint8Array(isoArrayBuffer);
    if (u8.byteLength < 17 * SECTOR_SIZE) {
      throw new Error("File is too small to be an ISO 9660 image");
    }
    const pvdOff = 16 * SECTOR_SIZE;
    const magic = asciiDecoder.decode(u8.subarray(pvdOff + 1, pvdOff + 6));
    if (magic !== "CD001") {
      throw new Error("Invalid ISO 9660 signature (expected CD001 at sector 16)");
    }

    const volumeId = asciiDecoder.decode(u8.subarray(pvdOff + 40, pvdOff + 72)).trim();
    const rootLba = readU32LE(u8, pvdOff + 156 + 2);
    const rootLen = readU32LE(u8, pvdOff + 156 + 10);

    function listRecursive(lba, size, prefix = "", depth = 0) {
      const out = [];
      for (const e of parseDirEntries(u8, lba, size)) {
        const full = `${prefix}/${e.name}`;
        out.push({ ...e, path: full });
        if (e.isDir && depth < 3 && (prefix === "" || prefix.toLowerCase().startsWith("/boot"))) {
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

    function findBootAssets() {
      let kernel = null;
      let initrd = null;
      let cfg = null;

      for (const e of entries) {
        if (e.isDir) continue;
        const low = e.path.toLowerCase();
        if (!kernel && (low.includes("/vmlinuz") || low.endsWith("/image"))) {
          kernel = e;
        } else if (!initrd && (low.includes("/initramfs") || low.includes("/initrd"))) {
          initrd = e;
        } else if (!cfg && (low.endsWith("grub.cfg") || low.endsWith("extlinux.conf"))) {
          cfg = e;
        }
      }
      return { kernel, initrd, cfg };
    }

    return { volumeId, entries, readEntryBytes, findBootAssets };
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

  async function unpackKernel(rawBytes) {
    const u8 = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
    if (isRawRiscvImage(u8)) {
      return { bytes: u8, format: "raw RISC-V Image" };
    }
    if (u8.byteLength >= 2 && u8[0] === 0x1f && u8[1] === 0x8b) {
      const dec = await gunzipBytes(u8);
      return { bytes: dec, format: "gzip -> RISC-V Image" };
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
      throw new Error(`EFI zboot compression '${compName}' is not supported natively in browser yet`);
    }
    throw new Error("Unrecognized kernel image format (expected raw RISC-V Image, gzip, or EFI zboot-gzip)");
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
    return { bytes: u8, format: "raw initrd" };
  }

  globalScope.rvemuIso = { openIso, unpackKernel, unpackInitrd, isRawRiscvImage, extractBootargsFromCfg };
})(typeof self !== "undefined" ? self : globalThis);
