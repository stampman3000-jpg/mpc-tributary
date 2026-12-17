# Agents

For the next agent. Stampman3000 is a hobby builder. Explain in plain language, and keep a change small enough that he can hear it on the MPC. The README is the page for people. This file is the map and the rules. This repository is public.

## What this is

Tributary plays Elektron Overbridge audio, over USB, on the MPC track the plugin sits on. One copy sums the outputs whose switches are on. Several copies share one USB read. The Digitone II is the machine this has been heard on. The other Overbridge 2 machines are listed in `src/devices.h` and are untested.

Analog Rytm MKI, Analog Four MKI and Analog Keys are unsupported, same as Overwitch. They speak Overbridge 1, which is the older isochronous link. Tributary only speaks the interrupt one. Leave those three machines out of the device table.

## Where the code is

- `src/probe.c` is the engine. Loading does not claim USB. **ACTIVE** claims audio interfaces 1 and 2, switches both to alt setting 3, and leaves interface 4 (USB audio control) and interface 5 (MIDI) on their kernel drivers. One thread sends silent bundles out of endpoint `0x03` and reads endpoint `0x83`. `render` sums the switches that are on, from a spare behind the newest sample. The spare is 256 Digitone frames when `song_pos` reports an MPC buffer of 128 or smaller, and twice the buffer (at least 512) when it is bigger. Since 1.4.1, all copies read a shared ring of resampled pairs, so extra copies usually only do their own mix. The host PCM replay checks the 32-tap output against 1.4.0. The first completed render for an interval publishes its samples and read clock. A concurrent callback can compute the same interval and uses the winner’s page. The wrapper calls `render` in 128-frame pieces; the real buffer size is the frame count on `song_pos`. A small drift is walked a hair faster or slower. A buffer change, or a spare far outside that walk, re-centres with a short crossfade. A late packet repeats the last sample. Do not change the USB read. The wrapper calls `create`, `destroy`, `midi`, `set_param`, `get_param`, `render`, and `song_pos`. `process` is null. `song_pos` is the playhead, the tempo, playing, and the host block size. `tributary_host_time` is the fuller clock (meter, bar start, loop points) for a wrapper that can pass them.
- `src/capture.c` keeps the old `cap_*` parameter slots. They stay in `params.json` in the same order, and they are not on the screen. Setting them does not arm, record, write a file, or open a socket. `T2` and `T3` project lines still load; the extra fields do not move the level, ACTIVE, or the switches.
- `src/devices.h` is the device table. Product ids, frame sizes and output names are facts from [Overwitch](https://github.com/dagargo/overwitch) by David García Goñi (dagargo), also GPL-3. Digitone II (`0x0b34`) is the only map marked heard. Digitakt II uses that same map. The 24-bit sample decode in `src/probe.c` is adapted from Overwitch `engine.c` and already names Stefan Rehm and David García Goñi. Keep that credit. No Overwitch source is copied into this tree.
- `vst/` holds `vst.json`, `params.json`, `layout.conf` and the artwork in `vst/art/`. That data goes through Open MPC's VST2 wrapper and tools. `vst/build/` is compiler output and includes `params.h`, the skin and `pluginlist-entry.xml`. [Open MPC source](https://github.com/open-mpc/mpc-vst-plugins)
- `test/` is the host test. `test/host_test.c` builds a fake sysfs and usbfs and drives the engine the way the MPC does. `test/capture_test.c` checks the old slots do not write a file. `test/state_test.c` and `test/tributary-regression.c` check project chunks. `test/run.sh` compiles and runs the suites and PCM replay in a `gcc:12` container, because the probe needs Linux headers.
- `tools/` in this repo is `pack_release.py` and `plugin_list.awk`. `pack_release.py` packs one architecture into a zip under `dist/`. A catalogue release uses the scripts in the mpc-vst-plugins checkout instead. See Release.
- `tested.json` is the device record the catalogue shows. `screenshots/tributary.png` is the rendered screen.

## Build

Start Docker and set `MPC_VST` to an Open MPC checkout. Run `"$MPC_VST/tools/build_port.sh" "$PWD/vst/vst.json" all` to draw the skin and build both architectures. Both compile `src/probe.c` with the wrapper, `-pthread` and `-lm`. The 32-bit output is `vst/build/tributary.so` and AArch64 is `vst/build/aarch64/tributary.so`.

The build needs glibc 2.34, so the plugin is MPC OS 3.x only. MPC OS 2.x cannot load a binary that needs glibc 2.34. Leave the compiler images in the README as they are. Do not add an OS 2.x target.

Do not commit `vst/build/`, `dist/`, `*.so`, or any other binary. Those paths are already in `.gitignore`.

## Test

```
sh test/run.sh
```

Each suite must print `ALL PASSED`. A real USB claim still needs an MPC. The probe test checks the decisions on a fake bus: which device is chosen, that interface 5 is left on its driver, the device table, that two copies can sum different outputs from one read, and that the old slots do not change that audio or write a file. The state test loads a 1.3.0 `T1` chunk and a 1.4.0 `T2`/`T3` chunk and checks the level, ACTIVE, and switches come back the same. It does not load the plugin in the official SDK host-sim. Host-sim is for an SDK-built plugin.

## Release

For Tributary 1.4.0, `vst/sounds_tile.py` builds the 270 × 110 Sounds tile and 64 × 64 Track Edit icon under `Plugin Skins/browser_images/`. Generate and commit a matching tile change if it is missing or stale. Check the tile in both zips. A tile fix alone needs neither a release nor a catalogue PR.

Build both architectures, then pack and check both catalogue zips.

```sh
OPEN_MPC="$MPC_VST" python3 tools/ci_release_check.py
```

The check uses Open MPC's `tools/release.py` and `tools/catalog_check.py`. Each arch has one zip with `mpc-plugin.json` and the portable `Stampman3000 - VST - Tributary` folder. Keep UID `Trib` (`54726962` in the registration entry) and the filename `tributary.so` stable. The legacy lists are `pluginList-arm` for armv7 and `pluginList-arm-64bit` for aarch64.

For a folder-only deploy zip, use the built portable plugin folder as the root entry. Keep numeric `X.Y.Z` and the existing four-character UID in `plugin.json`. Use `file32` only in Gen1 and `file64` only in Gen2. Exclude shell scripts and `.DS_Store`.

**Never delete, replace or re-upload a published release zip.** Keep the source and build flags public, tag the exact build commit after approval and ship fixes as a new version next to the original. `tools/pack_release.py` is for legacy hand packages.

## Catalogue

The catalogue reads versions and checksums from the GitHub release. With Johnny's approval, propose registry changes from a fork against `open-mpc/mpc-vst-plugins`. [Tributary registry entry](https://github.com/open-mpc/mpc-vst-plugins/blob/main/catalog/plugins/tributary.json)

## Rules

- The MPC must be the clock master. Set the Elektron machine to follow MIDI clock and press play on the MPC. Clock the other way shares the USB cable with the audio and wobbles. Leave interface 5's kernel driver in place, and do not set USB configuration 1. Either one recreates the Digitone sound card, so play and clock stop arriving.
- The build needs glibc 2.34, so this is MPC OS 3.x only.
- Do not commit `vst/build/` or binaries.
- Ask Johnny before touching the MPC, pushing, changing remotes, tagging, cutting a release, opening PRs or publishing.
- Keep the licence GPL-3.0-only. Keep the Overwitch credit to David García Goñi (dagargo). The sample decode keeps its Stefan Rehm and David García Goñi credit too.
- This is a public repository. Do not add a home address, a personal email, or private files. Git commits are `Stampman3000 <stampman3000@gmail.com>`.
- Never delete, replace or re-upload a published release zip. Fixes ship as a new version beside the old release, so download counts and "it works" ticks are kept.
- Do not rewrite history. No force-push, and no rebase or amend of commits that are already on the remote.
