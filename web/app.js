/* Minimal self-contained ANSI terminal + Web Worker UI controller. */

const termWrap = document.getElementById("terminal-wrap");
const termEl = document.getElementById("terminal");
const termInput = document.getElementById("term-input");
const statusPill = document.getElementById("status-pill");
const metricPc = document.getElementById("metric-pc");
const metricMips = document.getElementById("metric-mips");
const metricInsn = document.getElementById("metric-insn");
const fileInfo = document.getElementById("file-info");

const archBadge = document.getElementById("arch-badge");
const archSub = document.getElementById("arch-sub");
const archRv32Btn = document.getElementById("arch-rv32");
const archRv64Btn = document.getElementById("arch-rv64");
const metricCowWrap = document.getElementById("metric-cow-wrap");
const metricCow = document.getElementById("metric-cow");
const lblDisk = document.getElementById("lbl-disk");
const lblBios = document.getElementById("lbl-bios");
const mmioFooter = document.getElementById("mmio-footer");

const btnDemo = document.getElementById("btn-demo");
const btnBootCustom = document.getElementById("btn-boot-custom");
const btnClearCow = document.getElementById("btn-clear-cow");
const btnReset = document.getElementById("btn-reset");
const btnClear = document.getElementById("btn-clear");
const fileImageInput = document.getElementById("file-image");
const fileDtbInput = document.getElementById("file-dtb");
const fileDiskInput = document.getElementById("file-disk");
const fileBiosInput = document.getElementById("file-bios");
const fileIsoInput = document.getElementById("file-iso");
const ramSelect = document.getElementById("ram-select");

const encoder = new TextEncoder();

/* --- Lightweight ANSI text buffer with basic SGR/cursor/clear handling --- */
const MAX_LINES = 600;
let termLines = [[{ text: "", cls: "" }]];
let curRow = 0;
let curCol = 0;
let curBold = false;
let curFg = "";
let curBg = "";
let escState = "normal"; // normal | esc | csi
let csiBuf = "";
let renderQueued = false;

function currentClass() {
  const parts = [];
  if (curBold) parts.push("bold");
  if (curFg) parts.push(curFg);
  if (curBg) parts.push(curBg);
  return parts.join(" ");
}

function lineToPlain(row) {
  return termLines[row].map((s) => s.text).join("");
}

function writeCharAtCursor(ch) {
  let line = lineToPlain(curRow);
  const cls = currentClass();

  if (curCol < line.length) {
    // Simple overwrite at end-ish or rebuild spans cleanly
    const chars = [];
    for (const seg of termLines[curRow]) {
      for (const c of seg.text) chars.push({ c, cls: seg.cls });
    }
    chars[curCol] = { c: ch, cls };
    const rebuilt = [];
    for (const cell of chars) {
      if (rebuilt.length && rebuilt[rebuilt.length - 1].cls === cell.cls) {
        rebuilt[rebuilt.length - 1].text += cell.c;
      } else {
        rebuilt.push({ text: cell.c, cls: cell.cls });
      }
    }
    termLines[curRow] = rebuilt;
  } else {
    const pad = curCol - line.length;
    const segs = termLines[curRow];
    if (pad > 0) {
      const spaces = " ".repeat(pad);
      if (segs.length && segs[segs.length - 1].cls === "") {
        segs[segs.length - 1].text += spaces;
      } else {
        segs.push({ text: spaces, cls: "" });
      }
    }
    if (segs.length && segs[segs.length - 1].cls === cls) {
      segs[segs.length - 1].text += ch;
    } else {
      segs.push({ text: ch, cls });
    }
  }
  curCol++;
}

function newLine() {
  curRow++;
  if (curRow >= termLines.length) {
    termLines.push([{ text: "", cls: "" }]);
  }
  if (termLines.length > MAX_LINES) {
    const drop = termLines.length - MAX_LINES;
    termLines.splice(0, drop);
    curRow = Math.max(0, curRow - drop);
  }
}

function clearTerminal() {
  termLines = [[{ text: "", cls: "" }]];
  curRow = 0;
  curCol = 0;
  scheduleRender();
}

function applySgr(params) {
  const nums = params === "" ? [0] : params.split(";").map((x) => parseInt(x || "0", 10));
  for (const n of nums) {
    if (n === 0) {
      curBold = false;
      curFg = "";
      curBg = "";
    } else if (n === 1) {
      curBold = true;
    } else if (n === 22) {
      curBold = false;
    } else if (n === 39) {
      curFg = "";
    } else if (n === 49) {
      curBg = "";
    } else if ((n >= 30 && n <= 37) || (n >= 90 && n <= 97)) {
      curFg = `fg-${n}`;
    } else if (n >= 40 && n <= 47) {
      curBg = `bg-${n}`;
    }
  }
}

function applyCsi(final, params) {
  if (final === "m") {
    applySgr(params);
  } else if (final === "J") {
    if (params === "2" || params === "3") {
      clearTerminal();
    }
  } else if (final === "H" || final === "f") {
    if (!params || params === "1;1") {
      curRow = 0;
      curCol = 0;
    }
  } else if (final === "K") {
    // Erase to end of line
    const chars = [];
    for (const seg of termLines[curRow]) {
      for (const c of seg.text) chars.push({ c, cls: seg.cls });
    }
    chars.length = Math.min(chars.length, curCol);
    const rebuilt = [];
    for (const cell of chars) {
      if (rebuilt.length && rebuilt[rebuilt.length - 1].cls === cell.cls) {
        rebuilt[rebuilt.length - 1].text += cell.c;
      } else {
        rebuilt.push({ text: cell.c, cls: cell.cls });
      }
    }
    termLines[curRow] = rebuilt.length ? rebuilt : [{ text: "", cls: "" }];
  }
}

function writeTerminal(text) {
  for (let i = 0; i < text.length; i++) {
    const ch = text[i];
    if (escState === "normal") {
      if (ch === "\x1b") {
        escState = "esc";
      } else if (ch === "\r") {
        curCol = 0;
      } else if (ch === "\n") {
        curCol = 0;
        newLine();
      } else if (ch === "\b") {
        if (curCol > 0) curCol--;
      } else if (ch === "\t") {
        const spaces = 8 - (curCol % 8);
        for (let s = 0; s < spaces; s++) writeCharAtCursor(" ");
      } else if (ch >= " ") {
        writeCharAtCursor(ch);
      }
    } else if (escState === "esc") {
      if (ch === "[") {
        escState = "csi";
        csiBuf = "";
      } else {
        escState = "normal";
      }
    } else if (escState === "csi") {
      if (ch >= "@" && ch <= "~") {
        applyCsi(ch, csiBuf);
        escState = "normal";
      } else {
        csiBuf += ch;
      }
    }
  }
  scheduleRender();
}

function scheduleRender() {
  if (renderQueued) return;
  renderQueued = true;
  requestAnimationFrame(() => {
    renderQueued = false;
    const frag = document.createDocumentFragment();
    for (let r = 0; r < termLines.length; r++) {
      const segs = termLines[r];
      for (const seg of segs) {
        if (!seg.text) continue;
        if (seg.cls) {
          const span = document.createElement("span");
          span.className = seg.cls;
          span.textContent = seg.text;
          frag.appendChild(span);
        } else {
          frag.appendChild(document.createTextNode(seg.text));
        }
      }
      if (r === curRow) {
        const cursor = document.createElement("span");
        cursor.className = "cursor";
        frag.appendChild(cursor);
      }
      if (r < termLines.length - 1) {
        frag.appendChild(document.createTextNode("\n"));
      }
    }
    termEl.textContent = "";
    termEl.appendChild(frag);
    termWrap.scrollTop = termWrap.scrollHeight;
  });
}

/* --- Emulator worker integration --- */
const worker = new Worker("worker.js");
let selectedArch = "rv32";
let customImage = null;
let customImageName = "";
let customDtb = null;
let customDtbName = "";
let customDisk = null;
let customDiskName = "";
let customBios = null;
let customBiosName = "";

function setArch(nextArch) {
  selectedArch = nextArch === "rv64" ? "rv64" : "rv32";
  const is64 = selectedArch === "rv64";
  archRv32Btn.classList.toggle("active", !is64);
  archRv64Btn.classList.toggle("active", is64);
  archBadge.textContent = is64 ? "RV64GC" : "RV32IMA";
  archSub.textContent = is64
    ? "31.0 KB C→Wasm · Sv39 + F/D + PLIC + virtio-blk"
    : "8.7 KB C→Wasm RISC-V Emulator";
  lblDisk.classList.toggle("hidden", !is64);
  lblBios.classList.toggle("hidden", !is64);
  btnClearCow.classList.toggle("hidden", !is64);
  metricCowWrap.classList.toggle("hidden", !is64);
  btnDemo.classList.toggle("hidden", is64);
  ramSelect.value = is64 ? "128" : "64";
  mmioFooter.textContent = is64
    ? "MMIO: Syscon 0x100000 · CLINT 0x2000000 · PLIC 0xC000000 · UART 0x10000000 · virtio-blk 0x10001000"
    : "MMIO: UART 0x10000000 · CLINT 0x11000000 · Syscon 0x11100000 · RAM 0x80000000";
  refreshCustomStatus();
}

function setFileBannerParts(parts, suffix) {
  fileInfo.textContent = "";
  parts.forEach((p, idx) => {
    if (idx > 0) fileInfo.appendChild(document.createTextNode(" · "));
    fileInfo.appendChild(document.createTextNode(p.label + ": "));
    const strong = document.createElement("strong");
    strong.textContent = p.name;
    fileInfo.appendChild(strong);
    fileInfo.appendChild(document.createTextNode(` (${p.meta})`));
  });
  if (suffix) {
    fileInfo.appendChild(document.createTextNode(suffix));
  }
}

function formatCount(n) {
  if (n >= 1e9) return (n / 1e9).toFixed(2) + "B";
  if (n >= 1e6) return (n / 1e6).toFixed(2) + "M";
  if (n >= 1e3) return (n / 1e3).toFixed(1) + "K";
  return String(n);
}

worker.onmessage = (ev) => {
  const msg = ev.data;
  if (msg.type === "tx") {
    writeTerminal(msg.text);
  } else if (msg.type === "stats") {
    statusPill.textContent = msg.status.toUpperCase();
    statusPill.className = `pill ${msg.status}`;
    const pcLo = (msg.pcLo >>> 0).toString(16).padStart(8, "0");
    if (msg.arch === "rv64" && msg.pcHi) {
      const pcHi = (msg.pcHi >>> 0).toString(16).padStart(8, "0");
      metricPc.textContent = "0x" + pcHi + pcLo;
    } else {
      metricPc.textContent = "0x" + pcLo;
    }
    metricMips.textContent = msg.mips.toFixed(1);
    metricInsn.textContent = formatCount(msg.instret);
    if (msg.arch === "rv64") {
      const stateTag = msg.cowPersist === "saving" ? " · saving…"
        : msg.cowPersist === "saved" ? " · saved"
        : msg.cowPersist === "error" ? " · mem"
        : "";
      metricCow.textContent = `${msg.cowDirty} sec${stateTag}`;
    }
  } else if (msg.type === "error") {
    statusPill.textContent = "ERROR";
    statusPill.className = "pill fault";
    writeTerminal(`\r\n\x1b[31m[error] ${msg.message}\x1b[0m\r\n`);
  }
};

function sendRxBytes(bytes) {
  if (bytes && bytes.length > 0) {
    worker.postMessage({ type: "rx", bytes });
  }
}

async function bootDemo() {
  setArch("rv32");
  clearTerminal();
  writeTerminal("Loading built-in RV32IMA demo ROM...\r\n");
  try {
    const resp = await fetch("demo.bin");
    if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
    const buf = await resp.arrayBuffer();
    const ramMb = parseInt(ramSelect.value, 10) || 64;
    setFileBannerParts([{ label: "Running", name: "demo.bin", meta: "built-in bare-metal RV32IMA shell" }], "");
    worker.postMessage({ type: "boot", arch: "rv32", image: buf, dtb: null, bios: null, disk: null, clearDisk: true, ramMb }, [buf]);
    focusTerminal();
  } catch (err) {
    writeTerminal(`\x1b[31mFailed to load demo.bin: ${err.message}\x1b[0m\r\n`);
  }
}

function bootCustom() {
  if (!customImage) return;
  clearTerminal();
  const ramMb = parseInt(ramSelect.value, 10) || (selectedArch === "rv64" ? 128 : 64);
  const imgCopy = customImage.slice(0);
  const dtbCopy = customDtb ? customDtb.slice(0) : null;
  const biosCopy = (selectedArch === "rv64" && customBios) ? customBios.slice(0) : null;
  const diskCopy = (selectedArch === "rv64" && customDisk) ? customDisk.slice(0) : null;
  const transfers = [imgCopy];
  if (dtbCopy) transfers.push(dtbCopy);
  if (biosCopy) transfers.push(biosCopy);
  if (diskCopy) transfers.push(diskCopy);

  refreshCustomStatus("Running");
  writeTerminal(`Booting [${selectedArch.toUpperCase()}] ${customImageName} (${(imgCopy.byteLength / 1024).toFixed(1)} KiB)` +
    (dtbCopy ? ` + ${customDtbName}` : "") +
    (diskCopy ? ` + disk:${customDiskName} (CoW)` : "") +
    (biosCopy ? ` + bios:${customBiosName}` : "") +
    ` with ${ramMb} MiB RAM...\r\n`);
  worker.postMessage({
    type: "boot",
    arch: selectedArch,
    image: imgCopy,
    dtb: dtbCopy,
    bios: biosCopy,
    disk: diskCopy,
    diskName: diskCopy ? customDiskName : "",
    clearDisk: !diskCopy,
    ramMb,
  }, transfers);
  focusTerminal();
}

function refreshCustomStatus(mode = "Ready") {
  btnBootCustom.disabled = !customImage;
  const parts = [];
  if (customImage) {
    parts.push({ label: mode === "Running" ? "Running Image" : "Image", name: customImageName, meta: `${(customImage.byteLength / 1024).toFixed(1)} KiB` });
  }
  if (customDtb) {
    parts.push({ label: "DTB", name: customDtbName, meta: `${customDtb.byteLength} B` });
  }
  if (selectedArch === "rv64" && customDisk) {
    parts.push({ label: "Disk (CoW)", name: customDiskName, meta: `${(customDisk.byteLength / (1024 * 1024)).toFixed(1)} MiB` });
  }
  if (selectedArch === "rv64" && customBios) {
    parts.push({ label: "BIOS", name: customBiosName, meta: `${(customBios.byteLength / 1024).toFixed(1)} KiB` });
  }
  if (parts.length > 0) {
    setFileBannerParts(parts, mode === "Running" ? "" : " — click Boot Custom to run.");
  } else if (selectedArch === "rv64") {
    fileInfo.textContent = "RV64GC selected — load Image, DTB, and optional Disk (.img / .cpio), then click Boot Custom.";
  }
}

async function bootIsoFile(file) {
  const prevRamMb = parseInt(ramSelect.value, 10) || 0;
  setArch("rv64");
  const ramMb = Math.max(256, prevRamMb);
  ramSelect.value = String(ramMb);
  clearTerminal();
  writeTerminal(`Reading ISO: ${file.name} (${(file.size / (1024 * 1024)).toFixed(1)} MiB)...\r\n`);

  try {
    const isoBuf = await file.arrayBuffer();
    const iso = rvemuIso.openIso(isoBuf);
    writeTerminal(`ISO Volume ID: ${iso.volumeId || "(none)"}\r\n`);
    const assets = iso.findBootAssets();
    if (!assets.kernel) {
      throw new Error("Could not find a Linux kernel (vmlinuz* / Image) inside ISO /boot");
    }

    writeTerminal(`Found kernel : ${assets.kernel.path} (${(assets.kernel.size / (1024 * 1024)).toFixed(2)} MiB)\r\n`);
    const rawKernel = iso.readEntryBytes(assets.kernel);
    const unpacked = await rvemuIso.unpackKernel(rawKernel);
    writeTerminal(`Unpacked     : ${unpacked.format} (${(unpacked.bytes.byteLength / (1024 * 1024)).toFixed(2)} MiB)\r\n`);

    let initrdBytes = null;
    let initrdAddr = 0;
    let initrdEnd = 0;
    if (assets.initrd) {
      writeTerminal(`Found initrd : ${assets.initrd.path} (${(assets.initrd.size / (1024 * 1024)).toFixed(2)} MiB)\r\n`);
      const rawInitrd = iso.readEntryBytes(assets.initrd);
      const unpInitrd = await rvemuIso.unpackInitrd(rawInitrd);
      initrdBytes = unpInitrd.bytes;
      if (unpInitrd.format !== "raw initrd") {
        writeTerminal(`Unpacked     : ${unpInitrd.format} (${(initrdBytes.byteLength / (1024 * 1024)).toFixed(2)} MiB)\r\n`);
      }
      const kernelEndOff = 0x200000 + unpacked.bytes.byteLength;
      const alignedOff = Math.max(0x04000000, (kernelEndOff + 0x1fffff) & ~0x1fffff);
      initrdAddr = 0x80000000 + alignedOff;
      initrdEnd = initrdAddr + initrdBytes.byteLength;
    }

    let bootargs = "console=ttyS0 modules=loop,squashfs,sd-mod,usb-storage";
    if (assets.cfg) {
      const cfgText = new TextDecoder("utf-8", { fatal: false }).decode(iso.readEntryBytes(assets.cfg));
      const parsed = rvemuIso.extractBootargsFromCfg(cfgText);
      if (parsed) {
        bootargs = parsed.includes("console=") ? parsed : `${parsed} console=ttyS0`;
        writeTerminal(`Boot config  : ${assets.cfg.path}\r\n`);
      }
    }
    writeTerminal(`Bootargs     : ${bootargs}\r\n`);

    const neededRamMb = (initrdBytes && (unpacked.bytes.byteLength + initrdBytes.byteLength) > 48 * 1024 * 1024) ? 512 : 256;
    const effectiveRamMb = Math.max(neededRamMb, ramMb);
    if (effectiveRamMb !== ramMb) {
      ramSelect.value = String(effectiveRamMb);
      writeTerminal(`Auto-sized   : ${effectiveRamMb} MiB RAM (needed for ${(initrdBytes.byteLength / (1024 * 1024)).toFixed(1)} MiB initrd tmpfs)\r\n`);
    }

    const dtbBytes = rvemuDtb.buildRv64VirtDtb({
      ramMb: effectiveRamMb,
      isa: "rv64imafdc",
      bootargs,
      initrdStart: initrdAddr,
      initrdEnd,
    });

    setFileBannerParts(
      [
        { label: "Running ISO", name: file.name, meta: `${(file.size / (1024 * 1024)).toFixed(1)} MiB` },
        { label: "Kernel", name: assets.kernel.name, meta: `${(unpacked.bytes.byteLength / (1024 * 1024)).toFixed(1)} MiB` },
        ...(initrdBytes ? [{ label: "Initrd", name: assets.initrd.name, meta: `${(initrdBytes.byteLength / (1024 * 1024)).toFixed(1)} MiB` }] : []),
      ],
      ""
    );

    const kBuf = unpacked.bytes.buffer.byteLength === unpacked.bytes.byteLength
      ? unpacked.bytes.buffer
      : unpacked.bytes.slice(0).buffer;
    const dBuf = dtbBytes.buffer.byteLength === dtbBytes.byteLength
      ? dtbBytes.buffer
      : dtbBytes.slice(0).buffer;
    const transfers = [kBuf, dBuf, isoBuf];
    let iBuf = null;
    if (initrdBytes) {
      iBuf = initrdBytes.buffer.byteLength === initrdBytes.byteLength
        ? initrdBytes.buffer
        : initrdBytes.slice(0).buffer;
      transfers.push(iBuf);
    }

    writeTerminal(`Booting RV64GC with ${effectiveRamMb} MiB RAM (direct ISO mode, zero-copy disk)...\r\n\r\n`);
    worker.postMessage(
      {
        type: "boot",
        arch: "rv64",
        image: kBuf,
        dtb: dBuf,
        initrd: iBuf,
        initrdAddr,
        bios: null,
        disk: isoBuf,
        diskName: file.name,
        clearDisk: false,
        ramMb: effectiveRamMb,
      },
      transfers
    );
    focusTerminal();
  } catch (err) {
    writeTerminal(`\x1b[31m[iso] Failed to boot ${file.name}: ${err.message}\x1b[0m\r\n`);
  }
}

async function handleFile(file, kind) {
  const lower = file.name.toLowerCase();
  if (kind === "iso" || (!kind && lower.endsWith(".iso"))) {
    await bootIsoFile(file);
    return;
  }
  const buf = await file.arrayBuffer();
  if (kind === "dtb" || (!kind && lower.endsWith(".dtb"))) {
    customDtb = buf;
    customDtbName = file.name;
  } else if (kind === "disk" || (!kind && /\.(img|ext2|ext4|raw|cpio)$/.test(lower))) {
    customDisk = buf;
    customDiskName = file.name;
  } else if (kind === "bios") {
    customBios = buf;
    customBiosName = file.name;
  } else {
    customImage = buf;
    customImageName = file.name;
  }
  refreshCustomStatus();
}

function focusTerminal() {
  termInput.focus({ preventScroll: true });
}

termWrap.addEventListener("click", focusTerminal);

document.addEventListener("keydown", (ev) => {
  const tag = ev.target && ev.target.tagName;
  if (tag === "SELECT" || tag === "BUTTON" || tag === "INPUT") return;

  if (ev.ctrlKey && !ev.metaKey && !ev.altKey) {
    const k = ev.key.toLowerCase();
    if (k === "v") return; // Let paste event handle clipboard
    if (k.length === 1 && k >= "a" && k <= "z") {
      ev.preventDefault();
      sendRxBytes([k.charCodeAt(0) - 96]);
      return;
    }
  }

  if (ev.metaKey || ev.altKey) return;

  switch (ev.key) {
    case "Enter":
      ev.preventDefault();
      sendRxBytes([13]);
      break;
    case "Backspace":
      ev.preventDefault();
      sendRxBytes([127]);
      break;
    case "Tab":
      ev.preventDefault();
      sendRxBytes([9]);
      break;
    case "Escape":
      ev.preventDefault();
      sendRxBytes([27]);
      break;
    case "ArrowUp":
      ev.preventDefault();
      sendRxBytes([27, 91, 65]);
      break;
    case "ArrowDown":
      ev.preventDefault();
      sendRxBytes([27, 91, 66]);
      break;
    case "ArrowRight":
      ev.preventDefault();
      sendRxBytes([27, 91, 67]);
      break;
    case "ArrowLeft":
      ev.preventDefault();
      sendRxBytes([27, 91, 68]);
      break;
    default:
      if (ev.key.length === 1) {
        ev.preventDefault();
        sendRxBytes(Array.from(encoder.encode(ev.key)));
      }
      break;
  }
});

termInput.addEventListener("paste", (ev) => {
  const txt = ev.clipboardData && ev.clipboardData.getData("text");
  if (txt) {
    ev.preventDefault();
    sendRxBytes(Array.from(encoder.encode(txt.replace(/\n/g, "\r"))));
  }
});

fileImageInput.addEventListener("change", async () => {
  const f = fileImageInput.files && fileImageInput.files[0];
  if (f) await handleFile(f, "image");
});

fileDtbInput.addEventListener("change", async () => {
  const f = fileDtbInput.files && fileDtbInput.files[0];
  if (f) await handleFile(f, "dtb");
});

fileDiskInput.addEventListener("change", async () => {
  const f = fileDiskInput.files && fileDiskInput.files[0];
  if (f) await handleFile(f, "disk");
});

fileBiosInput.addEventListener("change", async () => {
  const f = fileBiosInput.files && fileBiosInput.files[0];
  if (f) await handleFile(f, "bios");
});

fileIsoInput.addEventListener("change", async () => {
  const f = fileIsoInput.files && fileIsoInput.files[0];
  if (f) await handleFile(f, "iso");
});

archRv32Btn.addEventListener("click", () => setArch("rv32"));
archRv64Btn.addEventListener("click", () => setArch("rv64"));

termWrap.addEventListener("dragover", (ev) => {
  ev.preventDefault();
  termWrap.classList.add("dragover");
});

termWrap.addEventListener("dragleave", () => {
  termWrap.classList.remove("dragover");
});

termWrap.addEventListener("drop", async (ev) => {
  ev.preventDefault();
  termWrap.classList.remove("dragover");
  const files = ev.dataTransfer && ev.dataTransfer.files;
  if (!files) return;
  for (const f of files) {
    await handleFile(f, null);
  }
});

btnDemo.addEventListener("click", bootDemo);
btnBootCustom.addEventListener("click", bootCustom);
btnClearCow.addEventListener("click", () => {
  worker.postMessage({ type: "clear_cow" });
  focusTerminal();
});
btnReset.addEventListener("click", () => {
  clearTerminal();
  worker.postMessage({ type: "reset" });
  focusTerminal();
});
btnClear.addEventListener("click", () => {
  clearTerminal();
  focusTerminal();
});

// Boot the built-in bare-metal RV32IMA demo automatically on load.
bootDemo();
