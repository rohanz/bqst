# Changelog

## Unreleased

- The VU needles now move smoothly at every screen refresh whatever buffer size the host uses.
  With large buffers (2048 samples and up) they used to move in steps, 10 to 20 times a second.
  How they respond to the music is unchanged.
- Fast Drive moves (a jump, or quick automation) are now smooth on all three types, cream, grit
  and bloom. During such a move the sound used to change in small steps every 16 samples, which
  could add a slight roughness (on grit only with Autogain on). On cream a fast move to or from
  Drive 0 also changed the sound much faster over its last or first moment than over the rest;
  cream's Drive moves now change the sound at an even pace from start to end. A held Drive
  sounds exactly as before.

## 1.4.0

- New saturation type, bloom: valve-style saturation, from gentle warmth to heavy drive. The
  type switch now steps cream, grit, bloom; it still sets both sides at once. With Autogain on
  its loudness is kept close across the Drive range; the matching is calibrated for
  mastering-level material, so quieter input comes out somewhat louder as Drive rises. Drive 0
  is still a clean bypass, Vintage works with bloom too, and two factory presets (Bloom Warmth,
  Bloom Bus Drive) show it off. Sessions and presets from earlier versions load unchanged.
- A / B compare in the top bar: two versions of the sound, a click to switch between them and
  a > b (or b > a) to copy the one you hear to the other. Each switch is a very short fade
  out and back in, and each switch or copy is one undo step. The versions hold what a preset
  holds and are not saved with the session; sessions, presets and automation are unchanged.
- Vintage now applies its full top rounding whenever it is on, at any Drive including 0,
  instead of fading in over the first 6 dB of Drive, so the tone no longer shifts as Drive
  leaves 0. Sessions using Vintage below 6 dB of Drive sound slightly darker. Everything
  else, including Vintage at 6 dB of Drive and above, is unchanged.
- Grit with Autogain on is now close to level across the Drive range on full mixes. Existing sessions
  using Grit above about 6 dB of Drive with Autogain on come out quieter (about 0.9 dB at 9,
  2.6 at 15, 3.8 at 18).
- Developers: the VST3 and AU straight out of the build tree now carry a valid bundle signature
  (the VST3 was signed before its moduleinfo.json was written; a relinked AU kept only its
  linker signature); scripts/check.sh verifies both.

## 1.3.3

- While bypassed, the VU needles fall smoothly to the left stop and stay there; releasing bypass
  lets them rise again with the normal movement. The sound is unchanged.
- When the host stops and later resumes processing, the VU needles carry on from where they
  had fallen instead of jumping back to their old reading.
- On macOS a needle that stands still no longer redraws at every screen refresh.
- On macOS the VU needles stay smooth while the About card or a value readout is open; they
  still pass behind it.

## 1.3.2

Interface:

- The VU needles move like a real VU movement: a needle with mass and damping that reaches
  its reading in 300 ms with a slight overshoot. They no longer trail the music, and their
  motion no longer depends on the host's buffer size or the display's frame rate.
- On macOS the needles are moved by a clock of their own at the screen's refresh rate, so
  they stay smooth even when the host is slow to update plugin windows.
- The meter face carries a true VU scale, where needle angle follows signal voltage, so the
  marks bunch up on the left as on a hardware meter. 0 VU is still -18 dBFS.
- While bypassed, the needles keep reading the signal passing through.
- Developers: an optional frame log (`BQST_FRAME_LOG`, see `docs/build-notes.md`) records how
  evenly a host refreshes the meters.

The sound is unchanged.

## 1.3.1

Interface:

- Resizing stops at the bottom of the screen, so the corner grip can no longer be dragged out
  of reach. Double-click the grip to return to the default size.
- The unlit Vintage, Cream and Grit lamps are a lighter grey.
- New PDF manual.

Sound changes:

- Grit is now one model, using the current Grit sound introduced as Hybrid in 1.2.0.
  Projects saved before 1.2.0 with Grit, or that selected Legacy or Captured through the
  host's Grit Model parameter, now use current Grit and will sound different. Cream,
  EQ and projects already using current Grit are unchanged. The Grit Model parameter
  has been removed.

## 1.3.0

Interface:

- Refreshed look. The module keeps its 500-series layout with a cleaner, flat faceplate, a
  redrawn VU meter and a rebuilt top bar with flat buttons, menus and tooltips.
- The window now resizes freely: drag the grip in the bottom-right corner. This replaces the
  fixed 75% to 150% Size menu. Projects saved with a fixed size open at the matching size.
- The VU needles move more smoothly on macOS.

Sound changes:

- Grit's low end is now consistent across oversampling settings. Grit's internal filters run at
  higher numerical precision, which removes a bass level error that grew with the oversampling
  factor. In our test sweep (48 kHz, sine tones at 20 to 200 Hz, Drive 6, 12 and 18 dB, Vintage
  off) Grit's level now agrees across Off, 2x, 4x and 8x to within about 0.003 dB, where 1.2.0
  differed by up to about 0.9 dB.
- This also fixes unstable Grit at 176.4 or 192 kHz with 8x oversampling, where the output could
  carry a residual that never died away or, on Intel Macs, become invalid.
- Projects that use Grit (Hybrid or Legacy) can sound slightly different from 1.2.0, mostly in
  the deep bass and mostly at 8x. In the same test sweep, Hybrid Grit at 8x changed by up to
  about +0.6 dB at 20 Hz, +0.3 dB at 50 Hz and -0.15 dB at 100 to 200 Hz; at 4x by up to about
  +0.15 dB at 20 Hz; with oversampling Off or at 2x by 0.03 dB or less. Legacy Grit changes a
  little more (up to about +0.85 dB at 20 Hz at 8x). Other sample rates and levels give similar
  but not identical figures. The tone settings, Drive, Autogain and presets are unchanged.
- Cream (with or without Vintage), Captured Grit and the EQ sound exactly as before.

## 1.2.0

Sound and behaviour changes:

- New Grit. New instances use Hybrid Grit: 75% of the original Grit, at its original Drive
  mapping, blended with 25% of a new model fitted to captures of a hardware unit's whole
  signal path. The captured branch has its own Drive mapping, filter state and Vintage, and is
  level-aligned before the blend. Hybrid has its own static Autogain table, measured offline;
  it is source dependent and does not promise an exact loudness match.
- New host parameter **Grit Model** (Legacy, Captured, Hybrid). Captured is the fitted hardware
  path on its own, with a calibrated Drive taper and its own static Autogain.
- Existing sessions and user presets saved before 1.2.0 keep the original (Legacy) Grit, so
  they sound the same. Factory presets and new instances use Hybrid. Saved state and the user
  preset format are now version 2.
- Cream, the EQ and the Legacy Grit signal path are unchanged. The plugin identity is unchanged,
  so DAWs recall existing instances.

## 1.1.2

- Brighter VU meter faces: the unlit part of the face is less dark.

## 1.1.1

- Fixed the VU meters occasionally dimming a frame before the rest of the panel when bypass
  was toggled while audio was playing.

## 1.1.0

Sound and behaviour changes:

- New Cream algorithm. Cream has been rebuilt: thicker low end, more harmonic density through the
  mids and top, gentler peak rounding, and a Drive knob that moves continuously and evenly from
  transparent to heavily saturated. Existing sessions and presets that use Cream will sound
  different. The Cream factory presets have been retuned to keep their saturation amount.
- New Vintage curve for both Cream and Grit: a broader, gentler top-end shelf.
- Linking now happens inside the plugin. With EQ Link or Sat Link on, the R/S side follows the
  L/M side and any R/S automation for that group is ignored. A linked knob move is now a single
  undo step in hosts (it used to write both sides, which cost two). Turning a link off from its
  button copies L/M into R/S first; Control no longer temporarily unlinks, but still moves both
  sides while unlinked.
- Sessions saved with a link on but differing sides now play R/S at the L/M value.

Look and feel:

- Backlit VU meters: an off-white face lit from below, with the scale numbers centred on their
  ticks and one minus and one plus sign at the ends of the scale.
- Bypass now dims the whole panel at once; the meters no longer dim separately when bypass is
  toggled quickly.
- Drop-down menus use the panel's font and colours, with a lamp marking the current choice.
- Top-bar buttons that are switched on (links, autogain, bypass) now light up pink.

Internal:

- Saturation state is reset through one shared path; mid/side conversion, parameter-ID prefixes
  and preset defaults each have a single source.
- Removed an unused legacy saturation curve.

## 1.0.3

Sound changes:

- Zero drive is now genuinely transparent. The saturation stage's tone shaping (and the Vintage
  shelf) used to snap on at full strength the instant Drive left 0.0, applying about 1.9 dB of
  tilt with no ramp. It now fades in with drive, reaching full strength at 6 dB. Settings above
  6 dB of drive are unchanged.
- The EQ curve no longer changes with the oversampling setting. The shelves were designed at
  whatever the oversampled rate happened to be, so the same nominal curve measured differently at
  2x than at 8x — and since realtime defaults to 2x and render to 4x, a bounce did not match
  playback. They now use a decramped design that tracks the analog prototype at the host rate to
  within 0.24 dB (previously up to 1.21 dB off at the 18 kHz position). The high shelf, especially
  the 18 kHz setting at 44.1/48 kHz, is the most affected.
- Parameter ramps now take the same time at every oversampling factor. Smoothing was set from the
  base rate but consumed per oversampled sample, so a 20 ms ramp finished in 2.5 ms at 8x.
- Added a DC blocker to the saturation path. Both curves are asymmetric and left a measurable DC
  offset (about -24.6 dBFS at full Cream drive) that nothing downstream removed.
- Switching oversampling, and entering an offline bounce, no longer clicks from stale filter state.
- The bypass crossfade no longer dips toward silence the first time bypass is engaged.
- The host's own bypass button now uses the plugin's latency-compensated crossfade.

Fixes:

- Fixed a potential crash: a host block larger than the prepared size could write past the end of
  the oversampler's buffer. Oversized blocks are now split, which also removed the last two
  allocations from the audio thread.
- Fixed linked EQ/saturation sides collapsing onto one value when a session or preset was loaded.
- Fixed the meters latching to NaN after a zero-length process block.
- Fixed the VU needle looking intermittently low-framerate: it is now synced to the display
  refresh with time-based rather than per-frame smoothing.
- Fixed hover readouts being able to latch onto a different instance of the plugin.
- Fixed a full-UI repaint running 60 times a second while the interface was idle.
- The selected preset name and the view size are now remembered when the editor is reopened.
- Preset files are validated before being applied; a malformed file no longer silently resets
  every parameter.
- Parameters missing from an older saved state now reset to their defaults instead of inheriting
  whatever was previously loaded.

Internal:

- Added chain-level tests covering the whole processing chain, not just the DSP helpers.
- Added CI, and `scripts/check.sh` now builds all formats and fails if validation did not run.
- The version and bundle identifier now live in one place instead of nine.

## 1.0.2

- Fixed the About panel being hidden behind the bypass dimming when bypass is on.
- Released under the EBR Audio Tech brand: manufacturer name and bundle id updated. Plugin identity codes are unchanged, so existing sessions still recall the plugin.
- Removed all heap allocation from the audio thread (in-place IIR coefficients via ArrayCoefficients, cached atomic parameter pointers) to prevent dropouts under load.
- Smoothed Drive, Mix, and autogain per sample so automating them no longer steps/zippers; steady-state sound is unchanged.
- Reported plugin latency to the host off the audio thread.
- Validated untrusted state and presets: non-finite (NaN/Inf) and out-of-range values are rejected before reaching the DSP.
- User presets now load self-contained (reset to defaults first); presets save atomically with a failure message; state and presets carry a format version.
- Cached the static faceplate to an offscreen image for smoother repaints (undo/redo, bypass).
- Guarded processBlock against non-stereo buffers; stop the editor timer on close; removed dead code.
- Build now defaults to a universal arm64+x86_64 / macOS 10.13 binary; signing no longer uses `codesign --deep`; added DSP unit tests and `scripts/check.sh`.

## 1.0.0

- Bumped the plugin version to 1.0.0.
- Added AU build output alongside VST3 and Standalone.
- Added a simple user manual in `docs/manual.md`.
- Split the editor implementation into focused files for setup, interaction/undo, layout/painting, and presets.

## 0.1.2

- Added a preset strip above the main utility bar.
- Added factory presets: Default, Clean Bax Lift, Cream Glue, Grit Console Push, Wide Air MS, and Subtle Master Polish.
- Added user preset saving as `.bqstpreset` XML files.
- User presets default to `~/Library/BQST/Presets`.
- Added previous/next preset buttons and preset hover help.
- Expanded fixed UI size options to 75%, 100%, 125%, and 150%.
- Updated factory preset values from user-tuned preset files and added Cream Sheen.
- Root-level user presets now appear directly under User instead of User > User.
- Presets now ignore utility/session controls: realtime/render oversampling, EQ/Sat in state, and global bypass.
- Split editor drawing support into dedicated style/widget files for easier maintenance.
- Added APVTS undo grouping for knob drags and reduced input trim to +/-12 dB.
- Refined VU meter markings and global bypass dimming behavior.

## 0.1.1

- Renamed the plugin to BQST.
- Added the current 500-series-inspired faceplate UI.
- Added fixed UI size selection: 100% and 125%, defaulting to 100%.
- Cleaned up host automation names to match the faceplate labels.
- Hid obsolete per-module bypass parameters from host automation.
- Added realtime/render oversampling controls up to 8x.
- Added global bypass crossfade and latency-matched bypass path.
- Added VU-style saturation output meters.
- Added Control-drag input/output trim compensation.
- Set Auto Gain on by default.

Validation status:

- Release VST3 builds successfully.
- pluginval strictness 10 passes on the built VST3.
- The installed VST3 has been copied to Rohan's custom Ableton VST3 folder and ad-hoc signed.

Known release tasks:

- Confirm the latest UI and automation names inside Ableton after a full plugin rescan.
- Run final listening tests on kick-heavy, bright, full-mix, and mono/stereo material.
