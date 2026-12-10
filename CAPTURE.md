# Capture

The second tab on Tributary. It records the sound already playing on this track, for a whole number of bars, and writes a wav you can load yourself. It does not drop the file onto a pad. The monitoring on the track keeps playing while it records and while it saves.

> **Requires [MPC Clip Bridge](https://github.com/stampman3000-jpg/mpc-clip-bridge) on MPC OS `3.10.1.12`.** Capture reads the MPC's real 960-PPQ sequence playhead (`POS` over `/run/mpc-ext.sock`) because the VST2 host's `ppqPos` wraps early by a varying amount and cannot reliably locate step 1. Without Clip Bridge installed, the status line shows **Needs Clip Bridge** and Arm does nothing.

## The knobs

Q-links come in fours. First page:

1. **Bars** — 1, 2, 3, 4, 5, 6, 7, 8, 16, 32, 64, or 128. It starts on 4.
2. **Arm** — turn it on. The line says **Armed**. Nothing is written yet. When the MPC is playing, the take starts on the next bar.
3. **Folder** — where the wav goes. The line under the status is the full path. It starts on **card**.
4. **Sync** — latency offset in ms (0–300 ms, default 100 ms). Covers the fixed external MIDI + machine delay; Capture measures the USB ring buffer delay automatically and adds it on top.

The take is whatever this copy of Tributary is already playing: the switches that are on, after the **Level** knob on the first page. There is no separate source knob.

Second page of the Q-links:

4. **Rearm** — after a take is saved, it arms again for the next bar.
5. **Cancel** — drops the take. Nothing is written. If the file is already being saved, Cancel leaves it.

The status line is one of:

- **Armed** — waiting for the next bar.
- **Recording 2/4** — bar 2 of a 4-bar take.
- **Saved** — the wav is in the folder.
- **Error: …** — the take was thrown away, and the line says why.
- **Cancelled**

## Where the file goes

| Folder knob | Path |
|---|---|
| card | `Tributary Captures` on the same drive this copy of Tributary was loaded from. The card can have any name. The path line shows the full folder, and the folder is created when Tributary loads. This is the one to use. |
| internal | `/storage/Tributary Captures` |
| sd | the same card folder, if Tributary itself is on a card |
| usb | `Tributary Captures` on another stick under `/media`, if one is plugged in |

If that drive is not there, the path line says **not plugged in** and Arm will not start.

The name looks like `DN2_120bpm_4bars_20261112-1915.wav`. Machine, tempo, bars, then the time the file was written. A second take in the same minute gets `-2` on the end. It will not overwrite.

The machine names are short: Digitone II is `DN2`, Digitakt II is `DT2`, Syntakt is `ST`, and so on.

## How the timing works

Capture connects to [MPC Clip Bridge](https://github.com/stampman3000-jpg/mpc-clip-bridge) (`/run/mpc-ext.sock`, Protocol v2) on a background thread and polls `POS` every ~6 ms while armed or recording (zero socket I/O on the audio or UI thread). Each `POS` reply carries `seq_tick` (960 PPQ), `seq_len`, `bpm`, `ts_num`/`ts_den`, `playing`, and a `CLOCK_MONOTONIC` timestamp `ts_us`. Capture averages `ts_us - seq_tick * (60e6 / (bpm * 960))` to remove polling jitter, maps the next step 1 to the exact host sample via `CLOCK_MONOTONIC` block timestamps, and then waits out `Sync` + the measured USB ring buffer delay. If Clip Bridge is unavailable, Capture shows **Needs Clip Bridge** and refuses to arm rather than falling back to `ppqPos`.

The file starts **470 samples** after the bar line. That is the monitoring spare: 512 Digitone samples at 48 kHz, which is 470 samples at the MPC's 44.1 kHz, about 11 ms. The spare is that long so a 256-sample MPC block does not run out of Digitone audio. The sound that belongs on the bar arrives that late. Starting the file then puts beat 1 at the start of the wav, in line with something you sequenced on the MPC. `HEAR_LAG` in `src/probe.c` is 512.

The length is the bars, at the tempo the take started at, at the Digitone's 48 kHz. 4 bars at 120 is 384000 samples, which is 8 seconds. The file is those samples as the Digitone sent them. It does not run them through the quick conversion the live track uses to fit the MPC's 44.1 kHz. That conversion is what made a take sound unlike the machine. The track you hear while it records is unchanged.

The wav is **24-bit stereo, 48 kHz**. The Digitone's samples are 16-bit, so the extra 8 bits are empty. 24-bit is a size the MPC sampler already accepts.

If the tempo changes during the take, or you hit stop, or the playhead jumps into the middle of a bar, the take is thrown away and the status says why. A jump back to the loop start is kept, so a take can cross the MPC loop. If the wrapper did not say where the loop is, a jump from one bar line back to an earlier bar line is treated as that loop. A jump that lands in the middle of a bar is thrown away.

The longest take is 128 bars at 60 BPM (about 8.5 minutes). Arm allocates a fixed 2 MB streaming ring buffer, not the audio block, and the side thread streams 24-bit wav samples to disk while the take runs.

## Latency path

From the MPC bar line to frame 0 of the recorded wav, audio passes through:

1. **MPC MIDI Out → Elektron machine → USB interrupt bundle (`ep 0x83`)**: fixed external latency (~100 ms on the MPC One + Digitone II, plus 28 frames ≈ 0.6 ms per 4-block Overbridge URB). Covered by the **Sync** knob.
2. **USB audio ring (`g_ring`, 16,384 frames at 48 kHz)**: `hear_thread` writes incoming 48 kHz frames at `g_w`, and `render()` reads at `P->rpos`. Nominal spare is `HEAR_LAG` (512 frames ≈ 10.7 ms), but `render()` only stall-jumps past half the ring (8,192 frames ≈ 170 ms) and otherwise walks back at ~0.5 ms/s, so `usb_ring_fill = w - P->rpos` can sit at a different level from take to take while staying steady within a take. Capture smooths `usb_ring_fill` over a 16-block (~50 ms) window before each bar boundary and adds it automatically to **Sync**.
3. **Resampler (`g_filt`) and capture streaming ring (`c->ring`)**: Capture copies raw 48 kHz frames directly from `g_ring` (bypassing the 32-tap resampler, 0 frames delay) into the FIFO `c->ring` (0 offset).

Compile with `-DTRIB_CAPTURE_DEBUG` to record a transport ring buffer and append per-take diagnostics to `capture-debug.txt` in the capture folder (capped at ~200 KB; off in release builds).

## What the computer already checked

`sh test/run.sh` prints `ALL PASSED` twice. The capture half also runs on a Mac with the `cc` line in the README. No Digitone is involved.

Checked on the computer:

- The take starts on the exact sample of the bar, including when that sample is in the middle of a block of 32, 128, or 256.
- The file is the exact number of samples for the bars and the tempo. 4/4 and 3/4.
- The real 470-sample wait, and a shorter 10-sample wait, both shift the start by that many samples.
- A loop that jumps back to its start keeps the samples in order. A bar-to-bar jump does too when the loop points were not passed in.
- A tempo change, a stop, a jump into the middle of a bar, and a jump to a different bar when the loop points say that is not the loop, each throw the take away and do not leave a file.
- Played back to back, the join is the next sample of the same wave.
- A second file does not overwrite the first.
- 16 bars at 60 is accepted. 16 bars at 59 is refused.
- Arming does not change the audio on the track.

Not checked on hardware. The official SDK `host-sim` was not pointed at Tributary. It loads an SDK-built plugin and plays it like the MPC host. It does not know about the Capture tab. The timing tests stand in for that clock.

## When you want it on the MPC

Not this pass. When you do:

1. Build against a current [mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins) that has `song_pos` in `wrapper/engine.h`. `vst.json` already sets `HAS_SONG_POS`. The October 2026 toolchain does not call `song_pos`, so a binary from that tree would never see the playhead and Capture would stay on Armed. Do not copy `vst2_wrap.c` into this repo.
2. The commands are the ones in the README. They compile `src/probe.c` and `src/capture.c`.
3. Copy `tributary.so` in with a temporary name, then `mv` it over the old file, in both the project folder and `VST2 Plugins/johnny - VST - Tributary`. Leave the previous `.so` beside it. Update the skin the same way as a normal Tributary install. The `plugin.json` that is already on the card can stay. Bump its version string to `1.2.0` if you want the browser to show the new one.
4. Take Tributary off the track and put it back, or restart when you were going to anyway. A new project does not rescan by itself.
5. The card is nearly full. One wav is small. A long session of takes is not.

The Akai SDK is the reference for what the host reports and for the folder layout. Tributary stays on the open-mpc wrapper.

## What to check on the MPC

- Arm, press play, and the status goes from Armed to Recording on the next bar, not when you touch the knob.
- The track you are hearing does not mute or change while it records or saves.
- Load the wav on a pad and play it against a kick you sequenced on beat 1. The start should sit with that kick, not late by a noticeable gap. The 11 ms wait is the room a 256-sample block needs. If it is obviously late or early, say so before anyone changes `HEAR_LAG`.
- Loop the wav. The join should not click.
- Change tempo while it is recording. The line should say the tempo changed, and no file should appear.
- Hit stop while it is recording. Same, with transport stopped.
- Let a take run across the MPC's loop. It should save, not say the transport moved.
- Rearm on, one take, and it should arm itself for the next bar.
