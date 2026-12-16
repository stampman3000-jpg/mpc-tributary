# Tributary

Bring Elektron Overbridge outputs straight into an MPC track over USB and capture a take in whole bars.

[![MPC Plugins](https://mpcplugins.github.io/badge/tributary.svg)](https://thediskking.com/plugins/tributary/)
[![CI](https://github.com/stampman3000-jpg/mpc-tributary/actions/workflows/ci.yml/badge.svg)](https://github.com/stampman3000-jpg/mpc-tributary/actions/workflows/ci.yml)

[Watch Tributary with a Digitone II](https://youtu.be/QJIlWZKR8m0)

![Tributary output switches on the MPC](screenshots/tributary.png)

Tributary is a small Overwitch rework for MPC standalone. Several copies can sit on several tracks. They share one USB read. Each copy sums the outputs whose switches are on. A mono output is sent to both sides. Levels stay on the Elektron machine.

## Caveats

- There is a small amount of latency. On a Digitone II the plugin holds about 11 milliseconds of audio behind the newest USB sample, enough for the MPC's 256-sample block, so a late packet does not become a gap. That can leave the audio a little late against the MPC grid. The plugin cannot shift the other tracks to match. USB or DIN, and which machine is the clock, do not remove that wait. The spare is `HEAR_LAG` in `src/probe.c`. The two clocks drift. If the spare grows or shrinks, playback walks a hair faster or slower until it is back. A packet that is later than the spare repeats the last sample instead of dropping to silence.
- Eight copies is the maximum in one project unless Hakai is installed. That is the MPC's own plugin limit.
- Other Overbridge machines are listed and untested. Only the Digitone II has been heard. Testers are welcome. Analog Rytm MKI, Analog Four MKI and Analog Keys are unsupported, same as Overwitch. They use the older Overbridge 1 link, and Tributary only speaks the interrupt one.
- You can only listen on the plugin track. The sound comes out of the track Tributary sits on. It is not a separate USB audio device. One copy sums the switches that are on.
- Recording. A project bounce does not grab this USB audio. The track you hear is resampled from the machine's 48 kHz to the MPC's 44.1 kHz. Capture writes the machine's own 48 kHz samples for the switches that are on, locked to a whole number of bars. Resample the track to record exactly what it played. [Capture guide](CAPTURE.md)
- Use the MPC as the clock. Set the Digitone to follow MIDI clock and press play on the MPC. The Digitone can be the clock instead. Play and tempo do reach the MPC, and they wobble, because the clock shares the USB cable with the audio. The screen says **MPC is the clock** along the bottom for this reason.

## What you need

- A Digitone II on OS 1.10A or newer, set to Overbridge, plugged into the MPC's USB host port.
- The MPC as the clock.

## On the screen

The light is the session:

- **Red** means no Digitone, or the stream is off.
- **Amber** means it is connecting.
- **Green** means audio is coming in.

The switches are the outputs of the connected machine. On a Digitone II that grid is **MAIN**, **ACTIVE**, tracks **1** to **16**, **DLY**, **REV**, **CHO**, and **IN**. A Digitakt, Syntakt, or the other listed machines show their own output names on those switches. Switches the connected machine does not have stay blank.

Turn a switch on to add that output to this track. Turn it off to take it out. The line above the switches names what is on. A fresh copy starts with **MAIN** on. Main already contains the tracks, so leave **MAIN** off when this copy should be one track on its own, or when several copies are splitting the machine across MPC tracks.

An older project that saved a single source opens with only that output on.

**ACTIVE** turns this copy on or off. The first copy to turn on opens the USB stream. Another copy just joins that stream. Turning **ACTIVE** off on the copy that opened it lets the Digitone go. Turning it off on another copy mutes that copy only.

Take the plugin off the track when you are finished. The last copy releases the audio interfaces. The Digitone's MIDI interface is left on its driver the whole time, and loading Tributary wires the sequencer link between the Digitone and the MPC.

The switch names follow the connected device. Maps for Digitakt, Digitakt II, Digitone, Digitone Keys, Syntakt, Analog Rytm MKII, Analog Four MKII, and Analog Heat (including MKII and +FX) come from Overwitch's device list. They are untested. Digitakt II uses the same outputs as Digitone II.

## Capture

The second tab records the selected outputs for 1, 2, 3, 4, 5, 6, 7, 8, 16, 32, 64, or 128 bars and writes a 24-bit 48 kHz WAV. Capture requires [MPC Clip Bridge](https://github.com/stampman3000-jpg/mpc-clip-bridge) on MPC OS `3.10.1.12` so it can lock step 1 to the MPC's real 960-PPQ sequencer clock (the VST2 host's `ppqPos` wraps early by a varying amount and cannot locate step 1 reliably). [Capture controls and file locations](CAPTURE.md)

## Install

Install Tributary with the OpenMPC Plugin Manager or get the **1.3.0** release from GitHub. [Tributary catalogue page](https://open-mpc.github.io/p/tributary.html) · [Plugin Manager setup](https://open-mpc.github.io/install.html) · [Tributary 1.3.0](https://github.com/stampman3000-jpg/mpc-tributary/releases/tag/v1.3.0)

For the local 1.4.0 build:

1. Unzip `Tributary-1.4.0-mpc-armv7.zip` for **Gen1** or `Tributary-1.4.0-mpc-aarch64.zip` for **Gen2**.
2. On MPC OS 3.10.1 or later, turn on **Enable Enhancements** and **External Plugin Support** in **Preferences → Enhancements**. Copy `portable/Stampman3000 - VST - Tributary` into `VST2 Plugins` at the root of your drive. For the older MPC OS 3.x installer, see `INSTALL.md` in the archive.
3. Plug the Digitone in with Overbridge enabled. Load Tributary on a Plugin track and turn **ACTIVE** on. **MAIN** is already on. Use the MPC as the clock.

If a session cannot open, a log is written to `/media/EOS_DIGITAL/tributary.log` (or `/sdcard/tributary.log` if that drive is missing). The one-second check writes there too. A stream that is already hearing does not keep logging.

## Compatibility

Tributary **1.3.0** was tested with a Digitone II on a Gen1 **MPC One running MPC OS 3.10.1**. The log also covers older releases on MPC OS 3.10.1.12 and 3.9.1.2. A Gen2 zip is available and its hardware test is pending. [Hardware test log](tested.json)

## Build

Tributary 1.4.0 enlarges labels and keys on the TRIBUTARY and CAPTURE screens. The Sounds tile has a matching icon on the Main screen's Track Edit button.

Build with `tools/build_port.sh` and the VST2 wrapper from the Open MPC checkout. The plugin description is `vst/vst.json` and the engine lives in `src/probe.c` and `src/devices.h`. [Open MPC source](https://github.com/open-mpc/mpc-vst-plugins)

The wrapper builds with these flags.

- compile: `-pthread`
- link: `-pthread -lm`

`-lm` is required because the wrapper uses `libm`. USB transfer structs come from `<linux/usbdevice_fs.h>`. Nothing in this repo writes out a 32-bit `usbdevfs` size or pointer.

Start Docker and set `MPC_VST` to your Open MPC checkout. This generates the skin and `params.h` and builds both Linux ARM targets.

```sh
"$MPC_VST/tools/build_port.sh" "$PWD/vst/vst.json" all
```

The toolchain uses `arm32v7/gcc:11-bullseye` for Gen1 (`pluginList-arm`) and `arm64v8/gcc:12-bookworm` for Gen2 (`pluginList-arm-64bit`). Both build the GNU C11 VST2 with `-O2 -fPIC -fvisibility=hidden -pthread` and link with `-pthread -lm -Wl,--no-undefined`. Generated files stay in `vst/build/`.

The catalogue package uses the Open MPC release tools. Build both targets and see [AGENTS.md](AGENTS.md) for the packaging checks.

The host test checks the USB decisions, the device table, and that arming Capture does not change the monitored audio. It needs Linux headers, so it runs in a container. The capture timing test is the same script, and it also runs on a Mac:

```
sh test/run.sh
cc -std=gnu11 -O1 -Wall -Wextra -pthread -o /tmp/capture_test test/capture_test.c src/capture.c -lm && /tmp/capture_test
```

## Further development

This has been heard on one Digitone II. It would be good to see other people take it further: a shorter wait, and the other Overbridge machines, which are listed and untested.

## Credits and licence

Tributary is by Stampman3000 and is released under GPL-3.0-only. David García Goñi's Overwitch supplied the device maps and protocol reference. The 24-bit sample decode credits Stefan Rehm and David García Goñi. [Overwitch](https://github.com/dagargo/overwitch) · [Licence](LICENSE)

If Tributary saves you a cable or two, you can [buy me a coffee](https://paypal.me/johnnybarter1).

## More from Stampman3000

- **Instruments** — [Twenty](https://github.com/stampman3000-jpg/twenty) ([catalogue](https://open-mpc.github.io/p/twenty.html)), [Phase](https://github.com/stampman3000-jpg/phase) ([catalogue](https://open-mpc.github.io/p/phase.html)), [OP3000](https://github.com/stampman3000-jpg/op3000) ([catalogue](https://open-mpc.github.io/p/op3000.html)), [Sidboy](https://github.com/stampman3000-jpg/sidboy) ([catalogue](https://open-mpc.github.io/p/sidboy.html)), [Resonator](https://github.com/stampman3000-jpg/mpc-resonator) ([catalogue](https://open-mpc.github.io/p/resonator.html))
- **Effects and recording** — [Twenty FX](https://github.com/stampman3000-jpg/twenty) ([catalogue](https://open-mpc.github.io/p/twenty-fx.html)), [Voxman](https://github.com/stampman3000-jpg/voxman) ([catalogue](https://open-mpc.github.io/p/voxman.html)), [Voxboy](https://github.com/stampman3000-jpg/voxman) ([catalogue](https://open-mpc.github.io/p/voxboy.html)), [Stream](https://github.com/stampman3000-jpg/mpc-stream) ([catalogue](https://open-mpc.github.io/p/stream.html)), [Recorder](https://github.com/stampman3000-jpg/mpc-recorder) ([catalogue](https://open-mpc.github.io/p/recorder.html))
- **Sequencing and clips** — [TrackBoy](https://github.com/stampman3000-jpg/trackboy) ([catalogue](https://open-mpc.github.io/p/trackboy.html)), [Groover](https://github.com/stampman3000-jpg/groover) ([catalogue](https://open-mpc.github.io/p/groover.html)), [MPC Clip Bridge](https://github.com/stampman3000-jpg/mpc-clip-bridge) ([catalogue](https://open-mpc.github.io/p/clip-bridge.html))
