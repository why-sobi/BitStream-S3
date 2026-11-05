"""Per-clip numbers from a tests/live_bench.py run: host side always, ESP side when its log exists.

Cuts each clip's window out of the host's and the ESP's once-a-second stats (skipping the first seconds, while
rate control settles), then prints one table per configuration and a summary over a set of clips.

Usage: python tests/live_report.py <run folder> [--skip 3] [--summary 1_forza,3_eldenring,8_gow,9_tlou2,10_nfsheat] [--csv]

Columns:
  host fps / Mbps   frames sent and bitrate (wire: JPEG + headers + parity)
  wire / JPEG KB    average frame size on the wire, and the JPEG the ESP decodes
  Q (min-max)       average JPEG quality, lowest and highest second
  send ms           host send time per frame, average / worst (pacing alone is ~half the frame interval)
  dec fps / p10     frames the ESP decoded, average and 10th-percentile second
  dec ms            decode time per frame;   skip/s  complete frames the ESP dropped for a newer one
  lost / chunks     frames lost (incomplete) / chunks missing;   gap ms  median of the longest packet gap per second
"""
import argparse
import re
import statistics as st
from pathlib import Path

HOST = re.compile(r"^(\d\d:\d\d:\d\d) \[Host\]\s+([\d.]+) fps \|\s+([\d.]+) Mbps \|\s+([\d.]+) KB/frame \(JPEG\s+([\d.]+)\) \| "
                  r"Q\s*(\d+) \(\s*(\d+)-(\d+)\s*\).*?send\s+([\d.]+)/\s*([\d.]+)")
ESP = re.compile(r"^(\d\d:\d\d:\d\d) \[stream\] \S+\s+([\d.]+) Mbps \| rx\s+(\d+) fps, decoded\s+(\d+) fps,\s+([\d.]+) ms, split\s+\d+ \| "
                 r"repaired\s+(\d+), lost (\d+), skipped (\d+) \| CPU[^|]*\| chunks lost (\d+), burst \d+, gap ([\d.]+) ms")
SUMMARY = "1_forza,3_eldenring,8_gow,9_tlou2,10_nfsheat"  # the single-player clips


def secs(hms):
    h, m, s = map(int, hms.split(":"))
    return h * 3600 + m * 60 + s


def rows(path, rx):
    if not path.exists():
        return []
    return [(secs(m[1]), [float(x) for x in m.groups()[1:]]) for m in map(rx.match, open(path, encoding="utf-8", errors="replace")) if m]


def clips(path):
    out = []
    for line in open(path, encoding="utf-8"):
        p = line.split()
        if p and p[0] == "START":
            out.append({"name": p[1], "start": secs(p[2])})
        elif p and p[0] == "END" and out:
            out[-1]["end"] = secs(p[2])
    return [c for c in out if "end" in c]


def clip_stats(clip, host, esp, skip):
    win = lambda rs: [v for t, v in rs if clip["start"] + skip <= t <= clip["end"]]
    h, e = win(host), win(esp)
    if not h:
        return None
    m = st.mean
    r = {"host_fps": m(v[0] for v in h), "mbps": m(v[1] for v in h), "wire_kb": m(v[2] for v in h), "jpeg_kb": m(v[3] for v in h),
         "q": m(v[4] for v in h), "q_min": min(v[5] for v in h), "q_max": max(v[6] for v in h),
         "send_ms": m(v[7] for v in h), "send_max": max(v[8] for v in h)}
    if e:
        dec = sorted(v[2] for v in e)
        r |= {"rx_fps": m(v[1] for v in e), "dec_fps": m(dec), "dec_p10": dec[len(dec) // 10], "dec_ms": m(v[3] for v in e),
              "skip": m(v[6] for v in e), "lost": sum(v[5] for v in e), "chunks_lost": sum(v[7] for v in e),
              "repaired": sum(v[4] for v in e), "gap_ms": st.median(v[8] for v in e)}
    return r


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("run", type=Path)
    parser.add_argument("--skip", type=int, default=3, help="seconds ignored at the start of each clip")
    parser.add_argument("--summary", default=SUMMARY, help="clips averaged in the summary")
    parser.add_argument("--csv", action="store_true")
    args = parser.parse_args()

    tags = sorted((p.stem[len("player_"):] for p in args.run.glob("player_*.log")), key=lambda t: (args.run / f"player_{t}.log").stat().st_mtime)
    results = {}
    if args.csv:
        print("config,clip,host_fps,mbps,wire_kb,jpeg_kb,q,q_min,q_max,send_ms,send_max,rx_fps,dec_fps,dec_p10,dec_ms,skip,lost,chunks_lost,repaired,gap_ms")
    for tag in tags:
        host, esp = rows(args.run / f"host_{tag}.log", HOST), rows(args.run / f"esp_{tag}.log", ESP)
        results[tag] = {}
        if not args.csv:
            print(f"\n=== {tag}" + ("" if esp else "  (no ESP log: host only)"))
            print(f"{'clip':13s} | host fps  Mbps wire/JPEG KB  Q (min-max)  send ms     | dec fps  p10 dec ms skip/s | lost chunks gap ms")
        for c in clips(args.run / f"player_{tag}.log"):
            r = clip_stats(c, host, esp, args.skip)
            if not r:
                continue
            results[tag][c["name"]] = r
            if args.csv:
                keys = ["host_fps", "mbps", "wire_kb", "jpeg_kb", "q", "q_min", "q_max", "send_ms", "send_max", "rx_fps", "dec_fps",
                        "dec_p10", "dec_ms", "skip", "lost", "chunks_lost", "repaired", "gap_ms"]
                print(",".join([tag, c["name"]] + [f"{r[k]:.2f}" if k in r else "" for k in keys]))
                continue
            line = (f"{c['name']:13s} | {r['host_fps']:8.1f} {r['mbps']:5.2f} {r['wire_kb']:5.1f}/{r['jpeg_kb']:5.1f}  "
                    f"{r['q']:3.0f} ({r['q_min']:2.0f}-{r['q_max']:2.0f})  {r['send_ms']:5.1f}/{r['send_max']:6.1f} | ")
            if "dec_fps" in r:
                line += (f"{r['dec_fps']:7.1f} {r['dec_p10']:4.0f} {r['dec_ms']:6.1f} {r['skip']:6.2f} | "
                         f"{r['lost']:4.0f} {r['chunks_lost']:6.0f} {r['gap_ms']:6.1f}")
            print(line)

    if args.csv:
        return
    names = args.summary.split(",")
    print(f"\n=== summary over {', '.join(names)}")
    print(f"{'config':12s} | clips   Q  JPEG KB | dec fps skip/s dec ms | lost")
    for tag, by in results.items():
        rs = [by[n] for n in names if n in by]
        if not rs:
            continue
        m = lambda k: st.mean(r[k] for r in rs)
        line = f"{tag:12s} | {len(rs):5d} {m('q'):3.0f} {m('jpeg_kb'):8.1f} | "
        if all("dec_fps" in r for r in rs):
            line += f"{m('dec_fps'):7.1f} {m('skip'):6.2f} {m('dec_ms'):6.1f} | {sum(r['lost'] for r in rs):4.0f}"
        else:
            line += "  (no ESP data for all clips)"
        print(line)


if __name__ == "__main__":
    main()
