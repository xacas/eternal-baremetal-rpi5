#!/usr/bin/env python3
"""
Boot eternal-baremetal-rpi5 via Circle's RPi 5 bench sequence, automatically
upload capsules/vmlinux.bootimage.xz over high-speed UART if not yet cached on
the Raspberry Pi 5's FAT32 SD card, and observe/capture UART + HDMI output.
"""
from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path

import serial

THIS_DIR = Path(__file__).resolve().parent
PROJECT_DIR = THIS_DIR.parent
CIRCLE_DIR = (PROJECT_DIR.parent / "circle").resolve()
BENCH_DIR = CIRCLE_DIR / "tools" / "rpi5_bench"
sys.path.insert(0, str(BENCH_DIR))

import rpi5_bench as bench  # type: ignore


def upload_xz_over_uart(
    uart_port: str,
    xz_data: bytes,
    candidate_bauds: list[int],
    chunk_size: int = 32768,
) -> None:
    total_size = len(xz_data)
    total_crc = zlib.crc32(xz_data) & 0xFFFFFFFF

    for idx, baud in enumerate(candidate_bauds):
        print(f"[upload] Negotiating UART upload at {baud} baud ({total_size} bytes, CRC32=0x{total_crc:08x})...")
        with serial.Serial(uart_port, 115200, timeout=0.3) as ser:
            if idx > 0:
                ready_deadline = time.monotonic() + 6.0
                rbuf = bytearray()
                while time.monotonic() < ready_deadline:
                    b = ser.read(256)
                    if b:
                        rbuf.extend(b)
                        if b"CAPSULE_UPLOAD_READY" in rbuf:
                            break
            cmd = f"UPLOAD_XZ {baud} {total_size} {total_crc:08x}\n".encode("ascii")
            ser.write(cmd)
            ser.flush()

            ack_deadline = time.monotonic() + 2.5
            ack_buf = bytearray()
            got_ack = False
            while time.monotonic() < ack_deadline:
                b = ser.read(256)
                if b:
                    ack_buf.extend(b)
                    if b"ACK_BAUD" in ack_buf:
                        got_ack = True
                        break
            if not got_ack:
                print(f"[upload] Did not receive ACK_BAUD at 115200 (buf={ack_buf!r}); retrying...")
                continue

        time.sleep(0.05)

        with serial.Serial(uart_port, baud, timeout=0.5) as hser:
            hser.reset_input_buffer()
            hser.write(b"PING55AA")
            hser.flush()

            pong = hser.read(8)
            if pong != b"PONG55AA":
                print(f"[upload] Baud {baud} ping failed (got {pong!r}); falling back to lower baud...")
                time.sleep(1.3)
                continue

            print(f"[upload] Link established at {baud} baud! Streaming {total_size / (1024*1024):.2f} MiB...")
            t0 = time.monotonic()
            offset = 0
            retries = 0
            last_report = t0

            while offset < total_size:
                chunk = xz_data[offset : offset + chunk_size]
                chunk_crc = zlib.crc32(chunk) & 0xFFFFFFFF
                hdr = struct.pack("<4sIII", b"CHNK", offset, len(chunk), chunk_crc)
                hser.write(hdr)
                hser.write(chunk)
                hser.flush()

                resp = hser.read(1)
                if resp == b"A":
                    offset += len(chunk)
                    now = time.monotonic()
                    if now - last_report >= 3.0 or offset == total_size:
                        elapsed = max(now - t0, 0.001)
                        rate_kb = (offset / 1024.0) / elapsed
                        pct = (offset * 100.0) / total_size
                        print(
                            f"[upload] {pct:5.1f}% ({offset // 1024}/{total_size // 1024} KiB, "
                            f"{rate_kb:.1f} KiB/s, retries={retries})"
                        )
                        last_report = now
                else:
                    retries += 1
                    print(f"[upload] Chunk at offset {offset} got {resp!r}; retransmitting (retry #{retries})...")
                    time.sleep(0.03)
                    hser.reset_input_buffer()
                    if retries > 40:
                        raise RuntimeError("Too many chunk retries during UART upload")

            final = hser.read(1)
            if final != b"D":
                raise RuntimeError(f"Expected final 'D' ACK after full CRC32 check, got {final!r}")

            elapsed = time.monotonic() - t0
            print(f"[upload] Transfer verified & completed in {elapsed:.1f}s ({(total_size/1024)/elapsed:.1f} KiB/s)!")
            return

    raise RuntimeError("All candidate baudrates failed handshake")


def main() -> int:
    ap = argparse.ArgumentParser(description="Build, flash, provision capsule if needed, and verify Eternal on RPi 5")
    ap.add_argument(
        "--xz",
        default=str(PROJECT_DIR.parent / "eternal" / "capsules" / "vmlinux.bootimage.xz"),
        help="Path to vmlinux.bootimage.xz",
    )
    ap.add_argument("--observe-sec", type=float, default=35.0, help="Post-load observation seconds")
    ap.add_argument("--send-cmd", default="", help="Optional shell command to inject over UART after observe-sec")
    ap.add_argument("--post-cmd-sec", type=float, default=10.0, help="Seconds to observe after --send-cmd")
    ap.add_argument("--out-dir", default="/tmp/rpi5_bench")
    args = ap.parse_args()

    uart = bench.discover_uart_port()
    power = bench.discover_power_port()
    hdmi = bench.discover_hdmi_device()
    assert uart and power and hdmi, f"Missing bench device: uart={uart} power={power} hdmi={hdmi}"

    print(f"[bench] Building build/kernel_2712.hex in {PROJECT_DIR} ...")
    subprocess.run(["make", "-C", str(PROJECT_DIR), "-j4"], check=True)
    hex_path = PROJECT_DIR / "build" / "kernel_2712.hex"
    if not hex_path.exists():
        raise FileNotFoundError(f"Expected built hex image at {hex_path}")
    xz_path = Path(args.xz).resolve()
    xz_data = xz_path.read_bytes()

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    live_jpg = out_dir / "_live_stream.jpg"
    final_jpg = out_dir / "hdmi_latest.jpg"
    app_log_path = out_dir / "app_uart.log"

    streamer = bench.HdmiStreamer(hdmi, max_sec=600.0, live_jpg=live_jpg)
    try:
        ready = streamer.start(settle_sec=1.2)
        print(f"[bench] HDMI stream active ({ready})")

        ser = serial.Serial(uart, 115200, timeout=0.2)
        ser.reset_input_buffer()

        def _cycle() -> None:
            time.sleep(0.2)
            res = bench.run_power_cmd(power, "cycle")
            print(f"[bench] power_ctl: {res}")

        t = threading.Thread(target=_cycle, daemon=True)
        t.start()

        boot_buf = bytearray()
        got_ihex = False
        deadline = time.monotonic() + 18.0
        while time.monotonic() < deadline:
            chunk = ser.read(4096)
            if chunk:
                boot_buf.extend(chunk)
                if b"IHEX-F" in boot_buf or b"IHEX\r\n" in boot_buf:
                    got_ihex = True
                    break
        t.join(timeout=5.0)
        ser.close()

        if not got_ihex:
            raise RuntimeError("Bootloader IHEX-F not detected")

        print(f"[bench] Flashing {hex_path} ...")
        subprocess.run(
            [str(bench.CFLASHY), uart, "--flashBaud:115200", "--userBaud:115200", str(hex_path)],
            check=True,
        )

        # Monitor initial startup to see whether capsule is already on SD or needs UART upload
        app_buf = bytearray()
        needs_upload = False
        with serial.Serial(uart, 115200, timeout=0.2) as app_ser:
            detect_deadline = time.monotonic() + 12.0
            while time.monotonic() < detect_deadline:
                chunk = app_ser.read(4096)
                if chunk:
                    app_buf.extend(chunk)
                    sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                    sys.stdout.flush()
                    if b"CAPSULE_UPLOAD_READY" in app_buf:
                        needs_upload = True
                        break
                    if b"Starting Eternal Subleq+ VM" in app_buf:
                        break

        if needs_upload:
            print("\n[upload] SD card does not have capsule yet; uploading vmlinux.bootimage.xz now...")
            upload_xz_over_uart(
                uart_port=uart,
                xz_data=xz_data,
                candidate_bauds=[2000000, 1000000, 921600, 460800],
            )

        print(f"\n[bench] Observing Eternal VM for {args.observe_sec:.1f}s ...")
        with serial.Serial(uart, 115200, timeout=0.2) as app_ser:
            obs_deadline = time.monotonic() + args.observe_sec
            while time.monotonic() < obs_deadline:
                chunk = app_ser.read(4096)
                if chunk:
                    app_buf.extend(chunk)
                    sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                    sys.stdout.flush()

            if args.send_cmd:
                cmd_bytes = (args.send_cmd + "\n").encode("ascii")
                print(f"\n[bench] Injecting command over UART: {args.send_cmd!r}")
                for ch in cmd_bytes:
                    app_ser.write(bytes([ch]))
                    app_ser.flush()
                    time.sleep(0.04)

                cmd_deadline = time.monotonic() + args.post_cmd_sec
                while time.monotonic() < cmd_deadline:
                    chunk = app_ser.read(4096)
                    if chunk:
                        app_buf.extend(chunk)
                        sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                        sys.stdout.flush()

        app_log_path.write_bytes(app_buf)
        if live_jpg.exists():
            shutil.copy2(live_jpg, final_jpg)
            print(f"\n[bench] Saved HDMI screenshot -> {final_jpg} ({final_jpg.stat().st_size} bytes)")
        return 0
    finally:
        streamer.stop()


if __name__ == "__main__":
    sys.exit(main())
