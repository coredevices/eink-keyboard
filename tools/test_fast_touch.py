#!/usr/bin/env python3
"""Simulate real fast single-thumb and overlapping two-thumb capacitive touches into X4 Pro via USB 0xA8.

Verifies zero dropped or doubled keys during:
  1) 12.5 taps/sec rapid single-thumb typing (35 ms tap duration, faster than a single e-ink scan)
  2) Overlapping two-thumb rollover (both finger IDs down simultaneously for 25 ms every transition)
  3) Noisy human thumb taps (+5 px low aim, +/-6 px jitter) + typos + autocorrect
  4) Rapid typing starting 50 ms after Send (right in the middle of the 590 ms top-chat refresh!)

Optionally captures a live OBS camera filmstrip so you can visually verify the physical glass.
"""

import argparse
import random
import struct
import subprocess
import sys
import threading
import time
import serial

BOT_Y0 = 400
KEY_H = 56
ROW_PITCH = 70
ROW0_Y = 120
ROW1_Y = ROW0_Y + ROW_PITCH
ROW2_Y = ROW1_Y + ROW_PITCH
ROW3_Y = ROW2_Y + ROW_PITCH

SEND_PT = (442, BOT_Y0 + 49)
CLEAR_PT = (113, BOT_Y0 + 12)


def build_key_centers():
    pts = {}
    for i, c in enumerate("qwertyuiop"):
        pts[c] = (8 + i * 47 + 21, BOT_Y0 + ROW0_Y + KEY_H // 2)
    for i, c in enumerate("asdfghjkl"):
        pts[c] = (31 + i * 47 + 21, BOT_Y0 + ROW1_Y + KEY_H // 2)
    for i, c in enumerate("zxcvbnm"):
        pts[c] = (78 + i * 47 + 21, BOT_Y0 + ROW2_Y + KEY_H // 2)
    pts[" "] = (122 + 118, BOT_Y0 + ROW3_Y + KEY_H // 2)
    pts["\r"] = (366 + 53, BOT_Y0 + ROW3_Y + KEY_H // 2)
    pts["\b"] = (414 + 29, BOT_Y0 + ROW2_Y + KEY_H // 2)
    return pts


KEY_CENTERS = build_key_centers()


def send_touch(ser, points):
    """Send 0xA8 <count> [<id> <x:le16> <y:le16>]*count into X4 Pro OS touch queue."""
    buf = bytearray([0xA8, len(points)])
    for fid, x, y in points:
        x = max(0, min(479, int(x)))
        y = max(0, min(799, int(y)))
        buf.extend(struct.pack("<BHH", fid & 0xFF, x, y))
    ser.write(buf)
    ser.flush()


def tap_point(ser, x, y, fid=0, hold_s=0.035, gap_s=0.045):
    send_touch(ser, [(fid, x, y)])
    time.sleep(hold_s)
    send_touch(ser, [])
    time.sleep(gap_s)


def type_fast_single(ser, text, hold_s=0.035, gap_s=0.045, jitter=0, y_offset=0):
    rng = random.Random(42)
    for ch in text.lower():
        x, y = KEY_CENTERS[ch]
        jx = rng.randint(-jitter, jitter) if jitter else 0
        jy = (rng.randint(-jitter, jitter) if jitter else 0) + y_offset
        tap_point(ser, x + jx, y + jy, fid=0, hold_s=hold_s, gap_s=gap_s)


def type_two_thumb_rollover(ser, text, step_s=0.045, overlap_s=0.025):
    """True overlapping two-thumb typing: thumb B lands BEFORE thumb A lifts on every key!"""
    chars = list(text.lower())
    active = None  # (fid, x, y)
    fid = 0
    for ch in chars:
        x, y = KEY_CENTERS[ch]
        nxt = (fid, x, y)
        if active is None:
            send_touch(ser, [nxt])
            time.sleep(step_s)
        else:
            # Both thumbs down simultaneously!
            send_touch(ser, [active, nxt])
            time.sleep(overlap_s)
            # Send a duplicate mid-overlap stationary/jitter sample (this used to trigger the rollover bug!)
            send_touch(ser, [(active[0], active[1] + 1, active[2]), (nxt[0], nxt[1], nxt[2] + 1)])
            time.sleep(0.010)
            # Older thumb lifts while new thumb stays down
            send_touch(ser, [nxt])
            time.sleep(max(0.015, step_s - overlap_s))
        active = nxt
        fid ^= 1
    if active is not None:
        send_touch(ser, [])
        time.sleep(0.06)


def query_state(ser, log_lines, timeout=2.0):
    start_idx = len(log_lines)
    ser.write(bytes([0xA8, 0xFF]))
    ser.flush()
    t0 = time.time()
    while time.time() - t0 < timeout:
        for line in log_lines[start_idx:]:
            if "X4_STATE|" in line:
                return line.split("X4_STATE|", 1)[1].strip()
        time.sleep(0.02)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/cu.usbmodem1034301")
    ap.add_argument("--obs-dir", default="")
    ap.add_argument("--obs-script", default="", help="Optional path to obs_shot.py helper")
    args = ap.parse_args()

    ser = serial.Serial(args.port, 115200, timeout=0.02)
    stop_flag = False
    log_lines = []
    sent_msgs = []

    def reader():
        buf = b""
        while not stop_flag:
            d = ser.read(4096)
            if d:
                buf += d
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    s = raw.decode("utf-8", "replace").strip()
                    if s:
                        log_lines.append(s)
                        if "X4_SENT|" in s:
                            sent_msgs.append(s.split("X4_SENT|", 1)[1])
                        if any(k in s for k in ("X4_SENT", "X4_STATE", "GT911_INIT", "UC8279_TOP_CHAT")):
                            print("  [DEV]", s)

    t_rd = threading.Thread(target=reader, daemon=True)
    t_rd.start()

    # Reset device for clean deterministic baseline
    ser.setDTR(False)
    ser.setRTS(True)
    time.sleep(0.1)
    ser.setRTS(False)
    time.sleep(3.2)

    obs_shots = []
    def snap(tag):
        if not args.obs_dir or not args.obs_script:
            return
        path = f"{args.obs_dir}/touch_test_{tag}.png"
        subprocess.run(["python3", args.obs_script, path],
                       check=True, stdout=subprocess.DEVNULL)
        obs_shots.append(path)

    print("=== TEST A: 12.5 taps/sec rapid single-thumb (35ms tap, mid-scan!) ===")
    t0 = time.time()
    type_fast_single(ser, "the quick brown fox", hold_s=0.035, gap_s=0.045)
    dt = time.time() - t0
    print(f"  Typed 19 chars in {dt:.2f}s ({19/dt:.1f} taps/s)")
    snap("1_mid_type")
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.04, gap_s=0.8)
    stA = query_state(ser, log_lines)
    print("  State A:", stA)

    print("=== TEST B: Overlapping two-thumb rollover (25ms simultaneous overlap every key!) ===")
    t0 = time.time()
    type_two_thumb_rollover(ser, "hello world this is fast", step_s=0.045, overlap_s=0.025)
    dt = time.time() - t0
    print(f"  Typed 24 chars with 2-thumb rollover in {dt:.2f}s ({24/dt:.1f} taps/s)")
    snap("2_rollover")
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.04, gap_s=0.8)
    stB = query_state(ser, log_lines)
    print("  State B:", stB)

    print("=== TEST C + D: Noisy human thumb typos + typing IMMEDIATELY during 590ms Send refresh! ===")
    type_fast_single(ser, "hwllo teh keybaord works awesmoe", hold_s=0.035, gap_s=0.045, jitter=6, y_offset=5)
    # Tap Send and wait ONLY 50ms before starting Test D right in the middle of top-chat refresh!
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.035, gap_s=0.050)
    type_fast_single(ser, "im typing during refresh", hold_s=0.035, gap_s=0.045)
    time.sleep(0.5)
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.04, gap_s=0.9)

    print("=== TEST E + F: Bayesian spatial fat-finger + bigrams + missed-space / space-slip ===")
    type_fast_single(ser, "i can type on this and see gkw fadt", hold_s=0.035, gap_s=0.045, jitter=5, y_offset=5)
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.04, gap_s=0.9)
    type_fast_single(ser, "yiu can type fkr real thisbworks seehow", hold_s=0.035, gap_s=0.045, jitter=4, y_offset=5)
    tap_point(ser, *SEND_PT, fid=0, hold_s=0.04, gap_s=1.2)
    # Leave a live word in the composer so OBS also verifies crisp composer text + QuickType pill!
    type_fast_single(ser, "see gkw", hold_s=0.04, gap_s=0.05)
    time.sleep(1.0)
    stD = query_state(ser, log_lines)
    print("  State Final:", stD)
    snap("3_final")

    stop_flag = True
    t_rd.join(timeout=0.5)
    ser.close()

    expected = [
        "side=L|msg=Tap below to type! Press send to chat.",
        "side=R|msg=The quick brown fox",
        "side=L|msg=Hello world this is fast",
        "side=R|msg=Hello the keyboard works awesome",
        "side=L|msg=I'm typing during refresh",
        "side=R|msg=I can type on this and see how fast",
        "side=L|msg=You can type for real this works see how",
    ]
    print("\n=== VERIFICATION SUMMARY ===")
    for i, exp in enumerate(expected):
        got = sent_msgs[i] if i < len(sent_msgs) else "<MISSING>"
        ok = "PASS" if got == exp else "FAIL"
        print(f"  [{ok}] #{i}: got={got!r}  expect={exp!r}")
    assert sent_msgs == expected, f"Mismatch!\nGOT: {sent_msgs}\nEXP: {expected}"
    assert stD and "drop=0" in stD, f"Touch queue dropped frames: {stD}"
    print("ALL 6 FAST REAL-TOUCH + BAYESIAN FAT-FINGER TESTS PASSED WITH 0 DROPPED KEYS!")


if __name__ == "__main__":
    main()
