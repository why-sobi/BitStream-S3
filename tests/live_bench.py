"""Live end-to-end benchmark: the real host captures gameplay clips played fullscreen and streams them to the ESP32-S3.

For each configuration (a tag and the host arguments to test), one pass over the clips:
  1. resets the ESP over its serial port and logs its output (the stream firmware prints one line per second),
  2. starts BitStreamer-S3-Host with `-i <ip> -f <fps>` plus the configuration's arguments and logs its stats,
  3. plays the clips fullscreen (tests/clip_player.py), then stops the host.
Every log line gets a wall-clock timestamp, and tests/live_report.py cuts per-clip numbers out of them.

Without --serial (e.g. --ip 127.0.0.1) it measures the host alone: quality and frame size per setting, no ESP.

Usage:
  python tests/live_bench.py --ip <esp ip> --serial COM3 nocap="-min-q 20" fkb44="-min-q 20 -fkb 44"
  python tests/live_report.py tests/results/<run folder>

Clips: tests/clips/<name>/clip60s.mp4 (git-ignored; see tests/make_clips.py). The PC must stay untouched while
it runs: the player window is on top and the host captures the primary monitor.
"""
import argparse
import shlex
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_HOST = ROOT / "build" / "host" / "BitStreamer-S3-Host.exe"
DEFAULT_CLIPS = ["1_forza", "3_eldenring", "5_cyberpunk", "8_gow", "9_tlou2", "10_nfsheat", "11_darksouls3", "12_bloodborne",
                 "13_cyberdrive", "14_arkhamknight", "7_hollowknight", "15_lol", "16_dota2", "2_cod", "6_fortnite", "4_tekken"]


def stamp(line):
    return time.strftime("%H:%M:%S ") + line.rstrip("\r\n") + "\n"


def serial_logger(port, path, stop):
    """Resets the ESP (RTS drives EN) and logs its serial output until `stop` is set."""
    import serial  # only needed with --serial

    with serial.Serial(port, 115200, timeout=0.5) as s, open(path, "w", encoding="utf-8", buffering=1) as f:
        s.dtr = False
        s.rts = True  # EN low: reset
        time.sleep(0.2)
        s.rts = False
        while not stop.is_set():
            try:
                line = s.readline()
            except serial.SerialException as e:  # USB dropout: note it in the log rather than end the run silently
                f.write(stamp(f"[live_bench] serial error: {e}"))
                return
            if line:
                f.write(stamp(line.decode("utf-8", "replace")))


def host_logger(proc, path):
    with open(path, "w", encoding="utf-8", buffering=1) as f:
        for line in proc.stdout:
            f.write(stamp(line))


def run_config(args, tag, host_args, out):
    print(f"== {tag}: {host_args}", flush=True)
    stop = threading.Event()
    esp = None
    if args.serial:
        esp = threading.Thread(target=serial_logger, args=(args.serial, out / f"esp_{tag}.log", stop), daemon=True)
        esp.start()
        time.sleep(args.boot_wait)  # boot, decoder calibration, Wi-Fi join
    host = subprocess.Popen([str(args.host), "-i", args.ip, "-f", str(args.fps), *shlex.split(host_args)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    host_log = threading.Thread(target=host_logger, args=(host, out / f"host_{tag}.log"), daemon=True)
    host_log.start()
    try:
        time.sleep(4)  # pipeline up before the first clip
        (out / f"player_{tag}.log").write_text("")
        subprocess.run([sys.executable, str(Path(__file__).with_name("clip_player.py")), "--log", str(out / f"player_{tag}.log"),
                        "--gap", str(args.gap), *[str(args.clips / c / "clip60s.mp4") for c in args.clip_names]], check=True)
    finally:  # never leave the host or the serial port behind
        host.kill()
        host.wait()
        host_log.join(5)
        stop.set()
        if esp:
            esp.join(5)
    print(f"== {tag} done", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ip", required=True, help="ESP's IP, or 127.0.0.1 for a host-only run")
    parser.add_argument("--serial", help="ESP's serial port (e.g. COM3); omit for a host-only run")
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--host", type=Path, default=DEFAULT_HOST)
    parser.add_argument("--clips", type=Path, default=ROOT / "tests" / "clips")
    parser.add_argument("--clip-names", default=",".join(DEFAULT_CLIPS), help="folders under --clips, in play order")
    parser.add_argument("--gap", type=float, default=5)
    parser.add_argument("--boot-wait", type=float, default=14, help="seconds from ESP reset to streaming")
    parser.add_argument("--out", type=Path, help="default: tests/results/<date-time>")
    parser.add_argument("configs", nargs="+", help='tag="host args", e.g. fkb44="-min-q 20 -fkb 44"')
    args = parser.parse_args()
    args.clip_names = args.clip_names.split(",")

    missing = [c for c in args.clip_names if not (args.clips / c / "clip60s.mp4").exists()]
    if missing:
        sys.exit(f"missing clips in {args.clips}: {', '.join(missing)} (see tests/make_clips.py)")
    if not args.host.exists():
        sys.exit(f"host not built: {args.host}")
    out = args.out or ROOT / "tests" / "results" / time.strftime("%Y-%m-%d_%H%M")
    out.mkdir(parents=True, exist_ok=True)
    configs = [c.split("=", 1) for c in args.configs]
    if any(len(c) != 2 for c in configs):
        sys.exit('configs are tag="host args"')
    print(f"logs in {out}", flush=True)
    if sys.platform == "win32":  # keep the display on: when it blanks or locks after the idle timeout, capture fails
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x00000002 | 0x00000001)  # CONTINUOUS | DISPLAY | SYSTEM
    for tag, host_args in configs:
        run_config(args, tag, host_args, out)


if __name__ == "__main__":
    main()
