// Player behaviour of BakedParametricNAM and namp.h beyond the conformance vectors:
//   - a load starts at the file's defaults (the plugin's slot values), and a restored session at its
//     saved values
//   - knob smoothing and bake rate don't depend on the host block size
//   - non-finite parameter values are ignored
//   - conditioning.mix (format 1.1) mixes the base weights before folding
//   - flipping a switch back while a crossfade runs doesn't click
//   - warming the standby for a switch costs at most kWarmSpeed extra samples per input sample in
//     every process() call
//
//   test_baked_player <vectors dir>   (NAMParametric/tests/vectors)
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <vector>

#include "../../NeuralAmpModelerCore/NAM/get_dsp.h"
#include "../ParametricNAM.h"

static int failures = 0;
static void check(bool ok, const char* what)
{
  printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
  failures += ok ? 0 : 1;
}

static nlohmann::json readJson(const std::string& path)
{
  std::ifstream f(path);
  if (!f)
  {
    fprintf(stderr, "cannot read %s\n", path.c_str());
    exit(2);
  }
  return nlohmann::json::parse(f);
}

static std::unique_ptr<BakedParametricNAM> makePlayer(const std::string& path)
{
  namp::Model cond(readJson(path));
  auto standby = cond.HasDiscreteControls() ? nam::get_dsp(std::filesystem::path(path)) : nullptr;
  return std::make_unique<BakedParametricNAM>(
    nam::get_dsp(std::filesystem::path(path)), std::move(cond), std::move(standby));
}

static std::vector<NAM_SAMPLE> guitar(int total, double sr)
{
  std::vector<NAM_SAMPLE> x(total);
  for (int n = 0; n < total; n++) // decaying plucks
    x[n] = (NAM_SAMPLE)(0.3 * std::sin(2 * M_PI * 110 * n / sr) * std::exp(-3.0 * std::fmod(n / sr, 0.25)));
  return x;
}

struct Event
{
  int at;
  size_t control;
  double value;
};

// Render x in blocks given by nextBlock(); events are applied at the first block starting at or after `at`.
template <typename NextBlock>
static std::vector<NAM_SAMPLE> render(BakedParametricNAM& p, const std::vector<NAM_SAMPLE>& x,
                                      const std::vector<Event>& events, NextBlock nextBlock)
{
  std::vector<NAM_SAMPLE> y(x.size());
  size_t e = 0;
  for (int n = 0; n < (int)x.size();)
  {
    while (e < events.size() && events[e].at <= n)
    {
      p.SetKnob(events[e].control, events[e].value);
      e++;
    }
    int b = std::min(nextBlock(), (int)x.size() - n);
    if (e < events.size())
      b = std::min(b, events[e].at - n); // hosts deliver parameter changes at block starts
    NAM_SAMPLE* in[1] = {const_cast<NAM_SAMPLE*>(x.data()) + n};
    NAM_SAMPLE* out[1] = {y.data() + n};
    p.process(in, out, b);
    n += b;
  }
  return y;
}

static double maxAbsDiff(const std::vector<NAM_SAMPLE>& a, const std::vector<NAM_SAMPLE>& b)
{
  double d = 0;
  for (size_t i = 0; i < a.size(); i++)
    d = std::max(d, std::abs((double)a[i] - (double)b[i]));
  return d;
}

static bool allFinite(const std::vector<NAM_SAMPLE>& y)
{
  for (auto v : y)
    if (!std::isfinite((double)v))
      return false;
  return true;
}

static void testBlockSizeIndependence(const std::string& path)
{
  const double sr = 48000;
  const auto x = guitar((int)(0.8 * sr), sr);
  const std::vector<Event> events{{9600, 0, 1.0}, {19200, 1, 0.0}, {21000, 0, 0.3}};
  auto play = [&](auto nextBlock) {
    auto p = makePlayer(path);
    p->Reset(sr, 4096);
    return render(*p, x, events, nextBlock);
  };
  const auto ref = play([] { return 64; });
  std::mt19937 rng(1);
  std::uniform_int_distribution<int> sizes(1, 300);
  double worst = 0;
  for (int fixed : {1, 7, 32, 100, 512})
    worst = std::max(worst, maxAbsDiff(ref, play([fixed] { return fixed; })));
  worst = std::max(worst, maxAbsDiff(ref, play([&] { return sizes(rng); })));
  printf("      max difference across block sizes 1..512 and random sizes: %.2e\n", worst);
  check(worst < 1e-6, "knob smoothing and baking are independent of the host block size");
}

static void testNonFiniteIgnored(const std::string& path)
{
  const double sr = 48000;
  const auto x = guitar((int)(0.3 * sr), sr);
  auto a = makePlayer(path), b = makePlayer(path);
  a->Reset(sr, 64);
  b->Reset(sr, 64);
  const auto ya = render(*a, x, {{4800, 0, NAN}, {6400, 1, INFINITY}}, [] { return 64; });
  const auto yb = render(*b, x, {}, [] { return 64; });
  check(allFinite(ya) && maxAbsDiff(ya, yb) == 0.0, "NaN/inf parameter values are ignored");
}

// conditioning.mix: with a constant mix network (zero weights, bias c), baking must equal baking a
// file whose base_weights are base + sum_m c[m] * deltas[m].
static void testMix(const std::string& path)
{
  auto doc = readJson(path);
  doc["metadata"]["parametric"]["format_version"] = "1.1.0"; // mix needs 1.1
  auto& cond = doc["metadata"]["parametric"]["variants"][0]["conditioning"];
  const auto base = cond["base_weights"].get<std::vector<double>>();
  const size_t inputs = cond["mlp"][0]["in"].get<size_t>();
  const std::vector<double> c{0.7, -0.4};
  std::mt19937 rng(2);
  std::normal_distribution<double> noise(0.0, 0.01);
  std::vector<std::vector<float>> deltas(c.size(), std::vector<float>(base.size()));
  std::vector<float> mixedBase(base.size());
  for (size_t k = 0; k < base.size(); k++)
  {
    double w = base[k];
    for (size_t m = 0; m < c.size(); m++)
    {
      deltas[m][k] = (float)noise(rng);
      w += c[m] * deltas[m][k];
    }
    mixedBase[k] = (float)w;
  }
  auto withMix = doc;
  auto& mixCond = withMix["metadata"]["parametric"]["variants"][0]["conditioning"];
  mixCond["mix"] = {{"mlp", nlohmann::json::array({{{"in", inputs},
                                                    {"out", c.size()},
                                                    {"activation", nullptr},
                                                    {"weight", std::vector<double>(inputs * c.size(), 0.0)},
                                                    {"bias", c}}})},
                    {"deltas", deltas}};
  auto premixed = doc;
  premixed["metadata"]["parametric"]["variants"][0]["conditioning"]["base_weights"] = mixedBase;
  premixed["metadata"]["parametric"]["variants"][0]["conditioning"].erase("mix");

  namp::Model a(withMix), b(premixed);
  std::vector<double> values;
  for (const auto& k : a.Controls())
    values.push_back(k.IsDiscrete() ? 0.0 : 0.8);
  std::vector<float> wa(a.NumWeights()), wb(b.NumWeights());
  a.Bake(values.data(), wa);
  b.Bake(values.data(), wb);
  double d = 0;
  for (size_t k = 0; k < wa.size(); k++)
    d = std::max(d, (double)std::abs(wa[k] - wb[k]));
  printf("      mix vs premixed base: max weight difference %.2e\n", d);
  check(d < 1e-5, "conditioning.mix adds sum c[m] * deltas[m] to the base before folding");

  auto bad = withMix;
  bad["metadata"]["parametric"]["variants"][0]["conditioning"]["mix"]["deltas"].erase(0);
  bool threw = false;
  try
  {
    namp::Model m(bad);
  }
  catch (const std::runtime_error&)
  {
    threw = true;
  }
  check(threw, "a mix network whose outputs don't match its deltas is rejected");
}

static void testSwitchBackDuringFade(const std::string& path)
{
  const double sr = 48000;
  const int total = (int)(1.0 * sr), flipAt = (int)(0.5 * sr);
  const auto x = guitar(total, sr);
  size_t sw = 0;
  {
    namp::Model cond(readJson(path));
    for (size_t i = 0; i < cond.Controls().size(); i++)
      if (cond.Controls()[i].type == namp::ControlType::Switch)
        sw = i;
  }
  // Flip, then flip back in the middle of the crossfade (after the warm-up: kWarmSamples of history
  // at kWarmSpeed - 1 net samples per input sample)
  auto p = makePlayer(path);
  p->Reset(sr, 64);
  const int warm = BakedParametricNAM::kWarmSamples / (BakedParametricNAM::kWarmSpeed - 1);
  const int back =
    flipAt + warm + 2 * BakedParametricNAM::kBakeInterval + (int)(0.5 * BakedParametricNAM::kFadeSeconds * sr);
  const auto y = render(*p, x, {{flipAt, sw, 1.0}, {back, sw, 0.0}}, [] { return 64; });
  auto steady = makePlayer(path);
  steady->Reset(sr, 64);
  const auto y0 = render(*steady, x, {}, [] { return 64; });
  double stepY = 0, stepRef = 0;
  for (int n = flipAt; n < flipAt + (int)(0.1 * sr); n++)
  {
    stepY = std::max(stepY, std::abs((double)y[n] - y[n - 1]));
    stepRef = std::max(stepRef, std::abs((double)y0[n] - y0[n - 1]));
  }
  printf("      max step while flipping back mid-fade: %.3e (steady playback %.3e)\n", stepY, stepRef);
  check(allFinite(y) && stepY <= 2.0 * stepRef, "flipping back during a crossfade doesn't click");
  double e = 0, s = 0;
  for (int n = (int)(0.8 * sr); n < total; n++)
  {
    e += ((double)y[n] - y0[n]) * ((double)y[n] - y0[n]);
    s += (double)y0[n] * y0[n];
  }
  check(e / (s + 1e-30) < 1e-6, "ends up back on the original variant");
}

// P-B1 of the review: a user's load sets every plugin slot to SlotDefaults() (the file's defaults;
// unused slots 0.5) before the model plays, so the first bake is the file's default setting, even
// if the slots held another model's values. A restored session sets its saved values instead.
static void testDefaults(const std::string& dir)
{
  const std::string path = dir + "/v1_lite_switch.namp";
  const auto expected = readJson(dir + "/expected.json");
  auto caseWeights = [&](const nlohmann::json& settings) {
    for (const auto& c : expected["cases"]["v1_lite_switch.namp"])
      if (c["settings"] == settings)
        return c["weights"].get<std::vector<float>>();
    fprintf(stderr, "no expected case %s\n", settings.dump().c_str());
    exit(2);
  };
  // What a plain NAM engine plays with the reference bake of `settings`
  auto reference = [&](const nlohmann::json& settings, const std::vector<NAM_SAMPLE>& x) {
    auto doc = readJson(path);
    doc["weights"] = caseWeights(settings);
    doc["metadata"].erase("parametric");
    auto dsp = nam::get_dsp(doc);
    dsp->Reset(48000, 64);
    std::vector<NAM_SAMPLE> y(x.size());
    for (size_t n = 0; n < x.size(); n += 64)
    {
      NAM_SAMPLE* in[1] = {const_cast<NAM_SAMPLE*>(x.data()) + n};
      NAM_SAMPLE* out[1] = {y.data() + n};
      dsp->process(in, out, 64);
    }
    return y;
  };
  auto relErr = [](const std::vector<NAM_SAMPLE>& a, const std::vector<NAM_SAMPLE>& b) {
    double peak = 0;
    for (auto v : b)
      peak = std::max(peak, std::abs((double)v));
    return maxAbsDiff(a, b) / (peak + 1e-30);
  };
  const auto x = guitar(9600, 48000);

  auto p = makePlayer(path);
  const auto slots = SlotDefaults(p->GetKnobs(), 12);
  bool slotsOk = slots.size() == 12 && slots[0] == 0.4 && slots[1] == 0.6 && slots[2] == 0.0;
  for (size_t i = 3; i < slots.size(); i++)
    slotsOk = slotsOk && slots[i] == 0.5;
  check(slotsOk, "slot defaults: the file's defaults, normalized; unused slots 0.5");

  // Slots left at another model's values (here: everything at 0.9, so the switch reads ON) ...
  for (size_t k = 0; k < p->NumKnobs(); k++)
    p->SetKnob(k, 0.9);
  // ... then the load applies the slot defaults before the first block (NAMParametric::_StageModel)
  for (size_t k = 0; k < p->NumKnobs(); k++)
    p->SetKnob(k, slots[k]);
  p->Reset(48000, 64);
  const auto y = render(*p, x, {}, [] { return 64; });
  const double e1 = relErr(y, reference(nlohmann::json::object(), x));
  printf("      after a load: max diff vs the reference default bake %.2e of peak\n", e1);
  check(e1 < 1e-4, "a loaded model plays the file's default setting (expected.json case {})");

  // A restored session: the saved slot values (gain 0.25, tone 0.75, bright on)
  auto r = makePlayer(path);
  for (auto [k, v] : std::vector<std::pair<size_t, double>>{{0, 0.25}, {1, 0.75}, {2, 1.0}})
    r->SetKnob(k, v);
  r->Reset(48000, 64);
  const auto yr = render(*r, x, {}, [] { return 64; });
  const double e2 = relErr(yr, reference({{"gain", 0.25}, {"tone", 0.75}, {"bright", 1}}, x));
  printf("      restored session: max diff vs the reference bake %.2e of peak\n", e2);
  check(e2 < 1e-4, "a restored session plays its saved values");
}

// P-B2 of the review: the standby's warm-up is budgeted per process() call. Count the samples the
// standby processes in every callback while a switch is warmed and crossfaded in.
static void testWarmBudget(const std::string& path)
{
  const double sr = 48000;
  size_t sw = 0;
  {
    namp::Model cond(readJson(path));
    for (size_t i = 0; i < cond.Controls().size(); i++)
      if (cond.Controls()[i].type == namp::ControlType::Switch)
        sw = i;
  }
  for (int block : {1, 32, 64, 512, 2048})
  {
    auto p = makePlayer(path);
    p->Reset(sr, block);
    const auto x = guitar((int)(1.0 * sr), sr);
    std::vector<NAM_SAMPLE> y(block);
    long long worst = 0;
    int calls = 0, switchingCalls = 0;
    for (int n = 0; n + block <= (int)x.size(); n += block, calls++)
    {
      if (calls == 10)
        p->SetKnob(sw, 1.0);
      const long long before = p->StandbySamplesProcessed();
      NAM_SAMPLE* in[1] = {const_cast<NAM_SAMPLE*>(x.data()) + n};
      NAM_SAMPLE* out[1] = {y.data()};
      p->process(in, out, block);
      worst = std::max(worst, p->StandbySamplesProcessed() - before);
      switchingCalls += p->Switching() ? 1 : 0;
    }
    char what[160];
    snprintf(what, sizeof what,
             "block %4d: at most %lld standby samples in one call (budget %d), switch done in %d calls", block, worst,
             BakedParametricNAM::kWarmSpeed * block, switchingCalls);
    check(worst <= (long long)BakedParametricNAM::kWarmSpeed * block && !p->Switching() && switchingCalls > 0, what);
  }
}

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    fprintf(stderr, "usage: %s <vectors dir>\n", argv[0]);
    return 2;
  }
  const std::string dir = argv[1];
  testDefaults(dir);
  testBlockSizeIndependence(dir + "/v11_lite_mix.namp");
  testBlockSizeIndependence(dir + "/v1_lite_switch.namp");
  testNonFiniteIgnored(dir + "/v11_lite_mix.namp");
  testMix(dir + "/v1_lite_switch.namp");
  testSwitchBackDuringFade(dir + "/v1_lite_switch.namp");
  testWarmBudget(dir + "/v1_lite_switch.namp");
  printf("%s\n", failures ? "FAILED" : "ALL PASSED");
  return failures ? 1 : 0;
}
