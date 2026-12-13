#!/usr/bin/env python3
"""Local web gamepad for InkBoy over ESP32-S3 USB-Serial/JTAG."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import re
import threading
import time

import serial

HTML = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>InkBoy Gamepad — Big2Small</title>
<style>
  :root {
    --bg: #15171a;
    --card: #21252b;
    --ink: #eceff4;
    --muted: #9aa3b2;
    --accent: #a3be8c;
    --btn: #323842;
    --btn-active: #ebcb8b;
    --btn-active-ink: #15171a;
    --ab: #bf616a;
  }
  * { box-sizing: border-box; user-select: none; -webkit-user-select: none; }
  body {
    margin: 0; min-height: 100vh; display: flex; flex-direction: column;
    align-items: center; justify-content: center; gap: 16px;
    background: var(--bg); color: var(--ink);
    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", system-ui, sans-serif;
    padding: 20px;
  }
  .shell {
    width: min(560px, 100%); background: var(--card); border-radius: 20px;
    padding: 22px 24px 24px; box-shadow: 0 18px 50px rgba(0,0,0,.45);
    border: 1px solid #2f3540;
  }
  .top {
    display: flex; align-items: center; justify-content: space-between;
    gap: 12px; margin-bottom: 18px;
  }
  h1 { margin: 0; font-size: 18px; letter-spacing: .06em; }
  .pill {
    font-size: 12px; padding: 4px 10px; border-radius: 999px;
    background: #2b313a; color: var(--muted); font-family: ui-monospace, monospace;
  }
  .pill.ok { background: rgba(163,190,140,.18); color: var(--accent); }
  .pill.err { background: rgba(191,97,106,.22); color: #f08c95; }
  .pad {
    display: flex; align-items: center; justify-content: space-between;
    gap: 20px; margin: 12px 0 20px;
  }
  .dpad {
    display: grid; grid-template-columns: repeat(3, 56px); grid-template-rows: repeat(3, 56px);
    gap: 4px;
  }
  .dpad .mid { background: #262b33; border-radius: 8px; }
  button.ctrl {
    border: 0; border-radius: 12px; background: var(--btn); color: var(--ink);
    font-weight: 700; font-size: 15px; cursor: pointer;
    box-shadow: 0 4px 0 #14171c; transition: transform .04s, background .05s;
    display: flex; flex-direction: column; align-items: center; justify-content: center;
    touch-action: none;
  }
  button.ctrl small { font-size: 10px; font-weight: 500; opacity: .7; margin-top: 2px; }
  button.ctrl.active {
    background: var(--btn-active) !important; color: var(--btn-active-ink) !important;
    transform: translateY(3px); box-shadow: 0 1px 0 #14171c;
  }
  .ab { display: flex; gap: 16px; align-items: center; }
  .ab button.ctrl {
    width: 72px; height: 72px; border-radius: 50%; background: var(--ab); font-size: 18px;
  }
  .ab button[data-bit="2"] { margin-top: 26px; }
  .ab button[data-bit="1"] { margin-bottom: 26px; }
  .meta {
    display: flex; justify-content: center; gap: 14px; margin-bottom: 18px;
  }
  .meta button.ctrl {
    height: 38px; padding: 0 18px; border-radius: 999px; font-size: 12px;
    letter-spacing: .06em;
  }
  .meta button.menu-btn { background: #3b4454; }
  .keys {
    font-size: 12px; color: var(--muted); line-height: 1.7;
    background: #1a1d22; border-radius: 10px; padding: 10px 14px;
    font-family: ui-monospace, monospace;
  }
  .keys b { color: var(--ink); }
  .log {
    margin-top: 10px; font-size: 11px; color: var(--muted);
    font-family: ui-monospace, monospace; white-space: nowrap;
    overflow: hidden; text-overflow: ellipsis;
  }
</style>
</head>
<body>
<div class="shell">
  <div class="top">
    <h1>INKBOY — BIG2SMALL</h1>
    <span id="status" class="pill">CONNECTING...</span>
  </div>

  <div class="pad">
    <div class="dpad">
      <div></div>
      <button class="ctrl" data-bit="64">▲<small>W / ↑</small></button>
      <div></div>
      <button class="ctrl" data-bit="32">◀<small>A / ←</small></button>
      <div class="mid"></div>
      <button class="ctrl" data-bit="16">▶<small>D / →</small></button>
      <div></div>
      <button class="ctrl" data-bit="128">▼<small>S / ↓</small></button>
      <div></div>
    </div>

    <div class="ab">
      <button class="ctrl" data-bit="2">B<small>X / J</small></button>
      <button class="ctrl" data-bit="1">A<small>Z / K</small></button>
    </div>
  </div>

  <div class="meta">
    <button class="ctrl" data-bit="4">SELECT <small>Shift</small></button>
    <button class="ctrl" data-bit="8">START <small>Enter</small></button>
    <button class="ctrl menu-btn" id="menuBtn">HOME / BACK <small>Esc</small></button>
  </div>

  <div class="keys">
    <b>Move:</b> Arrows or WASD &nbsp;|&nbsp;
    <b>A:</b> Z / K / Space &nbsp;|&nbsp;
    <b>B:</b> X / J<br>
    <b>Start:</b> Enter &nbsp;|&nbsp;
    <b>Select:</b> Shift / Backspace &nbsp;|&nbsp;
    <b>Home / Menu / Back:</b> Esc
  </div>
  <div id="log" class="log">Ready. Focus this window and press keys.</div>
</div>

<script>
const KEY_MAP = {
  ArrowUp: 64, KeyW: 64,
  ArrowDown: 128, KeyS: 128,
  ArrowLeft: 32, KeyA: 32,
  ArrowRight: 16, KeyD: 16,
  KeyZ: 1, KeyK: 1, Space: 1,
  KeyX: 2, KeyJ: 2,
  ShiftLeft: 4, ShiftRight: 4, Backspace: 4,
  Enter: 8,
};

const heldKeys = new Set();
const heldPointers = new Map();
let lastSentMask = -1;
let sending = false;
let dirty = false;

function currentMask() {
  let mask = 0;
  for (const code of heldKeys) mask |= KEY_MAP[code] || 0;
  for (const bit of heldPointers.values()) mask |= bit;
  return mask;
}

function renderButtons(mask) {
  for (const el of document.querySelectorAll('button[data-bit]')) {
    const bit = Number(el.dataset.bit);
    el.classList.toggle('active', (mask & bit) !== 0);
  }
}

async function flushMask() {
  const mask = currentMask();
  renderButtons(mask);
  if (mask === lastSentMask) return;
  if (sending) { dirty = true; return; }
  sending = true;
  try {
    do {
      dirty = false;
      const target = currentMask();
      renderButtons(target);
      if (target === lastSentMask) break;
      lastSentMask = target;
      await fetch('/mask', { method: 'POST', body: String(target) });
    } while (dirty);
  } catch (e) {
    lastSentMask = -1;
  } finally {
    sending = false;
  }
}

async function sendEvent(cmd) {
  const btn = document.getElementById('menuBtn');
  btn.classList.add('active');
  setTimeout(() => btn.classList.remove('active'), 120);
  try {
    await fetch('/event', { method: 'POST', body: String(cmd) });
  } catch (e) {}
}

window.addEventListener('keydown', (e) => {
  if (e.code === 'Escape') {
    e.preventDefault();
    if (!e.repeat) sendEvent(1);
    return;
  }
  if (KEY_MAP[e.code]) {
    e.preventDefault();
    if (!heldKeys.has(e.code)) {
      heldKeys.add(e.code);
      flushMask();
    }
  }
});

window.addEventListener('keyup', (e) => {
  if (KEY_MAP[e.code]) {
    e.preventDefault();
    if (heldKeys.delete(e.code)) flushMask();
  }
});

function releaseAll() {
  if (heldKeys.size || heldPointers.size) {
    heldKeys.clear();
    heldPointers.clear();
    flushMask();
  }
}
window.addEventListener('blur', releaseAll);
document.addEventListener('visibilitychange', () => { if (document.hidden) releaseAll(); });

for (const el of document.querySelectorAll('button[data-bit]')) {
  const bit = Number(el.dataset.bit);
  el.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    el.setPointerCapture(e.pointerId);
    heldPointers.set(e.pointerId, bit);
    flushMask();
  });
  const end = (e) => {
    if (heldPointers.delete(e.pointerId)) flushMask();
  };
  el.addEventListener('pointerup', end);
  el.addEventListener('pointercancel', end);
}

document.getElementById('menuBtn').addEventListener('click', () => sendEvent(1));

async function pollStatus() {
  try {
    const r = await fetch('/status');
    const s = await r.json();
    const pill = document.getElementById('status');
    pill.className = 'pill ' + (s.connected ? 'ok' : 'err');
    pill.textContent = s.connected ? `USB OK · mask 0x${s.mask.toString(16).padStart(2,'0')}` : 'USB DISCONNECTED';
    if (s.last_line) document.getElementById('log').textContent = s.last_line;
  } catch (e) {
    const pill = document.getElementById('status');
    pill.className = 'pill err';
    pill.textContent = 'SERVER OFFLINE';
  }
}
pollStatus();
setInterval(pollStatus, 1000);
</script>
</body>
</html>
"""


class SerialGamepad:
    def __init__(self, port: str, baud: int = 115200):
        self.port = port
        self.baud = baud
        self.lock = threading.Lock()
        self.ser = None
        self.connected = False
        self.mask = 0
        self.last_line = ""
        self.last_menu = ""
        self._stop = False
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def _open(self):
        try:
            # Open without toggling DTR/RTS so the running ESP32-S3 does not reset.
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
                    if line:
                        with self.lock:
                            if any(k in line for k in ("PLAYER_MENU,", "WEB_GAMEPAD", "PLAYER_DEMO_READY", "PLAYER_SESSION_END", "PLAYER_GRAY_SCAN")):
                                self.last_line = line
                            if "PLAYER_MENU," in line:
                                self.last_menu = line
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

    def send_mask(self, mask: int) -> bool:
        mask &= 0xFF
        with self.lock:
            self.mask = mask
            if not self.ser:
                return False
            try:
                self.ser.write(bytes((0xA5, mask)))
                self.ser.flush()
                return True
            except Exception:
                self.connected = False
                return False

    def send_event(self, cmd: int) -> bool:
        cmd &= 0xFF
        with self.lock:
            if not self.ser:
                return False
            try:
                self.ser.write(bytes((0xA6, cmd)))
                self.ser.flush()
                return True
            except Exception:
                self.connected = False
                return False

    def status(self):
        with self.lock:
            return {
                "connected": self.connected,
                "port": self.port,
                "mask": self.mask,
                "last_menu": self.last_menu,
                "last_line": self.last_line,
            }


def make_handler(pad: SerialGamepad):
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
                self._send(200, json.dumps(pad.status()).encode("utf-8"), "application/json")
            else:
                self._send(404, b"not found", "text/plain")

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0") or "0")
            body = self.rfile.read(min(n, 64)).decode("utf-8", "replace").strip()
            if self.path == "/mask":
                try:
                    val = int(body)
                except ValueError:
                    self._send(400, b"bad mask", "text/plain")
                    return
                ok = pad.send_mask(val)
                self._send(200 if ok else 503, b"ok" if ok else b"disconnected", "text/plain")
            elif self.path == "/event":
                try:
                    val = int(body)
                except ValueError:
                    self._send(400, b"bad event", "text/plain")
                    return
                ok = pad.send_event(val)
                self._send(200 if ok else 503, b"ok" if ok else b"disconnected", "text/plain")
            else:
                self._send(404, b"not found", "text/plain")

    return Handler


def main():
    p = argparse.ArgumentParser(description="InkBoy local web gamepad")
    p.add_argument("--port", default="/dev/cu.usbmodem1034301")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--http-port", type=int, default=8765)
    args = p.parse_args()

    pad = SerialGamepad(args.port)
    srv = ThreadingHTTPServer((args.host, args.http_port), make_handler(pad))
    print(f"InkBoy web gamepad listening on http://{args.host}:{args.http_port} -> {args.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
