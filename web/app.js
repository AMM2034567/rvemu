/* Minimal self-contained ANSI terminal + Web Worker UI controller. */

const workspaceEl = document.getElementById("workspace");
const fbWrap = document.getElementById("fb-wrap");
const fbStage = document.getElementById("fb-stage");
const fbCanvas = document.getElementById("fb-canvas");
const fbCursor = document.getElementById("fb-cursor");
const fbCursorCtx = fbCursor ? fbCursor.getContext("2d") : null;
const fbCtx = fbCanvas ? fbCanvas.getContext("2d") : null;
const fbResSelect = document.getElementById("fb-res-select");
const viewGroup = document.getElementById("view-group");
const viewTermBtn = document.getElementById("view-term");
const viewFbBtn = document.getElementById("view-fb");
const viewSplitBtn = document.getElementById("view-split");
const btnFbFullscreen = document.getElementById("btn-fb-fullscreen");
const fbDot = document.getElementById("fb-dot");
const termWrap = document.getElementById("terminal-wrap");
const termEl = document.getElementById("terminal");
const termInput = document.getElementById("term-input");
const termModeSelect = document.getElementById("term-mode-select");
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
const lblInitrd = document.getElementById("lbl-initrd");
const lblBios = document.getElementById("lbl-bios");
const mmioFooter = document.getElementById("mmio-footer");

const btnDemo = document.getElementById("btn-demo");
const btnBootCustom = document.getElementById("btn-boot-custom");
const btnJitToggle = document.getElementById("btn-jit-toggle");
const btnClearCow = document.getElementById("btn-clear-cow");
const netGroup = document.getElementById("net-group");
const netRelayUrlInput = document.getElementById("net-relay-url");
const btnNetToggle = document.getElementById("btn-net-toggle");
const btnReset = document.getElementById("btn-reset");
const btnClear = document.getElementById("btn-clear");
const fileImageInput = document.getElementById("file-image");
const fileDtbInput = document.getElementById("file-dtb");
const fileInitrdInput = document.getElementById("file-initrd");
const fileDiskInput = document.getElementById("file-disk");
const fileBiosInput = document.getElementById("file-bios");
const fileIsoInput = document.getElementById("file-iso");
const ramSelect = document.getElementById("ram-select");
const bootargsInput = document.getElementById("bootargs-input");
const vdbGroup = document.getElementById("vdb-group");
const vdiskSelect = document.getElementById("vdisk-select");
const btnExportVdb = document.getElementById("btn-export-vdb");
const btnFilesVdb = document.getElementById("btn-files-vdb");
const fileImportVdbInput = document.getElementById("file-import-vdb");
const btnWipeVdb = document.getElementById("btn-wipe-vdb");

const fsModal = document.getElementById("fs-modal");
const fsTitle = document.getElementById("fs-title");
const fsBadge = document.getElementById("fs-badge");
const fsClose = document.getElementById("fs-close");
const fsBanner = document.getElementById("fs-banner");
const fsBreadcrumbs = document.getElementById("fs-breadcrumbs");
const fsUp = document.getElementById("fs-up");
const fsRefresh = document.getElementById("fs-refresh");
const fsMkdir = document.getElementById("fs-mkdir");
const fsUploadLbl = document.getElementById("fs-upload-lbl");
const fsUploadInput = document.getElementById("fs-upload-input");
const fsFormat = document.getElementById("fs-format");
const fsMeta = document.getElementById("fs-meta");
const fsListWrap = document.getElementById("fs-list-wrap");
const fsDropHint = document.getElementById("fs-drop-hint");
const fsList = document.getElementById("fs-list");
const fsPreview = document.getElementById("fs-preview");
const fsPreviewTitle = document.getElementById("fs-preview-title");
const fsPreviewBody = document.getElementById("fs-preview-body");
const fsPreviewDownload = document.getElementById("fs-preview-download");
const fsPreviewClose = document.getElementById("fs-preview-close");
const fsStatus = document.getElementById("fs-status");

const VALID_VDB_SIZES = ["0", "64", "128", "256", "512", "1024"];
const VALID_FB_MODES = ["640x480", "800x600", "1024x768", "1280x720"];
const VALID_TERM_MODES = ["wrap", "80x24", "120x36"];

try {
  const savedVdb = localStorage.getItem("rvemu-vdb-mb");
  if (savedVdb !== null && VALID_VDB_SIZES.includes(savedVdb)) {
    vdiskSelect.value = savedVdb;
  }
  const savedFbRes = localStorage.getItem("rvemu-fb-res");
  if (fbResSelect && savedFbRes && VALID_FB_MODES.includes(savedFbRes)) {
    fbResSelect.value = savedFbRes;
  }
  const savedTermMode = localStorage.getItem("rvemu-term-mode");
  if (termModeSelect && savedTermMode && VALID_TERM_MODES.includes(savedTermMode)) {
    termModeSelect.value = savedTermMode;
  }
  const savedRelay = localStorage.getItem("rvemu-net-relay");
  if (savedRelay) netRelayUrlInput.value = savedRelay;
} catch {}

function getSelectedFbMode() {
  const val = fbResSelect ? fbResSelect.value : "800x600";
  const m = val.match(/^(\d+)x(\d+)$/);
  if (!m) return { width: 800, height: 600 };
  return { width: parseInt(m[1], 10), height: parseInt(m[2], 10) };
}

const encoder = new TextEncoder();

/* --- Self-contained VT100/ANSI terminal buffer --- */
const MAX_LINES = 600;
let termLines = [[{ text: "", cls: "", style: "" }]];
let curRow = 0;
let curCol = 0;
let savedRow = 0;
let savedCol = 0;
let curBold = false;
let curDim = false;
let curItalic = false;
let curUnderline = false;
let curRev = false;
let curStrike = false;
let curFg = "";
let curBg = "";
let curFgColor = "";
let curBgColor = "";
let cursorVisible = true;
let termFixedCols = 0; // 0 = fluid CSS wrap; >0 = fixed VT100 grid width
let termFixedRows = 0;
let autoWrap = true;   // DECSET ?7h/l (DECAWM)
let pendingWrap = false; // VT100 xenl: defer wrap after writing last column
let escState = "normal"; // normal | esc | esc_consume1 | csi | osc | osc_esc

function clampCol(col) {
  return termFixedCols > 0 ? Math.min(termFixedCols - 1, Math.max(0, col)) : Math.max(0, col);
}

function applyTermMode(mode, persist = true) {
  const safe = VALID_TERM_MODES.includes(mode) ? mode : "wrap";
  if (termModeSelect && termModeSelect.value !== safe) {
    termModeSelect.value = safe;
  }
  const m = safe.match(/^(\d+)x(\d+)$/);
  if (m) {
    termFixedCols = parseInt(m[1], 10);
    termFixedRows = parseInt(m[2], 10);
    termEl.classList.add("term-fixed");
    termEl.style.setProperty("--term-cols", String(termFixedCols));
    termEl.style.setProperty("--term-rows", String(termFixedRows));
  } else {
    termFixedCols = 0;
    termFixedRows = 0;
    pendingWrap = false;
    termEl.classList.remove("term-fixed");
    termEl.style.removeProperty("--term-cols");
    termEl.style.removeProperty("--term-rows");
  }
  if (persist) {
    try { localStorage.setItem("rvemu-term-mode", safe); } catch {}
  }
  scheduleRender();
}
let escDesignator = "";
let g0Charset = "B"; // "B" ASCII | "0" DEC Special Graphics
let g1Charset = "B";
let activeGl = 0;    // 0 = G0 (SI), 1 = G1 (SO)
let csiBuf = "";
let renderQueued = false;

const DEC_SPECIAL_GRAPHICS = {
  _: " ", "`": "◆", a: "▒", b: "␉", c: "␌", d: "␍", e: "␊", f: "°",
  g: "±", h: "␤", i: "␋", j: "┘", k: "┐", l: "┌", m: "└", n: "┼",
  o: "⎺", p: "⎻", q: "─", r: "⎼", s: "⎽", t: "├", u: "┤", v: "┴",
  w: "┬", x: "│", y: "≤", z: "≥", "{": "π", "|": "≠", "}": "£", "~": "·",
};

function mapTerminalChar(ch) {
  const cs = activeGl === 1 ? g1Charset : g0Charset;
  if (cs === "0" && Object.prototype.hasOwnProperty.call(DEC_SPECIAL_GRAPHICS, ch)) {
    return DEC_SPECIAL_GRAPHICS[ch];
  }
  return ch;
}

const ANSI_16_HEX = [
  "#4b5563", "#f87171", "#4ade80", "#fbbf24",
  "#60a5fa", "#c084fc", "#22d3ee", "#e5e7eb",
  "#6b7280", "#fca5a5", "#86efac", "#fde68a",
  "#93c5fd", "#d8b4fe", "#67e8f9", "#ffffff",
];
const ANSI_CUBE_LEVELS = [0, 95, 135, 175, 215, 255];

function clampByte(v) {
  const n = Math.floor(Number(v) || 0);
  return n < 0 ? 0 : n > 255 ? 255 : n;
}

function ansi256ToCss(idx) {
  const n = clampByte(idx);
  if (n < 16) return ANSI_16_HEX[n];
  if (n >= 232) {
    const v = 8 + (n - 232) * 10;
    return `rgb(${v},${v},${v})`;
  }
  const c = n - 16;
  const r = ANSI_CUBE_LEVELS[Math.floor(c / 36)];
  const g = ANSI_CUBE_LEVELS[Math.floor((c % 36) / 6)];
  const b = ANSI_CUBE_LEVELS[c % 6];
  return `rgb(${r},${g},${b})`;
}

function resetSgr() {
  curBold = false;
  curDim = false;
  curItalic = false;
  curUnderline = false;
  curRev = false;
  curStrike = false;
  curFg = "";
  curBg = "";
  curFgColor = "";
  curBgColor = "";
}

function currentClass() {
  const parts = [];
  if (curBold) parts.push("bold");
  if (curDim) parts.push("dim");
  if (curItalic) parts.push("italic");
  if (curUnderline) parts.push("underline");
  if (curRev && !curFgColor && !curBgColor) parts.push("rev");
  if (curStrike) parts.push("strike");
  if (curFg && !curFgColor) parts.push(curFg);
  if (curBg && !curBgColor) parts.push(curBg);
  return parts.join(" ");
}

function currentStyle() {
  if (!curFgColor && !curBgColor) return "";
  let fg = curFgColor;
  let bg = curBgColor;
  if (curRev) {
    const tmp = fg;
    fg = bg || "#07090d";
    bg = tmp || "#dce3f0";
  }
  const parts = [];
  if (fg) parts.push(`color:${fg}`);
  if (bg) parts.push(`background:${bg}`);
  return parts.join(";");
}

function lineToCells(row) {
  const cells = [];
  for (const seg of termLines[row]) {
    const st = seg.style || "";
    for (const c of seg.text) cells.push({ c, cls: seg.cls, style: st });
  }
  return cells;
}

function cellsToLine(cells) {
  const segs = [];
  for (const cell of cells) {
    const st = cell.style || "";
    const last = segs.length ? segs[segs.length - 1] : null;
    if (last && last.cls === cell.cls && last.style === st) {
      last.text += cell.c;
    } else {
      segs.push({ text: cell.c, cls: cell.cls, style: st });
    }
  }
  return segs.length ? segs : [{ text: "", cls: "", style: "" }];
}

function lineToPlain(row) {
  return termLines[row].map((s) => s.text).join("");
}

function ensureRow(row) {
  while (termLines.length <= row) {
    termLines.push([{ text: "", cls: "", style: "" }]);
  }
  if (termLines.length > MAX_LINES) {
    const drop = termLines.length - MAX_LINES;
    termLines.splice(0, drop);
    curRow = Math.max(0, curRow - drop);
    savedRow = Math.max(0, savedRow - drop);
  }
}

function writeCharAtCursor(ch) {
  if (termFixedCols > 0) {
    if (pendingWrap) {
      pendingWrap = false;
      if (autoWrap) {
        curCol = 0;
        newLine();
      }
    }
    if (curCol >= termFixedCols) {
      curCol = termFixedCols - 1;
    }
  }
  ensureRow(curRow);
  const line = lineToPlain(curRow);
  const cls = currentClass();
  const style = currentStyle();

  if (curCol < line.length) {
    const cells = lineToCells(curRow);
    cells[curCol] = { c: ch, cls, style };
    termLines[curRow] = cellsToLine(cells);
  } else {
    const pad = curCol - line.length;
    const segs = termLines[curRow];
    if (pad > 0) {
      const spaces = " ".repeat(pad);
      const last = segs.length ? segs[segs.length - 1] : null;
      if (last && last.cls === "" && last.style === "") {
        last.text += spaces;
      } else {
        segs.push({ text: spaces, cls: "", style: "" });
      }
    }
    const last = segs.length ? segs[segs.length - 1] : null;
    if (last && last.cls === cls && last.style === style) {
      last.text += ch;
    } else if (last && last.text === "") {
      last.text = ch;
      last.cls = cls;
      last.style = style;
    } else {
      segs.push({ text: ch, cls, style });
    }
  }
  if (termFixedCols > 0 && curCol >= termFixedCols - 1) {
    curCol = termFixedCols - 1;
    pendingWrap = true;
  } else {
    curCol++;
  }
}

function newLine() {
  curRow++;
  ensureRow(curRow);
}

function clearTerminal() {
  termLines = [[{ text: "", cls: "", style: "" }]];
  curRow = 0;
  curCol = 0;
  pendingWrap = false;
  cursorVisible = true;
  scheduleRender();
}

function parseCsiNums(params) {
  if (!params) return [];
  return params.split(";").map((x) => {
    const v = parseInt(x, 10);
    return Number.isNaN(v) ? 0 : v;
  });
}

function eraseInLine(mode) {
  ensureRow(curRow);
  const cells = lineToCells(curRow);
  if (mode === 0) {
    cells.length = Math.min(cells.length, curCol);
  } else if (mode === 1) {
    const end = Math.min(cells.length, curCol + 1);
    for (let i = 0; i < end; i++) cells[i] = { c: " ", cls: "" };
  } else if (mode === 2) {
    cells.length = 0;
  }
  termLines[curRow] = cellsToLine(cells);
}

function eraseInDisplay(mode) {
  pendingWrap = false;
  if (mode === 2 || mode === 3) {
    termLines = [[{ text: "", cls: "", style: "" }]];
    curRow = 0;
    curCol = 0;
    cursorVisible = true;
    return;
  }
  ensureRow(curRow);
  if (mode === 0) {
    eraseInLine(0);
    termLines.length = curRow + 1;
  } else if (mode === 1) {
    for (let r = 0; r < curRow; r++) {
      termLines[r] = [{ text: "", cls: "" }];
    }
    eraseInLine(1);
  }
}

function applySgr(params) {
  if (params === "") {
    resetSgr();
    return;
  }
  const tokens = params.split(";");
  for (let i = 0; i < tokens.length; i++) {
    const rawTok = tokens[i];
    if (rawTok.includes(":")) {
      // ISO-8613-6 colon sub-parameters, e.g. 38:5:208 or 38:2::255:128:0
      const sub = rawTok.split(":");
      const code = parseInt(sub[0], 10);
      if (code === 38 || code === 48) {
        const mode = parseInt(sub[1], 10);
        let color = "";
        if (mode === 5 && sub.length >= 3) {
          color = ansi256ToCss(sub[2]);
        } else if (mode === 2 && sub.length >= 5) {
          const offset = sub.length >= 6 ? 3 : 2;
          color = `rgb(${clampByte(sub[offset])},${clampByte(sub[offset + 1])},${clampByte(sub[offset + 2])})`;
        }
        if (color) {
          if (code === 38) { curFgColor = color; curFg = ""; }
          else { curBgColor = color; curBg = ""; }
        }
      }
      continue;
    }

    const n = rawTok === "" ? 0 : parseInt(rawTok, 10);
    if (Number.isNaN(n)) continue;
    if (n === 0) {
      resetSgr();
    } else if (n === 1) {
      curBold = true;
    } else if (n === 2) {
      curDim = true;
    } else if (n === 3) {
      curItalic = true;
    } else if (n === 4) {
      curUnderline = true;
    } else if (n === 7) {
      curRev = true;
    } else if (n === 9) {
      curStrike = true;
    } else if (n === 22) {
      curBold = false;
      curDim = false;
    } else if (n === 23) {
      curItalic = false;
    } else if (n === 24) {
      curUnderline = false;
    } else if (n === 27) {
      curRev = false;
    } else if (n === 29) {
      curStrike = false;
    } else if (n === 38 || n === 48) {
      const mode = parseInt(tokens[i + 1], 10);
      let color = "";
      if (mode === 5 && i + 2 < tokens.length) {
        color = ansi256ToCss(tokens[i + 2]);
        i += 2;
      } else if (mode === 2 && i + 4 < tokens.length) {
        const r = clampByte(tokens[i + 2]);
        const g = clampByte(tokens[i + 3]);
        const b = clampByte(tokens[i + 4]);
        color = `rgb(${r},${g},${b})`;
        i += 4;
      }
      if (color) {
        if (n === 38) { curFgColor = color; curFg = ""; }
        else { curBgColor = color; curBg = ""; }
      }
    } else if (n === 39) {
      curFg = "";
      curFgColor = "";
    } else if (n === 49) {
      curBg = "";
      curBgColor = "";
    } else if ((n >= 30 && n <= 37) || (n >= 90 && n <= 97)) {
      curFg = `fg-${n}`;
      curFgColor = "";
    } else if ((n >= 40 && n <= 47) || (n >= 100 && n <= 107)) {
      curBg = `bg-${n}`;
      curBgColor = "";
    }
  }
}

function applyCsi(final, rawParams) {
  const isPrivate = rawParams.startsWith("?");
  const params = isPrivate ? rawParams.slice(1) : rawParams;
  const nums = parseCsiNums(params);
  const p0 = nums[0] || 0;
  const n1 = p0 || 1;

  if (isPrivate) {
    if (nums.includes(25)) cursorVisible = final === "h";
    if (nums.includes(7)) {
      autoWrap = final === "h";
      if (!autoWrap) pendingWrap = false;
    }
    return;
  }

  switch (final) {
    case "m":
      applySgr(params);
      break;
    case "J":
      eraseInDisplay(p0);
      break;
    case "K":
      eraseInLine(p0);
      break;
    case "H":
    case "f": {
      const r = Math.max(1, nums[0] || 1) - 1;
      const c = Math.max(1, nums[1] || 1) - 1;
      curRow = Math.min(r, MAX_LINES - 1);
      ensureRow(curRow);
      curCol = clampCol(c);
      pendingWrap = false;
      break;
    }
    case "A":
      curRow = Math.max(0, curRow - n1);
      pendingWrap = false;
      break;
    case "B":
      curRow = Math.min(MAX_LINES - 1, curRow + n1);
      ensureRow(curRow);
      pendingWrap = false;
      break;
    case "C":
      curCol = clampCol(curCol + n1);
      pendingWrap = false;
      break;
    case "D":
      curCol = Math.max(0, curCol - n1);
      pendingWrap = false;
      break;
    case "E": // Cursor Next Line
      curRow = Math.min(MAX_LINES - 1, curRow + n1);
      ensureRow(curRow);
      curCol = 0;
      pendingWrap = false;
      break;
    case "F": // Cursor Previous Line
      curRow = Math.max(0, curRow - n1);
      curCol = 0;
      pendingWrap = false;
      break;
    case "G":
      curCol = clampCol(Math.max(0, n1 - 1));
      pendingWrap = false;
      break;
    case "d":
      curRow = Math.min(Math.max(0, n1 - 1), MAX_LINES - 1);
      ensureRow(curRow);
      pendingWrap = false;
      break;
    case "X": { // Erase characters (without moving cursor)
      ensureRow(curRow);
      const cells = lineToCells(curRow);
      const end = Math.min(cells.length, curCol + n1);
      for (let i = curCol; i < end; i++) cells[i] = { c: " ", cls: "" };
      termLines[curRow] = cellsToLine(cells);
      break;
    }
    case "P": { // Delete characters
      ensureRow(curRow);
      const cells = lineToCells(curRow);
      cells.splice(curCol, n1);
      termLines[curRow] = cellsToLine(cells);
      break;
    }
    case "@": { // Insert blank characters
      ensureRow(curRow);
      const cells = lineToCells(curRow);
      while (cells.length < curCol) cells.push({ c: " ", cls: "" });
      const blanks = Array.from({ length: n1 }, () => ({ c: " ", cls: "" }));
      cells.splice(curCol, 0, ...blanks);
      termLines[curRow] = cellsToLine(cells);
      break;
    }
    case "L": { // Insert blank lines
      ensureRow(curRow);
      const blanks = Array.from({ length: n1 }, () => [{ text: "", cls: "" }]);
      termLines.splice(curRow, 0, ...blanks);
      if (termLines.length > MAX_LINES) termLines.length = MAX_LINES;
      break;
    }
    case "M": { // Delete lines
      ensureRow(curRow);
      termLines.splice(curRow, n1);
      if (termLines.length === 0) termLines.push([{ text: "", cls: "" }]);
      if (curRow >= termLines.length) curRow = termLines.length - 1;
      break;
    }
    case "s":
      savedRow = curRow;
      savedCol = curCol;
      pendingWrap = false;
      break;
    case "u":
      curRow = Math.min(savedRow, termLines.length - 1);
      curCol = clampCol(savedCol);
      pendingWrap = false;
      break;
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
        pendingWrap = false;
      } else if (ch === "\n") {
        curCol = 0;
        pendingWrap = false;
        newLine();
      } else if (ch === "\b") {
        if (curCol > 0) curCol--;
        pendingWrap = false;
      } else if (ch === "\x0e") { // SO: select G1
        activeGl = 1;
      } else if (ch === "\x0f") { // SI: select G0
        activeGl = 0;
      } else if (ch === "\t") {
        const spaces = 8 - (curCol % 8);
        for (let s = 0; s < spaces; s++) {
          if (termFixedCols > 0 && curCol >= termFixedCols - 1) {
            curCol = termFixedCols - 1;
            pendingWrap = false;
            break;
          }
          writeCharAtCursor(" ");
        }
      } else if (ch >= " ") {
        writeCharAtCursor(mapTerminalChar(ch));
      }
    } else if (escState === "esc") {
      if (ch === "[") {
        escState = "csi";
        csiBuf = "";
      } else if (ch === "]") {
        escState = "osc";
      } else if (ch === "c") {
        // RIS: Reset to Initial State
        resetSgr();
        g0Charset = "B";
        g1Charset = "B";
        activeGl = 0;
        autoWrap = true;
        clearTerminal();
        escState = "normal";
      } else if (ch === "7") {
        savedRow = curRow;
        savedCol = curCol;
        pendingWrap = false;
        escState = "normal";
      } else if (ch === "8") {
        curRow = Math.min(savedRow, termLines.length - 1);
        curCol = clampCol(savedCol);
        pendingWrap = false;
        escState = "normal";
      } else if (ch === "D") {
        newLine();
        pendingWrap = false;
        escState = "normal";
      } else if (ch === "M") {
        if (curRow > 0) curRow--;
        pendingWrap = false;
        escState = "normal";
      } else if (ch === "(" || ch === ")" || ch === "*" || ch === "+" || ch === "#" || ch === "%") {
        // Consume 1 trailing designator byte (e.g., ESC ( 0, ESC ) 0, ESC ( B, ESC % G)
        escDesignator = ch;
        escState = "esc_consume1";
      } else {
        escState = "normal";
      }
    } else if (escState === "esc_consume1") {
      if (escDesignator === "(") g0Charset = ch;
      else if (escDesignator === ")") g1Charset = ch;
      escDesignator = "";
      escState = "normal";
    } else if (escState === "csi") {
      if (ch >= "@" && ch <= "~") {
        applyCsi(ch, csiBuf);
        escState = "normal";
      } else if (csiBuf.length < 64) {
        csiBuf += ch;
      } else {
        escState = "normal";
      }
    } else if (escState === "osc") {
      if (ch === "\x07") {
        escState = "normal";
      } else if (ch === "\x1b") {
        escState = "osc_esc";
      }
    } else if (escState === "osc_esc") {
      escState = ch === "\\" ? "normal" : "osc";
    }
  }
  scheduleRender();
}

function appendStyledRun(frag, text, cls, style) {
  if (!text) return;
  if (cls || style) {
    const span = document.createElement("span");
    if (cls) span.className = cls;
    if (style) span.style.cssText = style;
    span.textContent = text;
    frag.appendChild(span);
  } else {
    frag.appendChild(document.createTextNode(text));
  }
}

function scheduleRender() {
  if (renderQueued) return;
  renderQueued = true;
  requestAnimationFrame(() => {
    renderQueued = false;
    const frag = document.createDocumentFragment();
    for (let r = 0; r < termLines.length; r++) {
      if (r === curRow && cursorVisible) {
        const cells = lineToCells(r);
        while (cells.length < curCol) cells.push({ c: " ", cls: "", style: "" });
        const before = cellsToLine(cells.slice(0, curCol));
        for (const seg of before) appendStyledRun(frag, seg.text, seg.cls, seg.style);

        const cursor = document.createElement("span");
        cursor.className = "cursor";
        if (curCol < cells.length) {
          cursor.textContent = cells[curCol].c;
          cursor.classList.add("cursor-over");
        }
        frag.appendChild(cursor);

        const after = cellsToLine(cells.slice(curCol + 1));
        for (const seg of after) appendStyledRun(frag, seg.text, seg.cls, seg.style);
      } else {
        for (const seg of termLines[r]) appendStyledRun(frag, seg.text, seg.cls, seg.style);
      }
      if (r < termLines.length - 1) {
        frag.appendChild(document.createTextNode("\n"));
      }
    }
    termEl.textContent = "";
    termEl.appendChild(frag);
    if (curRow === 0 && termLines.length <= 2) {
      termWrap.scrollTop = 0;
    } else if (curRow >= termLines.length - 2) {
      termWrap.scrollTop = termWrap.scrollHeight;
    }
  });
}

/* --- Emulator worker integration --- */
const worker = new Worker("worker.js?v=26");
let jitEnabled = false;
try {
  jitEnabled = localStorage.getItem("rvemu-jit") === "1";
} catch {}
function updateJitBtn(jitStats) {
  if (!btnJitToggle) return;
  btnJitToggle.classList.toggle("net-on", jitEnabled);
  btnJitToggle.textContent = jitEnabled ? "JIT ON" : "JIT OFF";
  if (jitStats && jitEnabled) {
    if (typeof jitStats.coveragePct === "number") {
      btnJitToggle.title = `Wasm Arena DBT ON · ${jitStats.activeArenas} arenas / ${jitStats.activeBlocks} blocks (cov ${jitStats.coveragePct}%, ${jitStats.arenaEntries} entries, ${Math.round(jitStats.compileMs || 0)}ms compile${jitStats.disabled ? ", DISABLED" : ""})`;
    } else {
      btnJitToggle.title = `Wasm JIT ON · ${jitStats.activeBlocks} blocks (${jitStats.compiled} compiled, ${jitStats.sideExitBlocks || 0} side-exit, ${jitStats.demoted || 0} demoted, ${jitStats.runs} runs, ${jitStats.exitsMiss} bails${jitStats.disabled ? ", DISABLED" : ""})`;
    }
  } else {
    btnJitToggle.title = "Experimental pure-JS Wasm Code Arena DBT (RV64IM+C)";
  }
}
updateJitBtn(null);
if (jitEnabled) worker.postMessage({ type: "set_jit", enabled: true });
let selectedArch = "rv32";
let currentIsoFile = null;
let netState = "off";
let viewMode = "term"; // "term" | "fb" | "split"
let fbImageData = null;
let gpuActive = false;
let gpuCursorVisible = false;
let gpuCursorW = 0;
let gpuCursorH = 0;
let gpuCursorHotX = 0;
let gpuCursorHotY = 0;

function updateGpuCursorPos(visible, x, y, hotX, hotY) {
  gpuCursorVisible = Boolean(visible);
  gpuCursorHotX = hotX || 0;
  gpuCursorHotY = hotY || 0;
  if (!fbCursor || !fbCanvas) return;
  if (!gpuCursorVisible || gpuCursorW <= 0 || gpuCursorH <= 0) {
    fbCursor.classList.add("hidden");
    fbCanvas.style.cursor = "default";
    return;
  }
  const fbW = fbCanvas.width || 800;
  const fbH = fbCanvas.height || 600;
  fbCursor.style.left = `${((x - gpuCursorHotX) / fbW) * 100}%`;
  fbCursor.style.top = `${((y - gpuCursorHotY) / fbH) * 100}%`;
  fbCursor.style.width = `${(gpuCursorW / fbW) * 100}%`;
  fbCursor.style.height = `${(gpuCursorH / fbH) * 100}%`;
  fbCursor.classList.remove("hidden");
  fbCanvas.style.cursor = "none";
}

function updateGpuCursorImg(msg) {
  if (!fbCursor || !fbCursorCtx) return;
  if (!msg.visible || !msg.buf || msg.width <= 0 || msg.height <= 0) {
    gpuCursorW = 0;
    gpuCursorH = 0;
    updateGpuCursorPos(false, 0, 0, 0, 0);
    return;
  }
  gpuCursorW = msg.width;
  gpuCursorH = msg.height;
  fbCursor.width = msg.width;
  fbCursor.height = msg.height;
  const img = new ImageData(new Uint8ClampedArray(msg.buf), msg.width, msg.height);
  fbCursorCtx.putImageData(img, 0, 0);
  updateGpuCursorPos(true, msg.x || 0, msg.y || 0, msg.hotX || 0, msg.hotY || 0);
}
let lastVdbDirty = -1;
let activeVdbMb = 0;
let lastExportUrl = null;
let lastExportTimer = null;

function revokeLastExportUrl() {
  if (lastExportTimer) {
    clearTimeout(lastExportTimer);
    lastExportTimer = null;
  }
  if (lastExportUrl) {
    URL.revokeObjectURL(lastExportUrl);
    lastExportUrl = null;
  }
}

window.addEventListener("beforeunload", revokeLastExportUrl);

function setViewMode(mode) {
  viewMode = mode;
  workspaceEl.className = `workspace view-${mode}`;
  viewTermBtn.classList.toggle("active", mode === "term");
  viewFbBtn.classList.toggle("active", mode === "fb");
  viewSplitBtn.classList.toggle("active", mode === "split");
  const active = selectedArch === "rv64" && (mode === "fb" || mode === "split");
  worker.postMessage({ type: "fb_active", active });
  if (mode === "fb" || mode === "split") {
    fbDot.classList.add("hidden");
  }
}

function renderFbFrame(width, height, buf) {
  if (!fbCtx || !fbCanvas) return;
  if (fbCanvas.width !== width || fbCanvas.height !== height || !fbImageData) {
    fbCanvas.width = width;
    fbCanvas.height = height;
    if (fbStage) fbStage.style.aspectRatio = `${width} / ${height}`;
    fbImageData = fbCtx.createImageData(width, height);
  }
  const src = new Uint8Array(buf);
  const dst = fbImageData.data;
  const n = width * height * 4;
  // Convert little-endian a8r8g8b8 ([B, G, R, A]) -> Canvas RGBA ([R, G, B, 255])
  for (let i = 0; i < n; i += 4) {
    dst[i] = src[i + 2];
    dst[i + 1] = src[i + 1];
    dst[i + 2] = src[i];
    dst[i + 3] = 255;
  }
  fbCtx.putImageData(fbImageData, 0, 0);
}
let customImage = null;
let customImageName = "";
let customDtb = null;
let customDtbName = "";
let customInitrd = null;
let customInitrdName = "";
let customDisk = null;
let customDiskName = "";
let customBios = null;
let customBiosName = "";

function updateVdbControls() {
  const mb = parseInt(vdiskSelect.value, 10) || 0;
  const hasVdb = mb > 0;
  if (btnExportVdb) btnExportVdb.disabled = !hasVdb;
  if (btnFilesVdb) btnFilesVdb.disabled = !hasVdb;
  if (btnWipeVdb) btnWipeVdb.disabled = !hasVdb;
}

function setArch(nextArch) {
  selectedArch = nextArch === "rv64" ? "rv64" : "rv32";
  const is64 = selectedArch === "rv64";
  archRv32Btn.classList.toggle("active", !is64);
  archRv64Btn.classList.toggle("active", is64);
  archBadge.textContent = is64 ? "RV64GC" : "RV32IMA";
  archSub.textContent = is64
    ? "70.9 KB C→Wasm · dcache + blk + net + fb + gpu + input + rtc"
    : "8.7 KB C→Wasm RISC-V Emulator";
  lblDisk.classList.toggle("hidden", !is64);
  if (btnJitToggle) btnJitToggle.classList.toggle("hidden", !is64);
  lblInitrd.classList.toggle("hidden", !is64);
  lblBios.classList.toggle("hidden", !is64);
  btnClearCow.classList.toggle("hidden", !is64);
  netGroup.classList.toggle("hidden", !is64);
  if (fbResSelect) fbResSelect.classList.toggle("hidden", !is64);
  viewGroup.classList.toggle("hidden", !is64);
  vdbGroup.classList.toggle("hidden", !is64);
  if (bootargsInput) bootargsInput.classList.toggle("hidden", !is64);
  updateVdbControls();
  metricCowWrap.classList.toggle("hidden", !is64);
  btnDemo.classList.toggle("hidden", is64);
  if (!is64) {
    setViewMode("term");
    fbDot.classList.add("hidden");
  } else {
    worker.postMessage({ type: "fb_active", active: viewMode === "fb" || viewMode === "split" });
  }
  ramSelect.value = is64 ? "128" : "64";
  mmioFooter.textContent = is64
    ? "MMIO: Syscon 0x100000 · RTC 0x101000 · CLINT 0x2000000 · PLIC 0xC000000 · UART 0x10000000 · blk 0x10001000/2000 · net 0x10003000 · input 0x10004000/5000 · gpu 0x10006000"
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
      if (msg.jitStats) updateJitBtn(msg.jitStats);
      lastVdbDirty = msg.vdbEnabled ? (msg.vdbDirty || 0) : -1;
      activeVdbMb = msg.vdbEnabled ? (parseInt(msg.vdbMb, 10) || 0) : 0;
      const pState = (msg.cowPersist === "saving" || msg.vdbPersist === "saving") ? "saving"
        : (msg.cowPersist === "error" || msg.vdbPersist === "error") ? "error"
        : (msg.cowPersist === "saved" || msg.vdbPersist === "saved") ? "saved"
        : "off";
      const stateTag = pState === "saving" ? " · saving…"
        : pState === "saved" ? " · saved"
        : pState === "error" ? " · mem"
        : "";
      if (msg.vdbEnabled) {
        const vdbLabel = `vdb ${msg.vdbDirty}s`;
        metricCow.textContent = msg.cowDirty > 0
          ? `vda ${msg.cowDirty}s · ${vdbLabel}${stateTag}`
          : `${vdbLabel}${stateTag}`;
      } else {
        metricCow.textContent = `${msg.cowDirty} sec${stateTag}`;
      }
    }
  } else if (msg.type === "net_status") {
    netState = msg.state || "off";
    btnNetToggle.classList.remove("net-on", "net-err");
    if (netState === "connected") {
      btnNetToggle.textContent = "Net ON";
      btnNetToggle.classList.add("net-on");
      btnNetToggle.title = `Connected to ${msg.detail || netRelayUrlInput.value}`;
    } else if (netState === "connecting") {
      btnNetToggle.textContent = "Net…";
      btnNetToggle.title = `Connecting to ${msg.detail || netRelayUrlInput.value}`;
    } else if (netState === "error") {
      btnNetToggle.textContent = "Net ERR";
      btnNetToggle.classList.add("net-err");
      btnNetToggle.title = msg.detail || "WebSocket relay error (run: node scripts/net_relay.mjs)";
    } else {
      btnNetToggle.textContent = "Net";
      btnNetToggle.title = "Connect to WebSocket net relay (run: node scripts/net_relay.mjs)";
    }
  } else if (msg.type === "fb_ready") {
    if (viewMode === "term") {
      fbDot.classList.remove("hidden");
    }
  } else if (msg.type === "fb_frame") {
    gpuActive = Boolean(msg.gpuActive);
    viewFbBtn.title = gpuActive ? "Framebuffer (virtio-gpu 2D active)" : "Framebuffer (simple-framebuffer)";
    renderFbFrame(msg.width, msg.height, msg.buf);
  } else if (msg.type === "gpu_cursor_img") {
    updateGpuCursorImg(msg);
  } else if (msg.type === "gpu_cursor_pos") {
    updateGpuCursorPos(msg.visible, msg.x, msg.y, msg.hotX, msg.hotY);
  } else if (msg.type === "fs_result") {
    handleFsResult(msg);
  } else if (msg.type === "vdb_exported") {
    revokeLastExportUrl();
    const url = URL.createObjectURL(msg.blob);
    lastExportUrl = url;
    const a = document.createElement("a");
    a.href = url;
    a.download = msg.filename || `rv64-vdb-${msg.mb}m.img`;
    document.body.appendChild(a);
    a.click();
    a.remove();
    // Keep object URL alive for 60s so large 512 MiB / 1 GiB downloads finish cleanly.
    lastExportTimer = setTimeout(revokeLastExportUrl, 60000);
    writeTerminal(`\r\n\x1b[32m[vdb] Exported ${a.download} (${msg.mb} MiB raw, ${msg.writtenSectors} non-zero sectors)\x1b[0m\r\n`);
  } else if (msg.type === "vdb_imported") {
    if (msg.mb === (parseInt(vdiskSelect.value, 10) || 0)) {
      lastVdbDirty = msg.writtenSectors;
    }
    const kib = (msg.writtenSectors * 512 / 1024).toFixed(1);
    writeTerminal(`\r\n\x1b[32m[vdb] Imported ${msg.filename} into ${msg.mb} MiB slot (${msg.writtenSectors} non-zero sectors, ${kib} KiB stored)${msg.active ? "" : " — boot/reset to mount"}\x1b[0m\r\n`);
  } else if (msg.type === "reboot_iso") {
    if (currentIsoFile) {
      bootIsoFile(currentIsoFile);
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
  currentIsoFile = null;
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

function getExtraBootargs() {
  return bootargsInput ? bootargsInput.value.trim().replace(/\s+/g, " ") : "";
}

function appendBootargs(base, extra) {
  if (!extra) return base;
  return base ? `${base} ${extra}` : extra;
}

function makeRngSeed() {
  if (typeof crypto !== "undefined" && typeof crypto.getRandomValues === "function") {
    const seed = new Uint8Array(64);
    crypto.getRandomValues(seed);
    return seed;
  }
  return null;
}

async function bootCustom() {
  if (!customImage) return;
  currentIsoFile = null;
  clearTerminal();

  let ramMb = parseInt(ramSelect.value, 10) || (selectedArch === "rv64" ? 128 : 64);
  let imgU8 = new Uint8Array(customImage.slice(0));
  let imgNote = "";
  let initrdBuf = null;
  let initrdAddr = 0;
  let initrdEnd = 0;
  let initrdNote = "";

  if (selectedArch === "rv64" && typeof rvemuIso !== "undefined") {
    const looksGzip = imgU8.byteLength >= 2 && imgU8[0] === 0x1f && imgU8[1] === 0x8b;
    const looksZstd = imgU8.byteLength >= 4 && imgU8[0] === 0x28 && imgU8[1] === 0xb5 && imgU8[2] === 0x2f && imgU8[3] === 0xfd;
    const looksZimg = imgU8.byteLength >= 8 && imgU8[4] === 0x7a && imgU8[5] === 0x69 && imgU8[6] === 0x6d && imgU8[7] === 0x67;
    const looksElf = imgU8.byteLength >= 4 && imgU8[0] === 0x7f && imgU8[1] === 0x45 && imgU8[2] === 0x4c && imgU8[3] === 0x46;
    if (looksGzip || looksZstd || looksZimg || looksElf) {
      try {
        if (looksZimg || looksZstd) {
          writeTerminal(`Unpacking kernel (${looksZimg ? "EFI zboot" : "zstd"})...\r\n`);
        }
        const unp = await rvemuIso.unpackKernel(imgU8);
        imgU8 = unp.bytes;
        imgNote = ` [${unp.format}]`;
      } catch (err) {
        writeTerminal(`\x1b[33m[boot] Kernel unpack skipped: ${err.message}\x1b[0m\r\n`);
      }
    }
  }

  if (selectedArch === "rv64" && customInitrd) {
    let initrdU8 = new Uint8Array(customInitrd.slice(0));
    if (typeof rvemuIso !== "undefined" && rvemuIso.unpackInitrd) {
      const unpI = await rvemuIso.unpackInitrd(initrdU8);
      initrdU8 = unpI.bytes;
      if (unpI.format !== "raw initrd") {
        initrdNote = ` [${unpI.format}]`;
      }
    }
    const totalBytes = imgU8.byteLength + initrdU8.byteLength;
    const minRam = totalBytes > 96 * 1024 * 1024 ? 1024 : totalBytes > 48 * 1024 * 1024 ? 512 : 256;
    if (ramMb < minRam) {
      ramMb = minRam;
      ramSelect.value = String(ramMb);
      writeTerminal(`Auto-sized   : ${ramMb} MiB RAM (needed for ${(imgU8.byteLength / (1024 * 1024)).toFixed(1)} MiB kernel + ${(initrdU8.byteLength / (1024 * 1024)).toFixed(1)} MiB initrd)\r\n`);
    }
    const kernelEndOff = 0x200000 + imgU8.byteLength;
    const alignedOff = Math.max(0x04000000, (kernelEndOff + 0x1fffff) & ~0x1fffff);
    initrdAddr = 0x80000000 + alignedOff;
    initrdEnd = initrdAddr + initrdU8.byteLength;
    initrdBuf = initrdU8.buffer.byteLength === initrdU8.byteLength
      ? initrdU8.buffer
      : initrdU8.slice(0).buffer;
  }

  const imgCopy = imgU8.buffer.byteLength === imgU8.byteLength
    ? imgU8.buffer
    : imgU8.slice(0).buffer;
  const vdbMb = selectedArch === "rv64" ? (parseInt(vdiskSelect.value, 10) || 0) : 0;
  const { width: fbWidth, height: fbHeight } = getSelectedFbMode();
  const biosCopy = (selectedArch === "rv64" && customBios) ? customBios.slice(0) : null;
  const diskCopy = (selectedArch === "rv64" && customDisk) ? customDisk.slice(0) : null;

  let dtbCopy = customDtb ? customDtb.slice(0) : null;
  let dtbLabel = customDtbName;
  const extraBootargs = getExtraBootargs();
  if (selectedArch === "rv64" && !dtbCopy && typeof rvemuDtb !== "undefined") {
    let bootargs = "console=ttyS0";
    if (diskCopy && !initrdBuf) {
      bootargs = "console=ttyS0 root=/dev/vda rw";
    }
    bootargs = appendBootargs(bootargs, extraBootargs);
    const autoDtb = rvemuDtb.buildRv64VirtDtb({
      ramMb,
      isa: "rv64imafdc",
      bootargs,
      initrdStart: initrdAddr,
      initrdEnd,
      enableBlk1: Boolean(diskCopy),
      enableBlk2: vdbMb > 0,
      enableNet: true,
      enableFb: true,
      enableInput: true,
      enableGpu: true,
      enableRtc: true,
      rngSeed: makeRngSeed(),
      fbWidth,
      fbHeight,
    });
    dtbCopy = autoDtb.buffer.byteLength === autoDtb.byteLength
      ? autoDtb.buffer
      : autoDtb.slice(0).buffer;
    dtbLabel = `auto-virt.dtb (${bootargs})`;
  } else if (selectedArch === "rv64" && dtbCopy) {
    if (initrdBuf) {
      writeTerminal(`\x1b[33m[boot] Using custom DTB with initrd @ 0x${initrdAddr.toString(16)}; ensure DTB declares linux,initrd-start/end.\x1b[0m\r\n`);
    }
    if (extraBootargs) {
      writeTerminal(`\x1b[33m[boot] Extra bootargs ignored when a custom DTB is loaded.\x1b[0m\r\n`);
    }
  }

  const transfers = [imgCopy];
  if (dtbCopy) transfers.push(dtbCopy);
  if (initrdBuf) transfers.push(initrdBuf);
  if (biosCopy) transfers.push(biosCopy);
  if (diskCopy) transfers.push(diskCopy);

  refreshCustomStatus("Running");
  writeTerminal(`Booting [${selectedArch.toUpperCase()}] ${customImageName}${imgNote} (${(imgCopy.byteLength / (1024 * 1024)).toFixed(2)} MiB)` +
    (dtbCopy ? ` + ${dtbLabel}` : "") +
    (initrdBuf ? ` + initrd:${customInitrdName}${initrdNote} (${(initrdBuf.byteLength / (1024 * 1024)).toFixed(2)} MiB)` : "") +
    (diskCopy ? ` + disk:${customDiskName} (CoW)` : "") +
    (vdbMb > 0 ? ` + vdb:${vdbMb} MiB (sparse)` : "") +
    (biosCopy ? ` + bios:${customBiosName}` : "") +
    ` with ${ramMb} MiB RAM...\r\n`);
  worker.postMessage({
    type: "boot",
    arch: selectedArch,
    image: imgCopy,
    dtb: dtbCopy,
    initrd: initrdBuf,
    initrdAddr,
    bios: biosCopy,
    disk: diskCopy,
    diskName: diskCopy ? customDiskName : "",
    diskReadOnly: false,
    vdbMb,
    clearDisk: !diskCopy,
    ramMb,
    fbWidth,
    fbHeight,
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
  } else if (selectedArch === "rv64" && customImage) {
    parts.push({ label: "DTB", name: "auto-virt.dtb", meta: "auto-generated" });
  }
  if (selectedArch === "rv64" && customInitrd) {
    parts.push({ label: "Initrd", name: customInitrdName, meta: `${(customInitrd.byteLength / (1024 * 1024)).toFixed(1)} MiB` });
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
    fileInfo.textContent = "RV64GC selected — Boot ISO, or load Image (+ optional Initrd / Disk / DTB / BIOS), then click Boot Custom.";
  }
}

async function bootIsoFile(file) {
  currentIsoFile = file;
  const prevRamMb = parseInt(ramSelect.value, 10) || 0;
  setArch("rv64");
  const ramMb = Math.max(256, prevRamMb);
  ramSelect.value = String(ramMb);
  clearTerminal();
  writeTerminal(`Reading ISO: ${file.name} (${(file.size / (1024 * 1024)).toFixed(1)} MiB)...\r\n`);

  try {
    const iso = await rvemuIso.openIsoFromFile(file);
    writeTerminal(`ISO Volume ID: ${iso.volumeId || "(none)"}\r\n`);
    const assets = iso.findBootAssets();
    if (!assets.kernel) {
      throw new Error("Could not find a Linux kernel (vmlinuz* / Image) inside ISO /boot");
    }

    writeTerminal(`Found kernel : ${assets.kernel.path} (${(assets.kernel.size / (1024 * 1024)).toFixed(2)} MiB)\r\n`);
    const rawKernel = await iso.readEntryBytes(assets.kernel);
    const unpacked = await rvemuIso.unpackKernel(rawKernel);
    writeTerminal(`Unpacked     : ${unpacked.format} (${(unpacked.bytes.byteLength / (1024 * 1024)).toFixed(2)} MiB)\r\n`);

    let initrdBytes = null;
    let initrdAddr = 0;
    let initrdEnd = 0;
    if (assets.initrd) {
      writeTerminal(`Found initrd : ${assets.initrd.path} (${(assets.initrd.size / (1024 * 1024)).toFixed(2)} MiB)\r\n`);
      const rawInitrd = await iso.readEntryBytes(assets.initrd);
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
      const cfgText = new TextDecoder("utf-8", { fatal: false }).decode(await iso.readEntryBytes(assets.cfg));
      const parsed = rvemuIso.extractBootargsFromCfg(cfgText);
      if (parsed) {
        bootargs = parsed.includes("console=") ? parsed : `${parsed} console=ttyS0`;
        writeTerminal(`Boot config  : ${assets.cfg.path}\r\n`);
      }
    }
    bootargs = appendBootargs(bootargs, getExtraBootargs());
    writeTerminal(`Bootargs     : ${bootargs}\r\n`);

    const isoTotalBytes = unpacked.bytes.byteLength + (initrdBytes ? initrdBytes.byteLength : 0);
    const neededRamMb = !initrdBytes ? 256
      : isoTotalBytes > 96 * 1024 * 1024 ? 1024
      : isoTotalBytes > 48 * 1024 * 1024 ? 512
      : 256;
    const effectiveRamMb = Math.max(neededRamMb, ramMb);
    if (effectiveRamMb !== ramMb) {
      ramSelect.value = String(effectiveRamMb);
      writeTerminal(`Auto-sized   : ${effectiveRamMb} MiB RAM (needed for ${(initrdBytes.byteLength / (1024 * 1024)).toFixed(1)} MiB initrd tmpfs)\r\n`);
    }

    const vdbMb = parseInt(vdiskSelect.value, 10) || 0;
    const { width: fbWidth, height: fbHeight } = getSelectedFbMode();
    const dtbBytes = rvemuDtb.buildRv64VirtDtb({
      ramMb: effectiveRamMb,
      isa: "rv64imafdc",
      bootargs,
      initrdStart: initrdAddr,
      initrdEnd,
      enableBlk2: vdbMb > 0,
      enableNet: true,
      enableFb: true,
      enableInput: true,
      enableGpu: true,
      enableRtc: true,
      rngSeed: makeRngSeed(),
      fbWidth,
      fbHeight,
    });

    setFileBannerParts(
      [
        { label: "Running ISO", name: file.name, meta: `${(file.size / (1024 * 1024)).toFixed(1)} MiB, RO lazy` },
        { label: "Kernel", name: assets.kernel.name, meta: `${(unpacked.bytes.byteLength / (1024 * 1024)).toFixed(1)} MiB` },
        ...(initrdBytes ? [{ label: "Initrd", name: assets.initrd.name, meta: `${(initrdBytes.byteLength / (1024 * 1024)).toFixed(1)} MiB` }] : []),
        ...(vdbMb > 0 ? [{ label: "vdb", name: `${vdbMb} MiB`, meta: "sparse persistent" }] : []),
      ],
      ""
    );

    const kBuf = unpacked.bytes.buffer.byteLength === unpacked.bytes.byteLength
      ? unpacked.bytes.buffer
      : unpacked.bytes.slice(0).buffer;
    const dBuf = dtbBytes.buffer.byteLength === dtbBytes.byteLength
      ? dtbBytes.buffer
      : dtbBytes.slice(0).buffer;
    const transfers = [kBuf, dBuf];
    let iBuf = null;
    if (initrdBytes) {
      iBuf = initrdBytes.buffer.byteLength === initrdBytes.byteLength
        ? initrdBytes.buffer
        : initrdBytes.slice(0).buffer;
      transfers.push(iBuf);
    }

    if (vdbMb > 0) {
      writeTerminal(`Virtual disk : ${vdbMb} MiB sparse persistent (/dev/vdb, IndexedDB)\r\n`);
    }
    if (assets.kernel.path.toLowerCase().endsWith("/kernel/kernel")) {
      writeTerminal(`\x1b[36mTip: at FreeBSD mountroot>, type: cd9660:/dev/vtbd0\x1b[0m\r\n`);
    }
    writeTerminal(`Booting RV64GC with ${effectiveRamMb} MiB RAM (direct ISO mode, RO lazy /dev/vda)...\r\n\r\n`);
    worker.postMessage(
      {
        type: "boot",
        arch: "rv64",
        image: kBuf,
        dtb: dBuf,
        initrd: iBuf,
        initrdAddr,
        bios: null,
        disk: null,
        diskFile: file,
        diskName: file.name,
        diskReadOnly: true,
        vdbMb,
        clearDisk: false,
        ramMb: effectiveRamMb,
        fbWidth,
        fbHeight,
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
  } else if (kind === "initrd" || (!kind && (/^initr(d|amfs)/i.test(lower) || /\.cpio(\.gz)?$/i.test(lower)))) {
    customInitrd = buf;
    customInitrdName = file.name;
  } else if (kind === "disk" || (!kind && /\.(img|ext2|ext4|raw)$/.test(lower))) {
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

const TERM_SENTINEL = " ";
let isComposing = false;
let lastKeydownSent = null; // Deduplicates synthetic input events fired immediately after keydown

function markKeydownSent(kind, data) {
  lastKeydownSent = { kind, data, ts: performance.now() };
}

function consumeDuplicateInput(kind, data) {
  if (!lastKeydownSent) return false;
  const age = performance.now() - lastKeydownSent.ts;
  const matched = age >= 0 && age <= 50 &&
    lastKeydownSent.kind === kind &&
    lastKeydownSent.data === data;
  if (matched) {
    lastKeydownSent = null;
    return true;
  }
  if (age > 50) lastKeydownSent = null;
  return false;
}

function resetTermInput() {
  termInput.value = TERM_SENTINEL;
  try {
    termInput.setSelectionRange(TERM_SENTINEL.length, TERM_SENTINEL.length);
  } catch {}
}

function stripSentinel(val) {
  if (val.startsWith(TERM_SENTINEL)) return val.slice(TERM_SENTINEL.length);
  if (val.endsWith(TERM_SENTINEL)) return val.slice(0, -TERM_SENTINEL.length);
  return val;
}

function sendRxText(text) {
  if (!text) return;
  const normalized = text.replace(/\r\n/g, "\r").replace(/\n/g, "\r");
  sendRxBytes(Array.from(encoder.encode(normalized)));
}

function focusTerminal() {
  if (!isComposing && termInput.value === "") {
    resetTermInput();
  }
  termInput.focus({ preventScroll: true });
}

resetTermInput();
termWrap.addEventListener("click", focusTerminal);

/* --- virtio-input (slot 0 = keyboard, slot 1 = absolute tablet) on #fb-canvas --- */
const heldFbKeys = new Set();

function sendInputEvents(events) {
  if (selectedArch !== "rv64" || !events || events.length === 0) return;
  worker.postMessage({ type: "input_events", events });
}

function pointerAbsEvents(ev) {
  const rect = fbCanvas.getBoundingClientRect();
  if (!rect.width || !rect.height) return null;
  const x = rvemuInput.normalizeAbsCoord(ev.clientX - rect.left, rect.width);
  const y = rvemuInput.normalizeAbsCoord(ev.clientY - rect.top, rect.height);
  return [
    [1, rvemuInput.EV_ABS, rvemuInput.ABS_X, x],
    [1, rvemuInput.EV_ABS, rvemuInput.ABS_Y, y],
  ];
}

function releaseAllFbKeys() {
  if (heldFbKeys.size === 0) return;
  const events = [];
  for (const code of heldFbKeys) {
    events.push([0, rvemuInput.EV_KEY, code, 0]);
  }
  heldFbKeys.clear();
  events.push([0, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0]);
  sendInputEvents(events);
}

if (fbWrap && fbCanvas && typeof rvemuInput !== "undefined") {
  const focusFb = () => fbCanvas.focus({ preventScroll: true });
  fbWrap.addEventListener("click", focusFb);

  fbCanvas.addEventListener("keydown", (ev) => {
    if (selectedArch !== "rv64") return;
    const code = rvemuInput.mapCodeToLinuxKey(ev.code);
    if (!code) return;
    ev.preventDefault();
    ev.stopPropagation();
    const val = ev.repeat ? 2 : 1;
    if (!ev.repeat) heldFbKeys.add(code);
    sendInputEvents([
      [0, rvemuInput.EV_KEY, code, val],
      [0, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0],
    ]);
  });

  fbCanvas.addEventListener("keyup", (ev) => {
    if (selectedArch !== "rv64") return;
    const code = rvemuInput.mapCodeToLinuxKey(ev.code);
    if (!code) return;
    ev.preventDefault();
    ev.stopPropagation();
    heldFbKeys.delete(code);
    sendInputEvents([
      [0, rvemuInput.EV_KEY, code, 0],
      [0, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0],
    ]);
  });

  fbCanvas.addEventListener("blur", releaseAllFbKeys);

  fbCanvas.addEventListener("pointermove", (ev) => {
    if (selectedArch !== "rv64") return;
    const abs = pointerAbsEvents(ev);
    if (!abs) return;
    abs.push([1, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0]);
    sendInputEvents(abs);
  });

  fbCanvas.addEventListener("pointerdown", (ev) => {
    if (selectedArch !== "rv64") return;
    focusFb();
    const events = pointerAbsEvents(ev) || [];
    const btn = rvemuInput.mapPointerButton(ev.button);
    if (btn) events.push([1, rvemuInput.EV_KEY, btn, 1]);
    if (events.length > 0) {
      events.push([1, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0]);
      sendInputEvents(events);
    }
    try { fbCanvas.setPointerCapture(ev.pointerId); } catch {}
  });

  fbCanvas.addEventListener("pointerup", (ev) => {
    if (selectedArch !== "rv64") return;
    const events = pointerAbsEvents(ev) || [];
    const btn = rvemuInput.mapPointerButton(ev.button);
    if (btn) events.push([1, rvemuInput.EV_KEY, btn, 0]);
    if (events.length > 0) {
      events.push([1, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0]);
      sendInputEvents(events);
    }
    try { fbCanvas.releasePointerCapture(ev.pointerId); } catch {}
  });

  fbCanvas.addEventListener("wheel", (ev) => {
    if (selectedArch !== "rv64") return;
    ev.preventDefault();
    const dir = ev.deltaY < 0 ? 1 : ev.deltaY > 0 ? -1 : 0;
    if (!dir) return;
    sendInputEvents([
      [1, rvemuInput.EV_REL, rvemuInput.REL_WHEEL, dir >>> 0],
      [1, rvemuInput.EV_SYN, rvemuInput.SYN_REPORT, 0],
    ]);
  }, { passive: false });

  fbCanvas.addEventListener("contextmenu", (ev) => {
    ev.preventDefault();
  });
}

document.addEventListener("keydown", (ev) => {
  if (fbCanvas && ev.target === fbCanvas) return;
  const tag = ev.target && ev.target.tagName;
  if (tag === "SELECT" || tag === "BUTTON" || tag === "INPUT") return;

  // Let mobile soft keyboards and desktop IMEs commit via compositionend / input.
  if (ev.isComposing || ev.keyCode === 229 || ev.key === "Process") return;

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
      markKeydownSent("enter", "\r");
      sendRxBytes([13]);
      break;
    case "Backspace":
      ev.preventDefault();
      markKeydownSent("backspace", "\x7f");
      sendRxBytes([127]);
      break;
    case "Tab":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([9]);
      break;
    case "Escape":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([27]);
      break;
    case "ArrowUp":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([27, 91, 65]);
      break;
    case "ArrowDown":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([27, 91, 66]);
      break;
    case "ArrowRight":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([27, 91, 67]);
      break;
    case "ArrowLeft":
      ev.preventDefault();
      lastKeydownSent = null;
      sendRxBytes([27, 91, 68]);
      break;
    default:
      if (ev.key && ev.key.length === 1) {
        ev.preventDefault();
        markKeydownSent("text", ev.key);
        sendRxText(ev.key);
      }
      break;
  }
});

termInput.addEventListener("compositionstart", () => {
  isComposing = true;
  lastKeydownSent = null;
});

termInput.addEventListener("compositionend", (ev) => {
  isComposing = false;
  lastKeydownSent = null;
  const committed = (typeof ev.data === "string" && ev.data.length > 0)
    ? ev.data
    : stripSentinel(termInput.value);
  resetTermInput();
  if (committed) {
    sendRxText(committed);
  }
});

termInput.addEventListener("input", (ev) => {
  const inputType = ev.inputType || "";
  if (inputType === "insertFromComposition" || inputType === "insertCompositionText") {
    return;
  }
  if (inputType === "insertLineBreak" || inputType === "insertParagraph") {
    resetTermInput();
    if (!consumeDuplicateInput("enter", "\r")) {
      sendRxBytes([13]);
    }
    return;
  }
  if (inputType === "deleteContentBackward") {
    resetTermInput();
    if (!consumeDuplicateInput("backspace", "\x7f")) {
      sendRxBytes([127]);
    }
    return;
  }
  if (isComposing) return;

  const val = termInput.value;
  if (val === "") {
    // Fallback for older mobile WebViews that omit inputType on Backspace
    resetTermInput();
    if (!consumeDuplicateInput("backspace", "\x7f")) {
      sendRxBytes([127]);
    }
    return;
  }
  const text = stripSentinel(val);
  resetTermInput();
  if (text && !consumeDuplicateInput("text", text)) {
    sendRxText(text);
  }
});

termInput.addEventListener("paste", (ev) => {
  lastKeydownSent = null;
  const txt = ev.clipboardData && ev.clipboardData.getData("text");
  if (txt) {
    ev.preventDefault();
    sendRxText(txt);
    resetTermInput();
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

fileInitrdInput.addEventListener("change", async () => {
  const f = fileInitrdInput.files && fileInitrdInput.files[0];
  if (f) await handleFile(f, "initrd");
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
viewTermBtn.addEventListener("click", () => {
  setViewMode("term");
  focusTerminal();
});
viewFbBtn.addEventListener("click", () => setViewMode("fb"));
viewSplitBtn.addEventListener("click", () => setViewMode("split"));
if (fbResSelect) {
  fbResSelect.addEventListener("change", () => {
    const { width, height } = getSelectedFbMode();
    try { localStorage.setItem("rvemu-fb-res", `${width}x${height}`); } catch {}
    if (selectedArch === "rv64") {
      writeTerminal(`\r\n\x1b[36m[fb] Resolution set to ${width}×${height} (takes effect on next Boot)\x1b[0m\r\n`);
    }
  });
}
if (btnFbFullscreen && fbWrap) {
  const getFsElement = () => document.fullscreenElement || document.webkitFullscreenElement || null;
  const syncFsUi = () => {
    const isFs = getFsElement() === fbWrap;
    btnFbFullscreen.classList.toggle("active", isFs);
    btnFbFullscreen.title = isFs ? "Exit fullscreen" : "Fullscreen framebuffer";
    if (isFs && fbCanvas) {
      fbCanvas.focus({ preventScroll: true });
    } else if (!isFs && viewMode === "term") {
      focusTerminal();
    }
  };
  btnFbFullscreen.addEventListener("click", () => {
    if (getFsElement() === fbWrap) {
      const exit = document.exitFullscreen || document.webkitExitFullscreen;
      if (exit) Promise.resolve(exit.call(document)).catch(() => {});
      return;
    }
    if (viewMode === "term") {
      setViewMode("fb");
    }
    const req = fbWrap.requestFullscreen || fbWrap.webkitRequestFullscreen;
    if (req) Promise.resolve(req.call(fbWrap)).catch(() => {});
  });
  document.addEventListener("fullscreenchange", syncFsUi);
  document.addEventListener("webkitfullscreenchange", syncFsUi);
}
vdiskSelect.addEventListener("change", () => {
  try { localStorage.setItem("rvemu-vdb-mb", vdiskSelect.value); } catch {}
  lastVdbDirty = -1;
  updateVdbControls();
  if (selectedArch === "rv64") {
    const mb = parseInt(vdiskSelect.value, 10) || 0;
    writeTerminal(`\r\n\x1b[36m[vdb] Selected ${mb > 0 ? `${mb} MiB sparse disk` : "No vdb"} (takes effect on next Boot / Reset)\x1b[0m\r\n`);
  }
});

/* --- /dev/vdb File Browser Controller --- */
let fsReqSeq = 0;
const fsPending = new Map();
let fsCurrentPath = "/";
let fsCurrentMb = 0;
let fsWritable = false;
let fsPreviewPath = "";

function fsCall(msg, transfers = []) {
  return new Promise((resolve, reject) => {
    const reqId = ++fsReqSeq;
    fsPending.set(reqId, { resolve, reject });
    worker.postMessage({ ...msg, reqId }, transfers);
  });
}

function handleFsResult(msg) {
  const entry = fsPending.get(msg.reqId);
  if (!entry) return;
  fsPending.delete(msg.reqId);
  if (msg.ok) entry.resolve(msg);
  else entry.reject(new Error(msg.error || "Filesystem operation failed"));
}

function setFsStatus(text, kind = "") {
  if (!fsStatus) return;
  fsStatus.textContent = text;
  fsStatus.className = kind ? `fs-status ${kind}` : "fs-status";
}

function formatBytes(n) {
  if (n >= 1024 * 1024 * 1024) return (n / (1024 * 1024 * 1024)).toFixed(2) + " GiB";
  if (n >= 1024 * 1024) return (n / (1024 * 1024)).toFixed(2) + " MiB";
  if (n >= 1024) return (n / 1024).toFixed(1) + " KiB";
  return `${n} B`;
}

function formatUnixTime(sec) {
  if (!sec) return "—";
  const d = new Date(sec * 1000);
  const p = (v) => String(v).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
}

function joinFsPath(dir, name) {
  return dir === "/" ? `/${name}` : `${dir}/${name}`;
}

function parentFsPath(p) {
  if (!p || p === "/") return "/";
  const parts = p.split("/").filter(Boolean);
  parts.pop();
  return "/" + parts.join("/");
}

function triggerBlobDownload(bytes, filename) {
  const blob = new Blob([bytes], { type: "application/octet-stream" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename || "file.bin";
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 15000);
}

function renderFsState(res) {
  fsCurrentMb = res.mb || fsCurrentMb;
  fsCurrentPath = res.path || "/";
  fsWritable = Boolean(res.writable);
  fsTitle.textContent = `/dev/vdb Files (${fsCurrentMb} MiB)`;

  // Badge
  if (res.fsType === "ext2") {
    fsBadge.textContent = "ext2 · R/W";
    fsBadge.className = "fs-badge rw";
  } else if (res.fsType === "ext3" || res.fsType === "ext4") {
    fsBadge.textContent = `${res.fsType} · Read-Only`;
    fsBadge.className = "fs-badge ro";
  } else {
    fsBadge.textContent = "Unformatted";
    fsBadge.className = "fs-badge";
  }

  // Banner
  const notes = [];
  if (res.fsType === "ext3" || res.fsType === "ext4") {
    notes.push(`${res.fsType} is opened read-only to prevent corruption. You can browse, preview, and download files; click "Format ext2" only if you want a browser-writable disk.`);
  }
  if (res.running && res.writable) {
    notes.push("VM is running — avoid editing /dev/vdb while Linux has it mounted read-write (unmount or stop/reset first).");
  }
  if (notes.length > 0) {
    fsBanner.textContent = notes.join(" ");
    fsBanner.classList.remove("hidden");
  } else {
    fsBanner.classList.add("hidden");
  }

  // Action buttons
  fsUp.disabled = fsCurrentPath === "/";
  fsMkdir.disabled = !fsWritable;
  fsUploadLbl.classList.toggle("hidden", !fsWritable);
  fsFormat.classList.toggle("btn-primary", res.fsType === "none");
  fsFormat.classList.toggle("btn-danger-ghost", res.fsType !== "none");

  // Breadcrumbs
  fsBreadcrumbs.textContent = "";
  const parts = fsCurrentPath.split("/").filter(Boolean);
  const addCrumb = (label, target) => {
    const b = document.createElement("button");
    b.type = "button";
    b.className = "fs-crumb";
    b.textContent = label;
    b.addEventListener("click", () => fsNavigate(target));
    fsBreadcrumbs.appendChild(b);
  };
  addCrumb("/", "/");
  let acc = "";
  for (let i = 0; i < parts.length; i++) {
    const part = parts[i];
    acc += `/${part}`;
    if (i > 0) {
      const sep = document.createElement("span");
      sep.textContent = "/";
      fsBreadcrumbs.appendChild(sep);
    }
    addCrumb(part, acc);
  }

  // Meta
  if (res.info) {
    const inf = res.info;
    fsMeta.textContent = `Label: ${inf.label || "(none)"} · Used: ${formatBytes(inf.usedBytes)} / ${formatBytes(inf.totalBytes)} · Free: ${formatBytes(inf.freeBytes)} · Free inodes: ${inf.freeInodesCount} · Items: ${res.items.length}`;
  } else {
    fsMeta.textContent = "No ext2/ext4 filesystem detected on this /dev/vdb slot. Click \"Format ext2\" to initialize an empty writable disk.";
  }

  // List
  fsList.textContent = "";
  if (res.fsType === "none") {
    const empty = document.createElement("div");
    empty.className = "fs-empty";
    empty.textContent = "Blank or unrecognized disk. Click \"Format ext2\" above to start dragging files in.";
    fsList.appendChild(empty);
  } else if (res.items.length === 0) {
    const empty = document.createElement("div");
    empty.className = "fs-empty";
    empty.textContent = fsWritable ? "Folder is empty — drop files here or click Upload…." : "Folder is empty.";
    fsList.appendChild(empty);
  } else {
    for (const item of res.items) {
      const row = document.createElement("div");
      row.className = `fs-row${item.type === "dir" ? " fs-row-dir" : ""}`;
      const fullPath = joinFsPath(fsCurrentPath, item.name);

      const nameBtn = document.createElement("button");
      nameBtn.type = "button";
      nameBtn.className = "fs-name-btn";
      const icon = item.type === "dir" ? "📁" : item.type === "symlink" ? "🔗" : "📄";
      nameBtn.textContent = `${icon} ${item.name}${item.type === "symlink" && item.linkTarget ? ` -> ${item.linkTarget}` : ""}`;
      nameBtn.title = item.name;
      nameBtn.addEventListener("click", () => {
        if (item.type === "dir") fsNavigate(fullPath);
        else if (item.type === "file") fsOpenPreview(fullPath, item.name, item.size);
      });
      row.appendChild(nameBtn);

      const sz = document.createElement("span");
      sz.className = "fs-col-mono";
      sz.textContent = item.type === "dir" ? "—" : formatBytes(item.size);
      row.appendChild(sz);

      const md = document.createElement("span");
      md.className = "fs-col-mono fs-hide-sm";
      md.textContent = item.modeStr || "";
      row.appendChild(md);

      const mt = document.createElement("span");
      mt.className = "fs-col-mono fs-hide-sm";
      mt.textContent = formatUnixTime(item.mtime);
      row.appendChild(mt);

      const acts = document.createElement("div");
      acts.className = "fs-row-actions";
      if (item.type === "file") {
        const dlBtn = document.createElement("button");
        dlBtn.type = "button";
        dlBtn.className = "btn fs-mini-btn";
        dlBtn.textContent = "DL";
        dlBtn.title = `Download ${item.name}`;
        dlBtn.addEventListener("click", () => fsDownloadFile(fullPath, item.name));
        acts.appendChild(dlBtn);
      }
      if (fsWritable && item.name !== "lost+found") {
        const delBtn = document.createElement("button");
        delBtn.type = "button";
        delBtn.className = "btn btn-danger-ghost fs-mini-btn";
        delBtn.textContent = "Del";
        delBtn.title = `Delete ${item.name}`;
        delBtn.addEventListener("click", () => fsDeleteEntry(item.name, item.type));
        acts.appendChild(delBtn);
      }
      row.appendChild(acts);
      fsList.appendChild(row);
    }
  }

  if (res.message) setFsStatus(res.message, "ok");
  else setFsStatus(res.fsType === "none" ? "Unformatted" : "Ready");
}

async function fsNavigate(targetPath) {
  const mb = parseInt(vdiskSelect.value, 10) || 0;
  if (mb <= 0) return;
  setFsStatus("Loading…");
  try {
    const res = await fsCall({ type: "fs_list", vdbMb: mb, path: targetPath || "/" });
    renderFsState(res);
  } catch (err) {
    setFsStatus(err.message, "err");
  }
}

async function fsOpenPreview(fullPath, name, size) {
  setFsStatus(`Loading preview: ${name}…`);
  try {
    const res = await fsCall({ type: "fs_read", vdbMb: fsCurrentMb, path: fullPath, preview: true });
    const bytes = new Uint8Array(res.buf);
    let hasNul = false;
    for (let i = 0; i < Math.min(bytes.length, 4096); i++) {
      if (bytes[i] === 0) { hasNul = true; break; }
    }
    fsPreviewPath = fullPath;
    fsPreviewTitle.textContent = `${name} (${formatBytes(size)}${res.truncated ? ", showing first 64 KiB" : ""})`;
    if (hasNul) {
      const hex = [];
      for (let i = 0; i < Math.min(bytes.length, 256); i++) {
        hex.push(bytes[i].toString(16).padStart(2, "0"));
      }
      fsPreviewBody.textContent = `[Binary file — hex head]\n${hex.join(" ")}`;
    } else {
      fsPreviewBody.textContent = new TextDecoder("utf-8", { fatal: false }).decode(bytes);
    }
    fsPreview.classList.remove("hidden");
    setFsStatus(`Previewing ${name}`);
  } catch (err) {
    setFsStatus(err.message, "err");
  }
}

async function fsDownloadFile(fullPath, name) {
  setFsStatus(`Reading ${name}…`);
  try {
    const res = await fsCall({ type: "fs_read", vdbMb: fsCurrentMb, path: fullPath, preview: false });
    triggerBlobDownload(res.buf, name);
    setFsStatus(`Downloaded ${name} (${formatBytes(res.size)})`, "ok");
  } catch (err) {
    setFsStatus(err.message, "err");
  }
}

async function fsUploadFiles(fileList) {
  if (!fsWritable) {
    setFsStatus("Filesystem is read-only — format as ext2 first to upload.", "err");
    return;
  }
  const files = Array.from(fileList || []);
  if (files.length === 0) return;
  let lastRes = null;
  try {
    for (const f of files) {
      setFsStatus(`Uploading ${f.name} (${formatBytes(f.size)})…`);
      const ab = await f.arrayBuffer();
      lastRes = await fsCall({ type: "fs_write", vdbMb: fsCurrentMb, dirPath: fsCurrentPath, name: f.name, buf: ab }, [ab]);
    }
    if (lastRes) {
      lastRes.message = files.length === 1 ? `Uploaded ${files[0].name}` : `Uploaded ${files.length} files`;
      renderFsState(lastRes);
    }
  } catch (err) {
    setFsStatus(err.message, "err");
  }
}

async function fsDeleteEntry(name, type) {
  if (!confirm(`Delete ${type === "dir" ? "empty folder" : "file"} "${name}" from ${fsCurrentPath}?`)) return;
  setFsStatus(`Deleting ${name}…`);
  try {
    const res = await fsCall({ type: "fs_delete", vdbMb: fsCurrentMb, dirPath: fsCurrentPath, name });
    renderFsState(res);
  } catch (err) {
    setFsStatus(err.message, "err");
  }
}

function openFsModal() {
  const mb = parseInt(vdiskSelect.value, 10) || 0;
  if (mb <= 0) return;
  fsPreview.classList.add("hidden");
  fsModal.classList.remove("hidden");
  fsCurrentPath = "/";
  fsNavigate("/");
}

function closeFsModal() {
  fsModal.classList.add("hidden");
  fsPreview.classList.add("hidden");
  focusTerminal();
}

if (btnFilesVdb && fsModal) {
  btnFilesVdb.addEventListener("click", openFsModal);
  fsClose.addEventListener("click", closeFsModal);
  fsModal.addEventListener("click", (ev) => {
    if (ev.target === fsModal) closeFsModal();
  });
  document.addEventListener("keydown", (ev) => {
    if (ev.key === "Escape" && !fsModal.classList.contains("hidden")) {
      ev.preventDefault();
      closeFsModal();
    }
  });
  fsUp.addEventListener("click", () => fsNavigate(parentFsPath(fsCurrentPath)));
  fsRefresh.addEventListener("click", () => fsNavigate(fsCurrentPath));
  fsMkdir.addEventListener("click", async () => {
    if (!fsWritable) return;
    const name = prompt("New folder name:");
    if (!name || !name.trim()) return;
    try {
      const res = await fsCall({ type: "fs_mkdir", vdbMb: fsCurrentMb, dirPath: fsCurrentPath, name: name.trim() });
      renderFsState(res);
    } catch (err) {
      setFsStatus(err.message, "err");
    }
  });
  fsUploadInput.addEventListener("change", async () => {
    await fsUploadFiles(fsUploadInput.files);
    fsUploadInput.value = "";
  });
  fsFormat.addEventListener("click", async () => {
    const mb = parseInt(vdiskSelect.value, 10) || 0;
    if (mb <= 0) return;
    if (!confirm(`Format /dev/vdb (${mb} MiB) as a clean ext2 filesystem? All existing data in this slot will be erased.`)) return;
    setFsStatus(`Formatting ${mb} MiB /dev/vdb as ext2…`);
    fsPreview.classList.add("hidden");
    try {
      const res = await fsCall({ type: "fs_format_ext2", vdbMb: mb, label: "vdb" });
      renderFsState(res);
    } catch (err) {
      setFsStatus(err.message, "err");
    }
  });
  fsPreviewClose.addEventListener("click", () => fsPreview.classList.add("hidden"));
  fsPreviewDownload.addEventListener("click", () => {
    if (fsPreviewPath) fsDownloadFile(fsPreviewPath, fsPreviewPath.split("/").pop() || "file");
  });
  fsListWrap.addEventListener("dragover", (ev) => {
    ev.preventDefault();
    ev.stopPropagation();
    fsListWrap.classList.add("dragover");
    fsDropHint.classList.remove("hidden");
  });
  fsListWrap.addEventListener("dragleave", (ev) => {
    if (!fsListWrap.contains(ev.relatedTarget)) {
      fsListWrap.classList.remove("dragover");
      fsDropHint.classList.add("hidden");
    }
  });
  fsListWrap.addEventListener("drop", async (ev) => {
    ev.preventDefault();
    ev.stopPropagation();
    fsListWrap.classList.remove("dragover");
    fsDropHint.classList.add("hidden");
    if (ev.dataTransfer && ev.dataTransfer.files && ev.dataTransfer.files.length > 0) {
      await fsUploadFiles(ev.dataTransfer.files);
    }
  });
}

btnExportVdb.addEventListener("click", () => {
  const mb = parseInt(vdiskSelect.value, 10) || 0;
  if (mb <= 0) return;
  if (activeVdbMb === mb && lastVdbDirty === 0 && !confirm(`/dev/vdb (${mb} MiB) currently reports 0 written sectors in this session. Export a ${mb} MiB .img anyway?`)) {
    focusTerminal();
    return;
  }
  writeTerminal(`\r\n\x1b[36m[vdb] Preparing ${mb} MiB backup image...\x1b[0m\r\n`);
  worker.postMessage({ type: "export_vdb", vdbMb: mb });
  focusTerminal();
});

fileImportVdbInput.addEventListener("change", async () => {
  const f = fileImportVdbInput.files && fileImportVdbInput.files[0];
  fileImportVdbInput.value = "";
  if (!f) return;
  const maxMb = 1024;
  if (f.size > maxMb * 1024 * 1024) {
    writeTerminal(`\r\n\x1b[31m[vdb] File too large (${(f.size / (1024 * 1024)).toFixed(1)} MiB). Max supported vdb size is ${maxMb} MiB.\x1b[0m\r\n`);
    return;
  }
  const fileMb = f.size / (1024 * 1024);
  let targetMb = parseInt(vdiskSelect.value, 10) || 0;
  if (targetMb === 0 || fileMb > targetMb) {
    const fit = [64, 128, 256, 512, 1024].find((s) => s >= fileMb);
    if (!fit) return;
    targetMb = fit;
    vdiskSelect.value = String(targetMb);
    try { localStorage.setItem("rvemu-vdb-mb", String(targetMb)); } catch {}
    updateVdbControls();
  }
  if (!confirm(`Import "${f.name}" (${fileMb.toFixed(1)} MiB) into /dev/vdb (${targetMb} MiB slot)? Existing sectors in that slot will be replaced.`)) {
    focusTerminal();
    return;
  }
  writeTerminal(`\r\n\x1b[36m[vdb] Importing ${f.name} into ${targetMb} MiB sparse slot...\x1b[0m\r\n`);
  worker.postMessage({ type: "import_vdb", file: f, vdbMb: targetMb });
  focusTerminal();
});

btnWipeVdb.addEventListener("click", () => {
  const mb = parseInt(vdiskSelect.value, 10) || 0;
  if (mb <= 0) return;
  if (!confirm(`Wipe all persisted sectors in /dev/vdb (${mb} MiB)? This cannot be undone.`)) {
    focusTerminal();
    return;
  }
  worker.postMessage({ type: "wipe_vdb", vdbMb: mb });
  focusTerminal();
});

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
if (btnJitToggle) {
  btnJitToggle.addEventListener("click", () => {
    jitEnabled = !jitEnabled;
    try { localStorage.setItem("rvemu-jit", jitEnabled ? "1" : "0"); } catch {}
    worker.postMessage({ type: "set_jit", enabled: jitEnabled });
    updateJitBtn(null);
  });
}
btnNetToggle.addEventListener("click", () => {
  if (netState === "connected" || netState === "connecting") {
    worker.postMessage({ type: "net_disconnect" });
  } else {
    const url = (netRelayUrlInput.value || "").trim();
    try { localStorage.setItem("rvemu-net-relay", url); } catch {}
    worker.postMessage({ type: "net_connect", url });
  }
  focusTerminal();
});
netRelayUrlInput.addEventListener("change", () => {
  try { localStorage.setItem("rvemu-net-relay", (netRelayUrlInput.value || "").trim()); } catch {}
});
if (termModeSelect) {
  termModeSelect.addEventListener("change", () => {
    applyTermMode(termModeSelect.value);
    focusTerminal();
  });
}
applyTermMode(termModeSelect ? termModeSelect.value : "wrap", false);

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
