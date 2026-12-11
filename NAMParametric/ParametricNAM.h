#pragma once
// Parametric NAM (.namp) player. Spec: FORMAT.md in https://github.com/vplsdev/namp.
//
// To everything outside (ResamplingNAM, the plugin) the player looks like an ordinary mono NAM
// model, plus ParametricModelBase's control list and SetKnob(). BakedParametricNAM plays .namp
// 1.0 / 1.1: the controls recompute ("bake") the weights of a plain A2 network (namp.h).
// Threading: construct, Reset() and prewarm() off the audio thread; process() and SetKnob() on
// the audio thread. process() doesn't allocate, lock or throw.

#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "../NeuralAmpModelerCore/NAM/dsp.h"
#include "namp.h"

struct ParametricKnob
{
  std::string id;
  std::string name;
  double defaultValue = 0.5; // normalized 0..1, like the plugin parameter
  int positions = 0; // 0: continuous knob; 2: switch; >2: selector
  std::vector<std::string> labels; // optional position names
};

// Normalized parameter values that put each of `slots` plugin parameters at its control's file
// default; slots the file doesn't use get 0.5. A player applies these when a user loads a file.
inline std::vector<double> SlotDefaults(const std::vector<ParametricKnob>& controls, size_t slots)
{
  std::vector<double> v(slots, 0.5);
  for (size_t i = 0; i < slots && i < controls.size(); i++)
    v[i] = controls[i].defaultValue;
  return v;
}

// What the plugin needs from any parametric model: knob list and knob targets.
class ParametricModelBase : public nam::DSP
{
public:
  using nam::DSP::DSP;
  virtual const std::vector<ParametricKnob>& GetKnobs() const = 0;
  size_t NumKnobs() const { return GetKnobs().size(); }
  // Set a control's target position (normalized 0..1). Call from the audio thread.
  virtual void SetKnob(size_t i, double value) = 0;
};

// .namp 1.0 / 1.1: a plain A2 network whose weights are recomputed from the control
// positions (namp.h) and swapped in place (nam::DSP::UpdateWeights) while a knob moves, so the
// per-sample cost is that of a stock A2 model.
//
// All control work runs on a fixed grid of kBakeInterval samples, independent of the host block
// size: one smoothing step and at most one bake per grid tick. (Tying it to process() calls would
// make the smoothing time and the bake rate depend on the host buffer size, and hosts or the
// resampler that send tiny blocks would bake on every call.)
//
// Knobs are smoothed. Switches and selectors never are: the MLP only ever sees a switch at exactly 0
// or 1 (FORMAT.md 2.2). On a switch or selector change, the new position (a different variant, or
// the same variant with a different switch input) is baked into a second network instance (the
// "standby"), warmed on recent input, then crossfaded in.
//
// Warming costs at most kWarmSpeed standby samples per input sample of each process() call, so
// the extra work in any one callback is bounded by kWarmSpeed times the callback's own inference
// (plus one block during the crossfade). The standby catches up on kWarmSamples of history in
// kWarmSamples / (kWarmSpeed - 1) samples of audio: about 66 ms at 48 kHz.
class BakedParametricNAM : public ParametricModelBase
{
public:
  static constexpr double kSmoothingSeconds = 0.03;
  static constexpr int kBakeInterval = 32; // samples per control tick (bake rate while a knob moves)
  static constexpr int kWarmSamples = 6400; // >= A2 receptive field (6,347 samples)
  static constexpr int kWarmSpeed = 3; // standby samples warmed per input sample of a process() call
  static constexpr int kWarmChunk = 512; // standby samples per engine call while warming
  static constexpr double kFadeSeconds = 0.015;
  static constexpr int kRing = 16384; // recent input, for warming the standby (>= kWarmSamples)

  // standby: a second instance of the same base network, required if the file has a switch or
  // selector.
  BakedParametricNAM(std::unique_ptr<nam::DSP> model, namp::Model conditioner,
                     std::unique_ptr<nam::DSP> standby = nullptr)
  : ParametricModelBase(1, 1, model->GetExpectedSampleRate())
  , mModel(std::move(model))
  , mStandby(std::move(standby))
  , mConditioner(std::move(conditioner))
  {
    if (mModel->NumInputChannels() != 1 || mModel->NumOutputChannels() != 1)
      throw std::runtime_error(".namp base network must be mono (1 input, 1 output)");
    if (mConditioner.HasDiscreteControls() && !mStandby)
      throw std::runtime_error(".namp with switches needs a second network instance");
    if (mModel->GetPrewarmSamples() > kWarmSamples)
      throw std::runtime_error(".namp base network has a longer receptive field than the player warms");
    const auto& controls = mConditioner.Controls();
    for (size_t i = 0; i < controls.size(); i++)
    {
      const namp::Control& c = controls[i];
      const int positions = c.type == namp::ControlType::Selector ? std::max(2, c.positions) : 2;
      ParametricKnob k;
      k.id = c.id;
      k.name = c.name;
      k.positions = c.IsDiscrete() ? positions : 0;
      k.defaultValue = c.IsDiscrete() ? c.defaultValue / (positions - 1) : c.defaultValue;
      k.labels = c.labels;
      mKnobs.push_back(std::move(k));
      mDiscrete.push_back(c.IsDiscrete());
      mTarget.push_back(c.defaultValue);
    }
    mCurrent = mStandbyValues = mTarget;
    mWeights.resize(mConditioner.NumWeights());
    mRing.assign(kRing, 0);
    mScratchIn.assign(kWarmChunk, 0);
    mScratchOut.assign(kWarmChunk, 0);
    _SetSampleRate(48000.0);
    // The engine must be able to take new weights in place (A2 fast path); check both instances
    // here so the audio thread never has to handle a failure.
    if (!_Bake(*mModel, mCurrent) || (mStandby && !_Bake(*mStandby, mCurrent)))
      throw std::runtime_error("This NAM engine build can't update A2 weights in place (needs the A2 fast path)");
    if (mModel->HasLoudness())
      SetLoudness(mModel->GetLoudness());
    if (mModel->HasInputLevel())
      SetInputLevel(mModel->GetInputLevel());
    if (mModel->HasOutputLevel())
      SetOutputLevel(mModel->GetOutputLevel());
  }

  const std::vector<ParametricKnob>& GetKnobs() const override { return mKnobs; }

  // value: normalized 0..1 (plugin parameter). Switches/selectors snap to their positions.
  // Call from the audio thread (or before the model is handed to it).
  void SetKnob(const size_t i, const double value) override
  {
    if (i >= mTarget.size() || !std::isfinite(value))
      return;
    const double v = std::clamp(value, 0.0, 1.0);
    const int positions = mKnobs[i].positions;
    mTarget[i] = positions > 0 ? (double)std::lround(v * (positions - 1)) : v;
  }

  bool SupportsArbitrarySampleRate() override { return mModel->SupportsArbitrarySampleRate(); }
  int GetPrewarmSamples() override { return mModel->GetPrewarmSamples(); }
  void prewarm() override { mModel->prewarm(); }

  // Not real-time safe (bakes, resets and prewarms the networks).
  void Reset(const double sampleRate, const int maxBufferSize) override
  {
    // Jump to the current targets (no smoothing), keeping the variant if the file has none for them
    std::vector<double> settled = mTarget;
    if (mConditioner.VariantFor(settled.data()) < 0)
      for (size_t i = 0; i < settled.size(); i++)
        if (mDiscrete[i])
          settled[i] = mCurrent[i];
    mCurrent = mStandbyValues = settled;
    mPhase = Phase::Idle;
    mTick = 0;
    _Bake(*mModel, mCurrent);
    mModel->SetPrewarmOnReset(false);
    mModel->Reset(sampleRate, maxBufferSize);
    if (mStandby)
    {
      mStandby->SetPrewarmOnReset(false);
      mStandby->Reset(sampleRate, std::max(maxBufferSize, kWarmChunk));
      std::fill(mRing.begin(), mRing.end(), 0);
      mRingWrite = 0;
    }
    _SetSampleRate(sampleRate);
    nam::DSP::Reset(sampleRate, maxBufferSize); // prewarms the base network via prewarm()
  }

  void process(NAM_SAMPLE** input, NAM_SAMPLE** output, const int num_frames) override
  {
    if (_Idle())
    {
      // Nothing moving: one call into the engine for the whole block.
      if (mStandby)
        _PushRing(input[0], num_frames);
      mModel->process(input, output, num_frames);
      mTick = 0; // the next change is handled at once
      return;
    }
    for (int done = 0; done < num_frames;)
    {
      if (mTick == 0)
        _ControlTick();
      const int n = std::min(kBakeInterval - mTick, num_frames - done);
      NAM_SAMPLE* in[1] = {input[0] + done};
      NAM_SAMPLE* out[1] = {output[0] + done};
      if (mStandby)
        _PushRing(in[0], n);
      mModel->process(in, out, n);
      if (mPhase == Phase::Fading)
        _FadeToStandby(in, out[0], n);
      mTick = (mTick + n) % kBakeInterval;
      done += n;
    }
    if (mPhase == Phase::Warming)
      _Warm(kWarmSpeed * num_frames);
  }

  // Samples the standby network has processed so far (warming and crossfades); for tests.
  long long StandbySamplesProcessed() const { return mStandbySamples; }
  bool Switching() const { return mPhase != Phase::Idle; }

private:
  enum class Phase
  {
    Idle, // only the active network plays
    Warming, // standby (new position) catches up on recent input; output is still the active network
    Fading // both play; output crossfades to the standby, which then becomes the active network
  };

  bool _Idle() const { return mPhase == Phase::Idle && !_KnobsMoving() && !_SwitchPending(); }

  // Once per kBakeInterval samples while anything is changing.
  void _ControlTick()
  {
    if (_KnobsMoving())
    {
      for (size_t k = 0; k < mCurrent.size(); k++)
      {
        if (mDiscrete[k])
          continue; // switches and selectors change via the crossfade, never through in-between values
        mCurrent[k] += mStepCoef * (mTarget[k] - mCurrent[k]);
        if (std::abs(mTarget[k] - mCurrent[k]) < 1e-5)
          mCurrent[k] = mTarget[k];
        mStandbyValues[k] = mCurrent[k];
      }
      _Bake(*mModel, mCurrent);
      if (mPhase != Phase::Idle)
        _Bake(*mStandby, mStandbyValues);
    }
    if (_SwitchPending())
      _StartVariantChange();
  }

  void _SetSampleRate(const double sampleRate)
  {
    mStepCoef = 1.0 - std::exp(-(double)kBakeInterval / (kSmoothingSeconds * sampleRate));
    mFadeLen = std::max(1, (int)std::lround(kFadeSeconds * sampleRate));
  }

  // Knobs are smoothed
  bool _KnobsMoving() const
  {
    for (size_t k = 0; k < mCurrent.size(); k++)
      if (!mDiscrete[k] && mCurrent[k] != mTarget[k])
        return true;
    return false;
  }

  // A switch/selector target differs from what is playing (or warming). A
  // crossfade in progress is never interrupted (that would jump back to the old variant: a click);
  // a newer target is picked up once it has finished.
  bool _SwitchPending() const
  {
    if (!mStandby || mPhase == Phase::Fading)
      return false;
    const std::vector<double>& ref = mPhase == Phase::Idle ? mCurrent : mStandbyValues;
    for (size_t k = 0; k < mCurrent.size(); k++)
      if (mDiscrete[k] && ref[k] != mTarget[k])
        return mConditioner.VariantFor(mTarget.data()) >= 0; // positions without a variant are ignored
    return false;
  }

  void _StartVariantChange()
  {
    mStandbyValues = mCurrent; // same size: copies without allocating
    for (size_t k = 0; k < mTarget.size(); k++)
      if (mDiscrete[k])
        mStandbyValues[k] = mTarget[k];
    _Bake(*mStandby, mStandbyValues);
    mWarmRead = (mRingWrite - kWarmSamples + kRing) % kRing;
    mPhase = Phase::Warming;
    mFadePos = 0;
  }

  void _PushRing(const NAM_SAMPLE* x, const int n)
  {
    for (int s = 0; s < n; s++)
    {
      mRing[mRingWrite] = x[s];
      mRingWrite = (mRingWrite + 1) % kRing;
    }
  }

  // Feed up to `budget` samples of recent input to the standby network (output discarded); once it
  // has caught up, the crossfade starts with the next block.
  void _Warm(int budget)
  {
    while (budget > 0)
    {
      const int lag = (mRingWrite - mWarmRead + kRing) % kRing;
      const int todo = std::min({lag, budget, kWarmChunk});
      if (todo <= 0)
        break;
      for (int s = 0; s < todo; s++)
        mScratchIn[s] = mRing[(mWarmRead + s) % kRing];
      NAM_SAMPLE* sIn[1] = {mScratchIn.data()};
      NAM_SAMPLE* sOut[1] = {mScratchOut.data()};
      mStandby->process(sIn, sOut, todo);
      mStandbySamples += todo;
      mWarmRead = (mWarmRead + todo) % kRing;
      budget -= todo;
    }
    if (mWarmRead == mRingWrite)
      mPhase = Phase::Fading; // caught up: crossfade from now on
  }

  // Run the standby on the same input and crossfade the output towards it; swap when done.
  void _FadeToStandby(NAM_SAMPLE** in, NAM_SAMPLE* out, const int n)
  {
    NAM_SAMPLE* sOut[1] = {mScratchOut.data()};
    mStandby->process(in, sOut, n);
    mStandbySamples += n;
    for (int s = 0; s < n; s++)
    {
      const double a = std::min(1.0, (double)(mFadePos + s) / mFadeLen);
      out[s] = (NAM_SAMPLE)((1.0 - a) * out[s] + a * mScratchOut[s]);
    }
    mFadePos += n;
    if (mFadePos >= mFadeLen)
    {
      std::swap(mModel, mStandby);
      mCurrent = mStandbyValues;
      mPhase = Phase::Idle;
    }
  }

  // Bake `values` into `net`. Returns false only if the engine can't update weights in place
  // (checked in the constructor). Positions without a variant keep what is playing.
  bool _Bake(nam::DSP& net, const std::vector<double>& values)
  {
    if (mConditioner.Bake(values.data(), mWeights) < 0)
      return true;
    return net.UpdateWeights(mWeights);
  }

  std::unique_ptr<nam::DSP> mModel; // the network that plays
  std::unique_ptr<nam::DSP> mStandby; // the new switch/selector position, during a change
  namp::Model mConditioner;
  std::vector<ParametricKnob> mKnobs;
  std::vector<bool> mDiscrete; // switch or selector: changes by crossfade, never smoothed
  std::vector<double> mTarget; // knobs 0..1, discrete controls as positions
  std::vector<double> mCurrent; // what the active network plays
  std::vector<double> mStandbyValues; // what the standby network is being prepared for
  std::vector<float> mWeights; // bake output (preallocated)
  std::vector<NAM_SAMPLE> mRing, mScratchIn, mScratchOut;
  int mRingWrite = 0, mWarmRead = 0, mFadePos = 0, mFadeLen = 720;
  int mTick = 0; // position within the current control tick, 0..kBakeInterval-1
  Phase mPhase = Phase::Idle;
  double mStepCoef = 0.0;
  long long mStandbySamples = 0;
};
