#include <algorithm> // std::clamp, std::min
#include <cctype>
#include <cmath> // pow
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <utility>

#include "Colors.h"
#include "../NeuralAmpModelerCore/NAM/activations.h"
#include "../NeuralAmpModelerCore/NAM/get_dsp.h"
// clang-format off
// These includes need to happen in this order or else the latter won't know
// a bunch of stuff.
#include "NAMParametric.h"
#include "IPlug_include_in_plug_src.h"
// clang-format on
#include "architecture.hpp"

#include "NAMParametricControls.h"

using namespace iplug;
using namespace igraphics;

const double kDCBlockerFrequency = 5.0;

// Styles
const IVColorSpec colorSpec{
  DEFAULT_BGCOLOR, // Background
  PluginColors::NAM_THEMECOLOR, // Foreground
  PluginColors::NAM_THEMECOLOR.WithOpacity(0.3f), // Pressed
  PluginColors::NAM_THEMECOLOR.WithOpacity(0.4f), // Frame
  PluginColors::MOUSEOVER, // Highlight
  DEFAULT_SHCOLOR, // Shadow
  PluginColors::NAM_THEMECOLOR, // Extra 1
  COLOR_RED, // Extra 2 --> color for clipping in meters
  PluginColors::NAM_THEMECOLOR.WithContrast(0.1f), // Extra 3
};

const IVStyle style =
  IVStyle{true, // Show label
          true, // Show value
          colorSpec,
          {DEFAULT_TEXT_SIZE + 3.f, EVAlign::Middle, PluginColors::NAM_THEMEFONTCOLOR}, // Knob label text5
          {DEFAULT_TEXT_SIZE + 3.f, EVAlign::Bottom, PluginColors::NAM_THEMEFONTCOLOR}, // Knob value text
          DEFAULT_HIDE_CURSOR,
          DEFAULT_DRAW_FRAME,
          false,
          DEFAULT_EMBOSS,
          0.2f,
          2.f,
          DEFAULT_SHADOW_OFFSET,
          DEFAULT_WIDGET_FRAC,
          DEFAULT_WIDGET_ANGLE};
const IVStyle titleStyle =
  DEFAULT_STYLE.WithValueText(IText(30, COLOR_WHITE, "Michroma-Regular")).WithDrawFrame(false).WithShadowOffset(2.f);
const IVStyle radioButtonStyle =
  style
    .WithColor(EVColor::kON, PluginColors::NAM_THEMECOLOR) // Pressed buttons and their labels
    .WithColor(EVColor::kOFF, PluginColors::NAM_THEMECOLOR.WithOpacity(0.1f)) // Unpressed buttons
    .WithColor(EVColor::kX1, PluginColors::NAM_THEMECOLOR.WithOpacity(0.6f)); // Unpressed buttons' labels

EMsgBoxResult _ShowMessageBox(iplug::igraphics::IGraphics* pGraphics, const char* str, const char* caption,
                              EMsgBoxType type)
{
#ifdef OS_MAC
  // macOS is backwards?
  return pGraphics->ShowMessageBox(caption, str, type);
#else
  return pGraphics->ShowMessageBox(str, caption, type);
#endif
}

const std::string kCalibrateInputParamName = "CalibrateInput";
const bool kDefaultCalibrateInput = false;
const std::string kInputCalibrationLevelParamName = "InputCalibrationLevel";
const double kDefaultInputCalibrationLevel = 12.0;


NAMParametric::NAMParametric(const InstanceInfo& info)
: Plugin(info, MakeConfig(kNumParams, kNumPresets))
{
  _InitToneStack();
  nam::activations::Activation::enable_fast_tanh();
  GetParam(kInputLevel)->InitGain("Input", 0.0, -20.0, 20.0, 0.1);
  GetParam(kToneBass)->InitDouble("Bass", 5.0, 0.0, 10.0, 0.1);
  GetParam(kToneMid)->InitDouble("Middle", 5.0, 0.0, 10.0, 0.1);
  GetParam(kToneTreble)->InitDouble("Treble", 5.0, 0.0, 10.0, 0.1);
  GetParam(kOutputLevel)->InitGain("Output", 0.0, -40.0, 40.0, 0.1);
  GetParam(kNoiseGateThreshold)->InitGain("Threshold", -80.0, -100.0, 0.0, 0.1);
  GetParam(kNoiseGateActive)->InitBool("NoiseGateActive", true);
  GetParam(kEQActive)->InitBool("ToneStack", true);
  GetParam(kOutputMode)->InitEnum("OutputMode", 1, {"Raw", "Normalized", "Calibrated"}); // TODO DRY w/ control
  GetParam(kCabToggle)->InitBool("IRToggle", true);
  GetParam(kCalibrateInput)->InitBool(kCalibrateInputParamName.c_str(), kDefaultCalibrateInput);
  GetParam(kInputCalibrationLevel)
    ->InitDouble(kInputCalibrationLevelParamName.c_str(), kDefaultInputCalibrationLevel, -60.0, 60.0, 0.1, "dBu");
  GetParam(kSlim)->InitDouble("Slim", 0.0, 0.0, 1.0, 0.01);
  for (int i = 0; i < kMaxModelKnobs; i++)
  {
    const std::string name = "Model Knob " + std::to_string(i + 1);
    GetParam(kModelKnob0 + i)->InitDouble(name.c_str(), 0.5, 0.0, 1.0, 0.001);
    mModelKnobValues[i].store(0.5);
  }

  mNoiseGateTrigger.AddListener(&mNoiseGateGain);
  mNoiseGateTrigger.AddListener(&mNoiseGateGainRight);

  mMakeGraphicsFunc = [&]() {

#ifdef OS_IOS
    auto scaleFactor = GetScaleForScreen(PLUG_WIDTH, PLUG_HEIGHT) * 0.85f;
#else
    auto scaleFactor = 1.0f;
#endif

    return MakeGraphics(*this, PLUG_WIDTH, PLUG_HEIGHT, PLUG_FPS, scaleFactor);
  };

  mLayoutFunc = [&](IGraphics* pGraphics) {
    pGraphics->AttachCornerResizer(EUIResizerMode::Scale, false);
    pGraphics->AttachTextEntryControl();
    pGraphics->EnableMouseOver(true);
    pGraphics->EnableTooltips(true);
    pGraphics->EnableMultiTouch(true);

    pGraphics->LoadFont("Roboto-Regular", ROBOTO_FN);
    pGraphics->LoadFont("Michroma-Regular", MICHROMA_FN);

    const auto gearSVG = pGraphics->LoadSVG(GEAR_FN);
    const auto fileSVG = pGraphics->LoadSVG(FILE_FN);
    const auto globeSVG = pGraphics->LoadSVG(GLOBE_ICON_FN);
    const auto crossSVG = pGraphics->LoadSVG(CLOSE_BUTTON_FN);
    const auto rightArrowSVG = pGraphics->LoadSVG(RIGHT_ARROW_FN);
    const auto leftArrowSVG = pGraphics->LoadSVG(LEFT_ARROW_FN);
    const auto modelIconSVG = pGraphics->LoadSVG(MODEL_ICON_FN);
    const auto cabIconOnSVG = pGraphics->LoadSVG(IR_ICON_ON_FN);
    const auto cabIconOffSVG = pGraphics->LoadSVG(IR_ICON_OFF_FN);
    const auto slimIconSVG = pGraphics->LoadSVG(SLIMMABLE_ICON_FN);

    const auto backgroundBitmap = pGraphics->LoadBitmap(BACKGROUND_FN);
    const auto fileBackgroundBitmap = pGraphics->LoadBitmap(FILEBACKGROUND_FN);
    const auto inputLevelBackgroundBitmap = pGraphics->LoadBitmap(INPUTLEVELBACKGROUND_FN);
    const auto linesBitmap = pGraphics->LoadBitmap(LINES_FN);
    const auto knobBackgroundBitmap = pGraphics->LoadBitmap(KNOBBACKGROUND_FN);
    const auto switchHandleBitmap = pGraphics->LoadBitmap(SLIDESWITCHHANDLE_FN);
    const auto meterBackgroundBitmap = pGraphics->LoadBitmap(METERBACKGROUND_FN);

    const auto b = pGraphics->GetBounds();
    const auto mainArea = b.GetPadded(-20);
    const auto contentArea = mainArea.GetPadded(-10);
    const auto titleHeight = 50.0f;
    const auto titleArea = contentArea.GetFromTop(titleHeight);

    // Areas for knobs
    const auto knobsPad = 20.0f;
    const auto knobsExtraSpaceBelowTitle = 13.0f; // upstream 25; tighter to make room for the parametric row
    const auto singleKnobPad = -2.0f;
    const auto knobsArea = contentArea.GetFromTop(NAM_KNOB_HEIGHT)
                             .GetReducedFromLeft(knobsPad)
                             .GetReducedFromRight(knobsPad)
                             .GetVShifted(titleHeight + knobsExtraSpaceBelowTitle);
    const auto inputKnobArea = knobsArea.GetGridCell(0, kInputLevel, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto noiseGateArea = knobsArea.GetGridCell(0, kNoiseGateThreshold, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto bassKnobArea = knobsArea.GetGridCell(0, kToneBass, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto midKnobArea = knobsArea.GetGridCell(0, kToneMid, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto trebleKnobArea = knobsArea.GetGridCell(0, kToneTreble, 1, numKnobs).GetPadded(-singleKnobPad);
    const auto outputKnobArea = knobsArea.GetGridCell(0, kOutputLevel, 1, numKnobs).GetPadded(-singleKnobPad);

    // Noise Gate / EQ switches, just under their knobs (upstream leaves 6 px more above and below them)
    const auto ngToggleArea = IRECT(noiseGateArea.L, knobsArea.B + 4.0f, noiseGateArea.R, knobsArea.B + 48.0f);
    const auto eqToggleArea = IRECT(midKnobArea.L, knobsArea.B + 4.0f, midKnobArea.R, knobsArea.B + 48.0f);

    // Row for parametric (.namp) model controls: from clear of the switch labels down to just above the
    // separator in the (stretched) background, which sits at 296/400 of its height
    mModelKnobsArea = IRECT(knobsArea.L, ngToggleArea.B + 10.0f, knobsArea.R, b.H() * (293.0f / 400.0f));

    // Areas for model and cab
    const auto fileWidth = 200.0f;
    const auto fileHeight = 30.0f;
    const auto cabYOffset = 38.0f;
    const auto modelArea =
      contentArea.GetFromBottom((2.0f * fileHeight)).GetFromTop(fileHeight).GetMidHPadded(fileWidth).GetVShifted(-1);
    const auto slimIconArea =
      IRECT(modelArea.R + 6.f, modelArea.MH() - 14.f, modelArea.R + 6.f + 2.f * 28.f, modelArea.MH() + 14.f);
    const auto modelIconArea = modelArea.GetFromLeft(30).GetTranslated(-40, 10);
    const auto cabArea = modelArea.GetVShifted(cabYOffset);
    const auto cabSwitchArea = cabArea.GetFromLeft(30.0f).GetHShifted(-40.0f).GetScaledAboutCentre(0.6f);

    // Areas for meters
    const auto inputMeterArea = contentArea.GetFromLeft(30).GetHShifted(-20).GetMidVPadded(100).GetVShifted(-25);
    const auto outputMeterArea = contentArea.GetFromRight(30).GetHShifted(20).GetMidVPadded(100).GetVShifted(-25);

    // Misc Areas
    const auto settingsButtonArea = CornerButtonArea(b);

    // Model loader button
    auto loadModelCompletionHandler = [&](const WDL_String& fileName, const WDL_String& path) {
      if (fileName.GetLength())
      {
        const std::string msg = _StageModel(fileName, /*applyFileDefaults=*/true);
        // TODO error messages like the cab loader.
        if (msg.size())
        {
          std::stringstream ss;
          ss << "Failed to load NAM model. Message:\n\n" << msg;
          _ShowMessageBox(GetUI(), ss.str().c_str(), "Failed to load model!", kMB_OK);
        }
        std::cout << "Loaded: " << fileName.Get() << std::endl;
      }
    };

    // Cab loader button
    auto loadCabCompletionHandler = [&](const WDL_String& fileName, const WDL_String& path) {
      if (fileName.GetLength())
      {
        const std::string error = _StageCab(fileName);
        if (!error.empty())
        {
          std::stringstream message;
          message << "Failed to load cab file " << fileName.Get() << ":\n" << error;
          _ShowMessageBox(GetUI(), message.str().c_str(), "Failed to load cab!", kMB_OK);
        }
      }
    };

    // The stock 600x400 background/lines bitmaps, stretched to the taller window. Of the lines only the one
    // under the main knob labels is kept (moved with them); the switch connectors would cut the parametric row.
    const float linesShift = knobsExtraSpaceBelowTitle - 25.0f;
    pGraphics->AttachControl(new ILambdaControl(
      b, [backgroundBitmap, linesBitmap, linesShift, knobsArea](ILambdaControl* pCaller, IGraphics& g, IRECT& r) {
        g.DrawFittedBitmap(backgroundBitmap, r);
        g.PathClipRegion(r.GetFromTop(knobsArea.MH()));
        g.DrawFittedBitmap(linesBitmap, r.GetVShifted(linesShift));
        g.PathClipRegion();
      }));
    pGraphics->AttachControl(new IVLabelControl(titleArea, "NAM PARAMETRIC", titleStyle));
    pGraphics->AttachControl(new ISVGControl(modelIconArea, modelIconSVG));

#ifdef NAM_PICK_DIRECTORY
    const std::string defaultNamFileString = "Select model directory...";
    const std::string defaultCabString = "Select cab directory...";
#else
    const std::string defaultNamFileString = "Select model...";
    const std::string defaultCabString = "Select cab...";
#endif
    // Getting started page listing additional resources
    const char* const getUrl = "https://www.neuralampmodeler.com/users#comp-marb84o5";
    pGraphics->AttachControl(
      new NAMFileBrowserControl(modelArea, kMsgTagClearModel, defaultNamFileString.c_str(), "nam namp",
                                loadModelCompletionHandler, style, fileSVG, crossSVG, leftArrowSVG, rightArrowSVG,
                                fileBackgroundBitmap, globeSVG, "Get NAM Models", getUrl),
      kCtrlTagModelFileBrowser);

    auto hideSlimOverlay = [](IControl* pCaller) {
      IGraphics* ui = pCaller->GetUI();
      if (auto* backdrop = ui->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        backdrop->Hide(true);
      if (auto* knob = ui->GetControlWithTag(kCtrlTagSlimKnob))
        knob->Hide(true);
      ui->SetAllControlsDirty();
    };
    auto showSlimOverlay = [](IControl* pCaller) {
      IGraphics* ui = pCaller->GetUI();
      if (auto* backdrop = ui->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        backdrop->Hide(false);
      if (auto* knob = ui->GetControlWithTag(kCtrlTagSlimKnob))
        knob->Hide(false);
      ui->SetAllControlsDirty();
    };

    pGraphics
      ->AttachControl(
        new NAMSquareButtonControl(slimIconArea, DefaultClickActionFunc, slimIconSVG), kCtrlTagSlimmableIcon)
      ->SetAnimationEndActionFunction(showSlimOverlay)
      ->Hide(true);

    pGraphics->AttachControl(new ISVGSwitchControl(cabSwitchArea, {cabIconOffSVG, cabIconOnSVG}, kCabToggle));
    pGraphics->AttachControl(
      new NAMFileBrowserControl(cabArea, kMsgTagClearCab, defaultCabString.c_str(), "wav nam", loadCabCompletionHandler,
                                style, fileSVG, crossSVG, leftArrowSVG, rightArrowSVG, fileBackgroundBitmap, globeSVG,
                                "Get cabs", getUrl),
      kCtrlTagCabFileBrowser);
    pGraphics->AttachControl(
      new NAMSwitchControl(ngToggleArea, kNoiseGateActive, "Noise Gate", style, switchHandleBitmap));
    pGraphics->AttachControl(new NAMSwitchControl(eqToggleArea, kEQActive, "EQ", style, switchHandleBitmap));

    // The knobs
    pGraphics->AttachControl(new NAMKnobControl(inputKnobArea, kInputLevel, "", style, knobBackgroundBitmap));
    pGraphics->AttachControl(new NAMKnobControl(noiseGateArea, kNoiseGateThreshold, "", style, knobBackgroundBitmap));
    pGraphics->AttachControl(
      new NAMKnobControl(bassKnobArea, kToneBass, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(
      new NAMKnobControl(midKnobArea, kToneMid, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(
      new NAMKnobControl(trebleKnobArea, kToneTreble, "", style, knobBackgroundBitmap), -1, "EQ_KNOBS");
    pGraphics->AttachControl(new NAMKnobControl(outputKnobArea, kOutputLevel, "", style, knobBackgroundBitmap));

    // Parametric model knobs: a fixed pool, laid out and labeled by _UpdateModelKnobsUI()
    pGraphics->AttachControl(
      new IVLabelControl(mModelKnobsArea.GetMidVPadded(20.f), "Load a .namp model for amp controls",
                         style.WithDrawFrame(false).WithDrawShadows(false).WithValueText(
                           style.valueText.WithSize(14.f).WithFGColor(PluginColors::HELP_TEXT))),
      kCtrlTagModelKnobsHint);
    for (int i = 0; i < kMaxModelKnobs; i++)
    {
      const auto cell = mModelKnobsArea.GetGridCell(0, i, 1, numKnobs);
      pGraphics
        ->AttachControl(new NAMModelLabelControl(cell, style.labelText), kCtrlTagModelLabel0 + i)
        ->Hide(true);
      pGraphics
        ->AttachControl(new NAMKnobControl(cell.GetPadded(-singleKnobPad), kModelKnob0 + i, "",
                                           style.WithShowLabel(false), knobBackgroundBitmap),
                        kCtrlTagModelKnob0 + i)
        ->Hide(true);
      pGraphics
        ->AttachControl(new NAMSwitchControl(cell, kModelKnob0 + i, "", style.WithShowLabel(false),
                                             switchHandleBitmap, 1.0f),
                        kCtrlTagModelSwitch0 + i)
        ->Hide(true);
    }

    // The meters
    pGraphics->AttachControl(new NAMMeterControl<1>(inputMeterArea, meterBackgroundBitmap, style), kCtrlTagInputMeter);
    pGraphics->AttachControl(
      new NAMMeterControl<2>(outputMeterArea, meterBackgroundBitmap, style), kCtrlTagOutputMeter);

    // Settings/help/about box
    pGraphics->AttachControl(new NAMCircleButtonControl(
      settingsButtonArea,
      [pGraphics](IControl* pCaller) {
        pGraphics->GetControlWithTag(kCtrlTagSettingsBox)->As<NAMSettingsPageControl>()->HideAnimated(false);
      },
      gearSVG));

    pGraphics
      ->AttachControl(new NAMSettingsPageControl(b, backgroundBitmap, inputLevelBackgroundBitmap, switchHandleBitmap,
                                                 crossSVG, style, radioButtonStyle),
                      kCtrlTagSettingsBox)
      ->Hide(true);

    const auto slimKnobArea = b.GetCentredInside(100.f, NAM_KNOB_HEIGHT + 24.f);
    pGraphics->AttachControl(new NAMSlimOverlayBackdropControl(b, hideSlimOverlay), kCtrlTagSlimOverlayBackdrop)
      ->Hide(true);
    pGraphics
      ->AttachControl(new NAMKnobControl(slimKnobArea, kSlim, "Slim", style, knobBackgroundBitmap), kCtrlTagSlimKnob)
      ->Hide(true);

    pGraphics->ForAllControlsFunc([](IControl* pControl) {
      pControl->SetMouseEventsWhenDisabled(true);
      pControl->SetMouseOverWhenDisabled(true);
    });

    // pGraphics->GetControlWithTag(kCtrlTagOutNorm)->SetMouseEventsWhenDisabled(false);
    // pGraphics->GetControlWithTag(kCtrlTagCalibrateInput)->SetMouseEventsWhenDisabled(false);
  };
}

void NAMParametric::ProcessBlock(iplug::sample** inputs, iplug::sample** outputs, int nFrames)
{
  const size_t numChannelsExternalIn = (size_t)NInChansConnected();
  const size_t numChannelsExternalOut = (size_t)NOutChansConnected();
  _ApplyDSPStaging();
  if (mModel != nullptr)
  {
    if (ParametricModelBase* parametric = mModel->GetParametricModel())
    {
      for (size_t k = 0; k < parametric->NumKnobs() && (int)k < kMaxModelKnobs; k++)
        parametric->SetKnob(k, mModelKnobValues[k].load(std::memory_order_relaxed));
    }
  }

  // The host buses have at most two channels. Offset each channel within the host block.
  std::array<sample*, kMaxNumChannelsInternal> chunkInputs{}, chunkOutputs{};
  for (int offset = 0; offset < nFrames;)
  {
    const int chunkFrames = std::min(nFrames - offset, kMaxInternalBlockSize);
    for (size_t ch = 0; ch < numChannelsExternalIn; ++ch)
      chunkInputs[ch] = inputs[ch] + offset;
    for (size_t ch = 0; ch < numChannelsExternalOut; ++ch)
      chunkOutputs[ch] = outputs[ch] + offset;

    _ProcessBlock(chunkInputs.data(), chunkOutputs.data(), chunkFrames, numChannelsExternalIn, numChannelsExternalOut);
    offset += chunkFrames;
  }
}

void NAMParametric::_ProcessBlock(iplug::sample** inputs, iplug::sample** outputs, int nFrames,
                                     size_t numChannelsExternalIn, size_t numChannelsExternalOut)
{
  const size_t numModelOutputs = mModel != nullptr ? mModel->NumOutputChannels() : 1;
  const size_t numFrames = (size_t)nFrames;
  const double sampleRate = GetSampleRate();

  // Disable floating point denormals
  std::fenv_t fe_state;
  std::feholdexcept(&fe_state);
  disable_denormals();

  _ProcessInput(inputs, numFrames, numChannelsExternalIn);
  sample* modelInput[]{mInputBuffer.data()};
  sample* modelOutput[]{mModelOutput[0].data(), mModelOutput[1].data()};
  const bool noiseGateActive = GetParam(kNoiseGateActive)->Value();
  const bool toneStackActive = GetParam(kEQActive)->Value();

  // Noise gate trigger
  sample** triggerOutput = modelInput;
  if (noiseGateActive)
  {
    const double time = 0.01;
    const double threshold = GetParam(kNoiseGateThreshold)->Value(); // GetParam...
    const double ratio = 0.1; // Quadratic...
    const double openTime = 0.005;
    const double holdTime = 0.01;
    const double closeTime = 0.05;
    const dsp::noise_gate::TriggerParams triggerParams(time, threshold, ratio, openTime, holdTime, closeTime);
    mNoiseGateTrigger.SetParams(triggerParams);
    mNoiseGateTrigger.SetSampleRate(sampleRate);
    triggerOutput = mNoiseGateTrigger.Process(modelInput, 1, numFrames);
  }

  if (mModel != nullptr)
  {
    mModel->process(triggerOutput, modelOutput, nFrames);
  }
  else
  {
    _FallbackDSP(triggerOutput, modelOutput, 1, numFrames); // Fallback is mono-mono
  }
  // Apply the same input-triggered gate envelope to both amp output channels.
  sample* gateGainPointers[]{modelOutput[0], modelOutput[1]};
  if (noiseGateActive)
  {
    gateGainPointers[0] = mNoiseGateGain.Process(modelOutput, 1, numFrames)[0];
    if (numModelOutputs == 2)
      gateGainPointers[1] = mNoiseGateGainRight.Process(modelOutput + 1, 1, numFrames)[0];
  }

  sample** toneStackOutPointers = (toneStackActive && mToneStack != nullptr)
                                    ? mToneStack->Process(gateGainPointers, numModelOutputs, nFrames)
                                    : gateGainPointers;

  size_t numOutputChannels = numModelOutputs;
  sample** cabPointers = toneStackOutPointers;
  sample* cabinetOutputPointers[]{mCabinetOutput[0].data(), mCabinetOutput[1].data()};
  if (mCab.model != nullptr && mCabEnabled)
  {
    if (mCab.model->NumOutputChannels() == 2)
    {
      sample* cabInputPointers[]{toneStackOutPointers[0]};
      if (numModelOutputs == 2)
      {
        for (size_t i = 0; i < numFrames; ++i)
          mCabinetInput[i] = 0.5 * (toneStackOutPointers[0][i] + toneStackOutPointers[1][i]);
        cabInputPointers[0] = mCabinetInput.data();
      }
      mCab.model->process(cabInputPointers, cabinetOutputPointers, nFrames);
      numOutputChannels = 2;
    }
    else
    {
      // Mono cabs process stereo amp outputs independently, preserving L/R.
      mCab.model->process(toneStackOutPointers, cabinetOutputPointers, nFrames);
      if (numModelOutputs == 2)
        mCab.right->process(toneStackOutPointers + 1, cabinetOutputPointers + 1, nFrames);
    }
    cabPointers = cabinetOutputPointers;
  }

  // And the HPF for DC offset (Issue 271)
  const double highPassCutoffFreq = kDCBlockerFrequency;
  const recursive_linear_filter::HighPassParams highPassParams(sampleRate, highPassCutoffFreq);
  mHighPass.SetParams(highPassParams);
  sample** hpfPointers = mHighPass.Process(cabPointers, numOutputChannels, numFrames);

  // restore previous floating point state
  std::feupdateenv(&fe_state);

  // Let's get outta here
  // Adapt the internal mono/stereo result to the host output bus.
  _ProcessOutput(hpfPointers, outputs, numFrames, numOutputChannels, numChannelsExternalOut);
  _UpdateMeters(modelInput, outputs, numFrames, numChannelsExternalOut);
}

void NAMParametric::OnReset()
{
  const auto sampleRate = GetSampleRate();

  mInputSender.Reset(sampleRate);
  mOutputSender.Reset(sampleRate);
  // If there is a model or cab loaded, they need to be checked for resampling.
  _ResetModelAndCab(sampleRate);
  mToneStack->Reset(sampleRate, kMaxInternalBlockSize);
  mCabEnabled = GetParam(kCabToggle)->Bool();
  _UpdateLatencyAndTail();
}

void NAMParametric::OnIdle()
{
  mInputSender.TransmitData(*this);
  mOutputSender.TransmitData(*this);
  _FreeRetiredDSP();
  _ApplySlimParamToLoadedNAMs();
  _ApplyStagedModelControls();

  if (mNewModelLoadedInDSP)
  {
    if (auto* pGraphics = GetUI())
    {
      _UpdateControlsFromModel();
      mNewModelLoadedInDSP = false;
    }
  }
  if (mModelCleared)
  {
    if (auto* pGraphics = GetUI())
    {
      // FIXME -- need to disable only the "normalized" model
      // pGraphics->GetControlWithTag(kCtrlTagOutputMode)->SetDisabled(false);
      static_cast<NAMSettingsPageControl*>(pGraphics->GetControlWithTag(kCtrlTagSettingsBox))->ClearModelInfo();
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimmableIcon))
        p->Hide(true);
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimOverlayBackdrop))
        p->Hide(true);
      if (auto* p = pGraphics->GetControlWithTag(kCtrlTagSlimKnob))
        p->Hide(true);
      _UpdateModelKnobsUI();
      pGraphics->SetAllControlsDirty();
      mModelCleared = false;
    }
  }
}

bool NAMParametric::SerializeState(IByteChunk& chunk) const
{
  // If this isn't here when unserializing, then we know we're dealing with something before v0.8.0.
  WDL_String header("###NAMParametric###"); // Don't change this!
  chunk.PutStr(header.Get());
  // Plugin version, so we can load legacy serialized states in the future!
  WDL_String version(PLUG_VERSION_STR);
  chunk.PutStr(version.Get());
  // Model directory (don't serialize the model itself; we'll just load it again
  // when we unserialize)
  {
    const std::lock_guard lock(mDSPStagingMutex);
    chunk.PutStr(mNAMPath.Get());
    chunk.PutStr(mCabPath.Get());
  }
  return SerializeParams(chunk);
}

int NAMParametric::UnserializeState(const IByteChunk& chunk, int startPos)
{
  // Look for the expected header. If it's there, then we'll know what to do.
  WDL_String header;
  int pos = startPos;
  pos = chunk.GetStr(header, pos);

  const char* kExpectedHeader = "###NAMParametric###";
  if (strcmp(header.Get(), kExpectedHeader) == 0)
  {
    return _UnserializeStateWithKnownVersion(chunk, pos);
  }
  else
  {
    return _UnserializeStateWithUnknownVersion(chunk, startPos);
  }
}

void NAMParametric::OnUIOpen()
{
  Plugin::OnUIOpen();
  _ApplyStagedModelControls();

  WDL_String modelPath, cabPath;
  bool modelLoaded, cabLoaded;
  {
    const std::lock_guard lock(mDSPStagingMutex);
    modelPath = mNAMPath;
    cabPath = mCabPath;
    modelLoaded = mModel != nullptr || mStagedModel != nullptr;
    cabLoaded = mCab.model != nullptr || mStagedCab.model != nullptr;
  }
  if (modelPath.GetLength())
  {
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadedModel, modelPath.GetLength(), modelPath.Get());
    // If it's not loaded yet, then mark as failed.
    // If it's yet to be loaded, then the completion handler will set us straight once it runs.
    if (!modelLoaded)
      SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadFailed);
  }

  if (cabPath.GetLength())
  {
    SendControlMsgFromDelegate(kCtrlTagCabFileBrowser, kMsgTagLoadedCab, cabPath.GetLength(), cabPath.Get());
    if (!cabLoaded)
      SendControlMsgFromDelegate(kCtrlTagCabFileBrowser, kMsgTagLoadFailed);
  }

  _UpdateControlsFromModel();
}

void NAMParametric::OnParamChange(int paramIdx)
{
  switch (paramIdx)
  {
    case kCalibrateInput:
    case kInputCalibrationLevel:
    case kInputLevel:
    case kOutputLevel:
    case kOutputMode:
    case kCabToggle: mDSPGainsAndTimingDirty = true; break;
    case kToneBass:
    case kToneMid:
    case kToneTreble: mToneStackDirty = true; break;
    case kSlim:
      mSlimDirty = true;
      _ApplySlimParamToLoadedNAMs();
      break;
    default:
      if (paramIdx >= kModelKnob0 && paramIdx <= kModelKnobLast)
        mModelKnobValues[paramIdx - kModelKnob0].store(GetParam(paramIdx)->Value(), std::memory_order_relaxed);
      break;
  }
}

void NAMParametric::OnParamChangeUI(int paramIdx, EParamSource source)
{
  if (auto pGraphics = GetUI())
  {
    bool active = GetParam(paramIdx)->Bool();

    switch (paramIdx)
    {
      case kNoiseGateActive: pGraphics->GetControlWithParamIdx(kNoiseGateThreshold)->SetDisabled(!active); break;
      case kEQActive:
        pGraphics->ForControlInGroup("EQ_KNOBS", [active](IControl* pControl) { pControl->SetDisabled(!active); });
        break;
      case kCabToggle: pGraphics->GetControlWithTag(kCtrlTagCabFileBrowser)->SetDisabled(!active); break;
      default: break;
    }
  }
}

bool NAMParametric::OnMessage(int msgTag, int ctrlTag, int dataSize, const void* pData)
{
  switch (msgTag)
  {
    case kMsgTagClearModel:
    {
      _FreeRetiredDSP();
      {
        std::unique_ptr<ResamplingNAM> superseded;
        const std::lock_guard lock(mDSPStagingMutex);
        superseded = std::move(mStagedModel);
        mNAMPath.Set("");
        mShouldRemoveModel = true;
        mStagedModelControls.clear();
        mModelControlsStaged = true;
      }
      _ApplyStagedModelControls();
      return true;
    }
    case kMsgTagClearCab:
    {
      _FreeRetiredDSP();
      Cabinet superseded;
      const std::lock_guard lock(mDSPStagingMutex);
      superseded = std::exchange(mStagedCab, {});
      mCabPath.Set("");
      mShouldRemoveCab = true;
      return true;
    }
    case kMsgTagHighlightColor:
    {
      mHighLightColor.Set((const char*)pData);

      if (GetUI())
      {
        GetUI()->ForStandardControlsFunc([&](IControl* pControl) {
          if (auto* pVectorBase = pControl->As<IVectorBase>())
          {
            IColor color = IColor::FromColorCodeStr(mHighLightColor.Get());

            pVectorBase->SetColor(kX1, color);
            pVectorBase->SetColor(kPR, color.WithOpacity(0.3f));
            pVectorBase->SetColor(kFR, color.WithOpacity(0.4f));
            pVectorBase->SetColor(kX3, color.WithContrast(0.1f));
          }
          pControl->GetUI()->SetAllControlsDirty();
        });
      }

      return true;
    }
    default: return false;
  }
}

// Private methods ============================================================

void NAMParametric::_ApplyDSPStaging()
{
  bool modelChanged = false, cabChanged = false;
  {
    // The audio thread keeps using the current modules if a publisher holds the lock.
    const std::unique_lock lock(mDSPStagingMutex, std::try_to_lock);
    if (lock.owns_lock())
    {
      // A staged replacement takes precedence over an earlier clear request.
      // Replaced modules are retired, not freed: freeing is left to the main thread (_FreeRetiredDSP()).
      if ((mStagedModel != nullptr || mShouldRemoveModel) && mRetiredModel == nullptr)
      {
        mRetiredModel = std::exchange(mModel, std::move(mStagedModel));
        mShouldRemoveModel = false;
        mNewModelLoadedInDSP = mModel != nullptr;
        mModelCleared = mModel == nullptr;
        modelChanged = true;
      }
      if ((mStagedCab.model != nullptr || mShouldRemoveCab) && mRetiredCab.model == nullptr)
      {
        mRetiredCab = std::exchange(mCab, std::exchange(mStagedCab, {}));
        mShouldRemoveCab = false;
        cabChanged = true;
      }
    }
  }

  // State recall and host automation can arrive off the audio thread.
  if (mToneStackDirty.exchange(false))
  {
    mToneStack->SetParam("bass", GetParam(kToneBass)->Value());
    mToneStack->SetParam("middle", GetParam(kToneMid)->Value());
    mToneStack->SetParam("treble", GetParam(kToneTreble)->Value());
  }
  if (mDSPGainsAndTimingDirty.exchange(false) || modelChanged || cabChanged)
  {
    mCabEnabled = GetParam(kCabToggle)->Bool();
    _SetInputGain();
    _SetOutputGain();
    _UpdateLatencyAndTail();
  }
}

void NAMParametric::_FallbackDSP(iplug::sample** inputs, iplug::sample** outputs, const size_t numChannels,
                                    const size_t numFrames)
{
  for (auto c = 0; c < numChannels; c++)
    for (auto s = 0; s < numFrames; s++)
      outputs[c][s] = inputs[c][s];
}

void NAMParametric::_FreeRetiredDSP()
{
  std::unique_ptr<ResamplingNAM> model;
  Cabinet cab;
  {
    const std::lock_guard lock(mDSPStagingMutex);
    model = std::move(mRetiredModel);
    cab = std::exchange(mRetiredCab, {});
  }
  // model and cab are freed here, outside the lock.
}

void NAMParametric::Cabinet::Reset(double sampleRate)
{
  if (model != nullptr)
    model->Reset(sampleRate, kMaxInternalBlockSize);
  if (right != nullptr)
    right->Reset(sampleRate, kMaxInternalBlockSize);
}

void NAMParametric::_ResetModelAndCab(const double sampleRate)
{
  const std::lock_guard lock(mDSPStagingMutex);
  mDSPStagingSampleRate = sampleRate;
  // The active module may still render if the pending handoff is delayed.
  if (mModel != nullptr)
    mModel->Reset(sampleRate, kMaxInternalBlockSize);
  if (mStagedModel != nullptr)
    mStagedModel->Reset(sampleRate, kMaxInternalBlockSize);
  mCab.Reset(sampleRate);
  mStagedCab.Reset(sampleRate);
}

void NAMParametric::_SetInputGain()
{
  iplug::sample inputGainDB = GetParam(kInputLevel)->Value();
  // Input calibration
  if ((mModel != nullptr) && (mModel->HasInputLevel()) && GetParam(kCalibrateInput)->Bool())
  {
    inputGainDB += GetParam(kInputCalibrationLevel)->Value() - mModel->GetInputLevel();
  }
  mInputGain = DBToAmp(inputGainDB);
}

void NAMParametric::_SetOutputGain()
{
  double gainDB = GetParam(kOutputLevel)->Value();
  if (mModel != nullptr)
  {
    const int outputMode = GetParam(kOutputMode)->Int();
    switch (outputMode)
    {
      case 1: // Normalized
        if (mModel->HasLoudness())
        {
          const double loudness = mModel->GetLoudness();
          const double targetLoudness = -18.0;
          gainDB += (targetLoudness - loudness);
        }
        break;
      case 2: // Calibrated
        if (mModel->HasOutputLevel())
        {
          const double inputLevel = GetParam(kInputCalibrationLevel)->Value();
          const double outputLevel = mModel->GetOutputLevel();
          gainDB += (outputLevel - inputLevel);
        }
        break;
      case 0: // Raw
      default: break;
    }
  }
  if (mCab.model != nullptr && mCab.isWav && mCabEnabled)
  {
    // Core compensates by sourceRate / hostRate when resampling IR coefficients.
    // This remaining factor preserves the legacy -18 dB * 48000 / hostRate level.
    gainDB += -18.0 + 20.0 * std::log10(48000.0 / mCab.model->GetEncapsulatedSampleRate());
  }
  mOutputGain = DBToAmp(gainDB);
}

void NAMParametric::_ApplySlimParamToLoadedNAMs()
{
  if (!mSlimDirty)
    return;
  const std::unique_lock lock(mDSPStagingMutex, std::try_to_lock);
  if (!lock.owns_lock() || !mSlimDirty.exchange(false))
    return;

  const double v = GetParam(kSlim)->Value();
  auto apply = [v](ResamplingNAM* p) {
    if (p == nullptr)
      return;
    if (nam::SlimmableModel* s = p->GetSlimmableModel())
      s->SetSlimmableSize(v);
  };
  apply(mModel.get());
  apply(mStagedModel.get());
  mDSPGainsAndTimingDirty = true;
}

std::string NAMParametric::_StageModel(const WDL_String& modelPath, const bool applyFileDefaults)
{
  _FreeRetiredDSP();
  try
  {
    auto dspPath = std::filesystem::u8path(modelPath.Get());
    std::unique_ptr<nam::DSP> model = nam::get_dsp(dspPath);
    model = _WrapParametricModel(std::move(model), dspPath, applyFileDefaults);

    // Support mono-input models with mono or stereo output.
    if (model->NumInputChannels() != 1)
    {
      throw std::runtime_error("Model must have 1 input channel, but has " + std::to_string(model->NumInputChannels()));
    }
    if (model->NumOutputChannels() < 1 || model->NumOutputChannels() > 2)
    {
      throw std::runtime_error("Model must have 1 or 2 output channels, but has "
                               + std::to_string(model->NumOutputChannels()));
    }

    const double sampleRate = mDSPStagingSampleRate.load();
    auto staged = std::make_unique<ResamplingNAM>(std::move(model), sampleRate);
    ParametricModelBase* parametric = staged->GetParametricModel();
    std::vector<ParametricKnob> controls = parametric ? parametric->GetKnobs() : std::vector<ParametricKnob>();
    auto* slimmable = staged->GetSlimmableModel();
    const double slim = GetParam(kSlim)->Value();
    if (slimmable != nullptr)
      slimmable->SetSlimmableSize(slim);
    // A user's load starts the model's controls at the file's defaults; a restored session keeps
    // the values it just set. Set before the model is published, so its first block plays them.
    if (applyFileDefaults)
      _SetModelKnobsToDefaults(controls);

    {
      const std::lock_guard lock(mDSPStagingMutex);
      const double currentRate = mDSPStagingSampleRate.load();
      if (currentRate != sampleRate)
        staged->Reset(currentRate, kMaxInternalBlockSize);
      const double currentSlim = GetParam(kSlim)->Value();
      if (slimmable != nullptr && currentSlim != slim)
        slimmable->SetSlimmableSize(currentSlim);
      mNAMPath = modelPath;
      std::swap(mStagedModel, staged);
      // The UI and the parameters' names, display and defaults follow on the main thread (this can
      // run on a host's state thread): _ApplyStagedModelControls(), from OnIdle() or right below.
      mStagedModelControls = std::move(controls);
      mModelControlsStaged = true;
    }
    if (applyFileDefaults) // a user's load: already on the main thread
      _ApplyStagedModelControls();
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadedModel, modelPath.GetLength(), modelPath.Get());
  }
  catch (const std::exception& e) // also JSON errors from a malformed .namp, which aren't runtime_errors
  {
    SendControlMsgFromDelegate(kCtrlTagModelFileBrowser, kMsgTagLoadFailed);
    std::cerr << "Failed to read DSP module" << std::endl;
    std::cerr << e.what() << std::endl;
    return e.what();
  }
  return "";
}

std::unique_ptr<nam::DSP> NAMParametric::_WrapParametricModel(std::unique_ptr<nam::DSP> model,
                                                              const std::filesystem::path& path,
                                                              const bool applyFileDefaults)
{
  auto checkControlCount = [](size_t count) {
    if ((int)count > kMaxModelKnobs)
      throw std::runtime_error("Model has " + std::to_string(count) + " controls; at most "
                               + std::to_string(kMaxModelKnobs) + " are supported");
  };
  std::ifstream file(path);
  const nlohmann::json doc = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
  if (doc.is_discarded() || !namp::Model::IsParametric(doc))
    return model; // a plain .nam
  // .namp: a mono A2 network plus a knob network; control moves recompute its weights. The reader
  // throws with a message for the user if the file is invalid or newer than it implements.
  namp::Model conditioner(doc);
  checkControlCount(conditioner.Controls().size());
  // Files with switches/selectors need a second network instance to crossfade between positions
  std::unique_ptr<nam::DSP> standby = conditioner.HasDiscreteControls() ? nam::get_dsp(doc) : nullptr;
  auto baked = std::make_unique<BakedParametricNAM>(std::move(model), std::move(conditioner), std::move(standby));
  // The model starts at the file's defaults; a restored session continues from its saved values.
  if (!applyFileDefaults)
    for (size_t k = 0; k < baked->NumKnobs(); k++)
      baked->SetKnob(k, mModelKnobValues[k].load(std::memory_order_relaxed));
  return baked;
}

std::string NAMParametric::_StageCab(const WDL_String& cabPath)
{
  _FreeRetiredDSP();
  try
  {
    // Finish loading before publishing the model, so a failed load preserves the current cab and path.
    const auto path = std::filesystem::u8path(cabPath.Get());
    nam::dspData config;
    auto model = nam::get_dsp(path, config);
    if (model->NumInputChannels() != 1 || model->NumOutputChannels() < 1 || model->NumOutputChannels() > 2)
      throw std::runtime_error("Cab model must have 1 input and 1 or 2 output channels.");

    const double sampleRate = mDSPStagingSampleRate.load();
    Cabinet staged;
    staged.model = std::make_unique<ResamplingNAM>(std::move(model), sampleRate);
    if (staged.model->NumOutputChannels() == 1)
    {
      // Use the same decoded data so both instances match even if the file changes.
      // Prepare the right instance here so changing amp width needs no model loading in ProcessBlock.
      staged.right = std::make_unique<ResamplingNAM>(nam::get_dsp(config), sampleRate);
    }
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    staged.isWav = extension == ".wav";

    {
      const std::lock_guard lock(mDSPStagingMutex);
      const double currentRate = mDSPStagingSampleRate.load();
      if (currentRate != sampleRate)
        staged.Reset(currentRate);
      mCabPath = cabPath;
      std::swap(mStagedCab, staged);
    }
    SendControlMsgFromDelegate(kCtrlTagCabFileBrowser, kMsgTagLoadedCab, cabPath.GetLength(), cabPath.Get());
  }
  catch (const std::exception& error)
  {
    SendControlMsgFromDelegate(kCtrlTagCabFileBrowser, kMsgTagLoadFailed);
    std::cerr << "Failed to load cab: " << error.what() << std::endl;
    return error.what();
  }
  return "";
}

void NAMParametric::_InitToneStack()
{
  // If you want to customize the tone stack, then put it here!
  mToneStack = std::make_unique<dsp::tone_stack::BasicNamToneStack>();
}
void NAMParametric::_ProcessInput(iplug::sample** inputs, const size_t nFrames, const size_t nChansIn)
{
  if (nChansIn == 0)
  {
    std::fill_n(mInputBuffer.data(), nFrames, 0.0);
    return;
  }

  // On the standalone, we can probably assume that the user has plugged into only one input and they expect it to be
  // carried straight through. Don't apply any division over nChansIn because we're just "catching anything out there."
  // However, in a DAW, it's probably something providing stereo, and we want to take the average in order to avoid
  // doubling the loudness. (This would change w/ double mono processing)
  double gain = mInputGain;
#ifndef APP_API
  gain /= static_cast<double>(nChansIn);
#endif
  for (size_t s = 0; s < nFrames; s++)
    mInputBuffer[s] = gain * inputs[0][s];
  for (size_t c = 1; c < nChansIn; c++)
    for (size_t s = 0; s < nFrames; s++)
      mInputBuffer[s] += gain * inputs[c][s];
}

void NAMParametric::_ProcessOutput(iplug::sample** inputs, iplug::sample** outputs, const size_t nFrames,
                                      const size_t nChansIn, const size_t nChansOut)
{
  const double gain = mOutputGain;
  for (size_t cout = 0; cout < nChansOut; ++cout)
    for (size_t s = 0; s < nFrames; ++s)
    {
      const double signal =
        nChansOut == 1 && nChansIn == 2 ? 0.5 * (inputs[0][s] + inputs[1][s]) : inputs[cout % nChansIn][s];
#ifdef APP_API // Ensure valid output to interface
      outputs[cout][s] = std::clamp(gain * signal, -1.0, 1.0);
#else
      outputs[cout][s] = gain * signal;
#endif
    }
}

// Labels without the first word, if every control shares it ("Amp Gain I", "Amp Bass" -> "Gain I", "Bass")
static std::vector<std::string> _ShortNames(std::vector<std::string> names)
{
  const size_t cut = names.size() < 2 ? std::string::npos : names[0].find(' ');
  if (cut == std::string::npos)
    return names;
  const std::string prefix = names[0].substr(0, cut + 1);
  for (const auto& n : names)
    if (n.size() <= prefix.size() || n.compare(0, prefix.size(), prefix) != 0)
      return names;
  for (auto& n : names)
    n.erase(0, prefix.size());
  return names;
}

void NAMParametric::_ApplyStagedModelControls()
{
  {
    const std::lock_guard lock(mDSPStagingMutex);
    if (!mModelControlsStaged)
      return;
    mModelControls = mStagedModelControls;
    mModelControlsStaged = false;
  }
  _UpdateModelParamInfo();
  _UpdateModelKnobsUI();
}

void NAMParametric::_SetModelKnobsToDefaults(const std::vector<ParametricKnob>& controls)
{
  const std::vector<double> defaults = SlotDefaults(controls, kMaxModelKnobs);
  for (int i = 0; i < kMaxModelKnobs; i++)
  {
    const int idx = kModelKnob0 + i;
    const double value = defaults[i];
    GetParam(idx)->SetDefault(value);
    mModelKnobValues[i].store(value, std::memory_order_relaxed);
    BeginInformHostOfParamChangeFromUI(idx);
    SendParameterValueFromUI(idx, value);
    EndInformHostOfParamChangeFromUI(idx);
    SendParameterValueFromDelegate(idx, value, true);
  }
}

void NAMParametric::_UpdateModelParamInfo()
{
  const std::vector<double> defaults = SlotDefaults(mModelControls, kMaxModelKnobs);
  for (int i = 0; i < kMaxModelKnobs; i++)
  {
    IParam* p = GetParam(kModelKnob0 + i);
    const bool used = i < (int)mModelControls.size();
    const int positions = used ? mModelControls[i].positions : 0;
    const std::vector<std::string> labels = used ? mModelControls[i].labels : std::vector<std::string>();
    if (positions >= 2 && (int)labels.size() == positions)
      p->SetDisplayFunc([positions, labels](double v, WDL_String& s) {
        s.Set(labels[std::clamp((int)std::lround(v * (positions - 1)), 0, positions - 1)].c_str());
      });
    else if (positions == 2)
      p->SetDisplayFunc([](double v, WDL_String& s) { s.Set(v >= 0.5 ? "On" : "Off"); });
    else if (positions > 2)
      p->SetDisplayFunc(
        [positions](double v, WDL_String& s) { s.SetFormatted(16, "%d", (int)std::lround(v * (positions - 1)) + 1); });
    else
      p->SetDisplayFunc(
        [](double v, WDL_String& s) { s.SetFormatted(16, "%.1f", v * 10.0); }); // 0-10, like a faceplate
    // Default: the file's (reset-to-default in the UI and host). SetDefault() also sets the value,
    // so the current value is put back; the audio thread reads mModelKnobValues, not the IParam.
    const double value = p->Value();
    p->SetDefault(defaults[i]);
    p->Set(value);
#ifdef VST3_API
    // What the host lists (automation, generic UI): the control's own name, not "Model Knob N"
    // full name (e.g. "Amp Bass"): the short UI label would collide with the player's own Bass/Input/...
    std::string title = used ? mModelControls[i].name : "Model Knob " + std::to_string(i + 1);
    for (int j = 0; j < kModelKnob0; j++)
      if (title == GetParam(j)->GetName())
        title += " (model)";
    if (auto* vp = parameters.getParameter(kModelKnob0 + i))
    {
      Steinberg::UString(vp->getInfo().title, 128).assign(title.c_str());
      vp->getInfo().defaultNormalizedValue = p->GetDefault(true);
    }
#endif
  }
#ifdef VST3_API
  if (componentHandler)
    componentHandler->restartComponent(Steinberg::Vst::kParamTitlesChanged); // titles and defaults
#endif
}

// Fit labels in cells `width` wide and `height` tall: one font size for the whole row, the largest from `text`'s
// size down to minSize at which every label fits on one line or, if two lines fit the height, wrapped at a space.
// Whatever still does not fit at minSize is ellipsized. Returns the size and each label's lines.
static float _FitLabels(const IGraphics& g, const IText& text, float minSize, const std::vector<std::string>& labels,
                        float width, float height, std::vector<std::vector<std::string>>& lines)
{
  auto measure = [&](float size, const std::string& str) {
    IRECT r;
    g.MeasureText(text.WithSize(size), str.c_str(), r);
    return r.W();
  };
  auto lineHeight = [](float size) { return std::ceil(1.15f * size); };
  // Best two-line split: the space that makes the wider line narrowest
  auto split = [&](float size, const std::string& str) {
    std::vector<std::string> best;
    float bestWidth = 0.f;
    for (size_t pos = str.find(' '); pos != std::string::npos; pos = str.find(' ', pos + 1))
    {
      std::vector<std::string> two{str.substr(0, pos), str.substr(pos + 1)};
      const float w = std::max(measure(size, two[0]), measure(size, two[1]));
      if (best.empty() || w < bestWidth)
      {
        best = two;
        bestWidth = w;
      }
    }
    return best;
  };
  auto ellipsize = [&](float size, std::string str) {
    if (measure(size, str) <= width)
      return str;
    while (!str.empty() && measure(size, str + "\u2026") > width)
    {
      str.pop_back();
      while (!str.empty() && (static_cast<unsigned char>(str.back()) & 0xC0) == 0x80) // whole UTF-8 characters
        str.pop_back();
    }
    return str + "\u2026";
  };
  auto fit = [&](float size, bool force) {
    lines.clear();
    const bool twoLines = 2.f * lineHeight(size) <= height;
    for (const auto& label : labels)
    {
      if (measure(size, label) <= width)
      {
        lines.push_back({label});
        continue;
      }
      auto two = twoLines ? split(size, label) : std::vector<std::string>{};
      if (!two.empty() && measure(size, two[0]) <= width && measure(size, two[1]) <= width)
      {
        lines.push_back(two);
        continue;
      }
      if (!force)
        return false;
      if (two.empty())
        lines.push_back({ellipsize(size, label)});
      else
        lines.push_back({ellipsize(size, two[0]), ellipsize(size, two[1])});
    }
    return true;
  };
  for (float size = text.mSize; size > minSize; size -= 0.5f)
    if (fit(size, false))
      return size;
  fit(minSize, true);
  return minSize;
}

void NAMParametric::_UpdateModelKnobsUI()
{
  IGraphics* pGraphics = GetUI();
  if (pGraphics == nullptr)
    return;
  const int count = std::min((int)mModelControls.size(), kMaxModelKnobs);
  std::vector<std::string> names;
  for (int i = 0; i < count; i++)
    names.push_back(mModelControls[i].name);
  const auto shortNames = _ShortNames(names);

  // Same cells as the main row while they fit; narrower (and smaller knobs) for up to 12 controls
  const IRECT& area = mModelKnobsArea;
  const float cellWidth = area.W() / (float)std::max(numKnobs, count);
  const float left = area.MW() - 0.5f * cellWidth * (float)count;

  // Labels on top, two lines' worth of space
  const float labelHeight = 28.0f;
  const float labelMinSize = 11.0f;
  std::vector<std::vector<std::string>> labelLines;
  const float labelSize =
    _FitLabels(*pGraphics, style.labelText, labelMinSize, shortNames, cellWidth - 6.0f, labelHeight, labelLines);

  // Knobs without their label, so the widget (and the value under it) match the main row's knobs exactly:
  // their control is 2 px larger than the cell on every side, minus the label row.
  IRECT measured;
  pGraphics->MeasureText(style.labelText, "Input", measured);
  const float knobHeight = NAM_KNOB_HEIGHT + 4.0f - measured.H();
  pGraphics->MeasureText(style.valueText, "0.0", measured);
  const float knobCentreY = area.B - measured.H() - 0.5f * (knobHeight - measured.H());
  const float switchWidth = std::min(0.5f * (area.W() / (float)numKnobs + 4.0f), cellWidth - 8.0f); // as Noise Gate
  const float switchHeight = 18.0f; // the handle bitmap
  for (int i = 0; i < kMaxModelKnobs; i++)
  {
    auto* label = pGraphics->GetControlWithTag(kCtrlTagModelLabel0 + i);
    auto* knob = pGraphics->GetControlWithTag(kCtrlTagModelKnob0 + i);
    auto* sw = pGraphics->GetControlWithTag(kCtrlTagModelSwitch0 + i);
    if (label == nullptr || knob == nullptr || sw == nullptr)
      continue;
    const bool used = i < count;
    const bool isSwitch = used && mModelControls[i].positions == 2;
    if (used)
    {
      const float l = left + i * cellWidth, r = l + cellWidth, mx = 0.5f * (l + r);
      const IRECT labelRect(l, area.T, r, area.T + labelHeight);
      label->SetTargetAndDrawRECTs(labelRect);
      if (auto* modelLabel = dynamic_cast<NAMModelLabelControl*>(label))
        modelLabel->SetLines(labelLines[i], labelSize, std::ceil(1.15f * labelSize));
      if (isSwitch) // a slide switch where the knob would be, no value
        sw->SetTargetAndDrawRECTs(IRECT(mx - 0.5f * switchWidth, knobCentreY - 0.5f * switchHeight,
                                        mx + 0.5f * switchWidth, knobCentreY + 0.5f * switchHeight));
      else
        knob->SetTargetAndDrawRECTs(IRECT(l - 2.0f, area.B - knobHeight, r + 2.0f, area.B));
    }
    label->Hide(!used);
    knob->Hide(!used || isSwitch);
    sw->Hide(!isSwitch);
  }
  if (auto* hint = pGraphics->GetControlWithTag(kCtrlTagModelKnobsHint))
    hint->Hide(count > 0);
  pGraphics->SetAllControlsDirty();
}

void NAMParametric::_UpdateControlsFromModel()
{
  if (auto* pGraphics = GetUI())
  {
    _UpdateModelKnobsUI();
    ModelInfo modelInfo;
    bool slimmable, hasLoudness;
    {
      const std::lock_guard lock(mDSPStagingMutex);
      if (mModel == nullptr)
        return;
      modelInfo.sampleRate.known = true;
      modelInfo.sampleRate.value = mModel->GetEncapsulatedSampleRate();
      modelInfo.inputCalibrationLevel.known = mModel->HasInputLevel();
      modelInfo.inputCalibrationLevel.value = mModel->HasInputLevel() ? mModel->GetInputLevel() : 0.0;
      modelInfo.outputCalibrationLevel.known = mModel->HasOutputLevel();
      modelInfo.outputCalibrationLevel.value = mModel->HasOutputLevel() ? mModel->GetOutputLevel() : 0.0;
      slimmable = mModel->GetSlimmableModel() != nullptr;
      hasLoudness = mModel->HasLoudness();
    }

    static_cast<NAMSettingsPageControl*>(pGraphics->GetControlWithTag(kCtrlTagSettingsBox))->SetModelInfo(modelInfo);

    const bool disableInputCalibrationControls = !modelInfo.inputCalibrationLevel.known;
    pGraphics->GetControlWithTag(kCtrlTagCalibrateInput)->SetDisabled(disableInputCalibrationControls);
    pGraphics->GetControlWithTag(kCtrlTagInputCalibrationLevel)->SetDisabled(disableInputCalibrationControls);
    {
      auto* c = static_cast<OutputModeControl*>(pGraphics->GetControlWithTag(kCtrlTagOutputMode));
      c->SetNormalizedDisable(!hasLoudness);
      c->SetCalibratedDisable(!modelInfo.outputCalibrationLevel.known);
    }

    if (auto* pSlimIcon = pGraphics->GetControlWithTag(kCtrlTagSlimmableIcon))
      pSlimIcon->Hide(!slimmable);
  }
}

void NAMParametric::_UpdateLatencyAndTail()
{
  int latency = 0;
  if (mModel)
  {
    latency += mModel->GetLatency();
  }
  const bool cabActive = mCab.model != nullptr && mCabEnabled;
  if (cabActive)
    latency += mCab.model->GetLatency();

  // Both wrappers report their models' history lengths in host-rate samples.
  // Allow another two seconds (ten cycles at 5 Hz) for the DC blocker.
  const double tail = 2.0 * GetSampleRate() + (mModel ? mModel->GetPrewarmSamples() : 0)
                      + (cabActive ? mCab.model->GetPrewarmSamples() : 0);
  SetTailSize(static_cast<int>(std::min(tail, static_cast<double>(std::numeric_limits<int>::max()))));

  // Feels weird to have to do this.
  if (GetLatency() != latency)
  {
    SetLatency(latency);
  }
}

void NAMParametric::_UpdateMeters(sample** inputPointer, sample** outputPointer, const size_t nFrames,
                                     const size_t nChansOut)
{
  mInputSender.ProcessBlock(inputPointer, (int)nFrames, kCtrlTagInputMeter, 1);
  if (nChansOut > 0)
  {
    // Mirror the host's mono output on both bars.
    sample* meterOutput[]{outputPointer[0], outputPointer[nChansOut == 1 ? 0 : 1]};
    mOutputSender.ProcessBlock(meterOutput, (int)nFrames, kCtrlTagOutputMeter);
  }
}

// HACK
#include "Unserialization.cpp"
