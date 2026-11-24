"""Rebuilds the gameplay clips tests/live_bench.py plays: a 60 s section of a YouTube gameplay video per game,
scaled to the monitor's resolution so the player shows it 1:1.

Needs yt-dlp and ffmpeg (not in requirements.txt: `pip install yt-dlp imageio-ffmpeg`). Writes
tests/clips/<name>/clip60s.mp4 (git-ignored) and source.txt. Clips are cut from 3 s into a 70 s download
(keyframe slop at the cut), H.264 CRF 16, no audio.

The clips used in docs/benchmarks_*.md (2026-11-02 to 2026-11-06) were picked by eye for continuous gameplay (no
menus or cutscenes); where their start wasn't recorded, START is None and a start must be given with
--start name=seconds after checking the video.

Usage: python tests/make_clips.py [--size 1366x768] [--start 8_gow=600] [names...]
"""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path

CLIPS_DIR = Path(__file__).resolve().parent / "clips"

# name: (video, start in seconds or None if not recorded, note)
CLIPS = {
    "1_forza":        ("https://www.youtube.com/watch?v=pYJxLSrDXD0", 900, "Forza Horizon 5, driving"),
    "2_cod":          ("https://www.youtube.com/watch?v=erpnLa1JcTk", 120, "CoD Black Ops 6, multiplayer"),
    "3_eldenring":    ("https://www.youtube.com/watch?v=aRB06pMwbwE", 420, "Elden Ring, Limgrave"),
    "4_tekken":       ("https://www.youtube.com/watch?v=OxeOAREtF2s", 120, "Tekken 8, ranked match (start reconstructed)"),
    "5_cyberpunk":    ("https://www.youtube.com/watch?v=hA55WshsKvg", 2700, "Cyberpunk 2077, dark interior"),
    "6_fortnite":     ("https://www.youtube.com/watch?v=KJZXCBV5ln4", 480, "Fortnite"),
    "7_hollowknight": ("https://www.youtube.com/watch?v=G1atkq4C1KU", 900, "Hollow Knight, 2D"),
    "8_gow":          ("https://www.youtube.com/watch?v=tgLq615VMC0", None, "God of War Ragnarok"),
    "9_tlou2":        ("https://www.youtube.com/watch?v=qCV4ivXi190", None, "The Last of Us Part II (30 fps source)"),
    "10_nfsheat":     ("https://www.youtube.com/watch?v=B9-7U5vD7-4", 3300, "Need for Speed Heat, driving"),
    "11_darksouls3":  ("https://www.youtube.com/watch?v=GZwioBJ3-lk", 3600, "Dark Souls 3"),
    "12_bloodborne":  ("https://www.youtube.com/watch?v=zEHwAaJOWXI", 1500, "Bloodborne, Yharnam streets"),
    "13_cyberdrive":  ("https://www.youtube.com/watch?v=_KhNS46VK8M", 600, "Cyberpunk 2077, driving through Night City at night, no HUD"),
    "14_arkhamknight": ("https://www.youtube.com/watch?v=TOJGn88cyVc", 120, "Batman: Arkham Knight, Batmobile in rainy Gotham at night, no HUD"),
    "15_lol":         ("https://www.youtube.com/watch?v=WjCM1CHug3k", 600, "League of Legends, ARAM (MOBA: small units, effects, dense HUD; shop open ~20-25 s, dead ~36-45 s)"),
    "16_dota2":       ("https://www.youtube.com/watch?v=pIqINYWDLwc", 300, "Dota 2, competitive match (MOBA; mostly still camera, little motion ~20-33 s)"),
}


def ffmpeg():
    exe = shutil.which("ffmpeg")
    if exe:
        return exe
    try:
        import imageio_ffmpeg
        return imageio_ffmpeg.get_ffmpeg_exe()
    except ImportError:
        sys.exit("ffmpeg not found: install it or `pip install imageio-ffmpeg`")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", default="1366x768", help="the primary monitor's resolution")
    parser.add_argument("--start", action="append", default=[], help="name=seconds, overrides or fills in a start")
    parser.add_argument("names", nargs="*", help="default: all")
    args = parser.parse_args()
    try:  # run as a module of this Python, so it works from a venv without it being on PATH
        import yt_dlp  # noqa: F401
    except ImportError:
        sys.exit("yt-dlp not found: `pip install yt-dlp`")
    starts = {k: int(v) for k, v in (s.split("=", 1) for s in args.start)}
    w, h = args.size.split("x")
    ff = ffmpeg()

    for name in args.names or CLIPS:
        url, start, note = CLIPS[name]
        start = starts.get(name, start)
        if start is None:
            print(f"{name}: start not recorded, give one with --start {name}=<seconds>")
            continue
        out = CLIPS_DIR / name
        out.mkdir(parents=True, exist_ok=True)
        raw = out / "clip.mp4"
        # sequential on purpose: parallel section downloads failed; avc1 so ffmpeg decodes it quickly
        subprocess.run([sys.executable, "-m", "yt_dlp", "-q", "--ffmpeg-location", ff, "-f", "bv*[height<=1080][vcodec^=avc1]", "--download-sections", f"*{start}-{start + 70}",
                        "-o", str(out / "clip.%(ext)s"), "--force-overwrites", url], check=True, stdin=subprocess.DEVNULL)
        subprocess.run([ff, "-nostdin", "-v", "error", "-y", "-ss", "3", "-t", "60", "-i", str(raw),
                        "-vf", f"scale={w}:{h}:flags=lanczos", "-c:v", "libx264", "-preset", "veryfast", "-crf", "16", "-an",
                        str(out / "clip60s.mp4")], check=True)
        (out / "source.txt").write_text(f"{note} | {url} | start {start} s\n", encoding="utf-8")
        print(f"{name}: {(out / 'clip60s.mp4').stat().st_size // 1048576} MB")


if __name__ == "__main__":
    main()
