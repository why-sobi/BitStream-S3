# Benchmarks: host and network

What the PC side and the network techniques achieve. Back to the [README](../README.md); ESP32-S3 decode numbers are in [benchmarks_esp32s3.md](benchmarks_esp32s3.md).

All numbers come from **one PC (Intel iGPU, 1366x768 monitor) streaming to itself over loopback**, with link conditions simulated by `tests/netsim.py`. Unless noted, the content is a synthetic animation of moving coloured shapes: busy, hard-edged, a near-worst case for JPEG.

## Host pipeline cost (per frame, 800x480)

| Stage | Typical time |
|---|---|
| Capture + GPU scale | 0.3-2.8 ms |
| GPU JPEG encode (Intel oneVPL) | 3-5 ms |
| Send | half the frame interval, by design (pacing) |

## What each network technique buys

| Technique | Test | Without | With |
|---|---|---|---|
| **Duplicate-frame skip** | mostly static desktop, 60 FPS cap | ~32 Mbps | **~3.5 Mbps** |
| **Packet pacing** | 30 Mbps link, 32 KB buffer, ~25 Mbps stream | ~33% packets dropped, **0 fps** arrive whole | ~0.3% dropped, **55-58 fps** |
| **Rate control** | 15 Mbps link, 64 KB buffer, 60 FPS cap | fixed Q70: 32 Mbps, ~50% dropped, **0 fps** | 12 Mbps target: ~0% dropped, **~35 fps** (fps reduced at the quality floor) |
| **FEC** (1 parity per 8 chunks) | 15 Mbps link, 1% random loss, 30 FPS cap | ~20 fps, **~33% frames lost** | ~30 fps, **~2% frames lost** |

Without FEC, one lost packet anywhere in a ~40-chunk frame throws the whole frame away; with parity a frame is only lost if two chunks go missing in the same group of 8.

## Host loop over a real Wi-Fi uplink (2026-11-02)
Live streaming to the ESP32-S3 over a phone hotspot, the PC on the same hotspot over Wi-Fi (Intel AC 3165, 65 Mbps link), 30 FPS cap, 13.5 Mbps rate control, YouTube gameplay clips played fullscreen. Per 75 s clip (from the host's per-second stats):

| Clip | Mbps | Loop steps/s | New captures/s | Sent fps | Send avg / max |
|---|---|---|---|---|---|
| Hollow Knight | 8.3 | 30.0 | 29.0 | 28.6 | 17.1 / 321 ms |
| Elden Ring | 10.5 | 29.7 | 28.7 | 28.3 | 17.8 / 84 ms |
| Cyberpunk 2077 | 6.9 | 29.6 | 28.7 | 28.3 | 17.5 / 173 ms |
| Forza Horizon 5 | 9.4 | 29.3 | 27.4 | 27.0 | 18.5 / 118 ms |
| CoD BO6 | 11.1 | 28.9 | 28.1 | 27.4 | 19.8 / 169 ms |
| Tekken 8 | 11.1 | 28.3 | 27.2 | 26.6 | 21.1 / 248 ms |
| Fortnite | 10.7 | 27.7 | 26.8 | 26.0 | 22.3 / 258 ms |

Capture (~1.4 ms) and encode (~3.2 ms) are not the issue. Two things cost the missing 2-4 fps:
- **Send stalls, and a loop that doesn't catch up.** A frame's packets are paced over half the interval (~16.7 ms), so a send should take ~17 ms; it averaged 17-22 ms with stalls of 80-320 ms. The send is blocking: when the PC's Wi-Fi uplink can't keep up (on this hotspot it tops out at ~13.5 Mbps, see `udp_blast`), `send_to` waits. The main loop schedules each step from the start of the previous one (`frame_start + frame_duration`), so an overrun is never made up: a 300 ms stall loses ~9 ticks, and small overruns slowly drift the schedule. Steps fall with bitrate (30.0/s at 8 Mbps, 27.7/s at 10.7 Mbps), but stalls occur at 6 Mbps too, so the PC's Wi-Fi also stalls on its own. The ESP saw the same stalls as 60-320 ms gaps between packets of one frame, with no loss.
- **No new screen content on some ticks** (~1/s): the clips played at 30 fps on a clock unsynchronised with the host's 30 Hz loop. A test artifact: with the clips at 60 fps, new captures matched loop steps within ~0.2/s.

Fixed since (2026-11-04/05): ticks sit on a fixed grid (`target += frame_duration`, resync if more than a frame behind); a sender thread does the paced send, holding at most one waiting frame that a newer one replaces ("superseded" in the stats line); and frame starts are kept at least 90% of the frame interval apart, so frames that queued behind a stall don't reach the receiver back to back. A wired PC would still remove the stalls themselves.

Same 7 single-player clips, live to the ESP32-S3 at 8 Mbps with a 40 KB frame cap (ESP-side averages over all clips):

| Host | Network | Loop steps/s | Sent fps | ESP received | ESP decoded | Skipped/s | Median / max packet gap in a frame |
|---|---|---|---|---|---|---|---|
| Old loop, blocking send | campus Wi-Fi | 22-29 | 21-27 | 23.8 | 22.6 | 1.25 | 71 / 229 ms |
| Sender thread | campus Wi-Fi | 30.5 | 29.3 (first 4 clips), 14-26 (last 3, uplink stalls up to 850 ms) | 28.2 | 26.4 | 1.81 | 61 / 139 ms |
| Sender thread + spacing | phone hotspot | 30.5-30.6 | 26.0-29.8 | 28.1 | **27.6** | **0.47** | 14 / 128 ms |

The loop now never loses ticks, and the spacing cut skips by about 4x, so the ESP decodes 98% of what arrives. Caveat: the last run was on a different network with far fewer send stalls (send max 20-87 ms), so part of the gain is the network; the stall-heavy campus case is still to be repeated with spacing. That run also lost 58 frames in a 4 s burst during Forza (13-21 chunks in a row, RSSI dipping to -63 dBm) while the host sent normally: a hotspot link drop, beyond what FEC (1 chunk per 8) repairs.

## Gameplay video: quality per bitrate at 30 FPS
Measured 2026-10-30. Gameplay videos played fullscreen on YouTube, captured as the host would capture a game, so this measures **how much picture quality a bitrate buys** on gameplay-like content (not the GPU load of running a game).

Setup: 800x480 on the Intel iGPU; host `-f 30 -max-q 95 -min-q 30 -b <target>` (the Q95 ceiling lets the bitrate decide quality); `netsim.py --rate 25 --queue 64 --loss 1` (FEC exercised, link never limits); 20 s runs after a 6 s settle, each re-seeked to the same footage, all 16 checked fullscreen and in motion. Clips: Tekken 8 [[Youtube Link](https://youtu.be/dNXX6uEE-Io?t=60)], CoD Black Ops 6 [[Youtube Link](https://youtu.be/J0QzgzuBfDg?t=60)], Dark Souls 3 [[Youtube Link](https://youtu.be/SyFNPZN82kg?t=30)], Elden Ring [[Youtube Link](https://youtu.be/BfuoqS6WBAE?t=60)].

**Average JPEG quality reached (min-max) and frame size**

| Game | 13.5 Mbps | 16 Mbps | 18 Mbps | 20 Mbps |
|---|---|---|---|---|
| Tekken 8 | Q38 (33-52), 50 KB | Q49 (45-56), 60 KB | Q59 (56-66), 68 KB | Q66 (63-72), 75 KB |
| CoD Black Ops 6 | Q64 (37-81), 50 KB | Q73 (50-86), 59 KB | Q78 (59-89), 68 KB | Q82 (65-91), 75 KB |
| Dark Souls 3 | Q83 (67-95), 46 KB | Q87 (76-95), 54 KB | Q90 (80-95), 61 KB | Q91 (83-95), 67 KB |
| Elden Ring | Q68 (60-74), 51 KB | Q76 (70-81), 60 KB | Q80 (76-85), 68 KB | Q83 (80-88), 75 KB |

**Frames arriving whole:** 28.3-29.5 fps in 15 of 16 runs (σ 0.6-1.5 fps). The exception, Dark Souls 3 at 13.5 Mbps (27.1 fps), had two one-second dips from a 130 ms encode and a 110 ms send stall. Across all runs: ~0 frames held back by rate control, 9-17 chunks/s repaired by FEC, 0.9-3.6% of frames still lost, and the receiver rendered every frame it got.

**What it says**
- **Content decides quality more than bitrate.** At 13.5 Mbps Tekken (busy arena, crowd, HUD) reached Q38, foggy Dark Souls 3 Q83.
- **Each +2 Mbps adds ~8 KB per frame,** with shrinking returns as quality rises (13.5 to 20 Mbps: Tekken +28 Q, Dark Souls 3 +8).
- **13.5 Mbps can't carry 60 FPS gameplay:** a fullscreen Tekken run at a 60 cap sat on the Q30 floor at ~39 fps.
- **A Q95 ceiling instead of Q70 is free** in motion, but a still screen's 500 ms refresh frame at Q85-95 (130-200 KB) bursts over the buffer: a paused video dropped up to 44% of packets in one run.
- **Frame size also caps the ESP's decode speed** ([ESP benchmarks](benchmarks_esp32s3.md)): under load, two cores need frames under ~45-50 KB for 30 fps. The host can now enforce this with `--max-frame-kb` (a JPEG size cap next to the bitrate budget; quality follows the tighter of the two).

## Frame-size cap: quality cost (2026-11-03, host only)
`--max-frame-kb` judged on the host alone: the ESP was out of action (broken antenna), so the host streamed to loopback while the same 60 s clips (1366x768, 30 fps, fullscreen) played under 13.5 Mbps rate control, quality floor 20. Per clip: average quality (lowest second), average JPEG KB, and the ESP decode time this predicts. The prediction is a least-squares fit over the live runs of 2026-11-02 ([ESP benchmarks](benchmarks_esp32s3.md#live-host-and-the-reception-problem-revisited-2026-11-02-evening)): **13.0 ms + 0.42 ms per JPEG KB** under receive load.

| Clip | No cap | 44 KB | 40 KB | 36 KB |
|---|---|---|---|---|
| Forza Horizon 5 | Q69 (61), 41.5 KB, 30.4 ms | Q67 (54), 39.9 KB, 29.7 ms | Q62 (46), 36.8 KB, 28.5 ms | Q54 (38), 33.2 KB, 26.9 ms |
| Elden Ring | Q68 (52), 38.7 KB, 29.2 ms | Q66 (46), 37.2 KB, 28.6 ms | Q63 (40), 35.1 KB, 27.7 ms | Q58 (33), 32.3 KB, 26.5 ms |
| God of War | Q70 (62), 33.7 KB, 27.2 ms | Q69 (57), 33.4 KB, 27.0 ms | Q68 (50), 32.3 KB, 26.6 ms | Q65 (41), 31.1 KB, 26.0 ms |
| The Last of Us Part II | Q69 (65), 39.8 KB, 29.7 ms | Q67 (60), 38.3 KB, 29.1 ms | Q62 (54), 35.7 KB, 28.0 ms | Q56 (45), 32.8 KB, 26.8 ms |
| NFS Heat | Q59 (37), 43.3 KB, 31.2 ms | Q54 (33), 40.3 KB, 29.9 ms | Q48 (28), 36.6 KB, 28.4 ms | Q39 (23), 33.1 KB, 26.9 ms |
| Cyberpunk 2077 | Q70 (70), 24.7 KB, 23.4 ms | Q70 (70), 24.6 KB, 23.3 ms | Q70 (68), 24.4 KB, 23.2 ms | Q70 (62), 24.6 KB, 23.3 ms |
| Tekken 8 (stress) | Q33 (28), 44.5 KB, 31.7 ms | Q29 (25), 40.9 KB, 30.2 ms | Q25 (21), 37.2 KB, 28.6 ms | Q21 (20), 34.1 KB, 27.3 ms |

- **The cap only touches the heaviest scenes.** The averages sit 3-7 KB under the cap because quality reacts per frame; light content (Cyberpunk's interiors, most of God of War) is untouched at every cap.
- **What the decode times mean in skipped frames:** in the live runs the ESP skipped ~0.1-0.2 frames/s at 24-26 ms, ~0.5/s at 29 ms and ~1/s at 30-32 ms. So no cap predicts ~0.5-1 skips/s on the single-player clips, **40 KB ~0.3-0.4/s, 36 KB ~0.1-0.2/s**, i.e. 29-30 fps.
- **Cost:** 40 KB costs the RPGs 2-7 quality points on average (Forza 69 to 62, TLOU2 69 to 62, Elden Ring 68 to 63, God of War 70 to 68) and NFS Heat 11; 36 KB costs 10-15 (NFS 20, Tekken pinned at the Q20 floor). At Q55-65 at 800x480 the difference is hard to see in motion; below ~Q40 blocking shows in foliage and water.
- **Suggested from this: 40 KB.** Measured on the ESP since ([results](benchmarks_esp32s3.md#frame-size-cap-on-the-esp-2026-11-05)), 44 KB already takes most of the gain, so the default was 44 KB.
- On loopback the host held 28.2-29.9 fps at every setting, against 26-28 over the hotspot: further evidence that the missing fps there came from Wi-Fi send stalls, not capture or encoding.
