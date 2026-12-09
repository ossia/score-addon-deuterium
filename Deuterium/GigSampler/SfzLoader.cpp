#include "SfzLoader.hpp"

#if DEUTERIUM_HAS_SFZ
#include <Deuterium/GigSampler/SamplerEngine.hpp>

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>

#include <Opcode.h>
#include <parser/Parser.h>
#include <parser/ParserListener.h>
#include <utility/StringViewHelpers.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#endif

namespace Deuterium::Gig
{
#if DEUTERIUM_HAS_SFZ
namespace
{
// sfizz's compile-time FNV-1a, in the global namespace
using ::hash;
using sfz::Opcode;

template <class T>
T readValue(const Opcode& op, T def, T lo, T hi, int flags = sfz::kPermissiveBounds)
{
  return op.read(sfz::OpcodeSpec<T>{def, sfz::Range<T>(lo, hi), flags});
}

// A key: a MIDI number or a note name (c4 = 60); -1 is legal and disables
int readKey(const Opcode& op, int def)
{
  return readValue<int32_t>(
      op, def, -1, 127, sfz::kCanBeNote | sfz::kEnforceBounds);
}
int readMidi(const Opcode& op, int def)
{
  return readValue<int32_t>(op, def, 0, 127, sfz::kEnforceBounds);
}
float readFloat(const Opcode& op, float def)
{
  return readValue<float>(
      op, def, -std::numeric_limits<float>::max(),
      std::numeric_limits<float>::max());
}

// The opcodes of every header that applies to a region, in the order SFZ
// applies them (<global>, <master>, <group>, then the region's own), and
// what the <control> header said when it was read
struct RawRegion
{
  std::vector<Opcode> opcodes;
  std::string defaultPath;
  int keyOffset{};
  int family{-1};
};

// Mirrors sfizz's own header handling (Synth::Impl::onParseFullBlock): a
// <global> starts over the <master> and <group> levels, a <master> the
// <group> level, and <control> resets the default path every time.
struct Collector final : sfz::ParserListener
{
  std::vector<Opcode> global, master, group;
  int globalBlock{-1}, masterBlock{-1}, groupBlock{-1};
  int blocks{};

  std::string defaultPath;
  int noteOffset{}, octaveOffset{};
  std::map<int, int> ccDefaults;
  std::map<int, std::string> keyLabels;
  std::vector<RawRegion> regions;

  void onParseFullBlock(const std::string& header, const std::vector<Opcode>& members)
      override
  {
    switch(hash(header))
    {
      case hash("control"):
        defaultPath.clear();
        for(const auto& raw : members)
          control(raw.cleanUp(sfz::kOpcodeScopeControl));
        break;
      case hash("global"):
        global = members;
        master.clear();
        group.clear();
        globalBlock = blocks++;
        masterBlock = groupBlock = -1;
        break;
      case hash("master"):
        master = members;
        group.clear();
        masterBlock = blocks++;
        groupBlock = -1;
        break;
      case hash("group"):
        group = members;
        groupBlock = blocks++;
        break;
      case hash("region"): {
        RawRegion r;
        r.opcodes.reserve(global.size() + master.size() + group.size() + members.size());
        for(auto* level : {&global, &master, &group})
          r.opcodes.insert(r.opcodes.end(), level->begin(), level->end());
        r.opcodes.insert(r.opcodes.end(), members.begin(), members.end());
        r.defaultPath = defaultPath;
        r.keyOffset = octaveOffset * 12 + noteOffset;
        // Alternatives (round-robin, random) are picked among the regions of
        // the innermost header block they share
        r.family = groupBlock >= 0    ? groupBlock
                   : masterBlock >= 0 ? masterBlock
                                      : globalBlock;
        regions.push_back(std::move(r));
        break;
      }
      default:
        // <curve>, <effect>, <sample>, <midi>: nothing this sampler plays
        break;
    }
  }

  void control(const Opcode& op)
  {
    if(op.value.empty())
      return;
    switch(op.lettersOnlyHash)
    {
      case hash("default_path"): {
        defaultPath = op.value;
        std::replace(defaultPath.begin(), defaultPath.end(), '\\', '/');
        // Trimmed: "default_path=$dir/ " is common
        while(!defaultPath.empty() && std::isspace((unsigned char)defaultPath.back()))
          defaultPath.pop_back();
        while(!defaultPath.empty() && std::isspace((unsigned char)defaultPath.front()))
          defaultPath.erase(defaultPath.begin());
        break;
      }
      case hash("note_offset"):
        noteOffset = readValue<int32_t>(op, 0, -127, 127);
        break;
      case hash("octave_offset"):
        octaveOffset = readValue<int32_t>(op, 0, -10, 10);
        break;
      case hash("set_cc&"):
        if(!op.parameters.empty() && op.parameters.back() < 128)
          ccDefaults[op.parameters.back()] = readMidi(op, 0);
        break;
      case hash("set_hdcc&"):
        if(!op.parameters.empty() && op.parameters.back() < 128)
          ccDefaults[op.parameters.back()] = std::clamp(
              (int)std::lround(readValue<float>(op, 0.f, 0.f, 1.f) * 127.f), 0, 127);
        break;
      case hash("label_key&"):
        if(!op.parameters.empty() && op.parameters.back() < 128)
          keyLabels[op.parameters.back()] = op.value;
        break;
      default:
        break;
    }
  }
};

// Velocity -> gain the SFZ way: the amp_velcurve_N points (linear between
// them, 0 at velocity 0 and 1 at 127 unless given), or velocity squared,
// then mixed with amp_veltrack
std::array<float, 128>
sfzVelocityTable(float veltrack01, const std::map<int, float>& points)
{
  std::array<float, 128> curve{};
  if(points.empty())
  {
    for(int v = 0; v < 128; v++)
      curve[v] = float(v * v) / (127.f * 127.f);
  }
  else
  {
    std::map<int, float> pts = points;
    pts.try_emplace(0, 0.f);
    pts.try_emplace(127, 1.f);
    auto it = pts.begin();
    for(int v = 0; v < 128; v++)
    {
      while(std::next(it) != pts.end() && std::next(it)->first <= v)
        ++it;
      const auto nx = std::next(it);
      if(nx == pts.end() || it->first == v)
        curve[v] = it->second;
      else
        curve[v] = it->second
                   + (nx->second - it->second) * float(v - it->first)
                         / float(nx->first - it->first);
    }
  }
  std::array<float, 128> table{};
  for(int v = 0; v < 128; v++)
  {
    const float g = std::abs(veltrack01) * (1.f - std::clamp(curve[v], 0.f, 1.f));
    table[v] = veltrack01 < 0.f ? g : 1.f - g;
  }
  return table;
}

// One SFZ LFO (v1 pitchlfo / amplfo / fillfo, or v2 lfoN)
struct SfzLfo
{
  float freq{0.f};
  float delay{0.f};
  float pitch{0.f};  // cents
  float volume{0.f}; // dB
  float cutoff{0.f}; // cents
};

// One SFZ envelope generator (v1 pitcheg / fileg)
struct SfzEg
{
  float delay{}, attack{}, hold{}, decay{}, sustain{1.f}, release{}, start{};
  float depth{}; // cents
};

// Everything a region's opcodes said, read in order: a later opcode
// overrides an earlier one, which is how the header levels inherit
struct RegionDraft
{
  std::string sample;
  int keyLow{0}, keyHigh{127}, keycenter{60};
  bool keycenterFromFile{false};
  int velLow{0}, velHigh{127};

  float pan{0.f};       // -100..100
  float transpose{0.f}, tune{0.f}, keytrack{100.f}, pitchRandom{0.f};
  float bendUp{200.f};

  float ampVeltrack{1.f};
  std::map<int, float> velPoints;

  float ampegDelay{0.f}, ampegAttack{0.f}, ampegHold{0.f}, ampegDecay{0.f},
      ampegSustain{1.f}, ampegRelease{0.001f}, ampegStart{0.f};

  std::optional<sfz::LoopMode> loopMode;
  int64_t loopStart{-1}, loopEnd{-1}, offset{0}, end{-1};

  std::optional<std::string> filterType;
  std::optional<float> cutoff;
  float resonance{0.f}, filKeytrack{0.f}, filVeltrack{0.f};
  int filKeycenter{60};

  std::map<int, SfzLfo> lfos; // v2, by number
  SfzLfo pitchLfo, ampLfo, filLfo;
  SfzEg pitchEg, filEg;

  sfz::Trigger trigger{sfz::Trigger::attack};
  int64_t group{0};
  std::optional<int64_t> offBy;
  sfz::OffMode offMode{sfz::OffMode::fast};
  float offTime{0.006f};
  float rtDecay{0.f};

  float loRand{0.f}, hiRand{1.f};
  bool hasRand{false};
  int seqLength{1}, seqPosition{1};

  int swLast{-1}, swLoLast{-1}, swHiLast{-1}, swDefault{-1};

  // Program selection (loprog / hiprog), and the labels of the levels
  int loProg{0}, hiProg{127};
  std::string globalLabel, masterLabel, groupLabel, regionLabel;

  std::map<int, std::pair<int, int>> ccRanges;
  // xfin / xfout, by source: -2 velocity, else the CC
  struct Xfade
  {
    int inLo{0}, inHi{0}, outLo{127}, outHi{127};
  };
  std::map<int, Xfade> xfades;

  // Played by something else than a key (on_loccN), or never
  bool notKeyTriggered{false};
  bool disabled{false};

  void apply(const Opcode& op)
  {
    // "key=" or an undefined $variable: nothing said. sfizz's note name
    // reader also must never see an empty value (it reads past its start).
    if(op.value.empty())
      return;
    const auto param = [&](std::size_t i = 0) -> int {
      return i < op.parameters.size() ? op.parameters[i] : -1;
    };
    const int lastParam = op.parameters.empty() ? -1 : op.parameters.back();

    switch(op.lettersOnlyHash)
    {
      // Sample and mapping
      case hash("sample"):
        sample = op.value;
        break;
      case hash("lokey"):
        keyLow = readKey(op, 0);
        break;
      case hash("hikey"):
        keyHigh = readKey(op, 127);
        break;
      case hash("key"):
        keyLow = keyHigh = keycenter = readKey(op, 60);
        keycenterFromFile = false;
        break;
      case hash("pitch_keycenter"):
        if(op.value == "sample")
        {
          keycenterFromFile = true;
        }
        else
        {
          keycenter = std::max(0, readKey(op, 60));
          keycenterFromFile = false;
        }
        break;
      case hash("lovel"):
        velLow = readMidi(op, 0);
        break;
      case hash("hivel"):
        velHigh = readMidi(op, 127);
        break;

      // Gain
      case hash("volume"):
      case hash("global_volume"):
      case hash("master_volume"):
      case hash("group_volume"):
        // Each level's own opcode adds up with the others; "volume" itself
        // is overridden level by level like any other opcode
        if(op.lettersOnlyHash == hash("volume"))
          volumeOwn = readFloat(op, 0.f);
        else
          volumeLevels[op.lettersOnlyHash] = readFloat(op, 0.f);
        break;
      case hash("amplitude"):
        amplitudeOwn = readFloat(op, 100.f) / 100.f;
        break;
      case hash("global_amplitude"):
      case hash("master_amplitude"):
      case hash("group_amplitude"):
        amplitudeLevels[op.lettersOnlyHash] = readFloat(op, 100.f) / 100.f;
        break;
      case hash("pan"):
        pan = std::clamp(readFloat(op, 0.f), -100.f, 100.f);
        break;
      case hash("amp_veltrack"):
        ampVeltrack = std::clamp(readFloat(op, 100.f), -100.f, 100.f) / 100.f;
        break;
      case hash("amp_velcurve_&"):
        if(lastParam >= 0 && lastParam <= 127)
          velPoints[lastParam] = std::clamp(readFloat(op, 0.f), 0.f, 1.f);
        break;
      case hash("rt_decay"):
        rtDecay = std::max(0.f, readFloat(op, 0.f));
        break;

      // Pitch
      case hash("transpose"):
        transpose = readFloat(op, 0.f);
        break;
      case hash("pitch"):
        tune = readFloat(op, 0.f);
        break;
      case hash("pitch_keytrack"):
        keytrack = readFloat(op, 100.f);
        break;
      case hash("pitch_random"):
        pitchRandom = std::abs(readFloat(op, 0.f));
        break;
      case hash("bend_up"):
        bendUp = readFloat(op, 200.f);
        break;

      // Amplitude envelope
      case hash("ampeg_delay"):
        ampegDelay = readFloat(op, 0.f);
        break;
      case hash("ampeg_attack"):
        ampegAttack = readFloat(op, 0.f);
        break;
      case hash("ampeg_hold"):
        ampegHold = readFloat(op, 0.f);
        break;
      case hash("ampeg_decay"):
        ampegDecay = readFloat(op, 0.f);
        break;
      case hash("ampeg_sustain"):
        ampegSustain = std::clamp(readFloat(op, 100.f), 0.f, 100.f) / 100.f;
        break;
      case hash("ampeg_release"):
        ampegRelease = readFloat(op, 0.001f);
        break;
      case hash("ampeg_start"):
        ampegStart = std::clamp(readFloat(op, 0.f), 0.f, 100.f) / 100.f;
        break;

      // Playback
      case hash("loop_mode"):
        loopMode = op.read(sfz::Default::loopMode);
        break;
      case hash("loop_start"):
        loopStart = readValue<int64_t>(op, 0, 0, INT32_MAX, sfz::kEnforceBounds);
        break;
      case hash("loop_end"):
        loopEnd = readValue<int64_t>(op, 0, 0, INT32_MAX, sfz::kEnforceBounds);
        break;
      case hash("offset"):
        offset = readValue<int64_t>(op, 0, 0, INT32_MAX, sfz::kEnforceBounds);
        break;
      case hash("end"):
        end = readValue<int64_t>(op, -1, INT32_MIN, INT32_MAX, sfz::kEnforceBounds);
        // end=0 or end=-1: the region is silent
        disabled = end <= 0;
        break;

      // Filter: only the first one
      case hash("fil&_type"):
        if(param() == 1)
          filterType = op.value;
        break;
      case hash("cutoff&"):
        if(param() == 1)
          cutoff = std::max(0.f, readFloat(op, 0.f));
        break;
      case hash("resonance&"):
        if(param() == 1)
          resonance = std::clamp(readFloat(op, 0.f), 0.f, 96.f);
        break;
      case hash("fil&_keytrack"):
        if(param() == 1)
          filKeytrack = readFloat(op, 0.f);
        break;
      case hash("fil&_keycenter"):
        if(param() == 1)
          filKeycenter = std::max(0, readKey(op, 60));
        break;
      case hash("fil&_veltrack"):
        if(param() == 1)
          filVeltrack = readFloat(op, 0.f);
        break;

      // LFOs, SFZ v1
      case hash("pitchlfo_depth"):
        pitchLfo.pitch = readFloat(op, 0.f);
        break;
      case hash("pitchlfo_freq"):
        pitchLfo.freq = readFloat(op, 0.f);
        break;
      case hash("pitchlfo_delay"):
        pitchLfo.delay = readFloat(op, 0.f);
        break;
      case hash("amplfo_depth"):
        ampLfo.volume = readFloat(op, 0.f);
        break;
      case hash("amplfo_freq"):
        ampLfo.freq = readFloat(op, 0.f);
        break;
      case hash("amplfo_delay"):
        ampLfo.delay = readFloat(op, 0.f);
        break;
      case hash("fillfo_depth"):
        filLfo.cutoff = readFloat(op, 0.f);
        break;
      case hash("fillfo_freq"):
        filLfo.freq = readFloat(op, 0.f);
        break;
      case hash("fillfo_delay"):
        filLfo.delay = readFloat(op, 0.f);
        break;
      // LFOs, SFZ v2: the fixed depths (the _onccN ones are not modelled)
      case hash("lfo&_freq"):
        lfos[param()].freq = readFloat(op, 0.f);
        break;
      case hash("lfo&_delay"):
        lfos[param()].delay = readFloat(op, 0.f);
        break;
      case hash("lfo&_pitch"):
        lfos[param()].pitch = readFloat(op, 0.f);
        break;
      case hash("lfo&_volume"):
        lfos[param()].volume = readFloat(op, 0.f);
        break;
      case hash("lfo&_cutoff&"):
        if(param(1) == 1)
          lfos[param()].cutoff = readFloat(op, 0.f);
        break;

      // Envelopes, SFZ v1
#define DEUTERIUM_SFZ_EG(prefix, eg)                                      \
  case hash(prefix "_delay"):                                             \
    eg.delay = readFloat(op, 0.f);                                        \
    break;                                                                \
  case hash(prefix "_attack"):                                            \
    eg.attack = readFloat(op, 0.f);                                       \
    break;                                                                \
  case hash(prefix "_hold"):                                              \
    eg.hold = readFloat(op, 0.f);                                         \
    break;                                                                \
  case hash(prefix "_decay"):                                             \
    eg.decay = readFloat(op, 0.f);                                        \
    break;                                                                \
  case hash(prefix "_sustain"):                                           \
    eg.sustain = std::clamp(readFloat(op, 100.f), 0.f, 100.f) / 100.f;    \
    break;                                                                \
  case hash(prefix "_release"):                                           \
    eg.release = readFloat(op, 0.f);                                      \
    break;                                                                \
  case hash(prefix "_start"):                                             \
    eg.start = std::clamp(readFloat(op, 0.f), 0.f, 100.f) / 100.f;        \
    break;                                                                \
  case hash(prefix "_depth"):                                             \
    eg.depth = readFloat(op, 0.f);                                        \
    break;
        DEUTERIUM_SFZ_EG("pitcheg", pitchEg)
        DEUTERIUM_SFZ_EG("fileg", filEg)
#undef DEUTERIUM_SFZ_EG

      // Triggering
      case hash("trigger"):
        trigger = op.read(sfz::Default::trigger);
        break;
      case hash("group"):
        group = op.read(sfz::Default::group);
        break;
      case hash("off_by"):
        if(auto v = op.readOptional(sfz::Default::group))
          offBy = *v;
        else
          offBy.reset();
        break;
      case hash("off_mode"):
        offMode = op.read(sfz::Default::offMode);
        break;
      case hash("off_time"):
        offTime = std::max(0.f, readFloat(op, 0.006f));
        break;
      case hash("lorand"):
        loRand = std::clamp(readFloat(op, 0.f), 0.f, 1.f);
        hasRand = true;
        break;
      case hash("hirand"):
        hiRand = std::clamp(readFloat(op, 1.f), 0.f, 1.f);
        hasRand = true;
        break;
      case hash("seq_length"):
        seqLength = readValue<int32_t>(op, 1, 1, 100, sfz::kEnforceBounds);
        break;
      case hash("seq_position"):
        seqPosition = readValue<int32_t>(op, 1, 1, 100, sfz::kEnforceBounds);
        break;

      // Keyswitches
      case hash("sw_last"):
        swLast = readKey(op, -1);
        swLoLast = swHiLast = -1;
        break;
      case hash("sw_lolast"):
        swLoLast = readKey(op, -1);
        swLast = -1;
        break;
      case hash("sw_hilast"):
        swHiLast = readKey(op, -1);
        swLast = -1;
        break;
      case hash("loprog"):
        loProg = readMidi(op, 0);
        break;
      case hash("hiprog"):
        hiProg = readMidi(op, 127);
        break;
      case hash("global_label"):
        globalLabel = op.value;
        break;
      case hash("master_label"):
        masterLabel = op.value;
        break;
      case hash("group_label"):
        groupLabel = op.value;
        break;
      case hash("region_label"):
        regionLabel = op.value;
        break;
      case hash("sw_default"):
        swDefault = readKey(op, -1);
        break;

      // Controller conditions and crossfades
      case hash("locc&"):
        if(lastParam >= 0 && lastParam < 128)
          ccRange(lastParam).first = readMidi(op, 0);
        break;
      case hash("hicc&"):
        if(lastParam >= 0 && lastParam < 128)
          ccRange(lastParam).second = readMidi(op, 127);
        break;
      case hash("lohdcc&"):
        if(lastParam >= 0 && lastParam < 128)
          ccRange(lastParam).first = (int)std::lround(
              std::clamp(readFloat(op, 0.f), 0.f, 1.f) * 127.f);
        break;
      case hash("hihdcc&"):
        if(lastParam >= 0 && lastParam < 128)
          ccRange(lastParam).second = (int)std::lround(
              std::clamp(readFloat(op, 1.f), 0.f, 1.f) * 127.f);
        break;
      case hash("start_locc&"):
      case hash("start_hicc&"):
      case hash("start_lohdcc&"):
      case hash("start_hihdcc&"):
        notKeyTriggered = true;
        break;
      case hash("xfin_lovel"):
        xfades[-2].inLo = readMidi(op, 0);
        break;
      case hash("xfin_hivel"):
        xfades[-2].inHi = readMidi(op, 0);
        break;
      case hash("xfout_lovel"):
        xfades[-2].outLo = readMidi(op, 127);
        break;
      case hash("xfout_hivel"):
        xfades[-2].outHi = readMidi(op, 127);
        break;
      case hash("xfin_locc&"):
        if(lastParam >= 0 && lastParam < 128)
          xfades[lastParam].inLo = readMidi(op, 0);
        break;
      case hash("xfin_hicc&"):
        if(lastParam >= 0 && lastParam < 128)
          xfades[lastParam].inHi = readMidi(op, 0);
        break;
      case hash("xfout_locc&"):
        if(lastParam >= 0 && lastParam < 128)
          xfades[lastParam].outLo = readMidi(op, 127);
        break;
      case hash("xfout_hicc&"):
        if(lastParam >= 0 && lastParam < 128)
          xfades[lastParam].outHi = readMidi(op, 127);
        break;
      default:
        break;
    }
  }

  std::pair<int, int>& ccRange(int cc)
  {
    return ccRanges.try_emplace(cc, 0, 127).first->second;
  }

  float volumeOwn{0.f};
  float amplitudeOwn{1.f};
  std::map<uint64_t, float> volumeLevels;    // global_ / master_ / group_volume
  std::map<uint64_t, float> amplitudeLevels; // and _amplitude

  float totalVolumeDb() const
  {
    float v = volumeOwn;
    for(const auto& [_, x] : volumeLevels)
      v += x;
    return v;
  }
  float totalAmplitude() const
  {
    float a = amplitudeOwn;
    for(const auto& [_, x] : amplitudeLevels)
      a *= std::max(0.f, x);
    return std::max(0.f, a);
  }
};

int filterTypeFor(std::string type)
{
  std::transform(type.begin(), type.end(), type.begin(), [](unsigned char c) {
    return (char)std::tolower(c);
  });
  if(type.starts_with("lpf"))
    return SamplerParams::FilterLowpass;
  if(type.starts_with("hpf"))
    return SamplerParams::FilterHighpass;
  if(type.starts_with("bpf"))
    return SamplerParams::FilterBandpass;
  if(type.starts_with("brf"))
    return SamplerParams::FilterNotch;
  // All-pass, peaking and shelving filters: not modelled
  return -1;
}

// Sample paths in SFZ banks come from Windows as often as not: backslashes,
// and a case that only a case-insensitive file system forgives. Resolves
// each path component case-insensitively when the exact path is missing.
class SamplePathResolver
{
public:
  QString resolve(const QString& path)
  {
    if(auto it = m_resolved.constFind(path); it != m_resolved.constEnd())
      return *it;
    QString res = QFileInfo::exists(path) ? path : resolveSlow(path);
    m_resolved.insert(path, res);
    return res;
  }

private:
  QString resolveSlow(const QString& path)
  {
    const QString clean = QDir::cleanPath(path);
    const auto parts = clean.split('/', Qt::KeepEmptyParts);
    if(parts.size() < 2)
      return {};
    // Walk down from the deepest directory that exists as written
    int first = parts.size() - 1;
    QString base;
    for(; first > 0; first--)
    {
      base = QStringList(parts.mid(0, first)).join('/');
      if(base.isEmpty())
        base = QStringLiteral("/");
      if(QFileInfo(base).isDir())
        break;
    }
    if(first == 0)
      return {};
    for(int i = first; i < parts.size(); i++)
    {
      const auto& entries = listing(base);
      auto it = entries.constFind(parts[i].toLower());
      if(it == entries.constEnd())
        return {};
      base = base.endsWith('/') ? QString(base + *it) : QString(base + '/' + *it);
    }
    return QFileInfo::exists(base) ? base : QString{};
  }

  const QHash<QString, QString>& listing(const QString& dir)
  {
    auto it = m_listings.find(dir);
    if(it == m_listings.end())
    {
      QHash<QString, QString> names;
      for(const auto& name :
          QDir{dir}.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
        names.insert(name.toLower(), name);
      it = m_listings.insert(dir, std::move(names));
    }
    return *it;
  }

  QHash<QString, QString> m_resolved;
  QHash<QString, QHash<QString, QString>> m_listings;
};

std::filesystem::path toFsPath(const QString& s)
{
#if defined(_WIN32)
  return std::filesystem::path(s.toStdWString());
#else
  return std::filesystem::path(s.toStdString());
#endif
}

QString fromFsPath(const std::filesystem::path& p)
{
#if defined(_WIN32)
  return QString::fromStdWString(p.wstring());
#else
  return QString::fromStdString(p.string());
#endif
}

struct ParsedSfz
{
  Collector collector;
  std::vector<QString> files;
  bool ok{};
};

// ARIA banks (sforzando, Karoryfer, ...) define variables their programs use
// -- most often $sample_dir -- in a .bank.xml at the root of the library:
// the folder of the .sfz, or one or two above it (Programs/, Programs/x/)
struct AriaDefines
{
  QString bankFile;
  std::vector<std::pair<std::string, std::string>> defines;
};
AriaDefines ariaDefines(const QString& sfzPath)
{
  // The file has two root elements (<Key> and <AriaBank>): no XML reader
  // takes it as it is, and only the <Define> elements matter here
  static const QRegularExpression define{QStringLiteral(
      R"re(<Define\s+name\s*=\s*"\$?([A-Za-z0-9_]+)"\s+value\s*=\s*"([^"]*)")re")};
  QDir dir = QFileInfo{sfzPath}.absoluteDir();
  for(int up = 0; up < 3; up++)
  {
    const auto banks
        = dir.entryList({QStringLiteral("*.bank.xml")}, QDir::Files, QDir::Name);
    for(const auto& name : banks)
    {
      QFile f{dir.filePath(name)};
      if(f.size() > 4 * 1024 * 1024 || !f.open(QIODevice::ReadOnly))
        continue;
      const auto text = QString::fromUtf8(f.readAll());
      AriaDefines res;
      for(auto it = define.globalMatch(text); it.hasNext();)
      {
        const auto m = it.next();
        res.defines.emplace_back(
            m.captured(1).toStdString(), m.captured(2).toStdString());
      }
      if(!res.defines.empty())
      {
        res.bankFile = QFileInfo{f}.absoluteFilePath();
        return res;
      }
    }
    if(!dir.cdUp())
      break;
  }
  return {};
}

void parseInto(const QString& filePath, ParsedSfz& out)
{
  sfz::Parser parser;
  const auto aria = ariaDefines(filePath);
  for(const auto& [id, value] : aria.defines)
    parser.addExternalDefinition(id, value);
  parser.setRecursiveIncludeGuardEnabled(true);
  parser.setListener(&out.collector);
  parser.parseFile(toFsPath(filePath));

  out.files.push_back(QFileInfo(filePath).absoluteFilePath());
  std::vector<QString> includes;
  for(const auto& inc : parser.getIncludedFiles())
  {
    auto abs = QFileInfo(QString::fromStdString(inc)).absoluteFilePath();
    if(abs != out.files.front())
      includes.push_back(std::move(abs));
  }
  if(!aria.bankFile.isEmpty())
    includes.push_back(aria.bankFile);
  std::sort(includes.begin(), includes.end());
  out.files.insert(out.files.end(), includes.begin(), includes.end());
  // A file that could not be opened produces an error and no block at all
  out.ok = parser.getErrorCount() == 0 || !out.collector.regions.empty();
}

}

bool sfzSupported() noexcept
{
  return true;
}

SfzParseResult parseSfz(const QString& filePath, const SfzParseOptions& options)
{
  // NB: info->selectedInstrument is left at 0; the caller picks
  SfzParseResult result;
  const QFileInfo fileInfo{filePath};
  if(!fileInfo.isFile())
    return result;

  ParsedSfz parsed;
  try
  {
    parseInto(fileInfo.absoluteFilePath(), parsed);
  }
  catch(...)
  {
    return result;
  }
  result.sfzFiles = parsed.files;
  if(!parsed.ok)
    return result;

  const auto& col = parsed.collector;
  const QDir rootDir = fileInfo.absoluteDir();
  SamplePathResolver resolver;

  auto info = std::make_shared<GigFileInfo>();
  info->filePath = fileInfo.absoluteFilePath().toStdString();
  info->name = fileInfo.completeBaseName().toStdString();
  info->selectedInstrument = 0;

  GigInstrument instr;
  instr.name = info->name;

  for(const auto& [cc, value] : col.ccDefaults)
    instr.ccDefaults.emplace_back((uint8_t)cc, (uint8_t)value);

  // Velocity tables are shared between the regions that have the same one
  std::map<std::array<float, 128>, std::shared_ptr<const std::array<float, 128>>>
      velTables;

  // SFZ groups and off_by numbers are arbitrary 64-bit values: renumbered
  // densely for the engine's choke groups
  std::map<int64_t, int> chokeIds;
  const auto chokeId = [&](int64_t g) {
    return chokeIds.try_emplace(g, (int)chokeIds.size()).first->second;
  };
  // Only the groups some region is cut by cut anything
  std::set<int64_t> cuttingGroups;
  std::vector<RegionDraft> drafts;
  drafts.reserve(col.regions.size());
  for(const auto& raw : col.regions)
  {
    RegionDraft d;
    for(const auto& op : raw.opcodes)
      d.apply(op.cleanUp(sfz::kOpcodeScopeRegion));
    if(d.offBy)
      cuttingGroups.insert(*d.offBy);
    drafts.push_back(std::move(d));
  }

  int maxBend = -1;
  // Per region kept: the programs it plays in, and the name it gives them
  struct ProgramInfo
  {
    int lo{0}, hi{127};
    std::string label;
  };
  std::vector<ProgramInfo> programs;
  int swDefault = -1;
  for(std::size_t i = 0; i < drafts.size(); i++)
  {
    const auto& d = drafts[i];
    const auto& raw = col.regions[i];
    if(d.swDefault >= 0 && swDefault < 0)
      swDefault = std::clamp(d.swDefault + raw.keyOffset, 0, 127);

    // Generators (*sine, *silence, ...) and regions nothing plays
    if(d.sample.empty() || d.sample.front() == '*' || d.notKeyTriggered)
      continue;
    const int shift = raw.keyOffset;
    const int keyLow = d.keyLow + shift, keyHigh = d.keyHigh + shift;
    if(d.keyLow < 0 || d.keyHigh < 0 || keyHigh < keyLow || keyHigh < 0 || keyLow > 127)
      continue;
    if(d.velHigh < d.velLow || d.disabled || d.hiRand <= d.loRand)
      continue;

    // The sample: relative to the root .sfz's folder, after the default path
    std::string rel = raw.defaultPath + d.sample;
    std::replace(rel.begin(), rel.end(), '\\', '/');
    const QString relQ = QString::fromStdString(rel);
    const QString wanted = QDir::isAbsolutePath(relQ) ? QDir::cleanPath(relQ)
                                                      : rootDir.absoluteFilePath(relQ);
    QString samplePath = resolver.resolve(wanted);
    if(samplePath.isEmpty())
    {
      result.missingSamples++;
      if(!options.keepMissingSamples)
        continue;
      samplePath = QDir::cleanPath(wanted);
    }

    GigRegion r;
    r.keyLow = (uint8_t)std::clamp(keyLow, 0, 127);
    r.keyHigh = (uint8_t)std::clamp(keyHigh, 0, 127);
    r.velLow = (uint8_t)d.velLow;
    r.velHigh = (uint8_t)d.velHigh;
    r.sample.sourceFile = samplePath.toStdString();
    r.sample.midiUnityNote = (uint32_t)std::clamp(d.keycenter + shift, 0, 127);
    r.sample.deferred.unityFromFile = d.keycenterFromFile;

    // Gain, pan, velocity response
    r.sampleAttenuation
        = std::pow(10.0, d.totalVolumeDb() / 20.0) * d.totalAmplitude();
    r.pan = (int8_t)std::clamp((int)std::lround(d.pan * 0.64f), -64, 63);
    {
      auto table = sfzVelocityTable(d.ampVeltrack, d.velPoints);
      auto& shared = velTables[table];
      if(!shared)
        shared = std::make_shared<const std::array<float, 128>>(table);
      r.velGainTable = shared;
    }

    // Pitch
    r.pitchTrack = d.keytrack != 0.f;
    r.keyScale = d.keytrack / 100.0;
    r.pitchOffset = d.transpose + d.tune / 100.0;
    r.randomPitch = d.pitchRandom / 100.0;
    maxBend = std::max(maxBend, (int)std::lround(std::abs(d.bendUp) / 100.f));

    // Amplitude envelope: SFZ times are time-to-target, like gig
    r.eg1DbSlope = false;
    r.eg1Delay = d.ampegDelay;
    r.eg1Attack = d.ampegAttack;
    r.eg1Hold = d.ampegHold;
    r.eg1Decay = d.ampegDecay;
    r.eg1Sustain = d.ampegSustain;
    r.eg1Release = d.ampegRelease;
    r.eg1PreAttack = d.ampegStart;

    // Playback: the loop mode the bank gives, or the file's own loop
    r.sampleStartOffset = (uint32_t)std::clamp<int64_t>(d.offset, 0, INT32_MAX);
    r.sample.deferred.end = d.end;
    r.sample.deferred.loopStart = d.loopStart;
    r.sample.deferred.loopEnd = d.loopEnd;
    if(!d.loopMode)
    {
      r.sample.deferred.loopFromFile = true;
    }
    else
    {
      switch(*d.loopMode)
      {
        case sfz::LoopMode::no_loop:
          break;
        case sfz::LoopMode::one_shot:
          r.oneShot = true;
          break;
        case sfz::LoopMode::loop_continuous:
          r.sample.hasLoop = true;
          break;
        case sfz::LoopMode::loop_sustain:
          r.sample.hasLoop = true;
          r.sample.loopUntilRelease = true;
          break;
      }
    }

    // Filter
    if(d.cutoff)
    {
      const int type = filterTypeFor(d.filterType.value_or("lpf_2p"));
      if(type >= 0)
      {
        r.vcfEnabled = true;
        r.vcfType = type;
        r.vcfCutoffHz = *d.cutoff;
        r.vcfQCb = d.resonance * 10.f;
        r.vcfKeytrackCents = d.filKeytrack;
        r.vcfKeycenter = std::clamp(d.filKeycenter + shift, 0, 127);
        r.vcfVeltrackCents = d.filVeltrack;
      }
    }

    // LFOs: the first one modulating pitch is the vibrato, the first one
    // modulating volume or cutoff the modulation LFO
    {
      std::vector<const SfzLfo*> all{&d.pitchLfo, &d.ampLfo, &d.filLfo};
      for(const auto& [_, l] : d.lfos)
        all.push_back(&l);
      for(const SfzLfo* l : all)
      {
        if(l->pitch != 0.f && l->freq > 0.f && r.vibLfoToPitch == 0.f)
        {
          r.vibLfoToPitch = l->pitch;
          r.vibLfoFreq = l->freq;
          r.vibLfoDelay = l->delay;
        }
        if((l->volume != 0.f || l->cutoff != 0.f) && l->freq > 0.f
           && r.modLfoToVol == 0.f && r.modLfoToFc == 0.f)
        {
          r.modLfoToVol = l->volume * 10.f; // dB -> cB
          r.modLfoToFc = l->cutoff;
          r.modLfoFreq = l->freq;
          r.modLfoDelay = l->delay;
        }
      }
    }

    // Modulation envelope: pitcheg and fileg share the engine's one
    {
      const SfzEg* eg = d.filEg.depth != 0.f   ? &d.filEg
                        : d.pitchEg.depth != 0.f ? &d.pitchEg
                                                 : nullptr;
      if(eg)
      {
        r.modEnvToPitch = d.pitchEg.depth;
        r.modEnvToFc = r.vcfEnabled ? d.filEg.depth : 0.f;
        r.eg2Delay = eg->delay;
        r.eg2Attack = eg->attack;
        r.eg2Hold = eg->hold;
        r.eg2Decay = eg->decay;
        r.eg2Sustain = eg->sustain;
        r.eg2Release = eg->release;
      }
    }

    // Triggering
    r.releaseTrigger = d.trigger == sfz::Trigger::release
                       || d.trigger == sfz::Trigger::release_key;
    r.releaseTriggerDecayDb = r.releaseTrigger ? d.rtDecay : 0.;
    if(cuttingGroups.contains(d.group))
      r.chokeGroup = chokeId(d.group);
    r.chokedBy = d.offBy ? chokeId(*d.offBy) : GigRegion::kNeverChoked;
    switch(d.offMode)
    {
      case sfz::OffMode::fast:
        r.chokeFade = 0.006f;
        break;
      case sfz::OffMode::normal:
        r.chokeFade = std::max(0.006f, d.ampegRelease);
        break;
      case sfz::OffMode::time:
        r.chokeFade = d.offTime;
        break;
    }

    // Alternatives: seq_position cycles, lorand / hirand pick at random
    r.altFamily = raw.family;
    if(d.seqLength > 1)
    {
      r.selectionAlgo = 1;
      r.rrIndex = d.seqPosition;
    }
    else if(d.hasRand && (d.loRand > 0.f || d.hiRand < 1.f))
    {
      r.selectionAlgo = 2;
      r.rrIndex = (int)std::lround(d.loRand * 1000.f);
    }

    // Keyswitches
    int swLo = d.swLast >= 0 ? d.swLast : d.swLoLast;
    int swHi = d.swLast >= 0 ? d.swLast : d.swHiLast;
    if(swLo >= 0 || swHi >= 0)
    {
      if(swLo < 0)
        swLo = swHi;
      if(swHi < 0)
        swHi = swLo;
      swLo = std::clamp(swLo + shift, 0, 127);
      swHi = std::clamp(swHi + shift, 0, 127);
      if(swLo > swHi)
        std::swap(swLo, swHi);
      r.swLow = swLo;
      r.swHigh = swHi;
      for(int k = swLo; k <= swHi; k++)
        instr.keyswitches.set(k);
    }

    // Controllers
    for(const auto& [cc, range] : d.ccRanges)
      if(range.first > 0 || range.second < 127)
        r.ccConditions.push_back(
            {(uint8_t)cc, (uint8_t)range.first, (uint8_t)range.second});
    {
      // One crossfade source: a controller rather than the velocity
      const RegionDraft::Xfade* xf{};
      for(const auto& [src, x] : d.xfades)
      {
        if(src >= 0 || !xf)
        {
          r.xfadeSource = src;
          xf = &x;
          if(src >= 0)
            break;
        }
      }
      if(xf)
      {
        r.xfadeInStart = (uint8_t)std::clamp(std::min(xf->inLo, xf->inHi), 0, 127);
        r.xfadeInEnd = (uint8_t)std::clamp(std::max(xf->inLo, xf->inHi), 0, 127);
        r.xfadeOutStart = (uint8_t)std::clamp(std::min(xf->outLo, xf->outHi), 0, 127);
        r.xfadeOutEnd = (uint8_t)std::clamp(std::max(xf->outLo, xf->outHi), 0, 127);
      }
    }

    if(r.keyLow == r.keyHigh)
      if(auto it = col.keyLabels.find(r.keyLow); it != col.keyLabels.end())
        r.noteLabel = it->second;

    sanitizeRegion(r);
    instr.regions.push_back(std::move(r));
    programs.push_back(
        {std::min(d.loProg, d.hiProg), std::max(d.loProg, d.hiProg),
         !d.masterLabel.empty()  ? d.masterLabel
         : !d.groupLabel.empty() ? d.groupLabel
                                 : d.globalLabel});
  }

  if(instr.regions.empty())
    return result;

  if(maxBend >= 0)
    instr.pitchbendRange = std::clamp(maxBend, 0, 96);

  // Without sw_default the articulation of the lowest keyswitch plays until
  // another is struck, rather than nothing at all
  const auto finish = [&](GigInstrument& in) {
    in.keyswitches.reset();
    for(const auto& r : in.regions)
      if(r.swLow >= 0)
        for(int k = r.swLow; k <= r.swHigh; k++)
          in.keyswitches.set(k);
    in.defaultKeyswitch = -1;
    if(in.keyswitches.any())
    {
      if(swDefault >= 0 && in.keyswitches.test(swDefault))
        in.defaultKeyswitch = swDefault;
      else
        for(int k = 0; k < 128; k++)
          if(in.keyswitches.test(k))
          {
            in.defaultKeyswitch = k;
            break;
          }
    }
  };

  // Banks of programs (loprog / hiprog, as GM banks are made): one instrument
  // per program, like the presets of a SoundFont; the regions of every
  // program play in each
  std::set<int> used;
  for(const auto& p : programs)
    if(p.lo > 0 || p.hi < 127)
      for(int prog = p.lo; prog <= p.hi; prog++)
        used.insert(prog);
  if(used.size() > 1)
  {
    for(const int prog : used)
    {
      GigInstrument in;
      in.pitchbendRange = instr.pitchbendRange;
      in.ccDefaults = instr.ccDefaults;
      for(std::size_t i = 0; i < instr.regions.size(); i++)
      {
        const auto& p = programs[i];
        if(prog < p.lo || prog > p.hi)
          continue;
        if(in.name.empty() && (p.lo > 0 || p.hi < 127) && !p.label.empty())
          in.name = p.label;
        in.regions.push_back(instr.regions[i]);
      }
      if(in.name.empty())
        in.name = "Program " + std::to_string(prog + 1);
      finish(in);
      info->instruments.push_back(std::move(in));
    }
  }
  else
  {
    finish(instr);
    info->instruments.push_back(std::move(instr));
  }
  result.info = std::move(info);
  return result;
}

#else

bool sfzSupported() noexcept
{
  return false;
}

SfzParseResult parseSfz(const QString&, const SfzParseOptions&)
{
  return {};
}

#endif
}
