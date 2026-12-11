#pragma once
// namp.h: reference loader for .namp files (bakeable parametric NAM models). MIT license.
//
// Reads .namp 1.0 and 1.1 (controls, and variants selected by switches/selectors). A .namp file is
// a valid A2 .nam (its "weights" are the model at the default control positions) plus
// metadata.parametric describing how controls change those weights. The constructor validates
// the file as FORMAT.md section 3 requires (it throws std::runtime_error for anything a reader must
// refuse, including a format_version newer than kReaderMajor.kReaderMinor).
// This header turns control positions into an A2 weight stream ("baking"); the caller gives
// those weights to any A2-capable NAM engine, ideally in place via nam::DSP::UpdateWeights()
// so the audio history is kept. Spec: FORMAT.md of https://github.com/vplsdev/namp;
// conformance vectors: tests/vectors.
//
// Dependencies: nlohmann/json only. Bake() does not allocate (real-time safe), but is not
// thread-safe for concurrent calls on the same Model (it uses internal scratch buffers).
//
// Folding (per layer j, channel i; s1 = 1 + mlp[0], t1 = mlp[1], t2 = mlp[2]):
//   conv.weight[i, :, :] *= s1[j][i];  conv.bias[i] = s1[j][i] * conv.bias[i] + t1[j][i]
//   mixin.weight[i]     *= s1[j][i]
//   l1x1.bias[i]        += sum_m l1x1.weight[i][m] * t2[j][m]
//   head.bias           += sum_m sum_k head.weight[m][k] * sum_j t2[j][m]
// Optional two extra last MLP outputs (a, b) ("...; gain_log, gain_scale"): g = exp(a) * b,
//   head.weight *= g;  head.bias *= g   (output level, e.g. a master knob, and polarity)
// Optional conditioning.mix (1.1): a second MLP gives c[M]; before the folding above the base
//   weights become  w = base_weights + sum_m c[m] * mix.deltas[m]  (deltas: full-length streams).

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace namp
{

// Newest format version this reader implements. Files with a newer minor version may use features
// that change the sound, so they are refused (FORMAT.md section 5).
constexpr int kReaderMajor = 1;
constexpr int kReaderMinor = 1;

enum class ControlType
{
  Knob,
  Switch,
  Selector
};

// A front-panel control. Knob values are normalized 0..1 (rotation); switches 0/1; selectors
// 0..positions-1.
struct Control
{
  std::string id;
  std::string name;
  double defaultValue = 0.5;
  ControlType type = ControlType::Knob;
  int positions = 2; // switch/selector
  std::vector<std::string> labels; // optional position names (switch/selector), e.g. {"High", "Low"}
  bool IsDiscrete() const { return type != ControlType::Knob; }
  int Positions() const { return type == ControlType::Knob ? 0 : type == ControlType::Switch ? 2 : positions; }
};

class Model
{
public:
  // True if the document has metadata.parametric (whether or not this reader can play it).
  static bool IsParametric(const nlohmann::json& doc)
  {
    return doc.is_object() && doc.contains("metadata") && doc["metadata"].is_object()
           && doc["metadata"].contains("parametric");
  }

  // Throws std::runtime_error (with a message for the user) for anything FORMAT.md section 3 says
  // to refuse.
  explicit Model(const nlohmann::json& doc)
  {
    if (!IsParametric(doc) || !doc["metadata"]["parametric"].is_object())
      throw std::runtime_error("Not a .namp file (no metadata.parametric)");
    const auto& p = doc["metadata"]["parametric"];
    const int minor = CheckVersion(p);
    if (doc.value("architecture", std::string()) != "WaveNet")
      throw std::runtime_error(".namp architecture must be WaveNet");
    ParseLayout(doc);
    if (!doc.contains("weights") || !doc["weights"].is_array() || doc["weights"].size() != mWeightCount)
      throw std::runtime_error(".namp weight count does not match the A2 layout");

    if (!p.contains("controls") || !p["controls"].is_array())
      throw std::runtime_error(".namp has no controls list");
    std::set<std::string> ids;
    for (const auto& c : p["controls"])
      mControls.push_back(ParseControl(c, ids));

    if (!p.contains("variants") || !p["variants"].is_array() || p["variants"].empty())
      throw std::runtime_error(".namp has no variants");
    for (const auto& v : p["variants"])
    {
      if (!v.is_object())
        throw std::runtime_error(".namp variant is not an object");
      Variant var;
      if (!v.contains("when") || !v["when"].is_object())
        throw std::runtime_error(".namp variant has no `when` object");
      for (auto it = v["when"].begin(); it != v["when"].end(); ++it)
      {
        const int ci = IndexOf(it.key());
        const Control& c = mControls[ci];
        if (!c.IsDiscrete())
          throw std::runtime_error(".namp variant `when` names '" + c.id + "', which is not a switch or selector");
        if (!it.value().is_number_integer() || it.value().get<int>() < 0 || it.value().get<int>() >= c.Positions())
          throw std::runtime_error(".namp variant `when` gives '" + c.id
                                   + "' a value that is not one of its positions");
        var.when.push_back({ci, it.value().get<int>()});
      }
      if (!v.contains("inputs") || !v["inputs"].is_array() || v["inputs"].empty())
        throw std::runtime_error(".namp variant `inputs` must be a non-empty list");
      for (const auto& id : v["inputs"])
      {
        if (!id.is_string())
          throw std::runtime_error(".namp variant input is not a control id");
        const int ci = IndexOf(id.get<std::string>());
        if (mControls[ci].type == ControlType::Selector)
          throw std::runtime_error(".namp selector '" + mControls[ci].id
                                   + "' is listed as a knob network input (selectors only select variants)");
        if (std::find(var.inputs.begin(), var.inputs.end(), ci) != var.inputs.end())
          throw std::runtime_error(".namp variant lists input '" + mControls[ci].id + "' twice");
        var.inputs.push_back(ci);
      }
      if (!v.contains("conditioning") || !v["conditioning"].is_object())
        throw std::runtime_error(".namp variant has no conditioning");
      ParseConditioning(v["conditioning"], var, minor);
      mVariants.push_back(std::move(var));
    }
    std::vector<double> defaults;
    for (const auto& c : mControls)
      defaults.push_back(c.defaultValue);
    if (VariantFor(defaults.data()) < 0)
      throw std::runtime_error(".namp: no variant covers the default control positions");

    size_t maxIn = 0;
    for (const auto& v : mVariants)
      maxIn = std::max(maxIn, v.inputs.size());
    mInput.resize(maxIn);
    mT2Total.resize(mChannels);
  }

  // All controls (knobs, switches, selectors) in file order.
  const std::vector<Control>& Controls() const { return mControls; }
  size_t NumWeights() const { return mWeightCount; }
  int Channels() const { return mChannels; }
  size_t NumVariants() const { return mVariants.size(); }

  // True if control i selects between variants (appears in some variant's `when`). Other
  // controls, including switches a single variant takes as inputs, only feed the knob network.
  bool IsVariantControl(size_t i) const
  {
    for (const auto& v : mVariants)
      for (const auto& w : v.when)
        if ((size_t)w.first == i)
          return true;
    return false;
  }

  // Variant used for these control values (one value per control), or -1 if none covers them
  // (a player should then disable that switch/selector position).
  int VariantFor(const double* values) const
  {
    for (size_t vi = 0; vi < mVariants.size(); vi++)
    {
      bool ok = true;
      for (const auto& w : mVariants[vi].when)
        ok = ok && (int)std::lround(values[w.first]) == w.second;
      if (ok)
        return (int)vi;
    }
    return -1;
  }

  // True if the file has a switch or selector.
  bool HasDiscreteControls() const
  {
    for (const auto& c : mControls)
      if (c.IsDiscrete())
        return true;
    return false;
  }

  // values: one per control (Controls()); knobs in 0..1 (clamped), discrete controls as positions.
  // out: resized only if its size is wrong (pre-size it with NumWeights() for real-time use).
  // Returns the variant used, or -1 (out untouched) if no variant covers the discrete values.
  int Bake(const double* values, std::vector<float>& out)
  {
    const int vi = VariantFor(values);
    if (vi < 0)
      return -1;
    Variant& v = mVariants[vi];
    if (out.size() != mWeightCount)
      out.resize(mWeightCount);
    for (size_t i = 0; i < v.inputs.size(); i++)
      mInput[i] = std::min(1.0, std::max(0.0, values[v.inputs[i]]));

    const double* film = RunMlp(v.mlp, v.scratch, mInput.data()); // [3][layers][channels] (+ gain)
    const int c = mChannels;
    const size_t n = mLayers.size();
    if (!v.mixDeltas.empty())
    {
      const double* cm = RunMlp(v.mixMlp, v.mixScratch, mInput.data());
      std::copy(v.base.begin(), v.base.end(), v.mixed.begin());
      for (size_t m = 0; m < v.mixDeltas.size(); m++)
      {
        const float cmf = (float)cm[m];
        const float* d = v.mixDeltas[m].data();
        float* w = v.mixed.data();
        for (size_t k = 0; k < mWeightCount; k++)
          w[k] += cmf * d[k];
      }
    }
    const std::vector<float>& base = v.mixDeltas.empty() ? v.base : v.mixed;
    auto s1 = [&](size_t j, int i) { return 1.0 + film[(0 * n + j) * c + i]; };
    auto t1 = [&](size_t j, int i) { return film[(1 * n + j) * c + i]; };
    auto t2 = [&](size_t j, int i) { return film[(2 * n + j) * c + i]; };

    std::copy(base.begin(), base.end(), out.begin());
    std::fill(mT2Total.begin(), mT2Total.end(), 0.0);
    for (size_t j = 0; j < n; j++)
    {
      const Layer& L = mLayers[j];
      const size_t rowLen = (size_t)c * L.kernel;
      for (int i = 0; i < c; i++)
      {
        const double s = s1(j, i);
        float* row = out.data() + L.convW + (size_t)i * rowLen;
        for (size_t k = 0; k < rowLen; k++)
          row[k] = (float)(row[k] * s);
        out[L.convB + i] = (float)(s * base[L.convB + i] + t1(j, i));
        out[L.mixinW + i] = (float)(s * base[L.mixinW + i]);
        double acc = base[L.l1x1B + i];
        for (int m = 0; m < c; m++)
          acc += (double)base[L.l1x1W + (size_t)i * c + m] * t2(j, m);
        out[L.l1x1B + i] = (float)acc;
      }
      for (int m = 0; m < c; m++)
        mT2Total[m] += t2(j, m);
    }
    double headB = base[mHeadB];
    for (int m = 0; m < c; m++)
    {
      double sumTaps = 0.0;
      for (int k = 0; k < mHeadKernel; k++)
        sumTaps += base[mHeadW + (size_t)m * mHeadKernel + k];
      headB += sumTaps * mT2Total[m];
    }
    double g = 1.0;
    if (v.hasGain)
    {
      g = std::exp(film[3 * n * c]) * film[3 * n * c + 1];
      for (size_t k = 0; k < (size_t)c * mHeadKernel; k++)
        out[mHeadW + k] = (float)(base[mHeadW + k] * g);
    }
    out[mHeadB] = (float)(headB * g);
    return vi;
  }

private:
  struct Layer
  {
    int kernel = 0;
    size_t convW = 0, convB = 0, mixinW = 0, l1x1W = 0, l1x1B = 0;
  };
  struct Dense
  {
    int in = 0, out = 0;
    bool gelu = false;
    std::vector<double> wT, b; // weight transposed to column-major ([in][out]); file stores row-major [out][in]
  };
  struct Variant
  {
    std::vector<std::pair<int, int>> when; // (control index, position)
    std::vector<int> inputs; // control indices fed to the MLP, in order
    std::vector<float> base;
    std::vector<Dense> mlp;
    std::vector<std::vector<double>> scratch;
    bool hasGain = false;
    std::vector<Dense> mixMlp; // optional weight mixing (1.1)
    std::vector<std::vector<double>> mixScratch;
    std::vector<std::vector<float>> mixDeltas; // [M][weights]
    std::vector<float> mixed; // base + sum c_m * deltas[m] (scratch)
  };

  static const double* RunMlp(const std::vector<Dense>& mlp, std::vector<std::vector<double>>& scratch, const double* h)
  {
    for (size_t li = 0; li < mlp.size(); li++)
    {
      const Dense& d = mlp[li];
      double* o = scratch[li].data();
      std::copy(d.b.begin(), d.b.end(), o);
      // Column by column (wT is column-major): the inner loop has no dependency chain and vectorizes.
      for (int k = 0; k < d.in; k++)
      {
        const double hk = h[k];
        const double* col = d.wT.data() + (size_t)k * d.out;
        for (int r = 0; r < d.out; r++)
          o[r] += col[r] * hk;
      }
      if (d.gelu)
        for (int r = 0; r < d.out; r++)
          o[r] = 0.5 * o[r] * (1.0 + std::erf(o[r] * 0.70710678118654752440));
      h = o;
    }
    return h;
  }

  static bool IsInt(const nlohmann::json& j) { return j.is_number_integer(); }

  // Returns the minor version; throws for malformed versions and versions this reader doesn't implement.
  static int CheckVersion(const nlohmann::json& p)
  {
    const std::string v =
      p.contains("format_version") && p["format_version"].is_string() ? p["format_version"].get<std::string>() : "";
    int parts[3] = {-1, -1, -1};
    size_t pos = 0;
    for (int i = 0; i < 3; i++)
    {
      size_t end = pos;
      while (end < v.size() && v[end] >= '0' && v[end] <= '9')
        end++;
      if (end == pos || end - pos > 6 || (i < 2 && (end >= v.size() || v[end] != '.')) || (i == 2 && end != v.size()))
        throw std::runtime_error(".namp format_version '" + v + "' is not MAJOR.MINOR.PATCH");
      parts[i] = std::stoi(v.substr(pos, end - pos));
      pos = end + 1;
    }
    if (parts[0] != kReaderMajor || parts[1] > kReaderMinor)
      throw std::runtime_error("Unsupported .namp format_version " + v + ". This player reads .namp 1.0 to "
                               + std::to_string(kReaderMajor) + "." + std::to_string(kReaderMinor)
                               + "; a newer player may play it.");
    return parts[1];
  }

  static Control ParseControl(const nlohmann::json& c, std::set<std::string>& ids)
  {
    if (!c.is_object() || !c.contains("id") || !c["id"].is_string())
      throw std::runtime_error(".namp control without an id");
    Control k;
    k.id = c["id"].get<std::string>();
    bool idOk = !k.id.empty();
    for (char ch : k.id)
      idOk = idOk && ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_');
    if (!idOk)
      throw std::runtime_error(".namp control id '" + k.id + "' must match [a-z0-9_]+");
    if (!ids.insert(k.id).second)
      throw std::runtime_error(".namp control id '" + k.id + "' appears twice");
    if (!c.contains("name") || !c["name"].is_string())
      throw std::runtime_error(".namp control '" + k.id + "' has no name");
    k.name = c["name"].get<std::string>();
    const std::string t = c.contains("type") && c["type"].is_string() ? c["type"].get<std::string>() : "";
    if (t != "knob" && t != "switch" && t != "selector")
      throw std::runtime_error(".namp control '" + k.id + "' has unknown type '" + t + "'");
    k.type = t == "switch" ? ControlType::Switch : t == "selector" ? ControlType::Selector : ControlType::Knob;
    if (k.type == ControlType::Selector)
    {
      if (!c.contains("positions") || !IsInt(c["positions"]) || c["positions"].get<int>() < 2)
        throw std::runtime_error(".namp selector '" + k.id + "' needs an integer positions >= 2");
      k.positions = c["positions"].get<int>();
    }
    if (!c.contains("default") || !c["default"].is_number())
      throw std::runtime_error(".namp control '" + k.id + "' has no default");
    if (k.IsDiscrete())
    {
      if (!IsInt(c["default"]) || c["default"].get<int>() < 0 || c["default"].get<int>() >= k.Positions())
        throw std::runtime_error(".namp control '" + k.id + "' has a default that is not one of its positions");
    }
    else if (!(c["default"].get<double>() >= 0.0 && c["default"].get<double>() <= 1.0))
      throw std::runtime_error(".namp knob '" + k.id + "' has a default outside 0..1");
    k.defaultValue = c["default"].get<double>();
    if (c.contains("display") && !c["display"].is_null())
    {
      const auto& d = c["display"];
      if (!d.is_object())
        throw std::runtime_error(".namp control '" + k.id + "' has a display that is not an object");
      if (k.IsDiscrete() && d.contains("labels"))
      {
        if (!d["labels"].is_array() || (int)d["labels"].size() != k.Positions())
          throw std::runtime_error(".namp control '" + k.id + "' needs one display label per position");
        for (const auto& l : d["labels"])
        {
          if (!l.is_string())
            throw std::runtime_error(".namp control '" + k.id + "' has a display label that is not a string");
          k.labels.push_back(l.get<std::string>());
        }
      }
    }
    return k;
  }

  static std::vector<Dense> ParseMlp(const nlohmann::json& layers, size_t width, size_t* outWidth)
  {
    if (!layers.is_array() || layers.empty())
      throw std::runtime_error(".namp knob network has no layers");
    std::vector<Dense> mlp;
    for (const auto& l : layers)
    {
      if (!l.is_object() || !l.contains("in") || !IsInt(l["in"]) || !l.contains("out") || !IsInt(l["out"]))
        throw std::runtime_error(".namp knob network layer needs integer `in` and `out`");
      if (!l.contains("activation"))
        throw std::runtime_error(".namp knob network layer has no activation");
      const auto& act = l["activation"];
      if (!act.is_null() && !(act.is_string() && act == "gelu"))
        throw std::runtime_error(".namp knob network has an unknown activation " + act.dump()
                                 + " (this player: \"gelu\", null)");
      Dense d;
      d.in = l["in"].get<int>();
      d.out = l["out"].get<int>();
      d.gelu = act.is_string();
      const auto w = l.at("weight").get<std::vector<double>>();
      d.b = l.at("bias").get<std::vector<double>>();
      if (d.in <= 0 || d.out <= 0 || (size_t)d.in != width || w.size() != (size_t)d.in * d.out
          || d.b.size() != (size_t)d.out)
        throw std::runtime_error(".namp knob network has inconsistent shapes");
      d.wT.resize(w.size());
      for (int r = 0; r < d.out; r++)
        for (int k = 0; k < d.in; k++)
          d.wT[(size_t)k * d.out + r] = w[(size_t)r * d.in + k];
      width = d.out;
      mlp.push_back(std::move(d));
    }
    *outWidth = width;
    return mlp;
  }

  int IndexOf(const std::string& id) const
  {
    for (size_t i = 0; i < mControls.size(); i++)
      if (mControls[i].id == id)
        return (int)i;
    throw std::runtime_error(".namp variant refers to unknown control '" + id + "'");
  }

  // The config must be A2 Lite or A2 Full exactly as NeuralAmpModelerCore's A2 detector
  // (nam::wavenet::a2_fast::is_a2_shape) accepts it (FORMAT.md 2.4); same check as the Python
  // reference (namp.check_a2_config). Then sets up the weight-stream layout.
  void ParseLayout(const nlohmann::json& doc)
  {
    static constexpr std::array<int, 23> kKernels = {
      6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 15, 15, 6, 6, 6, 6, 6, 6, 6};
    static constexpr std::array<int, 23> kDilations = {
      1, 3, 7, 17, 41, 101, 239, 1, 3, 7, 17, 41, 101, 239, 1, 13, 1, 3, 7, 17, 41, 101, 239};
    auto fail = [](const std::string& why) {
      throw std::runtime_error(".namp base network is not A2 Lite or A2 Full (FORMAT.md 2.4): " + why);
    };
    if (!doc.contains("config") || !doc["config"].is_object())
      fail("no config");
    const auto& config = doc["config"];
    auto isNull = [](const nlohmann::json& j) { return j.is_null(); };
    auto absentOr = [](
                      const nlohmann::json& o, const char* key, auto pred) { return !o.contains(key) || pred(o[key]); };
    if (!config.contains("layers") || !config["layers"].is_array() || config["layers"].size() != 1)
      fail("needs exactly one layer array");
    if (!absentOr(config, "head", isNull) || !absentOr(config, "condition_dsp", isNull))
      fail("post-stack head or condition_dsp");
    if (!config.contains("head_scale") || !config["head_scale"].is_number())
      fail("head_scale missing");
    if (!absentOr(config, "in_channels", [](const nlohmann::json& j) { return j == 1; }))
      fail("in_channels != 1");
    const auto& la = config["layers"][0];
    if (!la.is_object())
      fail("layer array is not an object");
    auto is = [&](const char* key, int v) { return la.contains(key) && IsInt(la[key]) && la[key].get<int>() == v; };
    if (!is("input_size", 1) || !is("condition_size", 1))
      fail("input_size and condition_size must be 1");
    mChannels = la.contains("channels") && IsInt(la["channels"]) ? la["channels"].get<int>() : 0;
    if ((mChannels != 3 && mChannels != 8) || !is("bottleneck", mChannels))
      fail("channels must be 3 or 8 and equal to bottleneck");
    auto intList = [&](const char* key, const std::array<int, 23>& want) {
      if (!la.contains(key) || !la[key].is_array() || la[key].size() != want.size())
        return false;
      for (size_t i = 0; i < want.size(); i++)
        if (!IsInt(la[key][i]) || la[key][i].get<int>() != want[i])
          return false;
      return true;
    };
    if (!intList("kernel_sizes", kKernels) || !intList("dilations", kDilations))
      fail("kernel_sizes or dilations differ from A2");
    bool actOk = la.contains("activation") && la["activation"].is_array() && la["activation"].size() == 23;
    for (size_t i = 0; actOk && i < 23; i++)
    {
      const auto& a = la["activation"][i];
      actOk = a.is_object() && a.value("type", std::string()) == "LeakyReLU" && a.contains("negative_slope")
              && a["negative_slope"].is_number() && std::abs(a["negative_slope"].get<double>() - 0.01) < 1e-6;
    }
    if (!actOk)
      fail("activation must be LeakyReLU(0.01) in every layer");
    auto allOf23 = [](const nlohmann::json& j, auto pred) {
      if (!j.is_array() || j.size() != 23)
        return false;
      for (const auto& x : j)
        if (!pred(x))
          return false;
      return true;
    };
    auto noneOrAllNone = [&](const nlohmann::json& j) {
      return j.is_null() || allOf23(j, [](const nlohmann::json& g) { return g == "none"; });
    };
    if (!absentOr(la, "gating_mode", noneOrAllNone) || (la.contains("gated") && la["gated"] == true))
      fail("gating");
    if (!absentOr(
          la, "secondary_activation", [&](const nlohmann::json& j) { return j.is_null() || allOf23(j, isNull); }))
      fail("secondary activation");
    auto active = [&](const char* key) {
      return la.contains(key) && la[key].is_object() && la[key].value("active", false);
    };
    if (active("head1x1"))
      fail("head1x1");
    if (!active("layer1x1") || la["layer1x1"].value("groups", 1) != 1)
      fail("layer1x1 must be active with groups 1");
    const bool headOk = la.contains("head") && la["head"].is_object() && la["head"].value("out_channels", 0) == 1
                        && la["head"].value("kernel_size", 0) == 16 && la["head"].value("head_dilation", 1) == 1
                        && la["head"].value("bias", false);
    if (!headOk)
      fail("layer head must be out_channels 1, kernel_size 16, bias");
    for (const char* key : {"conv_pre_film", "conv_post_film", "input_mixin_pre_film", "input_mixin_post_film",
                            "activation_pre_film", "activation_post_film", "layer1x1_post_film", "head1x1_post_film"})
      if (active(key))
        fail("FiLM");
    if (la.value("groups_input", 1) != 1 || la.value("groups_input_mixin", 1) != 1)
      fail("grouped convolutions");
    if (!absentOr(la, "slimmable", isNull))
      fail("slimmable");

    mHeadKernel = 16;
    const int c = mChannels;
    size_t pos = c; // rechannel
    for (const int k : kKernels)
    {
      Layer L;
      L.kernel = k;
      L.convW = pos;
      pos += (size_t)c * c * L.kernel;
      L.convB = pos;
      pos += c;
      L.mixinW = pos;
      pos += c;
      L.l1x1W = pos;
      pos += (size_t)c * c;
      L.l1x1B = pos;
      pos += c;
      mLayers.push_back(L);
    }
    mHeadW = pos;
    pos += (size_t)c * mHeadKernel;
    mHeadB = pos;
    pos += 2; // head bias, head_scale
    mWeightCount = pos;
  }

  void ParseConditioning(const nlohmann::json& cond, Variant& var, int minor) const
  {
    const std::string type = cond.contains("type") && cond["type"].is_string() ? cond["type"].get<std::string>() : "";
    if (type != "a2_film_mlp")
      throw std::runtime_error(".namp conditioning type '" + type + "' is not supported (this player: a2_film_mlp)");
    var.base = cond.at("base_weights").get<std::vector<float>>();
    if (var.base.size() != mWeightCount)
      throw std::runtime_error(".namp base weight count does not match the A2 layout");
    size_t width = 0;
    var.mlp = ParseMlp(cond.at("mlp"), var.inputs.size(), &width);
    if (cond.contains("mix"))
    {
      if (minor < 1)
        throw std::runtime_error(".namp conditioning.mix needs format_version 1.1 or later");
      const auto& mix = cond.at("mix");
      size_t m = 0;
      var.mixMlp = ParseMlp(mix.at("mlp"), var.inputs.size(), &m);
      for (const auto& d : mix.at("deltas"))
      {
        var.mixDeltas.push_back(d.get<std::vector<float>>());
        if (var.mixDeltas.back().size() != mWeightCount)
          throw std::runtime_error(".namp mix delta length does not match the A2 layout");
      }
      if (var.mixDeltas.size() != m)
        throw std::runtime_error(".namp mix network output size does not match its deltas");
      for (const auto& d : var.mixMlp)
        var.mixScratch.emplace_back(d.out);
      var.mixed.resize(mWeightCount);
    }
    const size_t filmSize = 3 * mLayers.size() * (size_t)mChannels;
    var.hasGain = width == filmSize + 2;
    if (width != filmSize && !var.hasGain)
      throw std::runtime_error(".namp knob network output size does not match the base network");
    for (const auto& d : var.mlp)
      var.scratch.emplace_back(d.out);
  }

  std::vector<Control> mControls;
  int mChannels = 0;
  int mHeadKernel = 16;
  std::vector<Layer> mLayers;
  size_t mHeadW = 0, mHeadB = 0, mWeightCount = 0;
  std::vector<Variant> mVariants;
  std::vector<double> mInput;
  std::vector<double> mT2Total;
};

} // namespace namp
