"""Plays gameplay clips fullscreen on the primary monitor in real time, for the host to capture (tests/live_bench.py).

Each clip is preceded and followed by a black gap, and the log records when each clip played, so per-clip numbers
can be cut out of the host and ESP logs (tests/live_report.py). Frames are dropped when behind, so a clip always
takes its real duration. The window stays on top and the cursor is parked in the corner: don't touch the PC while
it plays.

Usage: python tests/clip_player.py --log <file> [--gap 5] <clip.mp4> [<clip.mp4> ...]
The clip's name in the log is its folder's name (tests/clips/<name>/clip60s.mp4).
"""
import argparse
import ctypes
import time
from pathlib import Path

import cv2
import numpy as np


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--log", required=True)
    parser.add_argument("--gap", type=float, default=5, help="seconds of black before, between and after clips")
    parser.add_argument("clips", nargs="+")
    args = parser.parse_args()

    user32 = ctypes.windll.user32
    user32.SetProcessDPIAware()
    w, h = user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)
    win = "bitstream clip player"
    cv2.namedWindow(win, cv2.WINDOW_NORMAL)
    cv2.setWindowProperty(win, cv2.WND_PROP_FULLSCREEN, cv2.WINDOW_FULLSCREEN)
    cv2.setWindowProperty(win, cv2.WND_PROP_TOPMOST, 1)
    black = np.zeros((h, w, 3), np.uint8)

    def show(frame, wait_ms):
        user32.SetCursorPos(w - 1, h - 1)  # keep the cursor out of the picture
        cv2.imshow(win, frame)
        cv2.waitKey(wait_ms)

    def show_black(seconds):
        end = time.perf_counter() + seconds
        while time.perf_counter() < end:
            show(black, 50)

    with open(args.log, "a", encoding="utf-8", buffering=1) as log:
        show_black(args.gap)
        for path in args.clips:
            cap = cv2.VideoCapture(path)
            fps = cap.get(cv2.CAP_PROP_FPS) or 60
            n = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
            name = Path(path).parent.name
            log.write(f"START {name} {time.strftime('%H:%M:%S')} {time.time():.3f} src {fps:.2f} fps {n} frames\n")
            start = time.perf_counter()
            shown = idx = 0
            while True:
                due = int((time.perf_counter() - start) * fps)
                while idx < due:  # behind: drop frames to stay real time
                    if not cap.grab():
                        break
                    idx += 1
                ok, frame = cap.read()
                if not ok:
                    break
                idx += 1
                if frame.shape[1] != w or frame.shape[0] != h:
                    frame = cv2.resize(frame, (w, h), interpolation=cv2.INTER_AREA)
                shown += 1
                show(frame, max(1, int((start + idx / fps - time.perf_counter()) * 1000)))
            secs = time.perf_counter() - start
            log.write(f"END   {name} {time.strftime('%H:%M:%S')} {time.time():.3f} shown {shown / secs:.1f} fps over {secs:.1f} s\n")
            cap.release()
            show_black(args.gap)
    cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
