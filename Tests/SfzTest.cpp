// SFZ: what the sfizioso-based loader makes of a bank (header inheritance,
// includes and defines, sample paths, opcodes), what phase 2 takes from the
// sample files (rate, smpl loop and root key), and how the executor plays
// what SFZ adds (keyswitches, controller conditions, off_by, alternation
// families, rt_decay). Ends with the SFZ instruments of the score packages
// when they are installed.

// The node is private to the executor's translation unit
#include <Deuterium/GigSampler/Executor/Component.cpp>
#include <Deuterium/GigSampler/SfzLoader.hpp>

#include <ossia/dataflow/exec_state_facade.hpp>

#include "TestHelpers.hpp"

#include <catch2/catch_approx.hpp>

#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <libremidi/ump_events.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <set>

using namespace Deuterium::Gig;
using Deuterium::Gig::Executor::gigsampler_node;

namespace
{
constexpr double rate = 48000.;
constexpr int frames = 480;

struct WavLoop
{
  uint32_t start{}, end{}; // end inclusive, as smpl counts it
};

void put32(QByteArray& b, uint32_t v)
{
  for(int i = 0; i < 4; i++)
    b.append(char((v >> (8 * i)) & 0xFF));
}
void put16(QByteArray& b, uint16_t v)
{
  b.append(char(v & 0xFF));
  b.append(char(v >> 8));
}

//! A mono 16-bit wav of a constant level, with a smpl chunk when given a
//! loop or a root key; the smpl chunk goes after the data, as most editors
//! write it
void writeWav(
    const QString& path, int sampleRate, int length, std::optional<WavLoop> loop = {},
    int unity = -1, int16_t level = 8000)
{
  QDir{}.mkpath(QFileInfo(path).absolutePath());
  QByteArray data;
  for(int i = 0; i < length; i++)
    put16(data, (uint16_t)level);

  QByteArray body;
  body.append("WAVE");
  body.append("fmt ");
  put32(body, 16);
  put16(body, 1);
  put16(body, 1);
  put32(body, sampleRate);
  put32(body, sampleRate * 2);
  put16(body, 2);
  put16(body, 16);
  body.append("data");
  put32(body, data.size());
  body.append(data);
  if(data.size() & 1)
    body.append('\0');
  if(loop || unity >= 0)
  {
    body.append("smpl");
    put32(body, 36 + (loop ? 24 : 0));
    put32(body, 0);
    put32(body, 0);
    put32(body, 1000000000u / sampleRate);
    put32(body, unity >= 0 ? unity : 60);
    put32(body, 0);
    put32(body, 0);
    put32(body, 0);
    put32(body, loop ? 1 : 0);
    put32(body, 0);
    if(loop)
    {
      put32(body, 0);
      put32(body, 0); // forward
      put32(body, loop->start);
      put32(body, loop->end);
      put32(body, 0);
      put32(body, 0);
    }
  }

  QFile f{path};
  REQUIRE(f.open(QIODevice::WriteOnly));
  f.write("RIFF");
  QByteArray size;
  put32(size, body.size());
  f.write(size);
  f.write(body);
}

void writeText(const QString& path, const char* text)
{
  QDir{}.mkpath(QFileInfo(path).absolutePath());
  QFile f{path};
  REQUIRE(f.open(QIODevice::WriteOnly));
  f.write(text);
}

std::shared_ptr<GigFileInfo> parse(const QString& path)
{
  auto res = parseSfz(path);
  return res.info;
}

const GigInstrument& instrumentOf(const std::shared_ptr<GigFileInfo>& info)
{
  REQUIRE(info);
  REQUIRE(info->instruments.size() == 1);
  return info->instruments[0];
}

//! The regions whose sample file ends with this name
std::vector<const GigRegion*> regionsOf(const GigInstrument& in, const char* name)
{
  std::vector<const GigRegion*> res;
  for(const auto& r : in.regions)
    if(QString::fromStdString(r.sample.sourceFile).endsWith(QString::fromUtf8(name)))
      res.push_back(&r);
  return res;
}
const GigRegion& regionOf(const GigInstrument& in, const char* name)
{
  auto res = regionsOf(in, name);
  REQUIRE(res.size() == 1);
  return *res[0];
}

std::shared_ptr<GigFileInfo> loadFull(const QString& path, int targetRate = int(rate))
{
  auto meta = loadGigFileMetadata(path);
  REQUIRE(meta);
  auto full = loadGigFileSamples(meta, targetRate, nullptr);
  REQUIRE(full);
  return full;
}

struct Rig
{
  ossia::execution_state st;
  std::shared_ptr<gigsampler_node> node;
  int64_t date{};

  explicit Rig(std::shared_ptr<GigFileInfo> info)
  {
    st.sampleRate = rate;
    st.bufferSize = frames;
    node = std::make_shared<gigsampler_node>(st);
    node->reload(std::move(info), rate);
  }

  void midi(const libremidi::ump& m) { node->midi_in->data.messages.push_back(m); }
  void on(int note, int vel = 100) { midi(libremidi::from_midi1::note_on(0, note, vel)); }
  void off(int note) { midi(libremidi::from_midi1::note_off(0, note, 0)); }
  void cc(int c, int v) { midi(libremidi::from_midi1::control_change(0, (uint8_t)c, (uint8_t)v)); }

  void tick()
  {
    ossia::token_request tk;
    auto flicks = [](int64_t s) {
      return ossia::time_value{int64_t(s * ossia::flicks_per_second<double> / rate)};
    };
    tk.prev_date = flicks(date);
    tk.date = flicks(date + frames);
    tk.start_sample = 0;
    tk.length_sample = frames;
    date += frames;
    st.samples_since_start += frames;
    node->run(tk, ossia::exec_state_facade{&st});
    node->midi_in->data.messages.clear();
    for(auto& c : node->audio_out->data.get())
      std::fill(c.begin(), c.end(), 0.);
  }

  //! Sample files of the voices still sounding (not released nor cut)
  std::multiset<std::string> sounding() const
  {
    std::multiset<std::string> res;
    for(const auto& v : node->m_voices)
      if(v.playing && !v.released && !v.choked && v.region)
        res.insert(QFileInfo(QString::fromStdString(v.region->sample.sourceFile))
                       .fileName()
                       .toStdString());
    return res;
  }
  //! Every playing voice, released or not
  std::vector<const Deuterium::Gig::Executor::gig_voice*> voices() const
  {
    std::vector<const Deuterium::Gig::Executor::gig_voice*> res;
    for(const auto& v : node->m_voices)
      if(v.playing && v.region)
        res.push_back(&v);
    return res;
  }
  void stopAll()
  {
    for(auto& v : node->m_voices)
    {
      v.playing = false;
      v.region = nullptr;
      v.note = -1;
    }
  }
};
}

/////////////////////////////
// Parsing
/////////////////////////////

TEST_CASE("sfz: the build reads SFZ", "[deuterium][sfz]")
{
  REQUIRE(sfzSupported());
}

TEST_CASE("sfz: header levels inherit and override", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"a.wav", "b.wav", "c.wav", "d.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
// a comment
<global> volume=-6 ampeg_release=0.5 lokey=10 hikey=20
<group> lovel=64 /* block
comment */ pitch_keycenter=15
<region> sample=a.wav
<region> sample=b.wav hikey=30 ampeg_release=1
<master> pan=50
<region> sample=c.wav
<global> volume=0
<region> sample=d.wav
)");
  auto info = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info);
  REQUIRE(in.regions.size() == 4);
  CHECK(info->name == "inst");

  const auto& a = regionOf(in, "a.wav");
  CHECK(a.keyLow == 10);
  CHECK(a.keyHigh == 20);
  CHECK(a.velLow == 64);
  CHECK(a.sample.midiUnityNote == 15);
  CHECK(a.eg1Release == Catch::Approx(0.5));
  CHECK(a.sampleAttenuation == Catch::Approx(std::pow(10., -6. / 20.)));

  const auto& b = regionOf(in, "b.wav");
  CHECK(b.keyHigh == 30);
  CHECK(b.eg1Release == Catch::Approx(1.0));

  // A <master> starts over the <group> level, keeps the <global> one
  const auto& c = regionOf(in, "c.wav");
  CHECK(c.velLow == 0);
  CHECK(c.keyLow == 10);
  CHECK(c.pan == 32);
  CHECK(c.sampleAttenuation == Catch::Approx(std::pow(10., -6. / 20.)));

  // A <global> starts over everything
  const auto& d = regionOf(in, "d.wav");
  CHECK(d.keyLow == 0);
  CHECK(d.keyHigh == 127);
  CHECK(d.pan == 0);
  CHECK(d.sampleAttenuation == Catch::Approx(1.0));
}

TEST_CASE("sfz: includes, defines, default path and file names", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("Samples/Piano/C4.wav"), 48000, 1000);
  writeWav(dir.filePath("Samples/Piano/D4.wav"), 48000, 1000);
  writeWav(dir.filePath("Samples/Piano/E4.wav"), 48000, 1000);
  writeText(dir.filePath("Programs/maps/keys.sfz"), R"(
<region> sample=Piano\C4.wav key=c4
<region> sample=piano/d4.WAV key=$NOTE
<region> sample=Piano/E4.wav key=e4
<region> sample=Piano/missing.wav key=f4
)");
  writeText(dir.filePath("Programs/inst.sfz"), R"(
#define $NOTE 62
<control>
default_path=../Samples/ // trailing space and comment
#include "maps\keys.sfz"
)");

  auto res = parseSfz(dir.filePath("Programs/inst.sfz"));
  const auto& in = instrumentOf(res.info);
  REQUIRE(in.regions.size() == 3);
  CHECK(res.missingSamples == 1);
  REQUIRE(res.sfzFiles.size() == 2);
  CHECK(res.sfzFiles[0] == QFileInfo(dir.filePath("Programs/inst.sfz")).absoluteFilePath());
  CHECK(res.sfzFiles[1] == QFileInfo(dir.filePath("Programs/maps/keys.sfz")).absoluteFilePath());

  // Backslashes, and the case of a file system that would forgive it
  const auto& c = regionOf(in, "Samples/Piano/C4.wav");
  CHECK(c.keyLow == 60);
  CHECK(c.sample.midiUnityNote == 60);
  const auto& d = regionOf(in, "Samples/Piano/D4.wav");
  CHECK(d.keyLow == 62);
  CHECK(QFileInfo::exists(QString::fromStdString(d.sample.sourceFile)));

  // Missing samples are kept for collecting the bank
  auto all = parseSfz(dir.filePath("Programs/inst.sfz"), {.keepMissingSamples = true});
  REQUIRE(all.info);
  CHECK(all.info->instruments[0].regions.size() == 4);

  // What collecting the bank copies: the included .sfz files and the samples
  auto files = externalSampleFiles(dir.filePath("Programs/inst.sfz"));
  std::set<QString> fileSet(files.begin(), files.end());
  CHECK(fileSet.contains("maps/keys.sfz"));
  CHECK(fileSet.contains("../Samples/Piano/C4.wav"));
  CHECK(fileSet.contains("../Samples/Piano/D4.wav"));
  CHECK(fileSet.contains("../Samples/Piano/missing.wav"));

  CHECK(formatName(dir.filePath("Programs/inst.sfz")) == "SFZ");
  CHECK(listInstruments(dir.filePath("Programs/inst.sfz"))
        == std::vector<std::string>{"inst"});
  CHECK(listInstrumentNames(dir.filePath("Programs/inst.sfz"))
        == std::vector<std::string>{"inst"});
  // The fragment alone names samples relative to another file: nothing to
  // play, nothing to list
  CHECK(listInstruments(dir.filePath("Programs/maps/keys.sfz")).empty());
  CHECK(!loadGigFileMetadata(dir.filePath("Programs/maps/keys.sfz")));
}

TEST_CASE("sfz: note offsets shift keys, roots and keyswitches", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("a.wav"), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<control> note_offset=2 octave_offset=-1
<region> sample=a.wav lokey=60 hikey=62 pitch_keycenter=61 sw_last=36
)");
  auto info1 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info1);
  const auto& r = in.regions.at(0);
  CHECK(r.keyLow == 50);
  CHECK(r.keyHigh == 52);
  CHECK(r.sample.midiUnityNote == 51);
  CHECK(r.swLow == 26);
  CHECK(in.keyswitches.test(26));
}

TEST_CASE("sfz: gain, pitch and envelope opcodes", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("a.wav"), 48000, 1000);
  writeWav(dir.filePath("b.wav"), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<global> global_volume=-6 bend_up=1200
<group> group_volume=-6 amplitude=50
<region> sample=a.wav volume=6 pan=-100 transpose=2 tune=-50 pitch_keytrack=50
  pitch_random=20 ampeg_attack=0.1 ampeg_hold=0.2 ampeg_decay=0.3
  ampeg_sustain=40 ampeg_release=0.4 ampeg_start=10 ampeg_delay=0.05
<region> sample=b.wav pitch_keytrack=0 gain=3
)");
  auto info2 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info2);
  CHECK(in.pitchbendRange == 12);

  const auto& a = regionOf(in, "a.wav");
  CHECK(a.sampleAttenuation == Catch::Approx(std::pow(10., -6. / 20.) * 0.5));
  CHECK(a.pan == -64);
  CHECK(a.pitchOffset == Catch::Approx(1.5));
  CHECK(a.pitchTrack);
  CHECK(a.keyScale == Catch::Approx(0.5));
  CHECK(a.randomPitch == Catch::Approx(0.2));
  CHECK(!a.eg1DbSlope);
  CHECK(a.eg1Delay == Catch::Approx(0.05));
  CHECK(a.eg1Attack == Catch::Approx(0.1));
  CHECK(a.eg1Hold == Catch::Approx(0.2));
  CHECK(a.eg1Decay == Catch::Approx(0.3));
  CHECK(a.eg1Sustain == Catch::Approx(0.4));
  CHECK(a.eg1Release == Catch::Approx(0.4));
  CHECK(a.eg1PreAttack == Catch::Approx(0.1));

  // gain is sfizz's alias of volume
  const auto& b = regionOf(in, "b.wav");
  CHECK(!b.pitchTrack);
  CHECK(b.sampleAttenuation == Catch::Approx(std::pow(10., -9. / 20.) * 0.5));
}

TEST_CASE("sfz: velocity response", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"a.wav", "b.wav", "c.wav", "d.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<region> sample=a.wav
<region> sample=b.wav amp_veltrack=0
<region> sample=c.wav amp_velcurve_64=1
<region> sample=d.wav amp_veltrack=50
)");
  auto info3 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info3);
  const auto table = [&](const char* n) {
    const auto& r = regionOf(in, n);
    REQUIRE(r.velGainTable);
    return *r.velGainTable;
  };
  // Velocity squared by default
  CHECK(table("a.wav")[127] == Catch::Approx(1.f));
  CHECK(table("a.wav")[64] == Catch::Approx((64.f / 127.f) * (64.f / 127.f)));
  // No velocity tracking
  CHECK(table("b.wav")[1] == Catch::Approx(1.f));
  // Curve points, linear in between
  CHECK(table("c.wav")[64] == Catch::Approx(1.f));
  CHECK(table("c.wav")[32] == Catch::Approx(0.5f));
  CHECK(table("c.wav")[100] == Catch::Approx(1.f));
  // Half the tracking: half the way from 1 to the curve
  CHECK(table("d.wav")[0] == Catch::Approx(0.5f));
  // The same response is one shared table
  CHECK(regionOf(in, "a.wav").velGainTable.get() != regionOf(in, "b.wav").velGainTable.get());
}

TEST_CASE("sfz: filter opcodes", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"a.wav", "b.wav", "c.wav", "d.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<region> sample=a.wav cutoff=1000 resonance=6 fil_keytrack=100 fil_keycenter=48 fil_veltrack=1200
<region> sample=b.wav fil_type=hpf_2p cutoff=200
<region> sample=c.wav fil_type=lpf_2p
<region> sample=d.wav fil_type=pkf_2p cutoff=500
)");
  auto info4 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info4);
  const auto& a = regionOf(in, "a.wav");
  CHECK(a.vcfEnabled);
  CHECK(a.vcfType == SamplerParams::FilterLowpass);
  CHECK(a.vcfCutoffHz == Catch::Approx(1000.f));
  CHECK(a.vcfQCb == Catch::Approx(60.f));
  CHECK(a.vcfKeytrackCents == Catch::Approx(100.f));
  CHECK(a.vcfKeycenter == 48);
  CHECK(a.vcfVeltrackCents == Catch::Approx(1200.f));
  CHECK(regionOf(in, "b.wav").vcfType == SamplerParams::FilterHighpass);
  // A type without a cutoff, and filters not modelled, are no filter
  CHECK(!regionOf(in, "c.wav").vcfEnabled);
  CHECK(!regionOf(in, "d.wav").vcfEnabled);
}

TEST_CASE("sfz: triggers, groups and alternatives", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n :
      {"rel.wav", "rt.wav", "open.wav", "closed.wav", "rr1.wav", "rr2.wav", "rnd1.wav",
       "rnd2.wav", "cc.wav", "sil.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<region> sample=rel.wav trigger=release rt_decay=6
<region> sample=rt.wav trigger=release_key
<region> sample=open.wav group=1 off_by=2 off_mode=normal ampeg_release=0.2 key=42
<region> sample=closed.wav group=2 key=42
<group> seq_length=2 key=50
<region> sample=rr1.wav seq_position=1
<region> sample=rr2.wav seq_position=2
<group> key=52
<region> sample=rnd1.wav hirand=0.5
<region> sample=rnd2.wav lorand=0.5
<region> sample=cc.wav on_locc64=64 on_hicc64=127
<region> sample=*silence
)");
  auto info5 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info5);
  // CC-triggered and generator regions are not played
  CHECK(regionsOf(in, "cc.wav").empty());
  CHECK(in.regions.size() == 8);

  CHECK(regionOf(in, "rel.wav").releaseTrigger);
  CHECK(regionOf(in, "rel.wav").releaseTriggerDecayDb == Catch::Approx(6.));
  CHECK(regionOf(in, "rt.wav").releaseTrigger);

  // group 2 cuts what is off_by=2, nothing cuts group 2
  const auto& open = regionOf(in, "open.wav");
  const auto& closed = regionOf(in, "closed.wav");
  CHECK(closed.chokeGroup >= 0);
  CHECK(open.chokedBy == closed.chokeGroup);
  CHECK(closed.chokedBy == GigRegion::kNeverChoked);
  CHECK(open.chokeGroup < 0); // no region is off_by=1
  CHECK(open.chokeFade == Catch::Approx(0.2f));
  CHECK(closed.chokeFade == Catch::Approx(0.006f));

  const auto& rr1 = regionOf(in, "rr1.wav");
  const auto& rr2 = regionOf(in, "rr2.wav");
  CHECK(rr1.selectionAlgo == 1);
  CHECK(rr1.rrIndex == 1);
  CHECK(rr2.rrIndex == 2);
  CHECK(rr1.altFamily == rr2.altFamily);
  CHECK(regionOf(in, "rnd1.wav").selectionAlgo == 2);
  CHECK(regionOf(in, "rnd1.wav").rrIndex < regionOf(in, "rnd2.wav").rrIndex);
  CHECK(regionOf(in, "rnd1.wav").altFamily != rr1.altFamily);
}

TEST_CASE("sfz: keyswitches, controllers and crossfades", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"ks1.wav", "ks2.wav", "lo.wav", "hi.wav", "xf.wav", "xv.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<control> set_cc1=100 set_hdcc7=0.5
<global> sw_lokey=24 sw_hikey=26 sw_default=25
<master> sw_last=24
<region> sample=ks1.wav
<master> sw_lolast=25 sw_hilast=26
<region> sample=ks2.wav
<global>
<region> sample=lo.wav hicc1=63 key=60
<region> sample=hi.wav locc1=64 key=60 lohdcc2=0.5
<region> sample=xf.wav xfin_locc10=0 xfin_hicc10=64 xfout_locc10=100 xfout_hicc10=127
<region> sample=xv.wav xfin_lovel=20 xfin_hivel=60
)");
  auto info6 = parse(dir.filePath("inst.sfz"));
  const auto& in = instrumentOf(info6);
  CHECK(in.keyswitches.count() == 3);
  CHECK(in.keyswitches.test(24));
  CHECK(in.keyswitches.test(26));
  CHECK(in.defaultKeyswitch == 25);
  CHECK(regionOf(in, "ks1.wav").swLow == 24);
  CHECK(regionOf(in, "ks1.wav").swHigh == 24);
  CHECK(regionOf(in, "ks2.wav").swLow == 25);
  CHECK(regionOf(in, "ks2.wav").swHigh == 26);
  CHECK(regionOf(in, "lo.wav").swLow == -1);

  std::map<int, int> defaults(in.ccDefaults.begin(), in.ccDefaults.end());
  CHECK(defaults[1] == 100);
  CHECK(defaults[7] == 64);

  const auto& lo = regionOf(in, "lo.wav");
  REQUIRE(lo.ccConditions.size() == 1);
  CHECK(lo.ccConditions[0].cc == 1);
  CHECK(lo.ccConditions[0].low == 0);
  CHECK(lo.ccConditions[0].high == 63);
  const auto& hi = regionOf(in, "hi.wav");
  REQUIRE(hi.ccConditions.size() == 2);

  const auto& xf = regionOf(in, "xf.wav");
  CHECK(xf.xfadeSource == 10);
  CHECK(xf.xfadeInStart == 0);
  CHECK(xf.xfadeInEnd == 64);
  CHECK(xf.xfadeOutStart == 100);
  CHECK(xf.xfadeOutEnd == 127);
  const auto& xv = regionOf(in, "xv.wav");
  CHECK(xv.xfadeSource == -2);
  CHECK(xv.xfadeInStart == 20);
  CHECK(xv.xfadeInEnd == 60);
}

TEST_CASE("sfz: banks of programs are instruments", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"piano.wav", "bass.wav", "all.wav"})
    writeWav(dir.filePath(n), 48000, 1000);
  writeText(dir.filePath("gm.sfz"), R"(
<region> sample=all.wav key=10
<master> loprog=0 hiprog=0 master_label=Piano
<region> sample=piano.wav
<master> loprog=33 hiprog=33
<region> sample=bass.wav
)");
  const auto path = dir.filePath("gm.sfz");
  CHECK(listInstruments(path) == std::vector<std::string>{"Piano", "Program 34"});

  auto bass = loadGigFileMetadata(path, 1);
  REQUIRE(bass);
  REQUIRE(bass->instruments.size() == 2);
  CHECK(bass->selectedInstrument == 1);
  const auto& in = bass->instruments[1];
  CHECK(in.regions.size() == 2);
  CHECK(regionsOf(in, "piano.wav").empty());
  CHECK(regionsOf(in, "all.wav").size() == 1);

  auto full = loadGigFileSamples(bass, int(rate), nullptr);
  REQUIRE(full);
  for(const auto& r : full->instruments[1].regions)
    CHECK(r.sample.data);
}

TEST_CASE("sfz: malformed banks", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("a.wav"), 48000, 1000);
  SECTION("not a file")
  {
    CHECK(!parseSfz(dir.filePath("nope.sfz")).info);
  }
  SECTION("garbage")
  {
    writeText(dir.filePath("g.sfz"), "\x01\x02<<<>>>= =\n<region\nsample=");
    CHECK(!parseSfz(dir.filePath("g.sfz")).info);
  }
  SECTION("include loop")
  {
    writeText(dir.filePath("x.sfz"), "#include \"y.sfz\"\n<region> sample=a.wav\n");
    writeText(dir.filePath("y.sfz"), "#include \"x.sfz\"\n");
    auto res = parseSfz(dir.filePath("x.sfz"));
    REQUIRE(res.info);
    CHECK(res.info->instruments[0].regions.size() == 1);
  }
  SECTION("huge key offsets")
  {
    writeText(dir.filePath("o.sfz"), R"(
<control> octave_offset=-2147483648 note_offset=99999999999
<region> sample=a.wav key=60
)");
    // Clamped offsets push the key off the keyboard: nothing to play, no UB
    (void)parseSfz(dir.filePath("o.sfz"));
  }
  SECTION("defines that expand forever")
  {
    // A library scan must not hang on these
    writeText(dir.filePath("d.sfz"), R"(
#define $a $a
#define $b $b$b
<region> sample=a.wav key=$a
<region> sample=a.wav key=$b
<region> sample=a.wav key=60
)");
    auto res = parseSfz(dir.filePath("d.sfz"));
    REQUIRE(res.info);
    CHECK(res.info->instruments[0].regions.size() >= 1);
  }
  SECTION("empty and inverted ranges")
  {
    writeText(dir.filePath("r.sfz"), R"(
<region> sample=a.wav lokey=70 hikey=60
<region> sample=a.wav lovel=100 hivel=10
<region> sample=a.wav hikey=-1
<region> sample=a.wav end=-1
<region> sample=a.wav lorand=0.5 hirand=0.5
)");
    CHECK(!parseSfz(dir.filePath("r.sfz")).info);
  }
  SECTION("out of range values are clamped")
  {
    writeText(dir.filePath("c.sfz"), R"(
<region> sample=a.wav volume=1000 ampeg_release=1e30 pitch_keycenter=300 tune=1e9 pan=500
  ampeg_delay=1e30 ampeg_hold=1e30 pitcheg_depth=1e30 pitcheg_delay=1e30 pitch_keytrack=1e9
  pitchlfo_depth=1e30 pitchlfo_freq=1e30 pitchlfo_delay=1e30 cutoff=1e30 resonance=1e30
)");
    auto info7 = parse(dir.filePath("c.sfz"));
  const auto& in = instrumentOf(info7);
    const auto& r = in.regions[0];
    CHECK(std::isfinite(r.sampleAttenuation));
    CHECK(r.sampleAttenuation <= 8.);
    CHECK(r.eg1Release <= 60.);
    CHECK(r.sample.midiUnityNote <= 127);
    CHECK(std::abs(r.pitchOffset) <= 60.);
    CHECK(r.pan == 63);
    CHECK(r.eg1Delay <= 60.);
    CHECK(r.eg1Hold <= 60.);
    CHECK(r.eg2Delay <= 120.f);
    CHECK(r.vibLfoDelay <= 120.f);
    CHECK(r.vibLfoFreq <= 100.f);
    CHECK(std::abs(r.keyScale) <= 12.);
    CHECK(r.vcfCutoffHz <= 22000.f);
  }
}

/////////////////////////////
// Sample files
/////////////////////////////

TEST_CASE("sfz: loops, ends and offsets from the bank and the file", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  // 24 kHz files decoded at 48 kHz: every frame position doubles
  writeWav(dir.filePath("looped.wav"), 24000, 2000, WavLoop{100, 199}, 64);
  writeWav(dir.filePath("plain.wav"), 24000, 2000);
  writeText(dir.filePath("inst.sfz"), R"(
<region> sample=looped.wav key=60
<region> sample=looped.wav key=61 loop_mode=no_loop
<region> sample=looped.wav key=62 loop_start=300 loop_end=399
<region> sample=looped.wav key=63 loop_mode=loop_sustain
<region> sample=looped.wav key=64 pitch_keycenter=sample
<region> sample=plain.wav key=65
<region> sample=plain.wav key=66 loop_mode=loop_continuous
<region> sample=plain.wav key=67 loop_mode=loop_continuous loop_start=10 loop_end=19
<region> sample=plain.wav key=68 offset=500 end=1499
<region> sample=plain.wav key=69 loop_mode=one_shot
)");
  auto info = loadFull(dir.filePath("inst.sfz"));
  const auto& in = info->instruments[0];
  REQUIRE(in.regions.size() == 10);
  const auto at = [&](int key) -> const GigRegion& {
    for(const auto& r : in.regions)
      if(r.keyLow == key)
        return r;
    FAIL("no region on key " << key);
    return in.regions[0];
  };
  for(const auto& r : in.regions)
  {
    REQUIRE(r.sample.data);
    CHECK((*r.sample.data)[0].size() == 4000);
    CHECK(r.sample.sampleRate == 48000);
  }

  // No loop mode: the file's own loop, end inclusive
  CHECK(at(60).sample.hasLoop);
  CHECK(at(60).sample.loopStart == 200);
  CHECK(at(60).sample.loopEnd == 400);
  CHECK(!at(60).sample.loopUntilRelease);
  CHECK(!at(61).sample.hasLoop);
  // The bank's points win over the file's
  CHECK(at(62).sample.hasLoop);
  CHECK(at(62).sample.loopStart == 600);
  CHECK(at(62).sample.loopEnd == 800);
  CHECK(at(63).sample.hasLoop);
  CHECK(at(63).sample.loopUntilRelease);
  // The root key from the smpl chunk, only when asked for
  CHECK(at(60).sample.midiUnityNote == 60);
  CHECK(at(64).sample.midiUnityNote == 64);

  CHECK(!at(65).sample.hasLoop);
  // A loop mode without points: the whole sample
  CHECK(at(66).sample.hasLoop);
  CHECK(at(66).sample.loopStart == 0);
  CHECK(at(66).sample.loopEnd == 4000);
  CHECK(at(67).sample.loopStart == 20);
  CHECK(at(67).sample.loopEnd == 40);
  CHECK(at(68).sampleStartOffset == 1000);
  CHECK(at(68).sampleEndOffset == 4000 - 3000);
  CHECK(at(69).oneShot);
  CHECK(!at(69).sample.hasLoop);
}

TEST_CASE("sfz: samples shared between regions are decoded once", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("a.wav"), 48000, 1000);
  writeText(dir.filePath("inst.sfz"), R"(
<region> sample=a.wav key=60
<region> sample=a.wav key=61
<region> sample=A.WAV key=62
)");
  clearLoaderCaches();
  const auto before = loaderCacheStats();
  auto info = loadFull(dir.filePath("inst.sfz"));
  const auto after = loaderCacheStats();
  CHECK(after.audioDecodes - before.audioDecodes == 1);
  const auto& rs = info->instruments[0].regions;
  REQUIRE(rs.size() == 3);
  CHECK(rs[0].sample.data == rs[1].sample.data);
  CHECK(rs[0].sample.data == rs[2].sample.data);
}

/////////////////////////////
// Playback
/////////////////////////////

TEST_CASE("sfz: keyswitches select the articulation", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"sus.wav", "stac.wav", "free.wav"})
    writeWav(dir.filePath(n), 48000, 48000);
  writeText(dir.filePath("inst.sfz"), R"(
<global> sw_default=36 loop_mode=one_shot
<group> sw_last=36
<region> sample=sus.wav lokey=48 hikey=72
<group> sw_last=37
<region> sample=stac.wav lokey=48 hikey=72
<group>
<region> sample=free.wav key=80
)");
  Rig rig{loadFull(dir.filePath("inst.sfz"))};

  rig.on(60);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"sus.wav"});
  rig.stopAll();

  // The keyswitch itself plays nothing (no region on it)
  rig.on(37);
  rig.tick();
  CHECK(rig.sounding().empty());
  rig.on(60);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"stac.wav"});
  rig.stopAll();

  // Regions without a keyswitch play whatever the articulation
  rig.on(80);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"free.wav"});
  rig.stopAll();

  // Loading again starts from the default articulation
  rig.node->reload(loadFull(dir.filePath("inst.sfz")), rate);
  rig.on(60);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"sus.wav"});
}

TEST_CASE("sfz: controller conditions and defaults", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"soft.wav", "hard.wav"})
    writeWav(dir.filePath(n), 48000, 48000);
  writeText(dir.filePath("inst.sfz"), R"(
<control> set_cc70=100
<global> loop_mode=one_shot key=60
<region> sample=soft.wav hicc70=63
<region> sample=hard.wav locc70=64
)");
  Rig rig{loadFull(dir.filePath("inst.sfz"))};

  rig.on(60);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"hard.wav"});
  rig.stopAll();

  rig.cc(70, 10);
  rig.on(60);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"soft.wav"});
  rig.stopAll();

  // Per channel: another channel still has the default
  rig.midi(libremidi::from_midi1::note_on(3, 60, 100));
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"hard.wav"});
}

TEST_CASE("sfz: off_by cuts other groups", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"open.wav", "closed.wav", "pedal.wav"})
    writeWav(dir.filePath(n), 48000, 48000);
  writeText(dir.filePath("inst.sfz"), R"(
<global> loop_mode=one_shot
<region> sample=open.wav key=46 group=1 off_by=2
<region> sample=closed.wav key=42 group=2
<region> sample=pedal.wav key=44 group=3 off_by=3
)");
  Rig rig{loadFull(dir.filePath("inst.sfz"))};

  // An open hat struck twice rings twice: group 1 cuts nothing
  rig.on(46);
  rig.tick();
  rig.on(46);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"open.wav", "open.wav"});

  // The closed hat cuts both, and is not cut itself
  rig.on(42);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"closed.wav"});
  rig.on(42);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"closed.wav", "closed.wav"});
  rig.stopAll();

  // group=N off_by=N: a new strike cuts the previous one
  rig.on(44);
  rig.tick();
  rig.on(44);
  rig.tick();
  CHECK(rig.sounding() == std::multiset<std::string>{"pedal.wav"});
}

TEST_CASE("sfz: layered groups pick their own alternatives in step", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  for(auto n : {"a1.wav", "a2.wav", "a3.wav", "b1.wav", "b2.wav", "b3.wav", "r1.wav", "r2.wav"})
    writeWav(dir.filePath(n), 48000, 48000);
  writeText(dir.filePath("inst.sfz"), R"(
<global> key=60 loop_mode=one_shot
<group> seq_length=3
<region> sample=a1.wav seq_position=1
<region> sample=a2.wav seq_position=2
<region> sample=a3.wav seq_position=3
<group> seq_length=3
<region> sample=b3.wav seq_position=3
<region> sample=b1.wav seq_position=1
<region> sample=b2.wav seq_position=2
<group> trigger=release
<region> sample=r1.wav hirand=0.5
<region> sample=r2.wav lorand=0.5
)");
  Rig rig{loadFull(dir.filePath("inst.sfz"))};

  // Both groups cycle, in step
  for(int i = 0; i < 6; i++)
  {
    rig.on(60);
    rig.tick();
    const auto n = QString::number(i % 3 + 1);
    CHECK(
        rig.sounding()
        == std::multiset<std::string>{
            QString("a" + n + ".wav").toStdString(),
            QString("b" + n + ".wav").toStdString()});
    rig.stopAll();
    rig.off(60);
    rig.tick();
    // One release sample of the two, at random
    const auto rel = rig.voices();
    REQUIRE(rel.size() == 1);
    CHECK(rel[0]->region->releaseTrigger);
    rig.stopAll();
  }

  std::set<std::string> releases;
  for(int i = 0; i < 40; i++)
  {
    rig.on(60);
    rig.tick();
    rig.stopAll();
    rig.off(60);
    rig.tick();
    const auto rel = rig.voices();
    REQUIRE(rel.size() == 1);
    releases.insert(
        QFileInfo(QString::fromStdString(rel[0]->region->sample.sourceFile))
            .fileName()
            .toStdString());
    rig.stopAll();
  }
  CHECK(releases == std::set<std::string>{"r1.wav", "r2.wav"});
}

TEST_CASE("sfz: release samples fade with the length of the note (rt_decay)", "[deuterium][sfz]")
{
  QTemporaryDir dir;
  writeWav(dir.filePath("note.wav"), 48000, 96000);
  writeWav(dir.filePath("rel.wav"), 48000, 48000);
  writeText(dir.filePath("inst.sfz"), R"(
<global> key=60
<region> sample=note.wav
<region> sample=rel.wav trigger=release rt_decay=20
)");
  Rig rig{loadFull(dir.filePath("inst.sfz"))};
  const auto releaseGain = [&](int heldTicks) {
    rig.on(60);
    for(int i = 0; i < heldTicks; i++)
      rig.tick();
    rig.off(60);
    rig.tick();
    double g = 0.;
    for(const auto* v : rig.voices())
      if(v->region->releaseTrigger)
        g = v->gain;
    rig.stopAll();
    return g;
  };
  const double shortGain = releaseGain(1);
  const double longGain = releaseGain(51); // ~0.5 s longer: -10 dB
  REQUIRE(shortGain > 0.);
  REQUIRE(longGain > 0.);
  CHECK(20. * std::log10(longGain / shortGain) == Catch::Approx(-10.).margin(0.5));
}

/////////////////////////////
// The SFZ instruments of the score packages
/////////////////////////////

namespace
{
QString packagesDir()
{
  return QDir::homePath() + "/Documents/ossia/score/packages/sf2";
}
std::shared_ptr<GigFileInfo> packaged(const char* rel)
{
  const auto path = packagesDir() + "/" + rel;
  if(!QFileInfo::exists(path))
    return {};
  auto res = parseSfz(path);
  // Every region of a complete library finds its sample
  CHECK(res.missingSamples == 0);
  return res.info;
}
}

TEST_CASE("sfz: packaged instruments", "[deuterium][sfz][packages]")
{
  if(!QFileInfo::exists(packagesDir()))
    SKIP("the score packages are not installed");

  SECTION("Emilyguitar: random alternatives per key")
  {
    auto info = packaged("Emilyguitar/emily_basic.sfz");
    if(!info)
      SKIP("Emilyguitar is not installed");
    const auto& in = info->instruments[0];
    CHECK(in.regions.size() > 100);
    // The fingering noises on key 90: five random alternatives
    int noises = 0;
    for(const auto& r : in.regions)
      if(r.keyLow == 90 && r.keyHigh == 90 && !r.releaseTrigger)
      {
        noises++;
        CHECK(r.selectionAlgo == 2);
        CHECK(in.pitchbendRange == 12);
      }
    CHECK(noises == 5);
  }

  SECTION("Karoryfer keyswitches and controls")
  {
    auto info = packaged("Karoryfer_Black_And_Green_Guitars_1000/Programs/01-green_keyswitch.sfz");
    if(!info)
      SKIP("Black And Green Guitars is not installed");
    const auto& in = info->instruments[0];
    CHECK(in.keyswitches.test(36));
    CHECK(in.keyswitches.test(37));
    CHECK(in.keyswitches.test(38));
    CHECK(in.defaultKeyswitch == 36);
    std::map<int, int> defaults(in.ccDefaults.begin(), in.ccDefaults.end());
    CHECK(defaults[27] == 31);

    // Each articulation, round robins alternating within it
    std::set<std::pair<int, int>> articulations;
    int rr = 0;
    for(const auto& r : in.regions)
    {
      if(r.swLow >= 0)
        articulations.insert({r.swLow, r.swHigh});
      if(r.selectionAlgo == 1)
        rr++;
    }
    CHECK(articulations.size() == 3);
    CHECK(rr > 0);

    // Loads, and every articulation plays something on an E3
    auto full = loadGigFileSamples(info, int(rate), nullptr);
    REQUIRE(full);
    Rig rig{full};
    for(int ks : {36, 37, 38})
    {
      rig.on(ks);
      rig.tick();
      rig.stopAll();
      rig.on(52);
      rig.tick();
      CHECK(!rig.sounding().empty());
      rig.stopAll();
      rig.off(52);
      rig.off(ks);
      rig.tick();
      rig.stopAll();
    }
  }

  SECTION("Shinyguitar: electric / acoustic blend and voices")
  {
    auto info = packaged("Shinyguitar/Programs/main.sfz");
    if(!info)
      SKIP("Shinyguitar is not installed");
    const auto& in = info->instruments[0];
    std::map<int, int> defaults(in.ccDefaults.begin(), in.ccDefaults.end());
    CHECK(defaults[100] == 0);
    int blend = 0, voices = 0;
    for(const auto& r : in.regions)
    {
      if(r.xfadeSource == 100)
        blend++;
      for(const auto& c : r.ccConditions)
        if(c.cc == 107)
          voices++;
    }
    CHECK(blend > 0);
    CHECK(voices > 0);

    // At the default blend (CC 100 = 0) only the electric guitar plays,
    // and at the default voice count (CC 107 = 0) one voice of it
    auto full = loadGigFileSamples(info, int(rate), nullptr);
    REQUIRE(full);
    Rig rig{full};
    rig.on(52, 64);
    rig.tick();
    const auto s = rig.voices();
    REQUIRE(!s.empty());
    for(const auto* v : s)
    {
      const auto file = QString::fromStdString(v->region->sample.sourceFile);
      CHECK(!file.contains("/acoustic/"));
    }
  }
}
