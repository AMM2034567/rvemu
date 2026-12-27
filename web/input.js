/* Pure-JS DOM KeyboardEvent.code / PointerEvent -> Linux evdev constants mapper for virtio-input. */

(function (globalScope) {
  const EV_SYN = 0x00;
  const EV_KEY = 0x01;
  const EV_REL = 0x02;
  const EV_ABS = 0x03;

  const SYN_REPORT = 0x00;

  const ABS_X = 0x00;
  const ABS_Y = 0x01;
  const ABS_MAX = 32767;

  const REL_WHEEL = 0x08;

  const BTN_LEFT = 0x110;
  const BTN_RIGHT = 0x111;
  const BTN_MIDDLE = 0x112;

  /* Standard Linux input-event-codes.h (1..127), matching rv64_virtio_input.c EV_BITS. */
  const CODE_TO_LINUX_KEY = Object.freeze({
    Escape: 1,
    Digit1: 2,
    Digit2: 3,
    Digit3: 4,
    Digit4: 5,
    Digit5: 6,
    Digit6: 7,
    Digit7: 8,
    Digit8: 9,
    Digit9: 10,
    Digit0: 11,
    Minus: 12,
    Equal: 13,
    Backspace: 14,
    Tab: 15,
    KeyQ: 16,
    KeyW: 17,
    KeyE: 18,
    KeyR: 19,
    KeyT: 20,
    KeyY: 21,
    KeyU: 22,
    KeyI: 23,
    KeyO: 24,
    KeyP: 25,
    BracketLeft: 26,
    BracketRight: 27,
    Enter: 28,
    ControlLeft: 29,
    KeyA: 30,
    KeyS: 31,
    KeyD: 32,
    KeyF: 33,
    KeyG: 34,
    KeyH: 35,
    KeyJ: 36,
    KeyK: 37,
    KeyL: 38,
    Semicolon: 39,
    Quote: 40,
    Backquote: 41,
    ShiftLeft: 42,
    Backslash: 43,
    KeyZ: 44,
    KeyX: 45,
    KeyC: 46,
    KeyV: 47,
    KeyB: 48,
    KeyN: 49,
    KeyM: 50,
    Comma: 51,
    Period: 52,
    Slash: 53,
    ShiftRight: 54,
    NumpadMultiply: 55,
    AltLeft: 56,
    Space: 57,
    CapsLock: 58,
    F1: 59,
    F2: 60,
    F3: 61,
    F4: 62,
    F5: 63,
    F6: 64,
    F7: 65,
    F8: 66,
    F9: 67,
    F10: 68,
    NumLock: 69,
    ScrollLock: 70,
    Numpad7: 71,
    Numpad8: 72,
    Numpad9: 73,
    NumpadSubtract: 74,
    Numpad4: 75,
    Numpad5: 76,
    Numpad6: 77,
    NumpadAdd: 78,
    Numpad1: 79,
    Numpad2: 80,
    Numpad3: 81,
    Numpad0: 82,
    NumpadDecimal: 83,
    IntlBackslash: 86,
    F11: 87,
    F12: 88,
    NumpadEnter: 96,
    ControlRight: 97,
    NumpadDivide: 98,
    PrintScreen: 99,
    AltRight: 100,
    Home: 102,
    ArrowUp: 103,
    PageUp: 104,
    ArrowLeft: 105,
    ArrowRight: 106,
    End: 107,
    ArrowDown: 108,
    PageDown: 109,
    Insert: 110,
    Delete: 111,
    Pause: 119,
    MetaLeft: 125,
    MetaRight: 126,
    ContextMenu: 127,
  });

  function mapCodeToLinuxKey(code) {
    if (typeof code !== "string") return 0;
    return Object.prototype.hasOwnProperty.call(CODE_TO_LINUX_KEY, code)
      ? CODE_TO_LINUX_KEY[code]
      : 0;
  }

  function mapPointerButton(button) {
    if (button === 0) return BTN_LEFT;
    if (button === 1) return BTN_MIDDLE;
    if (button === 2) return BTN_RIGHT;
    return 0;
  }

  function normalizeAbsCoord(pos, size) {
    if (!size || size <= 0) return 0;
    const clamped = pos < 0 ? 0 : pos > size ? size : pos;
    return Math.round((clamped / size) * ABS_MAX);
  }

  globalScope.rvemuInput = {
    EV_SYN,
    EV_KEY,
    EV_REL,
    EV_ABS,
    SYN_REPORT,
    ABS_X,
    ABS_Y,
    ABS_MAX,
    REL_WHEEL,
    BTN_LEFT,
    BTN_RIGHT,
    BTN_MIDDLE,
    CODE_TO_LINUX_KEY,
    mapCodeToLinuxKey,
    mapPointerButton,
    normalizeAbsCoord,
  };
})(typeof self !== "undefined" ? self : globalThis);
