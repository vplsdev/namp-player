# NAMParametric

A NAM player plugin (VST3 / AU / standalone, built with iPlug2) that also plays **`.namp`**
parametric captures: one file per piece of gear, with its knobs, switches and selectors as plugin
parameters. It is based on the Neural Amp Modeler plugin by Steven Atkinson
([NeuralAmpModelerPlugin](https://github.com/sdatkinson/NeuralAmpModelerPlugin)); plain `.nam`
models play as in that plugin.

This is a proposal and a working reference player for the `.namp` format, not an official Neural
Amp Modeler product. It is a separate plugin target (`NAMParametric/`: a renamed copy of
`NeuralAmpModeler/` plus the parametric layer) rather than a patch to `NeuralAmpModeler/`, so it
can be built, installed and tried next to the stock plugin with its own plugin IDs and saved
sessions, while the format is discussed. The parametric layer itself is small and
self-contained (`namp.h`, `ParametricNAM.h` and about 300 lines in `NAMParametric.cpp`), so it
can move into the stock plugin if that is wanted.

The `.namp` format is specified in `FORMAT.md` of [namp](https://github.com/vplsdev/namp). In short: a `.namp` is a
valid A2 `.nam` (its weights are the model at the default settings) plus `metadata.parametric`,
which says how to recompute ("bake") the A2 weights for any control setting. When a knob moves,
the player bakes new weights and swaps them into the running network, so playback costs the same
as a plain A2 model.

## Build

```sh
git submodule update --init --recursive    # once, from the repository root
cd NAMParametric
xcodebuild -project projects/NAMParametric-macOS.xcodeproj -xcconfig config/NAMParametric-mac.xcconfig \
  -target VST3 -configuration Release -UseModernBuildSystem=NO
```

The `NeuralAmpModelerCore` submodule points at
[vplsdev/NeuralAmpModelerCore](https://github.com/vplsdev/NeuralAmpModelerCore), branch
`update-weights`: the Core commit that upstream NeuralAmpModelerPlugin pins, plus one commit that
adds `nam::DSP::UpdateWeights()`, which replaces an A2 model's weights in place without resetting
its state.

This installs `~/Library/Audio/Plug-Ins/VST3/NAMParametric.vst3`. To build somewhere else (e.g.
without replacing the copy a DAW is using), add `VST3_PATH="$PWD/out" DSTROOT="$PWD/out"`; to
build without a signing identity, add `DEVELOPMENT_TEAM="" CODE_SIGN_IDENTITY="-"
CODE_SIGN_STYLE=Manual`. Other targets: `-target AU`, `-target APP`. Windows: `NAMParametric.sln`
(not built or tested so far). CI (`.github/workflows/namparametric.yml`) builds the macOS
VST3, runs the Steinberg validator on it and runs the tests below.

## Test

```sh
NAMParametric/tests/run.sh
```

Builds NeuralAmpModelerCore and the tests with the system compiler (no Xcode project needed),
and runs them against the conformance vectors in `tests/vectors`
(copied from [namp](https://github.com/vplsdev/namp)):

| test | checks |
|---|---|
| `test_namp_vectors` | `namp.h` reproduces the reference bakes, NeuralAmpModelerCore playing them reproduces the reference audio (FORMAT.md section 6), and `namp.h` refuses what FORMAT.md section 3 says to refuse |
| `test_namp_switch` | a switch change (a switch selecting a variant, or a switch fed to the MLP) crossfades cleanly and settles on the new position |
| `test_baked_player` | a load plays the file's defaults; knob smoothing is independent of the host block size; NaN parameters are ignored; `conditioning.mix`; flipping a switch back mid-crossfade doesn't click; the warm-up of a switch stays within its per-callback budget |

## Code map

| file | what |
|---|---|
| `namp.h` | header-only `.namp` reader and baker (`namp::Model`). Depends on nlohmann/json only; usable in other players |
| `ParametricNAM.h` | the player, `BakedParametricNAM` (`.namp` 1.0 / 1.1) |
| `NAMParametric.cpp/.h` | the plugin: parameters, UI, model loading (`_StageModel`, `_WrapParametricModel`) |
| `Unserialization.cpp` | session/preset state, including the model control values |
| `NAMParametricControls.h` | UI controls |
| `ResamplingNAM.h` | runs a model at its own sample rate inside a host at another |

How `.namp` playback works (`BakedParametricNAM`):

- The plugin exposes a fixed pool of 12 "Model Knob" parameters (hosts need a static list); a
  loaded `.namp` names them and sets their display text and defaults. Loading a file sets them to
  the file's defaults (unused ones to 0.5); a restored session keeps its saved values. Each audio
  block passes their values to the player's `SetKnob()`. Loading a `.namp` doesn't change any
  other setting (gate, EQ, output mode). The file's loudness metadata describes its default
  setting, so the "Normalized" output mode is exact there only.
- Control work runs on a fixed 32-sample grid: each tick moves the smoothed knob values one
  step (one-pole, 30 ms) and, while any of them moves, bakes and swaps in the new weights
  (`nam::DSP::UpdateWeights`). Bakes don't allocate; everything is sized at load time.
- Switches and selectors never pass through in-between values: the new position (another
  variant, or the same MLP with the switch input at 0 or 1) is baked into a second network,
  warmed on the last 6,400 input samples (the A2 receptive field), then crossfaded in over 15 ms.
  The warm-up is budgeted per audio callback: at most 3 extra network samples per input sample
  (about 66 ms of audio until the crossfade starts at 48 kHz).
- Loading, `Reset()` and prewarming happen off the audio thread. Loaded models and cabs reach the
  audio thread through upstream's staging (a mutex the audio thread only try-locks). What they
  replace is parked and freed on the main thread (`OnIdle()` or the next load), so the audio
  thread never frees a model.

## License

The Neural Amp Modeler plugin code this is based on is MIT, copyright Steven Atkinson, see the
repository's `LICENSE`. The additions in this folder are MIT, copyright vplsdev, see
[LICENSE](LICENSE).
