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

Possible fixes, not done: schedule ticks on a fixed grid (`next += frame_duration`, resync if more than a frame behind) so short overruns are absorbed; send from a separate thread so a stalled uplink doesn't hold up capture and encode (a stalled frame is still late, but the next one is ready); a wired PC removes the uplink stalls altogether.

## Gameplay video: quality per bitrate at 30 FPS
Measured 2026-10-30. Gameplay videos played fullscreen on YouTube, captured as the host would capture a game, so this measures **how much picture quality a bitrate buys** on gameplay-like content (not the GPU load of running a game).

Setup: 800x480 on the Intel iGPU; host `-f 30 -max-q 95 -min-q 30 -b <target>` (the Q95 ceiling lets the bitrate decide quality); `netsim.py --rate 25 --queue 64 --loss 1` (FEC exercised, link never limits); 20 s runs after a 6 s settle, each re-seeked to the same footage, all 16 checked fullscreen and in motion. Clips: Tekken 8 [dNXX6uEE-Io](https://youtu.be/dNXX6uEE-Io?t=60), CoD Black Ops 6 [J0QzgzuBfDg](https://youtu.be/J0QzgzuBfDg?t=60), Dark Souls 3 [SyFNPZN82kg](https://youtu.be/SyFNPZN82kg?t=30), Elden Ring [BfuoqS6WBAE](https://youtu.be/BfuoqS6WBAE?t=60).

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
- **Frame size also caps the ESP's decode speed** ([ESP benchmarks](benchmarks_esp32s3.md)): under load, two cores need frames under ~45-50 KB for 30 fps, which rate control will have to enforce as well.
