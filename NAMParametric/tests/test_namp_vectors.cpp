// Conformance (FORMAT.md section 6): namp.h must reproduce the reference bakes, the baked weights
// played by NeuralAmpModelerCore must reproduce the reference audio, and namp.h must refuse the
// files FORMAT.md section 3 says to refuse.
//
//   test_namp_vectors <vectors dir>     (expected.json, the .namp files and audio/ it names)
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <vector>

#include "../../NeuralAmpModelerCore/NAM/get_dsp.h"
#include "../namp.h"

static int failures = 0;

static nlohmann::json readJson(const std::string& path)
{
  std::ifstream f(path);
  if (!f)
  {
    fprintf(stderr, "cannot read %s\n", path.c_str());
    exit(2);
  }
  std::stringstream ss;
  ss << f.rdbuf();
  return nlohmann::json::parse(ss.str());
}

static std::vector<float> readF32(const std::string& path)
{
  std::ifstream f(path, std::ios::binary);
  if (!f)
  {
    fprintf(stderr, "cannot read %s\n", path.c_str());
    exit(2);
  }
  std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  std::vector<float> x(bytes.size() / 4);
  for (size_t i = 0; i < x.size(); i++) // little-endian float32
  {
    uint32_t u = 0;
    for (int b = 3; b >= 0; b--)
      u = (u << 8) | (uint8_t)bytes[4 * i + b];
    std::memcpy(&x[i], &u, 4);
  }
  return x;
}

// One value per control: the case's settings over the defaults (switch/selector positions as numbers).
static std::vector<double> valuesFor(const namp::Model& m, const nlohmann::json& settings)
{
  std::vector<double> values;
  for (const auto& ctl : m.Controls())
    values.push_back(settings.value(ctl.id, ctl.defaultValue));
  return values;
}

static void bakeCases(const std::string& dir, const nlohmann::json& expected, int& cases)
{
  const double tol = expected.at("tolerance").get<double>();
  for (auto it = expected.at("cases").begin(); it != expected.at("cases").end(); ++it)
  {
    namp::Model m(readJson(dir + "/" + it.key()));
    std::vector<float> w(m.NumWeights());
    for (const auto& c : it.value())
    {
      const auto values = valuesFor(m, c.at("settings"));
      const int vi = m.Bake(values.data(), w);
      const auto ref = c.at("weights").get<std::vector<double>>();
      double maxDiff = vi < 0 ? INFINITY : 0.0;
      for (size_t k = 0; vi >= 0 && k < ref.size(); k++)
        maxDiff = std::max(maxDiff, std::abs((double)w[k] - ref[k]));
      const bool ok = vi >= 0 && ref.size() == w.size() && maxDiff <= tol;
      printf("%s  bake  %-20s %-44s variant %d  max diff %.2e\n", ok ? "PASS" : "FAIL", it.key().c_str(),
             c.at("settings").dump().c_str(), vi, maxDiff);
      failures += ok ? 0 : 1;
      cases++;
    }
  }
}

// The audio cases: bake with namp.h, play with NeuralAmpModelerCore from zero history (Reset()
// prewarms on silence), compare with NAM's reference engine within the tolerance of expected.json.
static void audioCases(const std::string& dir, const nlohmann::json& expected, int& cases)
{
  const auto& audio = expected.at("audio");
  const double maxAbsRel = audio.at("max_abs_rel").get<double>(), esrTol = audio.at("esr").get<double>();
  const auto x = readF32(dir + "/" + audio.at("input").get<std::string>());
  for (const auto& c : audio.at("cases"))
  {
    auto doc = readJson(dir + "/" + c.at("file").get<std::string>());
    namp::Model m(doc);
    std::vector<float> w(m.NumWeights());
    const auto values = valuesFor(m, c.at("settings"));
    const bool baked = m.Bake(values.data(), w) >= 0;
    doc["weights"] = w;
    doc["metadata"].erase("parametric");
    auto dsp = nam::get_dsp(doc);
    const int block = 256;
    dsp->Reset(audio.at("sample_rate").get<double>(), block);
    std::vector<NAM_SAMPLE> in(x.begin(), x.end()), z(x.size());
    for (size_t n = 0; n < x.size(); n += block)
    {
      const int len = (int)std::min<size_t>(block, x.size() - n);
      NAM_SAMPLE* pin[1] = {in.data() + n};
      NAM_SAMPLE* pout[1] = {z.data() + n};
      dsp->process(pin, pout, len);
    }
    const auto y = readF32(dir + "/" + c.at("output").get<std::string>());
    double maxErr = 0, peak = 0, e = 0, s = 0;
    for (size_t n = 0; n < y.size() && n < z.size(); n++)
    {
      const double d = (double)z[n] - y[n];
      maxErr = std::max(maxErr, std::abs(d));
      peak = std::max(peak, std::abs((double)y[n]));
      e += d * d;
      s += (double)y[n] * y[n];
    }
    const double esr = e / (s + 1e-30);
    const bool ok = baked && y.size() == z.size() && peak > 1e-3 && maxErr <= maxAbsRel * peak && esr <= esrTol;
    printf("%s  audio %-26s max |diff| %.2e (peak %.3f)  ESR %.2e\n", ok ? "PASS" : "FAIL",
           c.at("output").get<std::string>().c_str(), maxErr, peak, esr);
    failures += ok ? 0 : 1;
    cases++;
  }
}

static void refusals(const std::string& dir)
{
  auto refuses = [&](const char* file, const char* what, const std::function<void(nlohmann::json&)>& edit) {
    auto doc = readJson(dir + "/" + file);
    edit(doc);
    try
    {
      namp::Model m(doc);
      printf("FAIL  accepted %s\n", what);
      failures++;
    }
    catch (const std::exception& e)
    {
      printf("PASS  refuses %s: %s\n", what, e.what());
    }
  };
  auto par = [](nlohmann::json& d) -> nlohmann::json& { return d["metadata"]["parametric"]; };
  auto la = [](nlohmann::json& d) -> nlohmann::json& { return d["config"]["layers"][0]; };
  const char* sw = "v1_lite_switch.namp";
  const char* mix = "v11_lite_mix.namp";
  // Versions: newer minors may change the sound, so they are refused like newer majors
  refuses(mix, "a newer minor version (1.2.0)", [&](auto& d) { par(d)["format_version"] = "1.2.0"; });
  refuses(mix, "a newer major version (2.0.0)", [&](auto& d) { par(d)["format_version"] = "2.0.0"; });
  refuses(mix, "major version 0", [&](auto& d) { par(d)["format_version"] = "0.2.0"; });
  refuses(mix, "a malformed version", [&](auto& d) { par(d)["format_version"] = "1.1"; });
  refuses(mix, "mix in a 1.0.0 file", [&](auto& d) { par(d)["format_version"] = "1.0.0"; });
  // Controls
  refuses(mix, "an id outside [a-z0-9_]+", [&](auto& d) { par(d)["controls"][0]["id"] = "Drive"; });
  refuses(mix, "a duplicate id", [&](auto& d) { par(d)["controls"][1]["id"] = "drive"; });
  refuses(mix, "an unknown control type", [&](auto& d) { par(d)["controls"][0]["type"] = "slider"; });
  refuses(mix, "a knob default outside 0..1", [&](auto& d) { par(d)["controls"][0]["default"] = 1.5; });
  refuses(sw, "a switch default that is not a position", [&](auto& d) { par(d)["controls"][2]["default"] = 0.5; });
  refuses(sw, "labels that don't match the positions",
          [&](auto& d) { par(d)["controls"][2]["display"]["labels"] = {"Off"}; });
  // Variants
  refuses(sw, "a knob in `when`", [&](auto& d) { par(d)["variants"][0]["when"] = {{"gain", 0}}; });
  refuses(sw, "a `when` position out of range", [&](auto& d) { par(d)["variants"][1]["when"] = {{"bright", 2}}; });
  refuses(
    sw, "default positions that select no variant", [&](auto& d) { par(d)["variants"][0]["when"] = {{"bright", 1}}; });
  refuses(mix, "empty inputs", [&](auto& d) { par(d)["variants"][0]["inputs"] = nlohmann::json::array(); });
  refuses(sw, "a selector as knob network input", [&](auto& d) {
    par(d)["controls"].push_back(
      {{"id", "voice"}, {"name", "Voice"}, {"type", "selector"}, {"positions", 3}, {"default", 0}});
    par(d)["variants"][0]["inputs"].push_back("voice");
  });
  refuses(
    mix, "a missing activation", [&](auto& d) { par(d)["variants"][0]["conditioning"]["mlp"][0].erase("activation"); });
  refuses(mix, "an unknown activation (tanh)",
          [&](auto& d) { par(d)["variants"][0]["conditioning"]["mlp"][0]["activation"] = "tanh"; });
  refuses(
    mix, "an unknown conditioning type", [&](auto& d) { par(d)["variants"][0]["conditioning"]["type"] = "other"; });
  refuses(
    mix, "a short mix delta", [&](auto& d) { par(d)["variants"][0]["conditioning"]["mix"]["deltas"][0].erase(0); });
  // The shared config: A2 Lite or A2 Full only
  refuses(mix, "a FiLM config", [&](auto& d) { la(d)["activation_pre_film"]["active"] = true; });
  refuses(mix, "4 channels", [&](auto& d) {
    la(d)["channels"] = 4;
    la(d)["bottleneck"] = 4;
  });
  refuses(mix, "other dilations", [&](auto& d) { la(d)["dilations"][0] = 2; });
  refuses(mix, "head kernel 8", [&](auto& d) { la(d)["head"]["kernel_size"] = 8; });
  refuses(mix, "a short base weight stream",
          [&](auto& d) { par(d)["variants"][0]["conditioning"]["base_weights"].erase(0); });
}

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    fprintf(stderr, "usage: %s <vectors dir>\n", argv[0]);
    return 2;
  }
  const std::string dir = argv[1];
  const auto expected = readJson(dir + "/expected.json");
  int cases = 0;
  bakeCases(dir, expected, cases);
  audioCases(dir, expected, cases);
  refusals(dir);
  printf("%d vector cases, %d failures\n", cases, failures);
  return failures == 0 ? 0 : 1;
}
