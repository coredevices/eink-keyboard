#!/usr/bin/env python3
"""Local live-typing webpage bridge for InkBoy's 200x200 iPhone keyboard demo."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import threading
import time

import serial

HTML = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>InkBoy — iPhone Keyboard Live Typing</title>
<style>
  :root {
    --bg: #f2f2f7;
    --card: #ffffff;
    --tray: #d1d5db;
    --mod: #acb3bf;
    --ink: #111317;
    --muted: #6c727f;
    --accent: #007aff;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; min-height: 100vh; display: flex; flex-direction: column;
    align-items: center; justify-content: center; gap: 14px;
    background: var(--bg); color: var(--ink);
    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", system-ui, sans-serif;
    padding: 20px;
  }
  .shell {
    width: min(620px, 100%); background: var(--card); border-radius: 22px;
    padding: 20px 22px 22px; box-shadow: 0 14px 40px rgba(0,0,0,.09);
    border: 1px solid #e2e5ec;
  }
  .top {
    display: flex; align-items: center; justify-content: space-between; gap: 12px;
    margin-bottom: 14px;
  }
  h1 { margin: 0; font-size: 17px; font-weight: 600; letter-spacing: -.01em; }
  .pill {
    font-size: 12px; padding: 4px 10px; border-radius: 999px;
    background: #ebedf2; color: var(--muted); font-family: ui-monospace, monospace;
  }
  .pill.ok { background: #e3f5e8; color: #1b7f37; }
  .pill.err { background: #fde8ea; color: #c02836; }

  .composer {
    border: 1.5px solid #cfd4dd; border-radius: 16px; padding: 12px 16px;
    min-height: 52px; display: flex; align-items: center; gap: 2px;
    font-size: 20px; background: #fff; margin-bottom: 12px; cursor: text;
    overflow: hidden; white-space: pre;
  }
  .composer:focus-within, .composer.focused { border-color: var(--accent); box-shadow: 0 0 0 3px rgba(0,122,255,.12); }
  .placeholder { color: #a1a7b3; }
  .caret {
    display: inline-block; width: 2px; height: 24px; background: var(--accent);
    animation: blink 1.05s steps(1) infinite; flex: 0 0 auto;
  }
  @keyframes blink { 0%,49% { opacity: 1; } 50%,100% { opacity: 0; } }

  .bar {
    display: flex; flex-wrap: wrap; gap: 8px; margin-bottom: 14px;
  }
  .bar button {
    border: 1px solid #d5d9e2; background: #f8f9fb; color: var(--ink);
    border-radius: 10px; padding: 7px 12px; font-size: 13px; font-weight: 500;
    cursor: pointer; transition: background .08s;
  }
  .bar button:hover { background: #eef1f6; }
  .bar button.on { background: var(--accent); color: #fff; border-color: var(--accent); }

  .kb {
    background: var(--tray); border-radius: 14px; padding: 10px 6px 8px;
    display: flex; flex-direction: column; gap: 8px; user-select: none;
  }
  .row { display: flex; justify-content: center; gap: 5px; }
  .key {
    height: 42px; min-width: 44px; flex: 0 1 48px; border: 0; border-radius: 7px;
    background: #fff; color: #000; font-size: 18px; font-weight: 400;
    box-shadow: 0 1.5px 0 #898a8d; cursor: pointer;
    display: flex; align-items: center; justify-content: center;
    transition: transform .04s, background .05s;
  }
  .key.mod { background: var(--mod); font-size: 14px; font-weight: 500; flex: 0 1 64px; }
  .key.space { flex: 1 1 220px; font-size: 14px; }
  .key.wide { flex: 0 1 105px; }
  .key.active { background: #e5e7eb; transform: translateY(1px); }
  .key.mod.active, .key.mod.lit { background: #fff; }
  .hint {
    margin-top: 10px; font-size: 12px; color: var(--muted);
    display: flex; justify-content: space-between; gap: 10px;
  }
</style>
</head>
<body>
<div class="shell">
  <div class="top">
    <h1>iPhone Keyboard — 200×200 E-Paper</h1>
    <span id="status" class="pill">CONNECTING...</span>
  </div>

  <div id="composer" class="composer focused" tabindex="0">
    <span id="textSpan"></span><span class="caret"></span>
  </div>

  <div class="bar">
    <button id="demoBtn">Auto-Type Demo</button>
    <button id="soundBtn" class="on">Key Clicks: ON</button>
    <button id="pageBtn">123 / ABC</button>
    <button id="clearBtn">Clear</button>
    <button id="cleanBtn">Clean Refresh</button>
    <button id="homeBtn">InkBoy Home (Esc)</button>
  </div>

  <div id="kb" class="kb"></div>

  <div class="hint">
    <span>Just type on your Mac keyboard — every key animates live on the e-ink display.</span>
    <span id="lastKey"></span>
  </div>
</div>

<script>
const EVT_DOWN = 1, EVT_UP = 2, EVT_CTL = 3;
const CTL = {
  SHIFT_DOWN: 1, SHIFT_UP: 2, CAPS_ON: 3, CAPS_OFF: 4,
  PAGE_123: 5, PAGE_SYM: 6, PAGE_ABC: 7,
  CLEAR: 8, SOUND_ON: 9, SOUND_OFF: 10, CLEAN: 11,
};

let mirrorText = "";
let soundOn = true;
let shiftHeld = false;
let shiftOnce = true;
let capsLock = false;
let page = 0;
let autoPage = false;

const sendQueue = [];
let flushing = false;

function enqueue(kind, value) {
  sendQueue.push([kind, value]);
  if (!flushing) flushQueue();
}

async function flushQueue() {
  flushing = true;
  try {
    while (sendQueue.length) {
      const batch = sendQueue.splice(0, 16);
      await fetch('/kb', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify(batch),
      });
    }
  } catch (e) {
  } finally {
    flushing = false;
  }
}

function isUpper() { return capsLock || shiftHeld || shiftOnce; }

function renderComposer() {
  const el = document.getElementById('textSpan');
  if (!mirrorText.length) {
    el.className = 'placeholder';
    el.textContent = 'iMessage';
  } else {
    el.className = '';
    el.textContent = mirrorText;
  }
}

const PAGES = [
  [
    "qwertyuiop".split(""),
    "asdfghjkl".split(""),
    ["⇧", ..."zxcvbnm".split(""), "⌫"],
    ["123", "space", "return"],
  ],
  [
    "1234567890".split(""),
    "-/:;()$&@\"".split(""),
    ["#+=", ".", ",", "?", "!", "'", "⌫"],
    ["ABC", "space", "return"],
  ],
  [
    "[]{}#%^*+=".split(""),
    "_\\|~<>`^$*".split(""),
    ["123", ".", ",", "?", "!", "'", "⌫"],
    ["ABC", "space", "return"],
  ],
];

function renderKeyboard() {
  const kb = document.getElementById('kb');
  kb.innerHTML = "";
  const upper = isUpper();
  for (const row of PAGES[page]) {
    const r = document.createElement('div');
    r.className = 'row';
    for (const label of row) {
      const b = document.createElement('button');
      b.type = 'button';
      const isMod = ["⇧","⌫","123","ABC","#+=","return"].includes(label);
      const isSpace = label === "space";
      b.className = 'key' + (isMod ? ' mod' : '') + (isSpace ? ' space' : '') +
                    ((label === "123" || label === "ABC" || label === "return") ? ' wide' : '');
      if (label === "⇧" && upper) b.classList.add('lit');
      const shown = (page === 0 && label.length === 1 && label >= 'a' && label <= 'z' && upper)
        ? label.toUpperCase() : label;
      b.textContent = shown;
      b.dataset.key = shown;
      b.addEventListener('pointerdown', (e) => {
        e.preventDefault();
        b.classList.add('active');
        handleVirtualPress(shown, true);
      });
      const up = () => {
        b.classList.remove('active');
        handleVirtualPress(shown, false);
      };
      b.addEventListener('pointerup', up);
      b.addEventListener('pointerleave', up);
      r.appendChild(b);
    }
    kb.appendChild(r);
  }
}

function applyLocalChar(ch) {
  if (ch === '\b') {
    mirrorText = mirrorText.slice(0, -1);
    if (!mirrorText.length) shiftOnce = true;
  } else if (ch === '\r') {
    mirrorText = "";
    shiftOnce = true;
    if (autoPage) { page = 0; autoPage = false; }
  } else if (ch === ' ') {
    mirrorText += ' ';
    if (/[.!?]$/.test(mirrorText.slice(0, -1))) shiftOnce = true;
    if (autoPage) { page = 0; autoPage = false; }
  } else {
    mirrorText += ch;
    if (/[a-zA-Z]/.test(ch)) {
      shiftOnce = false;
      page = 0; autoPage = false;
    } else if (PAGES[1].flat().includes(ch)) {
      if (page !== 1) { page = 1; autoPage = true; }
    } else if (PAGES[2].flat().includes(ch)) {
      if (page !== 2) { page = 2; autoPage = true; }
    }
  }
  document.getElementById('lastKey').textContent =
    ch === ' ' ? 'Key: space' : ch === '\b' ? 'Key: ⌫' : ch === '\r' ? 'Key: return' : `Key: ${ch}`;
  renderComposer();
  renderKeyboard();
}

function handleVirtualPress(label, down) {
  if (label === "⇧") {
    if (down) { shiftOnce = !shiftOnce; enqueue(EVT_CTL, shiftOnce ? CTL.SHIFT_DOWN : CTL.SHIFT_UP); renderKeyboard(); }
    return;
  }
  if (label === "123" || label === "ABC") {
    if (down) {
      if (label === "123" && page === 2) { page = 1; enqueue(EVT_CTL, CTL.PAGE_SYM); }
      else { page = (page === 0 ? 1 : 0); autoPage = false; enqueue(EVT_CTL, CTL.PAGE_123); }
      renderKeyboard();
    }
    return;
  }
  if (label === "#+=") {
    if (down) { page = 2; autoPage = false; enqueue(EVT_CTL, CTL.PAGE_SYM); renderKeyboard(); }
    return;
  }
  const code = label === "⌫" ? 8 : label === "space" ? 32 : label === "return" ? 13 : label.charCodeAt(0);
  if (down) {
    enqueue(EVT_DOWN, code);
    applyLocalChar(String.fromCharCode(code));
  } else {
    enqueue(EVT_UP, code);
  }
}

const downCodeToChar = new Map();

window.addEventListener('keydown', (e) => {
  if (e.metaKey || e.ctrlKey) return;
  if (e.key === 'Escape') {
    e.preventDefault();
    fetch('/event', { method: 'POST', body: '1' });
    return;
  }
  if (e.key === 'Shift') {
    if (!shiftHeld) { shiftHeld = true; enqueue(EVT_CTL, CTL.SHIFT_DOWN); renderKeyboard(); }
    return;
  }
  if (e.key === 'CapsLock') {
    capsLock = e.getModifierState('CapsLock');
    enqueue(EVT_CTL, capsLock ? CTL.CAPS_ON : CTL.CAPS_OFF);
    renderKeyboard();
    return;
  }
  let ch = null;
  if (e.key === 'Backspace') ch = '\b';
  else if (e.key === 'Enter') ch = '\r';
  else if (e.key === ' ') ch = ' ';
  else if (e.key.length === 1 && e.key.charCodeAt(0) >= 33 && e.key.charCodeAt(0) <= 126) ch = e.key;
  if (!ch) return;

  e.preventDefault();
  if (e.repeat && ch !== '\b') return;
  /* Respect auto-capitalization on first letter if user didn't hold Shift! */
  if (ch >= 'a' && ch <= 'z' && isUpper()) ch = ch.toUpperCase();

  downCodeToChar.set(e.code, ch);
  enqueue(EVT_DOWN, ch.charCodeAt(0));
  applyLocalChar(ch);
  const btn = document.querySelector(`.key[data-key="${CSS.escape(ch === ' ' ? 'space' : ch === '\b' ? '⌫' : ch === '\r' ? 'return' : ch)}"]`);
  if (btn) btn.classList.add('active');
});

window.addEventListener('keyup', (e) => {
  if (e.key === 'Shift') {
    shiftHeld = false;
    enqueue(EVT_CTL, CTL.SHIFT_UP);
    renderKeyboard();
    return;
  }
  const ch = downCodeToChar.get(e.code);
  if (ch) {
    downCodeToChar.delete(e.code);
    enqueue(EVT_UP, ch.charCodeAt(0));
    renderKeyboard();
  }
});

window.addEventListener('blur', () => {
  for (const ch of downCodeToChar.values()) enqueue(EVT_UP, ch.charCodeAt(0));
  downCodeToChar.clear();
  if (shiftHeld) { shiftHeld = false; enqueue(EVT_CTL, CTL.SHIFT_UP); }
  renderKeyboard();
});

document.getElementById('soundBtn').addEventListener('click', (e) => {
  soundOn = !soundOn;
  e.target.textContent = soundOn ? 'Key Clicks: ON' : 'Key Clicks: OFF';
  e.target.classList.toggle('on', soundOn);
  enqueue(EVT_CTL, soundOn ? CTL.SOUND_ON : CTL.SOUND_OFF);
});
document.getElementById('pageBtn').addEventListener('click', () => {
  page = page === 0 ? 1 : 0; autoPage = false;
  enqueue(EVT_CTL, CTL.PAGE_123);
  renderKeyboard();
});
document.getElementById('clearBtn').addEventListener('click', () => {
  mirrorText = ""; shiftOnce = true;
  enqueue(EVT_CTL, CTL.CLEAR);
  renderComposer(); renderKeyboard();
});
document.getElementById('cleanBtn').addEventListener('click', () => enqueue(EVT_CTL, CTL.CLEAN));
document.getElementById('homeBtn').addEventListener('click', () => fetch('/event', { method: 'POST', body: '1' }));

let demoRunning = false;
document.getElementById('demoBtn').addEventListener('click', async () => {
  if (demoRunning) return;
  demoRunning = true;
  mirrorText = ""; shiftOnce = true;
  enqueue(EVT_CTL, CTL.CLEAR);
  renderComposer(); renderKeyboard();
  const phrase = "Hello from iPhone on 30fps e-ink!";
  for (const ch of phrase) {
    enqueue(EVT_DOWN, ch.charCodeAt(0));
    applyLocalChar(ch);
    await new Promise(r => setTimeout(r, 95));
    enqueue(EVT_UP, ch.charCodeAt(0));
    await new Promise(r => setTimeout(r, 65));
  }
  demoRunning = false;
});

async function pollStatus() {
  try {
    const r = await fetch('/status');
    const s = await r.json();
    const pill = document.getElementById('status');
    const devs = s.devices || [];
    const up = devs.filter(d => d.connected).map(d => d.port.split('/').pop());
    pill.className = 'pill ' + (up.length ? 'ok' : 'err');
    pill.textContent = up.length ? `USB OK · ${up.join(' + ')}` : 'USB DISCONNECTED';
  } catch (e) {
    const pill = document.getElementById('status');
    pill.className = 'pill err';
    pill.textContent = 'SERVER OFFLINE';
  }
}

renderComposer();
renderKeyboard();
pollStatus();
setInterval(pollStatus, 1500);
</script>
</body>
</html>
"""


class SerialKeyboard:
    def __init__(self, port: str, baud: int = 115200):
        self.port = port
        self.baud = baud
        self.lock = threading.Lock()
        self.ser = None
        self.connected = False
        self.last_line = ""
        self._stop = False
        threading.Thread(target=self._loop, daemon=True).start()

    def _open(self):
        try:
            if "usbserial" in self.port:
                ser = serial.Serial()
                ser.port = self.port
                ser.baudrate = self.baud
                ser.timeout = 0.1
                ser.dtr = False
                ser.rts = False
                ser.open()
                # Cleanly pulse EN (RTS) with IO0 high (DTR=False) so CP2104 boots app reliably.
                ser.dtr = False
                ser.rts = True
                time.sleep(0.05)
                ser.rts = False
            else:
                ser = serial.Serial(self.port, self.baud, timeout=0.1)
            with self.lock:
                self.ser = ser
                self.connected = True
                self.last_line = f"Connected to {self.port}"
            return ser
        except Exception as e:
            with self.lock:
                self.connected = False
                self.last_line = f"Waiting for {self.port}: {e}"
            return None

    def _loop(self):
        while not self._stop:
            ser = self.ser
            if ser is None:
                ser = self._open()
                if ser is None:
                    time.sleep(1.0)
                    continue
            try:
                raw = ser.readline()
                if raw:
                    line = raw.decode("utf-8", "replace").strip()
                    if line and any(k in line for k in ("IOS_KB_", "WATCHY_KB_RX", "PLAYER_DISPLAY_FULL", "WEB_GAMEPAD", "PLAYER_MENU")):
                        with self.lock:
                            self.last_line = line
            except Exception as e:
                with self.lock:
                    self.connected = False
                    self.last_line = f"Serial lost: {e}"
                    try:
                        ser.close()
                    except Exception:
                        pass
                    self.ser = None
                time.sleep(0.5)

    def send_kb_events(self, events) -> bool:
        buf = bytearray()
        for kind, val in events:
            buf.extend((0xA7, int(kind) & 0xFF, int(val) & 0xFF))
        if not buf:
            return True
        with self.lock:
            if not self.ser:
                return False
            try:
                self.ser.write(buf)
                self.ser.flush()
                return True
            except Exception:
                self.connected = False
                return False

    def send_hw_event(self, cmd: int) -> bool:
        with self.lock:
            if not self.ser:
                return False
            try:
                self.ser.write(bytes((0xA6, cmd & 0xFF)))
                self.ser.flush()
                return True
            except Exception:
                self.connected = False
                return False

    def status(self):
        with self.lock:
            return {"connected": self.connected, "port": self.port, "last_line": self.last_line}


class MultiSerialKeyboard:
    def __init__(self, ports, baud: int = 115200):
        self.devices = [SerialKeyboard(p, baud) for p in ports]

    def send_kb_events(self, events) -> bool:
        results = [d.send_kb_events(events) for d in self.devices]
        return any(results)

    def send_hw_event(self, cmd: int) -> bool:
        results = [d.send_hw_event(cmd) for d in self.devices]
        return any(results)

    def status(self):
        devs = [d.status() for d in self.devices]
        return {
            "connected": any(d["connected"] for d in devs),
            "port": ", ".join(d["port"] for d in devs),
            "devices": devs,
        }


def make_handler(kb):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _send(self, code: int, body: bytes, ctype: str):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/" or self.path.startswith("/?"):
                self._send(200, HTML.encode("utf-8"), "text/html; charset=utf-8")
            elif self.path == "/status":
                self._send(200, json.dumps(kb.status()).encode("utf-8"), "application/json")
            else:
                self._send(404, b"not found", "text/plain")

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0") or "0")
            body = self.rfile.read(min(n, 4096)).decode("utf-8", "replace").strip()
            if self.path == "/kb":
                try:
                    events = json.loads(body)
                except Exception:
                    self._send(400, b"bad json", "text/plain")
                    return
                ok = kb.send_kb_events(events)
                self._send(200 if ok else 503, b"ok" if ok else b"disconnected", "text/plain")
            elif self.path == "/event":
                try:
                    cmd = int(body)
                except ValueError:
                    self._send(400, b"bad event", "text/plain")
                    return
                ok = kb.send_hw_event(cmd)
                self._send(200 if ok else 503, b"ok" if ok else b"disconnected", "text/plain")
            else:
                self._send(404, b"not found", "text/plain")

    return Handler


def main():
    p = argparse.ArgumentParser(description="InkBoy live iPhone keyboard webpage")
    p.add_argument("--port", nargs="+", default=["/dev/cu.usbmodem1034301"],
                   help="One or more serial ports to drive simultaneously")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--http-port", type=int, default=8765)
    args = p.parse_args()

    kb = MultiSerialKeyboard(args.port)
    srv = ThreadingHTTPServer((args.host, args.http_port), make_handler(kb))
    print(f"InkBoy iPhone keyboard listening on http://{args.host}:{args.http_port} -> {', '.join(args.port)}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
