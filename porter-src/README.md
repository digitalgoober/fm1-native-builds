# fm1-native: FM-1 firmwares compiled for the ayvatOS handheld

The FM-1 emulator (fm1-live) emulates the FM-1's CPU, and the RG40XXV's A53 cores are too slow for that (0.37x real time). Many FM-1 firmwares also ship a browser emulator, which is their whole firmware compiled as ordinary C for a desktop. fm1-native compiles that build for the handheld itself and puts the handheld's screen, buttons, sound and MIDI where the FM-1's panel would be. The result runs 5 to 50x faster than real time on emulated ARM.

## Pieces

- `runner.c`: the handheld side. It draws the 240x240 screen (scaled x2) between two columns of the FM-1's 14 buttons, which light up as the firmware lights them. It maps the pad and plays sound through ALSA. It takes MIDI from every ALSA sequencer port, including the ayvatOS Notes player. It keeps saves on the card. Controls are in the file header and on screen (press Select).
- `fw.h` + `adapters/generic.c`: one adapter for every family. At start it finds which browser-build exports the firmware has, by name:
  - Felucca style: `web_screen`, `web_nor` flash.
  - X0X style: `web_fb`, `web_store` objects, MASTER 0..4096.
  - melodee style: matrix-id buttons, `web_encoder`, `web_midi_in`.
- `porter/fm1-port REPO OUT`: ports one repository. It runs the repo's own `tools/build.py generate()`, then its `web/emu/build.sh` with `porter/emcc` (a stand-in for Emscripten that compiles for the handheld) first on PATH, then links the result to the runner.
- `porter/fm1-port-all CATALOG SRC OUT`: the build service. It ports every Hub firmware and writes `ports.json`.
- `.github/workflows/ports.yml`: runs fm1-port-all nightly on GitHub's free Arm runner and publishes a `ports` release.

## On the handheld

- The ports built into the image are in `/usr/lib/fm1-native`. Ports downloaded over Wi-Fi go in `/roms/fm1/native`.
- To turn on Wi-Fi downloads, put a ports catalog URL in `/roms/fm1/ports-url`. It is the `ports` release's download URL, ending in `/`.
- `fm1-hub native ID` names the build to run. `run-firmware.sh` uses that build when there is one, and the emulator otherwise.
- To force the emulator for one firmware: `touch /roms/fm1/emulate/ID`.
- Saves go in `/roms/fm1/saves/ID.native.bin`. They are kept apart from the emulator's flash dumps because the layouts differ.

## Status (2026-12-06)

- 393 Hub repositories in all. 88 have a browser build.
- 73 of those 88 port and play with no hand edits.
- Most of the other 15 have broken web builds upstream. Two build with Zig instead of Emscripten. Those 15 still run in the emulator.
