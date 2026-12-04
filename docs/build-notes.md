# Build Notes

## Configure

```sh
cmake -S . -B build
```

## Build Debug VST3

```sh
cmake --build build --config Debug
```

The development artifact is written to:

```text
build/BQST_artefacts/VST3/BQST.vst3
```

To install a local VST3 test build manually:

```sh
mkdir -p ~/Library/Audio/Plug-Ins/VST3
cp -R build/BQST_artefacts/VST3/BQST.vst3 ~/Library/Audio/Plug-Ins/VST3/
```

If your DAW scans a custom VST3 folder, point `BQST_VST3_DIR` at it when running the install script:

```sh
BQST_VST3_DIR="/path/to/custom/vst3" scripts/install-local.sh
```

## Build Release

```sh
scripts/build-macos-release.sh
```

By default, this creates a universal macOS release containing both Apple Silicon
and Intel slices. To build an architecture-specific test artifact instead, pass
`arm64` or `x86_64`.

The default deployment target is macOS 10.13 so the plugin can load on older
Intel systems instead of inheriting the build machine's current macOS version.
Override with `MACOS_DEPLOYMENT_TARGET=...` only when intentionally raising the
minimum supported macOS version.

The release artifacts are written to:

```text
build-release/BQST_artefacts/Release/VST3/BQST.vst3
build-release/BQST_artefacts/Release/AU/BQST.component
```

Install the release build with:

```sh
scripts/install-local.sh
```

The local install script copies:

```text
VST3 -> ${BQST_VST3_DIR:-~/Library/Audio/Plug-Ins/VST3}/BQST.vst3
AU   -> ~/Library/Audio/Plug-Ins/Components/BQST.component
```

## Validate

```sh
/Applications/pluginval.app/Contents/MacOS/pluginval --validate build-release/BQST_artefacts/Release/VST3/BQST.vst3 --strictness-level 10
/Applications/pluginval.app/Contents/MacOS/pluginval --validate ~/Library/Audio/Plug-Ins/Components/BQST.component --strictness-level 10
```

This may need to run outside the sandbox because pluginval opens plugin bundles and editors.

## Package and Notarize

Build a local installer package:

```sh
scripts/package-macos.sh
```

This produces `dist/BQST-$BQST_VERSION-macOS-universal.pkg` with ad-hoc signed universal plugin bundles. It is useful for install testing, but it is not suitable for public distribution.

The package script verifies that both VST3 and AU binaries include `arm64` and
`x86_64` before staging the installer. For an architecture-specific internal
package, override the build and expected architecture explicitly:

```sh
BUILD_DIR="$PWD/build-release-arm64" \
PKG_FLAVOR="arm64" \
EXPECTED_MACOS_ARCHS="arm64" \
scripts/package-macos.sh
```

For a public macOS package, install the Developer ID Application and Developer ID Installer certificates, then create a notary keychain profile:

```sh
xcrun notarytool store-credentials bqst-notary --apple-id "you@example.com" --team-id "TEAMID" --password "app-specific-password"
```

If Xcode was just installed and `xcode-select -p` still prints `/Library/Developer/CommandLineTools`, switch the active developer directory once:

```sh
sudo xcode-select -s /Applications/Xcode.app/Contents/Developer
```

If you cannot switch it globally, prefix the package command with:

```sh
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
```

Then run:

```sh
PLUGIN_SIGN_IDENTITY="Developer ID Application: Your Name (TEAMID)" \
INSTALLER_SIGN_IDENTITY="Developer ID Installer: Your Name (TEAMID)" \
NOTARY_PROFILE="bqst-notary" \
NOTARIZE=1 \
scripts/package-macos.sh
```

The script signs the VST3/AU bundles, signs the installer package, submits it with `notarytool`, staples the notarization ticket, and verifies the final package with `spctl`.

The macOS installer uses `packaging/macos/Distribution.xml.in` (configured into the build folder) with Welcome and Read Me pages. The installer artwork is generated from the BQST project banner in the separate website repo.

## Windows Installer

The Windows installer project uses Inno Setup 6 and the cropped artwork in `packaging/windows`.

The Windows installer is built locally on Windows (there is no CI workflow in this repo).
Build the VST3, then run the packaging script:

```powershell
cmake -S . -B build-windows -DCMAKE_BUILD_TYPE=Release
cmake --build build-windows --config Release
powershell -ExecutionPolicy Bypass -File scripts/package-windows.ps1
```

The script expects:

```text
build-windows/BQST_artefacts/Release/VST3/BQST.vst3
```

It writes:

```text
dist/BQST-$BQST_VERSION-Windows.exe
```

## Current Build Status

The project configures and builds Debug and Release VST3, AU, and Standalone artifacts.

The Release VST3 has passed pluginval strictness level 10.

The macOS package script can build, sign, submit, staple, and verify a notarized installer
when run with Developer ID identities and `NOTARIZE=1`.

Implemented in the current build:

- JUCE/CMake plugin target.
- Stereo VST3 processor.
- Independent L/R and M/S routing for the EQ and saturation modules.
- Input Trim from -12 dB to +12 dB.
- EQ Link and Saturation Link controls.
- Per-side low/high Bax-style shelves in 0.1 dB gain steps.
- Bax shelves use a broad low-Q curve and clamp very high shelf frequencies safely below Nyquist.
- Three saturation types, Cream, Grit and bloom, set for both sides by one switch.
- Cream uses a smooth asymmetric nonlinear curve with drive-scaled harmonic weighting.
- Cream is a fitted model from generated data; its body, treble and low-end shaping are part of the model (the
  low-end guard shelf pair is Grit-only).
- Grit uses transformer-inspired low/low-mid weighting, partial low restore, and post-saturation top rounding.
- Grit is one model: 75% original Grit + 25% captured hardware whole-path model.
  Older Grit model choices in states and presets are ignored.
- bloom is valve-style saturation (two valve stages, a parallel stage and an output transformer, double
  precision at the oversampled rate), from gentle warmth to heavy drive; Drive 0 is an exact bypass.
- Saturation Drive from 0 dB to +18 dB, with reduced internal drive scaling for gentler onset.
- Vintage adds optional top rounding after saturation, at full strength at every Drive (including 0) for all three types.
- Per-side saturation Mix controls.
- Shared Vintage saturation tone control on the saturation module plate.
- Auto Gain level-matches the wet saturation path before per-side Mix blending, from a static table per type
  (Grit's calibrated on full mixes; bloom's for mastering-level material).
- Continuous gain/color controls use short smoothing ramps to reduce zipper noise during moves and automation.
- Oversampling wraps the saturation stage (routing, saturation, Mix and output trim); the EQ runs at the session rate
  before it, so Dry/wet Mix is aligned inside the same oversampled path.
- Sliders support Shift fine-drag and explicit double-click reset values.
- Drive at 0 skips saturation and saturation autogain (with Vintage on, only the Vintage shelf runs).
- A / B compare in the top bar: two slots holding what a preset holds, switched through a short fade; not
  saved with the session or exposed as a host parameter.
- Per-side output trim.
- Per-side VU-style saturation output meters in the editor.
- VU meter calibration: 0 VU = -18 dBFS with sample-time moving-coil ballistics reaching 99% in 300 ms.
  The audio thread records the movement every 1 ms; the needle on screen plays those positions back at
  the audio's own clock (each host block from when its callback has processed it, 1 ms late), so it moves at
  every screen refresh whatever the host buffer size, on the same path at the same time at any size.
- Realtime/render oversampling up to 8x around the saturation stage.
- Oversampling latency reporting with global-bypass delay matching.
- Global bypass uses a short dry/wet crossfade to avoid clicky hard switching.
- Top-bar controls for input, mode, link, oversampling, auto gain and bypass; the editor resizes freely from a corner grip.
- Preset strip with factory presets, previous/next navigation, and user preset saving.
- 500-series-inspired UI using local PNG assets and procedural faceplate rendering.

## Single-model Grit regression (1.3.1)

Compared native arm64 Release renders with Apple clang 21.0.0 before and after
removing the Grit Model choice. Each of the nine scenarios contains 382,976 bytes
of interleaved-by-block float32 output.

| Scenario | Before | Result |
|---|---|---|
| 1–3 | Cream | Byte-identical |
| 4 | Current Grit (formerly Hybrid) | Byte-identical |
| 5–7 | Cream/EQ | Byte-identical |
| 8 | Legacy Grit, Vintage on | Changed intentionally to current Grit |
| 9 | Current Grit, M/S, 8x | Byte-identical |

Full render SHA-256 before:
`d051d231c304aa1af95c3dda89e3cd1fcbb1a753ea9fc33e90ba4b272c626517`

Full render SHA-256 after:
`bbd7d81b8d461e764326d9cbbe1d79493ddad0554054a3d64a5741f779a3157c`

The chain tests also load state versions 0–3 with each old revision value, no value,
out-of-range values and NaN; rendered output must match fresh current Grit byte for
byte, with Vintage off/on. Old preset revision values are covered separately.
Session state is written as v3; presets are still written as v2 (so 1.3.0 can read them); old revisions are discarded/ignored.

## Generated data and how it is tested

The model constants are generated, never hand-edited; the steps and every test are described in `AGENTS.md`.

- **bloom** (`src/BqtTubeParams.h`, fixture `tests/data/tube_fixture.bin`): written by the offline exporter in
  the private model checkout at `tools/cream_model/` (gitignored; the plugin builds and tests without it),
  `cd tools/cream_model && uv run python -m tube.fast.bqst_export`. `BqstTubeTests` checks the C++ model
  against the fixture, plus the larger reference test vectors when `BQST_TUBE_VECTORS` points at them, and
  the release limits (bypass, fade, Drive moves, compensation rate). `BqstTubeRender` renders the model from
  a runtime voicing file (`bqst_export --runtime`) without a rebuild; `BqstTubeTests ... --runtime <file>`
  proves that path bit-identical to the compiled data.
- **Grit autogain** (`src/BqtGritHybridParams.h`): `uv run tools/grit_model/calibrate_program.py --render
  <BqstRender> <clips...>` fits the table from full-mix clips (minus the median integrated-LUFS change per
  Drive, Autogain off) and writes an anonymised report, `tools/grit_model/program_calibration.json`
  (clips named "clip 1..N" only); `--export-existing` regenerates the header from the report.
- **Cream** (`src/BqtCreamParams.h`): `cd tools/cream_model && uv run python -m density.bqst_export`.

After any regeneration run `scripts/check.sh` and the golden render (`BqstGoldenRender`, see `AGENTS.md`).

## 1.4.0 render changes

Golden render, nine Cream/Grit/EQ scenarios plus five bloom scenarios (10–14), 382,976 bytes each:

| Change | Scenarios moved |
|---|---|
| Vintage at full strength at every Drive | 2 and 8 (start-up ramp only) |
| bloom added | 10–14 are new |
| Grit autogain refit on program material | 4, 8 and 9 (Grit with Autogain on) |

First nine scenarios, SHA-256 after all three changes:
`e104fb6719335c54460dff0c6102b3c91d49fa755396ea96f62dcb9644a5bef4`; full file
`558a31b5b315912149276d44bd8cea912301f7fad04d293aa6b49b37c4a2501d` (native arm64, Apple clang; bloom data as
released, with its taper bridged over Drive 5.5–7.5 dB).
Scenarios 1, 3, 5, 6 and 7 are byte-identical to 1.3.3.

## Frame log

Quit the host, then start its executable from Terminal with a writable log path:

```sh
BQST_FRAME_LOG="$HOME/Desktop/bqst-frames.log" "/Applications/Your Host.app/Contents/MacOS/Your Host"
```

The variable is read when each BQST editor opens. An unset/empty value disables
logging; an invalid path leaves it disabled. Output appends, so use a fresh path
for each capture and open one BQST editor for an unambiguous trace. No parameters,
presets or saved state are changed. Close the editor to stop logging.

A background writer flushes one line per second even when the host message thread
is stalled. `interval_ms` is the actual reporting interval. `frames` counts completed
display-refresh callbacks, `gap_max_ms` and `gap_p95_ms` describe callback entry gaps
(nearest-rank 95th percentile), and `gaps_gt25`/`gaps_gt50` count gaps strictly above
25/50 ms. Gaps cross reporting boundaries; a stall appears in the gap statistics
when the next callback completes. A zero-frame interval itself indicates no
completed display callback, including when the editor is hidden.

`callback_ms`/`callback_max_ms` are total/maximum time inside display callbacks;
`timers`, `timer_ms` and `timer_max_ms` are the count and total/maximum time inside
the 60 Hz editor timer. Times are wall-clock milliseconds, including any OS
preemption. `audio_blocks_per_s` is the processor's block count divided by the
actual interval; `samples_per_block` is its mean host block size (zero if idle).
Audio counters are sampled atomically and are approximate at interval boundaries.
`native_frames`, `painted_frames` and `mixed_frames` count callbacks ending with
both needles native, both painted, or one of each. `dropped` counts diagnostic
events discarded if the bounded queue fills while disk I/O is slow; such intervals
are incomplete. Disk writing never runs in either editor callback or audio processing.

On macOS a native needle is not moved by those display callbacks: the editor's needle
clock (a display link bound to the screen the editor's window is on, running on its
own thread) moves it at every refresh of that screen, however often the host lets the
message thread run (`src/BqtVuNeedleLayer.h`). Anything BQST paints over a needle's
sweep either reports its opaque shape (`bqst::vu::OpaqueCover`: the About card, the value
readout), and the needle layer is masked by that shape so the needle stays native and
still passes behind it, or it does not, and that needle is painted instead. A shape is a
rounded rectangle, which the mask cuts out exactly; the cover paints its fill from the same
shape. The editor re-presents the needles in the same turn as a cover is shown, hidden or
moved, so no frame pairs a cover with an old mask. One limit: on the one-pixel antialiased
fringe of a cover the result is a layer above the paint, not the needle painted under the
cover. Where the cover has coverage `a` over needle N, cover colour C and face B, the
screen shows (1-a)N + a(aC + (1-a)B) instead of (1-a)N + aC, a difference of a(1-a)(B-C),
at most a quarter of B-C. These fields
show its real rate next to the callback rate above:

- `refresh_hz`: the clock's display link refresh rate (the screen's current rate);
  0 until the clock has ticked once.
- `screen_max_fps`: the maximum refresh rate macOS reports for that screen (macOS 12+;
  0 if unknown). A 60 here means the screen itself is limited to 60 Hz (for example a
  ProMotion panel set to a fixed 60 Hz, or an external display).
- `needle_presents_per_s`: changed needle positions the clock committed to the system
  compositor per second of the actual interval (one commit moves both needles). The
  clock commits only when a reading changed, so it should equal `refresh_hz` whenever a
  native needle is moving, at any host buffer size (the reading is the movement played
  back on the wall clock, see `bqt::MeterCapture::displayLevel`), even in an interval
  with `frames=0`. It is 0 while the needles stand still (bypassed and at rest, or fully
  released) or both are painted (a cover over them that does not report its shape; the
  clock stops then).
- `needle_gap_max_ms`: the longest time between two consecutive commits in the
  interval, while the clock was running (a refresh skipped because the message thread
  was changing a needle at that instant shows up here). A needle that stood still for
  more than 250 ms starts a fresh measurement when it moves again.
- `needle_cpu_ms`: CPU time the clock thread spent inside its ticks during the
  interval (path, Core Animation commit). At 60 Hz it measured about 3 ms per second
  on an M-series Mac, so about 6 ms per second (0.6% of one core) at 120 Hz.

A commit is what this process controls. That the window server then shows each one on
screen is proven by `BqstVuNeedleTests`, which captures its own window with
ScreenCaptureKit while the message thread is stalled or throttled to 30 events per
second (it needs Screen Recording permission for the terminal running it, and says
SKIP without it).
