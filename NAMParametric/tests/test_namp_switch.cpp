// Switching in the player (BakedParametricNAM): flip a switch mid-stream and check that the output
// stays finite and click-free, is a clean crossfade between the old and the new position (the MLP
// never sees the switch between 0 and 1), and settles to what a fresh player at the new position
// plays. Two layouts:
//   - a switch that selects between two variants (`when`): tests/vectors/v1_lite_switch.namp
//   - a switch fed to the MLP of a single variant (`inputs`): made from the same file below
//
//   test_namp_switch <vectors dir>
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

static BakedParametricNAM makePlayer(const nlohmann::json& doc)
{
  return BakedParametricNAM(nam::get_dsp(doc), namp::Model(doc), nam::get_dsp(doc));
}

// The two-variant file turned into one variant whose MLP takes the switch as a third input. The
// new input column is random, so the switch changes the sound.
static nlohmann::json switchAsInput(nlohmann::json doc)
{
  auto& p = doc["metadata"]["parametric"];
  auto v = p["variants"][0];
  v["when"] = nlohmann::json::object();
  v["inputs"].push_back("bright");
  auto& first = v["conditioning"]["mlp"][0];
  const int in = first["in"].get<int>(), out = first["out"].get<int>();
  const auto w = first["weight"].get<std::vector<double>>();
  std::vector<double> w2;
  std::mt19937 rng(3);
  std::normal_distribution<double> nd(0.0, 1.0);
  for (int r = 0; r < out; r++)
  {
    for (int k = 0; k < in; k++)
      w2.push_back(w[(size_t)r * in + k]);
    w2.push_back(nd(rng));
  }
  first["in"] = in + 1;
  first["weight"] = w2;
  p["variants"] = nlohmann::json::array({v});
  return doc;
}

static void run(const nlohmann::json& doc, const char* label)
{
  printf("-- %s\n", label);
  namp::Model cond(doc);
  int sw = -1;
  for (size_t i = 0; i < cond.Controls().size(); i++)
    if (cond.Controls()[i].type == namp::ControlType::Switch)
      sw = (int)i;
  check(sw >= 0, "file has a switch");

  const double sr = 48000;
  const int block = 64, total = (int)(1.5 * sr), flipAt = (int)(0.5 * sr);
  auto player = makePlayer(doc);
  player.Reset(sr, block);
  auto ref = makePlayer(doc); // starts directly at the new position
  ref.SetKnob(sw, 1.0);
  ref.Reset(sr, block);
  auto old = makePlayer(doc); // stays at the old position
  old.Reset(sr, block);

  std::vector<NAM_SAMPLE> x(total), y(total), yr(total), yold(total);
  for (int n = 0; n < total; n++) // guitar-ish: decaying plucks
    x[n] = (NAM_SAMPLE)(0.3 * std::sin(2 * M_PI * 110 * n / sr) * std::exp(-3.0 * std::fmod(n / sr, 0.25)));
  for (int n = 0; n < total; n += block)
  {
    if (n == flipAt)
      player.SetKnob(sw, 1.0);
    NAM_SAMPLE* in[1] = {x.data() + n};
    NAM_SAMPLE* out[1] = {y.data() + n};
    NAM_SAMPLE* outR[1] = {yr.data() + n};
    NAM_SAMPLE* outO[1] = {yold.data() + n};
    player.process(in, out, block);
    ref.process(in, outR, block);
    old.process(in, outO, block);
  }
  {
    // Where does the transition happen, and is it a clean blend of old and new?
    int first = -1, last = -1;
    double maxDev = 0, maxStepOld = 0, maxStepNew = 0, maxStepY = 0, maxDiff = 0;
    for (int n = flipAt; n < flipAt + (int)(0.15 * sr); n++)
    {
      const bool isOld = std::abs((double)y[n] - yold[n]) < 1e-9, isNew = std::abs((double)y[n] - yr[n]) < 1e-9;
      if (!isOld && first < 0)
        first = n;
      if (!isNew)
        last = n;
      const double lo = std::min((double)yold[n], (double)yr[n]), hi = std::max((double)yold[n], (double)yr[n]);
      maxDev = std::max(maxDev, std::max(lo - (double)y[n], (double)y[n] - hi));
      maxDiff = std::max(maxDiff, hi - lo);
      if (n > flipAt)
      {
        maxStepOld = std::max(maxStepOld, std::abs((double)yold[n] - yold[n - 1]));
        maxStepNew = std::max(maxStepNew, std::abs((double)yr[n] - yr[n - 1]));
        maxStepY = std::max(maxStepY, std::abs((double)y[n] - y[n - 1]));
      }
    }
    printf("      transition samples %d..%d after the flip; outside the old/new envelope by %.2e\n", first - flipAt,
           last - flipAt, maxDev);
    printf("      steps in window: old %.3e new %.3e switched %.3e\n", maxStepOld, maxStepNew, maxStepY);
    const int fadeLen = (int)std::lround(BakedParametricNAM::kFadeSeconds * sr);
    // The standby warms kWarmSamples of history at kWarmSpeed - 1 net samples per input sample.
    const int warm = BakedParametricNAM::kWarmSamples / (BakedParametricNAM::kWarmSpeed - 1);
    check(first >= 0 && maxDev <= 1e-9,
          "transition is a clean blend of old and new (the switch is never between positions)");
    check(maxStepY <= std::max(maxStepOld, maxStepNew) + 1.05 * maxDiff / fadeLen,
          "no click: steps within normal playback plus the 15 ms fade slope");
    check(last - first <= fadeLen + block && first - flipAt <= warm + 2 * BakedParametricNAM::kBakeInterval + block,
          "switch completes within the warm-up plus the 15 ms fade");
  }
  bool finite = true;
  for (auto v : y)
    finite = finite && std::isfinite((double)v);
  check(finite, "output finite through the switch");

  // After the transition the output equals a player that was at the new position all along
  double e = 0, s = 0, d = 0;
  for (int n = (int)(0.8 * sr); n < total; n++)
  {
    e += ((double)y[n] - yr[n]) * ((double)y[n] - yr[n]);
    d += ((double)yold[n] - yr[n]) * ((double)yold[n] - yr[n]);
    s += (double)yr[n] * yr[n];
  }
  printf("      ESR vs fresh player at the new position (after 0.3 s): %.2e\n", e / (s + 1e-30));
  check(e / (s + 1e-30) < 1e-6, "settles to the new position exactly");
  check(d / (s + 1e-30) > 1e-3, "the two positions sound different (test is meaningful)");
}

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    fprintf(stderr, "usage: %s <vectors dir>\n", argv[0]);
    return 2;
  }
  std::ifstream f(std::string(argv[1]) + "/v1_lite_switch.namp");
  const auto doc = nlohmann::json::parse(f);
  run(doc, "switch selects a variant");
  run(switchAsInput(doc), "switch is an MLP input");
  printf("%s\n", failures ? "FAILED" : "ALL PASSED");
  return failures ? 1 : 0;
}
