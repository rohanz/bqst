# BQST Agent Guide

This file is for AI coding agents working on BQST. Read it before changing code.

Machine-specific values — the user's custom DAW VST3 folder, the website repo
location, and the Developer ID signing cert hash — live in `AGENTS.local.md`, a
gitignored, local-only companion to this file (kept out of this public repo). Read it
for the concrete local paths/identifiers; if it is missing, ask the user.

## Project

BQST is a JUCE/C++ audio plugin with VST3, AU, and Standalone targets. It is a 500-series-inspired mastering tone tool: a Baxandall-style EQ module feeding a saturation module.

## Build And Install

Configure release builds when needed:

```sh
scripts/build-macos-release.sh
```

The default release build is universal macOS and must include both Apple Silicon
and Intel slices, pinned to `CMAKE_OSX_DEPLOYMENT_TARGET` macOS 10.13. These are
now defaulted in `CMakeLists.txt` (each overridable with `-D`), so even a plain
`cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release` produces a universal
10.13 build; do not let a release build inherit the build machine's macOS
version. Verify with:

```sh
lipo -info build-release/BQST_artefacts/Release/VST3/BQST.vst3/Contents/MacOS/BQST
lipo -info build-release/BQST_artefacts/Release/AU/BQST.component/Contents/MacOS/BQST
otool -l build-release/BQST_artefacts/Release/AU/BQST.component/Contents/MacOS/BQST | grep -A3 LC_BUILD_VERSION
```

Standalone only:

```sh
cmake --build build-release --config Release --target BQST_Standalone -j 8
```

After building, install local test bundles, clear xattrs, ad-hoc sign, and verify:

```sh
scripts/install-local.sh
codesign --verify --deep --strict "${BQST_VST3_DIR:-$HOME/Library/Audio/Plug-Ins/VST3}/BQST.vst3"
codesign --verify --deep --strict "$HOME/Library/Audio/Plug-Ins/Components/BQST.component"
```

Use `BQST_VST3_DIR=/path/to/custom/vst3 scripts/install-local.sh` if a DAW scans a nonstandard VST3 folder.

The user's DAW scans a custom VST3 folder (absolute path in `AGENTS.local.md`); install
the VST3 there via `BQST_VST3_DIR`. The AU still must go to
`~/Library/Audio/Plug-Ins/Components`; there is no VST2 build.

## Fast Local Checks

For day-to-day work, prefer a native (non-universal) build and the check script,
which is the same gate CI runs (`.github/workflows/ci.yml` runs `scripts/check.sh` on
every push and pull request):

```sh
scripts/check.sh   # configure native arch, build VST3 + unit tests, run ctest, codesign --verify, pluginval s10
```

Env overrides: `BUILD_DIR`, `STRICTNESS`, `PLUGINVAL`.

The VST3 straight out of the build tree must pass `codesign --verify --deep --strict` (hosts refuse a
broken seal). JUCE's post-build steps ad-hoc sign the bundle before writing
`Contents/Resources/moduleinfo.json`; when the binary is not already linker-signed (every universal build)
that seal then misses the file. `CMakeLists.txt` re-runs JUCE's signing check after the manifest step,
and `scripts/check.sh` verifies the signature. The AU gets the same post-build check (a relink leaves only the
linker's signature on its binary, which does not seal the bundle) and the same verification in check.sh.

Unit tests live in `tests/dsp_tests.cpp` (pure `BqtDsp.h` helpers, no JUCE) and
`tests/chain_tests.cpp` (the real processor through `processBlock`; it also links
`tests/grit_precision_tests.cpp`, `tests/tube_tests.cpp`, `tests/compare_tests.cpp`, `tests/drive_sweep_tests.cpp`
and `tests/drive_jump_tests.cpp`) and
`tests/cream_model_tests.cpp` (the Cream model against its Python fixture) and
`tests/tube_model_tests.cpp` (`BqstTubeTests`, the bloom model, see Tube model workflow), all
gated by `BQST_BUILD_TESTS` and registered with CTest. `BqstGoldenRender` (not a CTest) renders
fixed scenarios to raw float32 for bit-exact refactor checks: render before, refactor,
render after, `cmp`. Each scenario is 382976 bytes (1 s, stereo, 48 kHz in 256-sample blocks).
Scenarios 10–14 are Tube (bloom) and change whenever the Tube reference is re-exported; for
Cream/Grit/EQ checks compare the first nine scenarios only
(`head -c 3446784 out.f32 | shasum -a 256`). Of the first nine, 4, 8 and 9 use Grit; the other six are Cream/EQ
only. The single-model Grit change in 1.3.1 changes only scenario 8 (formerly Legacy).
Scenarios 1–7 and 9 remain byte-identical to 1.3.0 (1.3.1–1.3.3 full render SHA-256
`bbd7d81b8d461e764326d9cbbe1d79493ddad0554054a3d64a5741f779a3157c`). Removing the Vintage
fade-in (1.4.0) changes only the two Vintage scenarios, 2 and 8, and only
at start-up: every scenario starts with the Drive smoother at 0 ramping to its target over
20 ms, and while Drive is below 6 dB Vintage is now at full strength instead of ramped.
Scenario 2 (Cream 12 dB) differs for its first 11.8 ms; scenario 8 (Grit 12/6 dB) differs
for its first 430 ms, peak 0.0073 in the ramp and under 1.3e-5 after 20 ms, because the
differing Vintage history decays out through Grit's 5 Hz DC blocker. Everything after that,
and scenarios 1, 3–7 and 9 entirely, is byte-identical. Adding bloom left scenarios 1–9
byte-identical. Refitting Grit's Autogain table from program material (1.4.0) changes
only the three Grit scenarios, 4, 8 and 9 (all Autogain on); scenarios 1–3, 5–7 and 10–14
are byte-identical. Moving bloom's controls per sample across each control block (after 1.4.0) changes only the
bloom scenarios, 10–14, and only through their start-up: each starts with the Drive ramping from 0 over 20 ms, a
Drive move, and the different circuit history then decays (largest difference 0.004-0.024 in the first 100 ms,
under 4e-4 from 100 ms, about 1e-5 or less in the last 100 ms); scenarios 1–9 are byte-identical. Moving Cream's
and Grit's controls and compensation the same way changes scenarios 1–6, 8 and 9, again only through the start-up
Drive ramp (largest difference 5e-4 to 6e-3 in the first 20 ms, under 2.7e-3 from 20 ms, under 5e-6 from 100 ms;
Cream/EQ scenarios byte-identical again from about 0.5 s, the Grit ones decay to float rounding, about 1e-7, through
their DC blockers); scenario 7 (no saturation) and 10–14 are byte-identical. Moving Cream's Drive along its own
drive (`bqt::DriveMove`) changes only the Cream scenarios, 1, 2, 3, 5 and 6, and only through the start-up Drive ramp
(largest difference 0.03-0.06 in the first 20 ms, under 1.5e-3 from 20 ms, under 1.2e-4 from 100 ms, byte-identical
again from 0.58-0.68 s); the Grit scenarios 4, 8 and 9, scenario 7 and 10–14 are byte-identical. Native arm64 Release,
Apple clang 21: SHA-256 of scenarios 1–9 `19775fa19784b4c3ebb6664099edf62e8099a00c1e1def82574854f797ebb0e2`, all 14
`4999a44174976ed73abb1d757b31fa5160d102e82da423f364489e4f13f8a4c8` (before the Cream Drive path
`135f41ff23601653866a14ca490c3143d9eeb79e6f4df0bff1a8dd8ef50941a6`, all 14
`1e14556a56f34623d7936f87ae91dd6592ccd08aa06cd273596b840f9854c020`; before the Cream and Grit glide `e104fb6719335c54460dff0c6102b3c91d49fa755396ea96f62dcb9644a5bef4`, before the refit
`267301f2a5cc5371938b2b9c0bd806c6f8a9c9945b093291d976059fe1655cda`; toolchain-specific). Run `scripts/check.sh` before handing off or releasing.

## Public macOS Release Signing

Do not embed Apple account passwords, app-specific passwords, private keys, or
certificate exports in this repo.

For public distribution, use Developer ID signing and notarization. Required
local setup:

- Valid `Developer ID Application: Rohan Kulshrestha (3KJDR8Q6RL)` identity in
  the login keychain.
- Valid `Developer ID Installer: Rohan Kulshrestha (3KJDR8Q6RL)` certificate in
  the login keychain.
- Stored notarytool profile named `apple-notary` (backed by an App Store Connect API
  key — preferred). The older `bqst-notary` (app-specific password) still works as a
  fallback. The key id / issuer / `.p8` location are in `AGENTS.local.md`.

Because Codex sandboxing can hide keychain identities, keychain/signing commands
may need elevated execution. Check setup with:

```sh
security find-identity -v -p codesigning
xcrun notarytool history --keychain-profile apple-notary
```

Build, sign, notarize, staple, and verify the universal package:

```sh
scripts/build-macos-release.sh

PLUGIN_SIGN_IDENTITY="<Developer ID Application SHA-1 — see AGENTS.local.md>" \
INSTALLER_SIGN_IDENTITY="Developer ID Installer: Rohan Kulshrestha (3KJDR8Q6RL)" \
NOTARY_PROFILE="apple-notary" \
NOTARIZE=1 \
scripts/package-macos.sh
```

There are two `Developer ID Application` certs in the keychain with the same name, so
`codesign` cannot disambiguate by name — pass `PLUGIN_SIGN_IDENTITY` as the SHA-1 hash
from `security find-identity -v -p codesigning`. The exact hash used for releases is in
`AGENTS.local.md`; if it ever fails, use the other listed hash. The Installer cert is
not duplicated, so its full name works as `INSTALLER_SIGN_IDENTITY`.

Final verification:

```sh
# The version is read from CMakeLists.txt, so these never go stale after a bump.
ROOT_DIR=$(pwd); . scripts/lib/project-info.sh
pkgutil --check-signature "dist/BQST-$BQST_VERSION-macOS-universal.pkg"
spctl -a -vv -t install "dist/BQST-$BQST_VERSION-macOS-universal.pkg"
```

Expected `spctl` result includes `accepted`, `source=Notarized Developer ID`,
and the Developer ID Installer origin. Do not publish a package that reports
`no signature` or `invalid signature`.

`scripts/package-macos.sh` signs bundles **without** `codesign --deep` (Apple
discourages `--deep` for applying signatures; the VST3/AU bundles have a single
Mach-O and no nested code, so a direct sign is equivalent — `--deep` is kept only
for verification). It also hard-fails if `pkgutil --check-signature` reports a bad
installer signature when an installer identity was provided. The bundle ID is
`tech.ebraudio.bqst` (`BUNDLE_ID` in `CMakeLists.txt`); the AU/VST3 plugin identity
comes from the `RohK`/`Bqs1` codes, not the bundle ID.

Run `git diff --check` before committing.

## Publishing a Release

End to end, to ship a new version:

1. **Bump the version in one place** — `project(BQST VERSION ...)` in `CMakeLists.txt` — and
   add a `CHANGELOG.md` entry. Everything else derives from it: the installer
   `Distribution.xml`, `ReadMe.html`, `Welcome.html` and `BQST.iss` are generated by CMake
   from the `.in` templates beside them, and the packaging scripts read the version and bundle
   identifier via `scripts/lib/project-info.sh`. Do not reintroduce a hardcoded version
   anywhere. (Manufacturer is `EBR Audio Tech`; do not change the `RohK`/`Bqs1` codes — that
   breaks DAW recall.)
2. **Clean universal build** — `scripts/build-macos-release.sh` now wipes the build directory
   itself, because incremental Unix Makefiles builds do NOT regenerate the bundle
   Info.plist/moduleinfo (see Validation Expectations).
   Confirm both slices + version + identity with `lipo -archs` and
   `PlistBuddy -c 'Print CFBundleShortVersionString'` / the moduleinfo `Vendor`.
3. **Sign + notarize**: `NOTARIZE=1 scripts/package-macos.sh` (see Public macOS Release
   Signing). Result is `dist/BQST-X.Y.Z-macOS-universal.pkg` — Developer-ID-signed bundles
   (hardened runtime + secure timestamp) inside a signed, notarized, stapled installer.
   The notary status must be `Accepted` and `spctl -a -vv -t install` must report
   `accepted` / `source=Notarized Developer ID`. Spot-check a bundle with `codesign -dvv`:
   it should show `Authority=Developer ID Application`, `flags=...(runtime)`, a `Timestamp`.
4. **Publish the download (separate website repo).** The website repo path is in
   `AGENTS.local.md`; within it, `projects/bqst.md` is the project page and
   `downloads/bqst/` is the served download folder:
   - Copy the notarized pkg in:
     `cp dist/BQST-X.Y.Z-macOS-universal.pkg <website>/downloads/bqst/`
   - Point both download buttons in `projects/bqst.md` at the new filename (two
     `<a href="/downloads/bqst/BQST-...-macOS-universal.pkg" ...>` links).
   - Re-verify the served file with `spctl -a -vv -t install`, then commit + deploy the
     website repo. Old `BQST-*.pkg` in `downloads/bqst/` become orphaned and can be deleted.

## Source Layout

Important files:

- `src/BqtDsp.h`: small DSP constants and inline saturation/autogain functions.
- `src/BqtCreamModel.h`: the Cream saturation model (header-only, JUCE-free).
- `src/BqtCreamParams.h`: GENERATED Cream constants, taper, autogain and Vintage tables; do not hand-edit (see Cream model workflow).
- `src/BqtTubeModel.h`: the Tube (bloom) saturation model (header-only, JUCE-free), its per-rate tables and
  compensation slew.
- `src/BqtTubeParams.h`: GENERATED Tube constants, valve tables, taper and compensation tables; do not hand-edit
  (see Tube model workflow).
- `tools/cream_model/`: uv project that fits and exports the Cream and Tube models. Not part of this repo: it is a private
  checkout of `rohanz/bqst-research` at this path (gitignored). Without it the plugin still builds and tests.
- `src/BqtProcessorDsp.cpp`: audio processing, oversampling, EQ, saturation chain, metering, bypass crossfade.
- `src/BqtParameterLayout.cpp`: APVTS parameter definitions, default values, parameter names visible to DAWs.
- `src/PluginProcessor.h`: processor members and DSP object declarations.
- `src/PluginEditor.cpp`: editor construction, attachments, button setup, top bar help strings.
- `src/BqtEditorLayout.cpp`: faceplate painting and component layout.
- `src/BqtEditorInteraction.cpp`: undo behavior, linked control mirroring, tooltips/readouts, hover behavior.
- `src/BqtEditorWidgets.cpp/.h`: custom look-and-feel, knobs, buttons, VU meters, readout bubble.
- `src/BqtMetering.h`: the VU movement (`bqt::MeterCapture`, run on the audio thread) and the display
  reading the needles draw. `src/BqtVuMeter.cpp`: the meter face and needle; `src/BqtVuNeedleLayer*`: the
  macOS native needle layer and the display-link clock that moves it.
- `src/BqtPresetManager.cpp/.h`: factory/user preset handling.
- `tests/dsp_tests.cpp`: dependency-free unit tests for `BqtDsp.h`.
- `scripts/check.sh`: local build + unit test + pluginval check.
- `assets/`: embedded UI image assets.

## Real-Time Safety

`processBlock` and everything it calls run on the audio thread and must stay
allocation-free and lock-free. These rules are enforced in the current code —
keep them:

- **No heap allocation on the audio thread.** Update IIR coefficients in place
  with `juce::dsp::IIR::ArrayCoefficients::makeXxx` (returns a `std::array` by
  value), never `Coefficients::makeXxx` (which `new`s a ref-counted object every
  call).
- **No string parameter lookups.** Read parameters through the cached
  `std::atomic<float>*` pointers in `paramPtrs` (populated once by
  `cacheParameterPointers()`), not `getRawParameterValue(prefix + "...")`. Never
  build a `juce::String` on the audio thread.
- The static saturation tone filters are rebuilt only when the sample rate or the
  vintage flag changes (`updateSaturationToneFilters` early-returns otherwise).
  That rebuild can run on the audio thread (structural changes), and it calls
  `TubeModel::prepare`, so everything rate-dependent for Tube is built in
  `prepareToPlay` for every rate the saturation can run at (`TubeRateTables`: host
  rate x 1/2/4/8; `TubeHeavyTables` once per process) and `prepare` only selects.
  With shared tables `TubeModel` never builds or allocates: a rate that is not a
  built one (e.g. a host whose `getSampleRate()` differs from `prepareToPlay`'s
  rate) takes the nearest built rate's table, and before the first build it passes
  the signal through. Only a model without shared tables (tests, tools) builds its
  own; `TubeModel::ownTableBuilds` counts that, and the tests check it stays put.
- Drive, pre-drive gain and mix are smoothed per sample inside `processSide` (do not go back to
  `SmoothedValue::skip`, which steps once per block and zippers on automation). All three types share one
  control block, fixed in host time (16 host samples) with its phase kept across host blocks: at each block start the
  model's Drive-dependent controls are recomputed for the Drive predicted at the next block's start and move there per
  sample (bloom inside `TubeModel`, Cream and the captured Grit path through `bqt::ControlGlide`, Grit's captured
  alignment and colour likewise), and the drive-derived autogain ramps per sample (`TubeAutoGainRamp`, for every
  type). With the Drive held nothing moves. The Autogain on/off blend is smoothed per sample.
- The Drive smoother ramps the knob linearly over 20 ms; Cream takes that ramp's progress along its own drive
  (`bqt::DriveMove`, `src/BqtDrivePath.h`): a Cream move runs linearly in the drive the clipper sees, mapped back to
  the knob value that then goes to the model, the colour ramp and the autogain as before. Its taper rises about ten
  times faster per knob dB below 1 dB than above, so a linear knob ramp to or from 0 bent the output there. Each new
  target (and an oversampling change, or a change away from Cream, during a Cream move) starts a new 20 ms move from
  the knob reached; a change to Cream during a move keeps the move's remaining time; both ends are
  the exact knobs, so a held Drive reaches the DSP unchanged. Grit and bloom keep the linear knob ramp: for bloom the
  same mapping through its internal drive (dB) was measured and left out (its remaining roughness on fast moves is the
  valve stages settling, and the level moved further from the held levels). A Cream move costs about 20 ns per
  processed sample (the inverse taper lookup), only while the Drive moves.
- Latency is reported off the audio thread: the audio thread only stores the new
  value in `currentLatencySamples` and raises `latencyNeedsReporting`; the
  processor's 20 Hz timer calls `setLatencySamples()` on the message thread
  (`prepareToPlay` reports directly).
- `processBlock` clears unused output channels and returns early if handed fewer
  than two channels.
- VU meters: the audio thread runs the needle's movement (`bqt::MeterCapture`, 1 ms steps in sample
  time) and only publishes it: one atomic store per 1 ms position into a fixed ring, and a lock-free
  snapshot per push. Readers (the native needle's display-link clock, the painted needle's timer) call
  `getMeterDisplayLevel` / `MeterCapture::displayLevel`, which plays those positions back at the audio's
  own clock (each block from when its callback has processed it, 1 ms late, later only if blocks come late),
  so the needle moves at every screen refresh with the same path and timing at any host buffer size. `getMeterLevel` is the movement itself (it steps once per host block). Keep
  any further display work on the reader side.

The DSP unit tests and `pluginval --strictness-level 10` (both run by
`scripts/check.sh`) guard these — keep them green.

## DSP Signal Flow

Overall:

```text
input
-> input trim
-> EQ module, if enabled
-> saturation module, if enabled
-> output
```

EQ and saturation can independently run in L/R or M/S.

Saturation module:

```text
dry copy saved
-> Grit: 75% original branch (guards, tone, pre-drive, shaper, Vintage, DC blocker)
       + 25% aligned captured branch (own tone/shapers/DC blocker, separate Vintage)
   Cream: Cream model (own emphasis, clipper, even-harmonic path, de-emphasis, DC blocker)
       -> vintage top rolloff, if enabled
   Tube (bloom): Tube model (own filters, valve stages, transformer, colour; double precision)
       -> vintage top rolloff (Cream's shelf), if enabled
-> wet autogain
-> mix with dry copy
-> output trim
```

Cream and Tube bypass the pre-drive gain, the low guards and the shared DC blocker: each model takes
the Drive knob through its own taper and carries its own tone shaping and DC removal.

Keep this order unless there is a strong reason to change it. In particular, autogain should not be inside the nonlinear waveshaper path. It should compensate the wet signal before dry/wet mix. Output trim is the final manual trim for the blended saturation side.

## EQ Design

The EQ is Baxandall-style broad tone shaping, not a parametric EQ.

Frequency positions in `BqtDsp.h`:

```cpp
lowShelfFrequenciesHz  = { 74, 84, 98, 116, 131, 166, 230, 361 };
highShelfFrequenciesHz = { 1600, 1800, 2100, 2500, 3400, 4800, 7100, 18000 };
```

Shelf gain range is `+/-6 dB`. Shelf Q is `0.38`. Coefficients come from `bqt::makeMatchedShelf` (`BqtDsp.h`, a matched shelf design) and run in JUCE IIR filters. Frequencies are clamped to `0.42 * currentSampleRate` as a safety measure.

## Oversampling

Only the saturation stage is oversampled. The EQ is linear and runs at the host
rate (its decramped shelves track the analog prototype there):

```text
host block
-> input trim + EQ (host rate)
-> processSamplesUp
-> currentSampleRate = hostSampleRate * oversamplingFactor
-> saturation stage
-> processSamplesDown
```

Choices are Off, 2x, 4x, 8x (IIR half-band polyphase), with separate realtime and
render parameters. Latency comes from the active oversampler and is reported via
the latency flag and timer (see Real-Time Safety). A factor change (including the
realtime -> render switch) is a structural change: it lands at the bottom of the 4 ms
structural fade, where the saturation smoothers are re-rated and the oversampler, the
saturation state and the dry delay lines are reset. Structural changes are adopted on
the sample the fade reaches zero (`processSubBlock` stops there), so the silent gap
never depends on the host block size.

## Saturation Algorithms

Saturation type values:

```cpp
SaturationType::density     // UI label: Cream
SaturationType::transformer // UI label: Grit
SaturationType::tube        // UI label: bloom (effective type only, never stored in SatType)
```

**Type parameters and compatibility.** `aSatType`/`bSatType` stay two-choice (Cream, Grit) so saved
sessions, presets and host automation keep their meaning (adding a third choice would have moved every
normalised value). The third type is called **bloom** everywhere a user sees it (faceplate, host parameter
name, presets, help, manual, changelog); in code it is Tube (`bqt::TubeModel`, `SaturationType::tube`,
`satTube`). The displayed lamp labels live in `bqt::editor::satTypeLabels`. Tube is the
separate global bool `satTube` (host name "Bloom", appended after all older
parameters): when on, both sides run Tube whatever their SatType says; a session or preset without it
loads with it off. The processor resolves the effective type into `StructuralConfig::satType`, so every
type change, including Tube on/off, goes through the structural fade.

Drive parameter is `0..18 dB`. Internally:

```cpp
drive01 = driveDb / 18
pre-drive gain = driveDb * 0.40   // Grit only
color = min(1, drive01 * 3)       // linear colouration ramp, full strength at 6 dB
```

At `0 dB` with Vintage off, saturation is exactly bypassed. This is intentional. The curves must ramp continuously from zero drive; do not reintroduce fixed minimum saturation that turns on abruptly at `0.1 dB`. The colour ramp covers every linear colouring (Cream's emphasis/de-emphasis tilt and DC blocker, Grit's tone filters, guards and DC blockers) except Vintage, which is not ramped (see Vintage).

### Cream

Cream is smooth, dense and polished: thick low end, harmonic density through the mids and
top, gentle peak rounding. It is a fitted model, implemented in `src/BqtCreamModel.h`
(header-only, JUCE-free, one stateful instance per side, run in double precision at the
oversampled rate). Per sample:

```text
u   = emphasis(x)                      high shelf emphHz, Q emphQ, +emphDb
z   = drive * inputLevel * u
v   = (clip(z + bias) - clip(bias)) / (drive * inputLevel)
      clip(x) = x / (1 + |x|^knee)^(1/knee)          soft-knee clipper, small bias
v  += lf2Gain * drive^lf2Slope * LP1(z, lf2Hz)^2 / (drive * inputLevel)
      (low-passed even-harmonic path: low-end thickening)
v   = deemphasis(v)                    high shelf emphHz, Q emphQ, post gain (see below)
out = v + (DCblock(v) - v) * color     Cream's own DC blocker (dcBlockerHz = 5 Hz), colour-blended
```

- **Drive** is the knob mapped through the generated taper table `knobDrive[]` (0.25 dB
  steps, linearly interpolated; strictly increasing, which `bqt::DriveMove` relies on to invert it). The taper is perceptually even (nonlinear energy rises
  linearly in dB with the knob) and starts at exactly 0, so knob 0 is an exact bypass and
  the clipper and even-harmonic path vanish continuously as drive goes to 0. Low knob
  settings are real low drive, not a wet/dry blend.
- **Net tilt is colour-ramped.** The emphasis/de-emphasis pair is not an exact inverse (a
  small net lift above about 1.2 kHz). The de-emphasis gain is interpolated as
  `post = -emphDb + (deemphDb + emphDb) * color`, with the same colour ramp as Grit (full
  at 6 dB of knob), so drive 0 is flat and 0 → 0.1 dB is continuous.
- **No pre-drive gain, no low guard, no shared DC blocker.** The model owns its gain
  structure and DC removal; the Low-End Guard is Grit-only.
- Coefficients and drive are refreshed at `controlRateInterval`; model state is reset
  through the shared saturation-state reset. Nothing allocates on the audio thread, and the
  model adds no latency.

**All constants live in the generated `src/BqtCreamParams.h`** (namespace `bqt::cream`:
`knee`, `bias`, `emphHz`, `emphQ`, `emphDb`, `deemphDb`, `lf2Gain`, `lf2Slope`, `lf2Hz`,
`inputLevel`, `dcBlockerHz`, the taper table `knobDrive[]`, the Cream autogain table
`autoGainDb[]` and the Vintage shelf). Never hand-edit it; regenerate it with
`cd tools/cream_model && uv run python -m density.bqst_export` (see Cream model workflow).
Vintage is the intentional additional top-softening control.

### Cream model workflow

The model pipeline lives in `tools/cream_model/` (a uv project: fitting, export, taper and
autogain generators, evaluation; results and the research report in
`tools/cream_model/results/`). It is a separate private repo (`rohanz/bqst-research`) checked
out at that path and gitignored here; clone it there before changing Cream:
`git clone https://github.com/rohanz/bqst-research.git tools/cream_model`. To change Cream:

1. **Refit** in `tools/cream_model/` (the fit writes its JSON under `results/`).
2. **Export:** `cd tools/cream_model && uv run python -m density.bqst_export`. This writes
   `src/BqtCreamParams.h`, the port fixture `tests/data/cream_fixture.bin` and
   `results/bqst_export.json`, and prints the knob position of each calibration landmark.
   Commit the header and the fixture together.
3. **Test:** build and run `ctest`. `BqstCreamTests` (`tests/cream_model_tests.cpp`) checks
   the C++ model against the Python fixture to 1e-9 relative, plus exact bypass at 0,
   continuity from 0 to 0.1 dB, bounded output at every oversampling rate, sample-rate
   independence, a monotonic taper starting at 0 and a sane autogain table. Never loosen the
   fixture tolerance; a mismatch is a port defect.
4. **Local regression check:** build the VST3, then
   `cd tools/cream_model && uv run python -m density.regress [path/to/BQST.vst3]`. It renders
   the reference clips in `references/density/` through the built plugin and prints tone,
   distortion, peak-rounding and null tables against the reference captures. The WAVs are
   gitignored, so this check is local only and not part of CI.

### Grit

Grit is one model as of 1.3.1: 75% complete original Grit plus 25% captured hardware
whole-path model. This is the unchanged sound formerly called Hybrid (the default since
1.2.0). There is no `gritRevision` / Grit Model host parameter or revision switching.
Older sessions and presets load regardless of the revision they carry; it is ignored.
This intentionally changes older Legacy/Captured projects. Cream, EQ and existing
Hybrid projects remain byte-identical. The state writer uses v3 (presets are still written as v2 for 1.3.0); all older
versions remain readable. State loading removes obsolete revision nodes before adoption.

The original branch lives in `src/BqtLegacyGrit.h` (`LegacyGrit<Sample>`: six tone
filters, shaper controls and DC blocker). The captured branch lives in
`src/BqtGritLabModel.h`: tone shaping, seven filtered odd shapers, four LF nonlinear
paths, fitted output knee and its own DC blocker. It bypasses the original branch's
pre-drive, guards and tone filters. The captured limiting has not been identified as
transformer versus amplifier/input limiting; do not call it a component-level
transformer simulation. Generate its constants/taper/alignment compensation with
`tools/grit_model/`; never hand-edit `BqtGritLabParams.h`. Keep the Python fixture
and generated header together.

Both branches run in double through coefficient design, filter state, shapers,
independent Vintage shelves, DC blockers and the sum, down to the final float wet
sample. Cream keeps its float Vintage filter. Do not move Grit back to float:
it lost LF gain at high processing rates and became marginal/unstable at 176.4/192 kHz
with 8x. `tests/grit_precision_tests.cpp` (in `BqstChainTests`) guards pole stability,
design LF gain within 1e-6 dB at 44.1–192 kHz x Off–8x, 30 s programme plus 5 s silence
at 176.4/192 kHz x8, Vintage response and 20–200 Hz level consistency across oversampling.

Grit tone filters:

```cpp
transformerLowDrive   = low shelf 165 Hz, Q 0.62, +1.10 dB
transformerLowRestore = low shelf 165 Hz, Q 0.62, -0.70 dB
transformerWeight     = peak 245 Hz, Q 0.72, +0.55 dB
transformerTop        = high shelf 7.8 kHz, Q 0.50, -0.75 dB
```

The low-drive/partial-restore pair makes low and low-mid content hit the nonlinear stage harder without simply adding a large final bass boost. The top filter is intentionally mild. It rounds Grit without making it dark.

### Grit branch blend

Grit is 75% complete original branch at the original Drive value plus 25% complete captured branch
at an independently remapped value (`GritHybrid::capturedKnob`). Never remap the old
contribution or the whole blend. The captured branch has independent Vintage filter
state and nominal level alignment before summing. Static blend Autogain is measured
at the user knob value, without remapping again. Its generated table lives in
`BqtGritHybridParams.h`; regenerate using `tools/grit_model/calibrate_program.py` (program
material, see Autogain) with Autogain off. No identity-table bootstrap is required anymore.
See the README and independent-path phase/identity validation report.
The user approved this sound; do not retune it, including the slight loudness variation
at maximum Drive. Historical Hybrid/Legacy names remain in the shared implementation
to avoid needless churn; they name internal branches, not selectable models.

### Tube (bloom)

bloom is valve-style saturation, from gentle warmth to heavy drive. It is a port of the
reference model (`tools/cream_model`, `tube/fast/engine.py`), sample-equivalent to it, implemented in
`src/BqtTubeModel.h` (`bqt::TubeModel`: header-only, JUCE-free, one instance per side, double precision
at the oversampled rate). Per sample: LF emphasis -> parallel stage -> input filter -> valve stage A
(pentode mode) -> valve stage B (triode mode) -> output transformer -> transformer LF correction ->
normalisation -> drive-dependent brightness -> colour shelves -> LF de-emphasis. The header comment has the
detail; keep the kernel's structure when the reference changes and only re-export data.

- **No gain reduction.** The stage-B output envelope (`sBenv`, time constant `envTauMs`) is kept only as the
  **brightness envelope**: it sets how much of the 1st-order high-pass brightness is added
  (`brightMax x min(env / brightEnvRef, 1)`). Both valve stages always run; the drive is shared between them by
  one blend (pad law), held over the whole knob.
- **No skip.** The knob->drive taper is one continuous curve (generated data); the heavy end (standing current
  and bias-shift knee of both stages, push-pull parallel stage, extra drive linear in its ramp) acts from the
  internal drive `heavyD0`, about Drive 6.3 dB; the taper is a smooth monotone bridge over Drive 5.5-7.5 dB, so
  the internal drive crosses it without a step (`tests/drive_sweep_tests.cpp` checks the whole knob).

- **Knob 0 is an exact bypass.** The effect fades in from 0 over the first `tube::fadeKnob` of the knob
  (generated data): corners, colour and the wet blend follow a smoothstep weight, and leaving 0 starts the
  circuit from rest at the current operating point. With Vintage on the wet path still runs at Drive 0 and
  is exactly the Vintage shelf (see Vintage).
- **Control rate.** `TubeModel::setKnob` runs once per control block, fixed in host time (16 host samples,
  so 16 x the oversampling factor at the processing rate). It recomputes the controls when the knob moved.
  The processor passes the Drive predicted for the next block's start and the block length
  (`setKnob(knob, glideSamples)`): the controls then move per sample across the block, the gains that multiply each
  other geometrically (one constant ratio per sample, so their products stay exact) and the rest linearly, and the
  running circuit follows them per sample (`rebias` against the moving controls). A move to knob 0 runs to knob 0's
  controls (wet weight 0, where the kernel returns its input exactly) and becomes the bypass at its end; starting
  from rest (leaving knob 0, after a reset) starts at the new knob at once, as before, whatever ran before. So a fast Drive move has no
  corner at the block starts (the reference, and `setKnob(knob)` without a glide, switch the controls and move the
  operating point once per block, which showed as 16-sample steps on fast moves). With the knob held nothing moves:
  the output is bit-identical to the reference path. The fixture and vector tests use the reference path. A move
  costs about 40 ns per processed sample on top of the held cost (rebias and the blend), only while the Drive moves.
  The control-block phase and the compensation ramp persist per side across host blocks
  (`tubeAutoGain`, reset with the slew), so knob updates, slew steps and the output do not depend on the
  host block size (`BqstChainTests` renders blocks of 1, 16, 17, 31, 64, 256 and a varying sequence).
- **One voicing.** BQST compiles one voicing, the reference's `main` (`bqt::tube::voicing`); the reference's other
  voicings are not exported.
- **Gentle-range layer.** With weight g = 1 - h (the heavy-end smoothstep over
  `heavyD0`..`heavyD1`, from the taper drive) it scales the LF emphasis, moves the brightness-envelope time
  constant from `envTauMs` toward `gentleTauMs` and scales the parallel amount, all in `applyKnob` (control
  rate; no per-sample code, no state); each step runs only when g > 0, as in the reference.
- **Precomputed tables.** `TubeRateTables` (parallel stage grid table at host rate x 1/2/4/8)
  is built in `prepareToPlay`; `TubeHeavyTables` (heavy-end operating points) once per process. On the
  audio thread they only give guesses for the reference's bisections, so results stay bit-identical.
- **Robustness.** Inputs beyond +-100 are clamped; a non-finite input or state resets the circuit to rest.
- State resets through the shared saturation-state reset (prepare, structural changes such as type,
  Vintage and oversampling). The model adds no latency, so latency is the same for every type.

**All constants live in the generated `src/BqtTubeParams.h`** (namespace `bqt::tube`: the voicing's stage
constants and tables, knob->drive taper, compensation table, fade constants). Never hand-edit it. The
header is public: the exporter maps the reference's internal names to generic ones (stage A/B, input filter, output
transformer) and refuses to write any hardware name.

### Tube model workflow

The reference and its exporter live in the private model checkout at `tools/cream_model/` (see Cream
model workflow), in `tube/fast/` with per-voicing parameters in `results/tube/fast/params.json` (only `main` is exported). To update
bloom after the reference changes:

1. **Export:** `cd tools/cream_model && uv run python -m tube.fast.bqst_export`. This writes
   `src/BqtTubeParams.h` and the port fixture `tests/data/tube_fixture.bin` (`--out <checkout>` targets
   another checkout; an unchanged header keeps its timestamp; `--params <file>` exports from another
   parameter file, either the params.json layout or a port JSON such as `results/tube/fast/tube_fast_port.json`,
   and the header records that file's sha256). Commit the header and the fixture together. Only port code changes by hand if the kernel's structure changed.
2. **Test:** build and run `ctest`. `BqstTubeTests` (`tests/tube_model_tests.cpp`) checks the C++ model
   against the fixture (1e-9 x RMS, or 10x the reference's own 1-ulp sensitivity per case for the
   ill-conditioned heavy end; never loosen it), exact bypass at 0, continuity from 0 and a monotonic fade up to
   its end (Drive 1.8 dB), bounded output and decay to silence at every rate, rate independence, Drive
   trajectories (silence below -80 dBFS; music: sample peak during and after the move at most 1 dB over the held
   ends, sub-20 Hz at most 3 dB over the target held), the compensation rate (at most 0.12 dB per sample on a
   Drive jump), the compensation slew, non-finite recovery, no control-rate corners on Drive jumps (curvature at
   the block starts with the glided controls at most 1.1 x that of controls recomputed every sample; switched once per
   block it is 10-100 x), a held knob bit-identical with and without the glide, and that the guided
   bisections and shared tables equal the plain ones. It also checks the reference's larger test vectors (every
   manifest case of the `main` voicing at its own tolerance, the other voicings' cases skipped and counted, input
   from the manifest's float64 `input_<rate>.npy`; knob-0 Vintage-off cases bit-exact) when `BQST_TUBE_VECTORS` (CMake cache path, default
   `tools/cream_model/data/tube/fast_vectors`) exists, and skips them with a message otherwise. `tests/tube_tests.cpp` (in `BqstChainTests`) covers the processor
   side: parameter layout, selection, bypass and Vintage at Drive 0, autogain, the click-free type switch,
   the fast downward Drive sweep (18 -> 2 dB in 0.2 s: 50 ms level at most 0.1 dB and sample peak at most
   0.5 dB over the louder held end), re-prepare, state and preset compatibility. `tests/drive_sweep_tests.cpp` (also in `BqstChainTests`)
   sweeps every Drive a host can set (0.1 dB steps, 4x, Autogain off and on) through the whole plugin and bounds each
   0.1 dB step and kink (second difference) of the output level (1 kHz sine, pink noise) and of H2/H3 relative to the
   fundamental, so a step in generated data (taper, compensation) fails; `BQST_DRIVE_SWEEP_ALL=1` adds Cream and Grit
   for information, `BQST_DRIVE_SWEEP_DUMP=<csv>` writes the points. These bounds are the release limits
   for bloom, each with its measured value in a
   comment beside it. `tests/drive_jump_tests.cpp` (also in `BqstChainTests`) jumps the Drive (18 -> 6, 6 -> 18,
   18 -> 0, 0 -> 9 dB; Autogain off and on; oversampling off, 2x, 4x), and interrupts and reverses moves with a second
   change inside a host block, and bounds the output's curvature during the move against the worst held Drive the
   move passes, for bloom, Cream and Grit. The limits that need the
   reference drum/mix clips are checked outside CTest (step 4).
3. **Golden render:** scenarios 10–14 change with the reference; scenarios 1–9 must not (see Fast Local
   Checks).
4. **Evidence tools (not CTests):** `BqstRender <in.wav> <out.wav> [id=value ...] [--render]` renders a WAV
   through the real processor, latency-aligned (`--list` shows parameters, `--state [id=value ...]` prints the
   state a host would save; the model checkout's
   `tube/fast/bqst_evidence.py` drives it). `BqstTubeBench [out.md]` times one instance (Drive 0, bloom,
   Cream, Grit, model alone) at 44.1/48 kHz and every oversampling factor; `--trajectory clip.f64` and
   `--silence` run the reference's Drive-move protocol through the whole processor (`--trajectory` exits 1 if a
   move breaks a release limit: peak during/after <= 1 dB, sub-20 Hz <= 3 dB, short-term <= 1 dB with 0 ms above
   1 dB, sag >= -2 dB, quiet gap <= 3 dB).
   `uv run python -m tube.fast.bqst_evidence --bin <BqstRender> --bench <BqstTubeBench> limits` checks the
   clip-based release limits on the real plugin: no fizz (crest change <= 0 dB, knob 0.2-1.0), distortion rising
   (drum share never falls by more than 2 %, above 20 % at the top) and the Drive moves on the reference clips.
5. **Fast tuning renders without a rebuild (not a CTest):** `BqstTubeRender` runs the model alone on voicing
   data loaded at run time, so new parameters can be tried without regenerating the header:
   ```
   cd tools/cream_model && uv run python -m tube.fast.bqst_export --runtime /tmp/v.bin [--params file]
   BqstTubeRender /tmp/v.bin in.wav 'out_{drive}.wav' --drive 2:18:2 [--no-comp] [--threads N]
   ```
   `--runtime` writes only the runtime voicing file for `main` (no header, no fixture; same derivation as the
   header, layout in `bqst_export.py`). The tool runs at the WAV's own rate (no oversampling; whole-plugin renders
   stay `BqstRender`), each channel through its own instance, Vintage off, the knob held (`--drive` dB or
   `--knob` 0..1, lists and `a:b:step` ranges; jobs knob x channel run in parallel), compensation as the
   held-knob static gain (table x fade weight, as the reference renders and the static vectors; `--no-comp`
   for the kernel alone). `.npy` outputs are float64, others 32-bit float WAV. Only the voicing data loads at
   run time (`TubeModel::useVoicingData`, `tests/tube_runtime.h`; file version 3, one voicing); if a global constant in the file differs
   from the compiled header the tool refuses and a rebuild is needed. Proof that both paths agree:
   `BqstTubeTests <fixture> <vectors> --runtime <file exported from the header's parameter file>` checks every
   field and table and renders the fixture and every `main` vector bit-identically through both.

### Low-End Guard

The Low-End Guard is Grit-only; Cream does not use it (its low end is shaped by the model).
It is a pre/post shelf pair:

```cpp
saturationLowGuardPre  = low shelf 95 Hz, Q 0.55, -2.2 dB
saturationLowGuardPost = low shelf 95 Hz, Q 0.55, +2.2 dB
```

This reduces sub energy before the waveshaper, then restores bass after. It is meant to prevent 808s/kicks from dominating the saturation and creating high-frequency buzz. Because saturation is nonlinear, the shelves do not perfectly cancel when Drive is active; this is intentional.

If bass still gets too buzzy, consider drive-dependent low guarding rather than heavy static filtering.

### Vintage

Vintage is an optional top rolloff after saturation, used by all three types. It is a
fitted broad high shelf whose constants come from the generated header:

```cpp
vintage = high shelf bqt::cream::vintageHz (~13.6 kHz), Q vintageQ (~0.3), vintageDb (~-2.75 dB) when enabled
```

It is built in `updateSaturationToneFilters`. **Vintage is not colour-ramped**: when it is on,
its full shelf is applied at every Drive, including Drive 0, so there is no tonal step as
Drive leaves 0. That holds at every place it is applied: Cream's `vintage` shelf (also used by bloom, on its
wet signal), the original Grit branch's `gritVintage` and the captured branch's `hybridCapturedVintage`. To
make that possible, `processSide` runs the wet path at Drive 0 whenever Vintage is on (Mix 0
still skips it, so Mix 0 stays an exact bypass). At Drive 0 the Cream model, the Grit tone
filters and shapers and both DC blockers are exact identities and the autogain is exactly
unity, so the wet signal is exactly the shelf. With Vintage off, the shelves are designed at
0 dB and keep their old colour ramp only so Vintage-off output stays byte-identical; Drive 0
with Vintage off is still an exact bypass. Toggling Vintage is a structural change and goes
through the 4 ms structural fade. Until 1.3.3 Vintage faded in over the first 6 dB of Drive;
removing that made sessions using Vintage below 6 dB of Drive slightly darker (deliberate).
Keep it obvious enough to be a mode, but not so dark that it is only special-effect material.

## Autogain

Autogain is static, drive-based, and saturation-type-specific. It is not live RMS matching. This is intentional.

Why not live RMS/LUFS matching inside the plugin:

- it reacts to source material and can change saturation feel
- 808s/bass dominate RMS and can cause strange level changes
- it can behave like hidden compression/pumping
- LUFS is better for offline calibration than real-time per-block gain correction

Cream and Grit: evaluated once per control block (16 host samples, shared with Tube) at the Drive predicted for
the next block's start and ramped linearly per sample from the previous block's end value (`TubeAutoGainRamp`;
with the Drive held the ramp is flat at exactly the table value), applied to the wet signal before the mix: Cream
through `bqt::saturationAutoGain(drive01, type)` in `BqtDsp.h`, Grit through `GritHybrid::autoGain`. The Autogain
on/off blend is smoothed per sample. Tube: see below.

**Cream** is a lookup into the generated static table `bqt::cream::autoGainDb[]` (0.5 dB
knob steps, linearly interpolated; exactly 0 dB at knob 0). It is calibrated offline for a
median loudness change of 0 LU across a multi-material set (sine, 808, bassline, drum bus,
dense master, plus the model's calibration clips), and the generator prints the per-material
spread. The table is makeup gain, at or above unity everywhere (0 dB at knob 0, rising to
about +3.7 dB at 18 dB), because the model gets quieter as it compresses; that is expected.
Regenerate it only through
`cd tools/cream_model && uv run python -m density.bqst_export`; never hand-edit the values.

**Grit** uses `GritHybrid::autoGain`, the generated static blend compensation table in
`BqtGritHybridParams.h`, at the original user knob value (0.5 dB steps, linearly interpolated,
0 dB at knob 0, strictly decreasing to about -14.5 dB at 18). It is fitted on program material
(full mixes) for a median loudness change of 0 LU: per Drive, minus the median over the clips
of integrated LUFS out minus in, rendered by `BqstRender` with Autogain off. Regenerate with
`uv run tools/grit_model/calibrate_program.py --render <BqstRender> <clips...>`; the report
`tools/grit_model/program_calibration.json` names clips only as "clip 1..N", and must never
hold program file names or paths (some are private mixes). `--export-existing` rewrites the
header from the report. The older five-source fit (`calibrate_hybrid.py`,
`hybrid_calibration.json`) under-compensated real masters above about 6 dB of Drive and is
kept only as history; running it would overwrite the header.

**Tube** uses `TubeModel::compDbForKnob`, the generated compensation table in
`BqtTubeParams.h` (scaled in dB by the fade weight, so exactly 0 dB at knob 0), at the user knob value.
Like Cream's and Grit's it ramps per sample between control blocks; in addition, once per control block it goes
through a rise slew (`TubeCompSlew`, `tube::compRiseMs`; a falling target applies at once), and the gain ramps
linearly per sample between the slewed values at the block's start and the next block's start. The slew
keeps a fast Drive rise from overshooting while the valve stages build their heavy-drive offsets. Comes
only from the exporter; never hand-edit it.

The captured branch's `GritLabModel::autoGain` table and the original branch's
`saturationAutoGain(..., transformer)` formula are still required for
`GritHybrid::capturedAlignment`: captured compensation at the remapped knob divided
by original compensation at the user knob. These align the branches before summing,
even when the Autogain toggle is off. Do not remove or retune them as obsolete
standalone-model compensation. `tools/calibrate_autogain.py` also supplies the material
signals used by the blend calibration.

If retuning either type, use multiple sources and keep the behavior predictable.

## GUI And UX

The GUI is a hardware-inspired 500-series faceplate that resizes freely from a corner grip (75%-200%, fixed aspect ratio).

Design goals:

- cream knobs and VU meters on pink faceplates
- strict rack/panel layout
- minimal, analog-inspired, but not clunky
- use digital conveniences where useful: M/S routing per module, autogain, link controls, separate realtime/render oversampling

Top bar controls include presets, A / B, input trim, EQ mode/link, saturation mode/link, realtime/render oversampling, autogain, bypass. The `eqBypass`/`satBypass` parameters have no editor control; they stay for session compatibility and the DSP still honours them.

All faceplate text (`l/m`, `r/s`, `hf`, `freq`, `lf`, `drive`, `mix`, `output`, scale numbers) is painted in `paintRack`, not `juce::Label`s. The saturation panel has one centered `drive` label between the two drive knobs. Keep it aligned with the visual language of the EQ center labels (`hf`, `freq`, `lf`).

There is one sat type control (`satTypeButton`, editor-level), centred under the right-hand VU meter: the
cream and grit lamps stacked on the cap's left, the bloom lamp on its right, all three labels at the same
gap from their lamps. The vint. switch stays where it was and is enabled for every type.
Each click cycles Cream -> Grit -> Tube -> Cream and writes both sides as one undo step
(`bqt::editor::satTypeClickWrites`): Cream -> Grit sets `aSatType`/`bSatType` to Grit, Grit -> Tube sets
`satTube`, Tube -> Cream clears `satTube` and sets both SatTypes to Cream. The display is polled from the
timer and reads the parameters (`displayedSatTypeIndex`: `satTube` first, then side A's SatType); there are
no per-side SatType ComboBoxes any more.

Global bypass dimming is deliberately implemented as one editor-level `BypassOverlay` sibling above `rackComponent`, with bounds matched to the rack. Do not move this back into `RackComponent::paintOverChildren()` or into a rack child component: the VU meters repaint independently at 60 Hz, and child-level dimming can flash as a separate meter-sized rectangle during rapid bypass toggles.

The faceplate is expensive to draw (procedural grain), so `RackComponent::paint`
renders `paintRack` once into an offscreen image (at display scale, like the VU
meter's `rebuildStaticLayer`) and blits it, rebuilding only on a size/scale
change. Keep `paintRack` purely size-dependent — no per-parameter or live content
— or the cache will show stale pixels.

## Tooltips And Readouts

There are two timing classes:

```cpp
hoverHelpDelayMs  = 700 // explanatory help for buttons/menus/etc.
hoverValueDelayMs = 300 // value readouts for knobs/sliders
```

This is intentional. Help text should feel consistent with the JUCE tooltip delay; value previews can appear faster.

Sat type help is dynamic on the sat type control:

- Cream: "Combination of op-amps, transistors and diodes for a smooth, thick saturation."
- Grit: "Transformer-inspired saturation with firmer edge and bite."
- Bloom: "Valve-style saturation, from gentle warmth to heavy drive."

When the sat type changes while help is visible, update the visible readout immediately.

All hover help goes through this custom top-bar system (`setTopBarHelp`), including
combo boxes. There is no JUCE `TooltipWindow`; do not call `setTooltip` on controls
(it would show a second, redundant hint on hover).

## Linking And Undo

Linking happens in the processor, not the editor. While `eqLink` is on, side B (R/S) runs on side A's `LowGain`/`LowFreq`/`HighGain`/`HighFreq`; while `satLink` is on, on side A's `Drive`/`Mix`/`OutputTrim` (`eqSourceSide`/`satSourceSide` in `BqtProcessorDsp.cpp`). Side B's own parameters are ignored but kept. `SatType` is not linked: its one button always writes both sides.

Why: hosts like Ableton record undo per parameter, so the old editor-side mirroring (a linked move wrote both sides) cost two Command-Z steps. A linked move now writes exactly one parameter.

Behavior:

- Gains, drive, mix and trim go through the existing smoothers, so a link toggle just retargets them. Shelf frequencies are latched in `StructuralConfig` as the *effective* (linked) indices, so a link toggle that changes side B's frequency goes through the structural fade.
- Editor: while a group is linked, side B's knobs are attached to side A's parameter IDs (`updateLinkedAttachments`, polled from the timer so host/state link changes are picked up; also called on a link click). Re-pointing waits until no knob in the group is mid-drag. Nothing is mirrored slider-to-slider while linked.
- Unlinking with the button copies A's group values into B (`unlinkGroupFromUi`, one gesture per parameter, one plugin undo step with the link change) so nothing jumps. Unlinking via host automation or state restore does not copy: side B reveals its stored values.
- Control no longer temporarily unlinks a linked group. With the group unlinked, Control-drag still moves both sides (editor-side mirroring, `ctrlMirrorsBothSides`).
- Sessions saved linked with differing sides now play R/S at the L/M value.
- Continuous knobs and stepped frequency selectors should undo as one gesture, not tiny increments.

Undo support is implemented with editor-side snapshots (and, for Control-drags while unlinked, mirrored parameter gestures). This is intentional: APVTS is constructed with a null `UndoManager` and there is no `juce::UndoManager` member, so the editor-side snapshot stack is the source of truth. Be careful when changing linked control behavior; test Command-Z in Ableton, not only Standalone.

### A / B compare

`bqt::CompareSlots` (`src/BqtCompareSlots.h`, owned by the processor, message thread) keeps the two slots: the
selected slot is always the live parameters, the other is a stored snapshot of what a preset holds (every
parameter except `workflowParameterIds`). A switch
writes only the differing values, each as one complete host gesture (like an undo step), inside a
`CompareSlots::Recall` scope, and always goes through the 4 ms structural fade. The scope bumps the begun count
(part of `StructuralConfig`, so it starts the fade) before the first write and sets the committed count after the
last. From the begun count on, the audio thread stops reading the parameters and fades out the sound it had (the
held view in `refreshParameterView`); at the bottom of the fade it adopts the parameters only once committed ==
begun, holding silence there until then (`recallHolding`), and then lands the complete recalled sound at once
(`landRecalledSound` snaps every smoother to its target; the saturation state is reset as for a type change). So a
slow host listener can neither ramp a value nor start a second fade. A switch between identical slots does not
fade; undo/redo of a switch fades like the switch. Without A/B use the counters never move, so renders are
unchanged. The slots are not saved and are not a host parameter: `setStateInformation` captures the restored
parameters right after the restore and hands them to `CompareSlots::restored` (any thread but audio; published
under a mutex), which bumps the restore generation; the next message-thread use seeds both slots from exactly those
values with A selected, whatever automation has moved since. The editor clears its undo history when the restore
generation changes (`forgetHistoryIfRestored`), since its entries describe a sound that is gone. A switch or an
undo/redo carries the generation its values belong to (the seeded one when a switch picks its target, the
history's for an undo entry) and writes nothing more once a restore has moved it, rechecking after each gesture
start too, because hosts may restore from a parameter or gesture callback; `restoreFrame` likewise keeps the
restored slots. A preset load is
an ordinary edit of the selected slot. The editor's undo entries (`bqt::editor::EditState`, `EditHistory`) hold
the parameters and the slot frame (selected slot + the other slot's values), so a switch and a copy are one step
each; `tests/compare_tests.cpp` drives that history the way the editor does.

## Presets

Factory/user presets live in `BqtPresetManager`.

Do not save non-musical workflow state into presets:

- size
- render oversampling
- bypass-like workflow state, unless deliberately changed

User presets are `.bqstpreset` files under the app data location returned by `BqtPresetManager::getUserPresetDirectory()`.

Other preset/state behavior to preserve:

- Loading a user preset resets musical params to their defaults first (like the
  factory path) so presets are self-contained; `defaultValues` excludes workflow
  state, so this does not touch oversampling/bypass.
- `saveUserPreset` writes atomically (temp file + swap) and the editor reports a
  failure box; do not go back to writing the target file directly.
- Saved state and presets carry a version attribute (`bqstStateVersion` /
  `bqstPresetVersion`); branch on it to migrate if the format ever changes.
- The editor tracks the selected preset by a stable key (`factory:category/name`
  or `user:<path>`), re-resolved after each refresh — not a raw array index.
- Untrusted input is validated: `setStateInformation` checks the root tag and
  strips non-finite values; `setValueNotifyingHost` drops non-finite values and
  clamps to range. A crafted/corrupt preset must never reach the DSP as NaN
  (e.g. `roundToInt(NaN)` as a choice index).

## Validation Expectations

Before handing off plugin changes:

1. `git diff --check`
2. `scripts/check.sh` passes (build + unit tests + `pluginval --strictness-level 10`).
3. If DSP changed, briefly describe the signal-flow impact and what to test.

### Installing a build the user can actually test in a DAW

This bit us once — follow it exactly:

- **Build universal, not native.** `scripts/check.sh` builds native arm64 for
  speed, which is fine for validation but **must not** be installed for DAW
  testing: an arm64-only bundle will not load in a Rosetta/x86_64 host, and a
  native build can leave an **empty AU binary** (`.component/Contents/MacOS` with
  no executable), which is the "audio unit could not be updated" error. For
  install, build universal: `scripts/build-macos-release.sh` (or a plain release
  `cmake` build — the CMake defaults are universal) into `build-release/`, then
  confirm both slices exist with `lipo -archs`.
- **Install from `build-release/`** with `scripts/install-local.sh`. The user's
  DAW scans a custom VST3 folder, so pass it through:
  `BQST_VST3_DIR="<custom VST3 folder — see AGENTS.local.md>" scripts/install-local.sh`.
  The AU always installs to `~/Library/Audio/Plug-Ins/Components`.
- **Remove conflicting older installs first.** A previously released build under
  `/Library/Audio/Plug-Ins/{VST3,Components}/BQST.*` (needs `sudo`) shares the
  VST3 UID and AU codes, so the DAW dedups to it and the new build "doesn't show
  up" / the AU registry conflicts. Also remove any stray copy in the standard
  `~/Library/Audio/Plug-Ins/VST3` if installing to a custom folder.
- After installing, rescan plugins in the DAW (and for AU,
  `killall -9 AudioComponentRegistrar` or relaunch the host).
- **Identity/version changes need a clean build.** Changing `COMPANY_NAME`,
  `BUNDLE_ID`, or the version does **not** regenerate the bundle's
  `Info.plist`/`moduleinfo.json` on an incremental Unix Makefiles build (it's
  timestamp-based and doesn't see the changed generator command). `rm -rf` the
  build dir (or build into a fresh one) so the new metadata is baked in — verify
  with `PlistBuddy -c 'Print CFBundleIdentifier'` and the moduleinfo `Vendor`.

For major release readiness, run the full notarized package build.

## Git

Remote:

```text
origin https://github.com/rohanz/bqst.git
```

Branch:

```text
master
```

Commit and push plugin changes often when the user asks. Do not include unrelated generated files.
