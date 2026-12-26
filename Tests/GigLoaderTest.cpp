// Unit tests for the Deuterium sample-file loader (GIG / DLS / SF2).
// Fixture files are generated on the fly: .gig and .dls through libgig's
// file-creation API, .sf2 as a hand-written minimal SoundFont.
#include <Deuterium/GigSampler/GigLoader.hpp>
#include <Deuterium/GigSampler/SamplerEngine.hpp>

#include <DLS.h>
#include <gig.h>

#include <QFile>
#include <QTemporaryDir>
#include "TestHelpers.hpp"

#include <atomic>
#include <cstdint>
#include <set>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

using namespace Deuterium::Gig;

namespace
{
static constexpr int FRAMES = 400;
static constexpr int RATE = 44100;

std::vector<int16_t> rampData()
{
  std::vector<int16_t> data(FRAMES);
  for(int i = 0; i < FRAMES; i++)
    data[i] = int16_t(i * 16);
  return data;
}

// Creates a mono 16-bit gig file with `instruments` instruments of one
// region each (named TestInstrument, TestInstrument2, ...).
// velocityLimits: if non-empty, adds a 2-zone velocity dimension with the
//                 given per-zone upper limits to the first instrument.
// loopEnd: if > 0, defines a forward loop [loopStart, loopEnd] on the sample.
QString makeGigFile(
    const QString& path, std::vector<int> velocityLimits = {},
    uint32_t loopStart = 0, uint32_t loopEnd = 0, int instruments = 1,
    uint32_t sampleRate = RATE)
{
  gig::File f;
  f.pInfo->Name = "TestBank";

  auto data = rampData();

  gig::Sample* smp = f.AddSample();
  smp->pInfo->Name = "TestSample";
  smp->Channels = 1;
  smp->BitDepth = 16;
  smp->FrameSize = 2;
  smp->SamplesPerSecond = sampleRate;
  smp->MIDIUnityNote = 60;
  if(loopEnd > 0)
  {
    smp->Loops = 1;
    smp->LoopType = gig::loop_type_normal;
    smp->LoopStart = loopStart;
    smp->LoopEnd = loopEnd;
    smp->LoopSize = loopEnd - loopStart;
  }
  smp->Resize(FRAMES);

  for(int i = 0; i < instruments; i++)
  {
    gig::Instrument* ins = f.AddInstrument();
    ins->pInfo->Name
        = i == 0 ? std::string("TestInstrument")
                 : std::string("TestInstrument") + std::to_string(i + 1);

    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(36 + i, 48 + i);
    rgn->SetSample(smp);
    rgn->pDimensionRegions[0]->pSample = smp;

    if(i == 0 && !velocityLimits.empty())
    {
      gig::dimension_def_t def{};
      def.dimension = gig::dimension_velocity;
      def.bits = 1;
      def.zones = 2;
      rgn->AddDimension(&def);

      for(uint32_t z = 0; z < rgn->DimensionRegions; z++)
      {
        auto* dr = rgn->pDimensionRegions[z];
        dr->pSample = smp;
        if(z < velocityLimits.size())
        {
          dr->DimensionUpperLimits[0] = velocityLimits[z];
          dr->VelocityUpperLimit = velocityLimits[z];
        }
      }
    }

    // gig players take the loop from each dimension region's wsmp chunk
    if(loopEnd > 0)
    {
      for(uint32_t z = 0; z < rgn->DimensionRegions; z++)
      {
        DLS::sample_loop_t loop{};
        loop.Size = sizeof(DLS::sample_loop_t);
        loop.LoopType = 0;
        loop.LoopStart = loopStart;
        loop.LoopLength = loopEnd - loopStart + 1;
        rgn->pDimensionRegions[z]->AddSampleLoop(&loop);
      }
    }
  }

  f.Save(path.toStdString());

  // Sample data can only be written once the chunks exist on disk
  smp->SetPos(0);
  smp->Write(data.data(), FRAMES);

  return path;
}

// A gig with one instrument whose regions each carry their own sample, so a
// single load has `samples` independent raw buffers to convert. Sample n is
// filled with a distinct waveform, so a converted buffer landing on the
// wrong region is visible.
QString makeMultiSampleGigFile(
    const QString& path, int samples, int frames, uint32_t sampleRate = RATE)
{
  gig::File f;
  f.pInfo->Name = "MultiBank";

  gig::Instrument* ins = f.AddInstrument();
  ins->pInfo->Name = "Multi";

  std::vector<gig::Sample*> smps;
  for(int s = 0; s < samples; s++)
  {
    gig::Sample* smp = f.AddSample();
    smp->pInfo->Name = "S" + std::to_string(s);
    smp->Channels = 1;
    smp->BitDepth = 16;
    smp->FrameSize = 2;
    smp->SamplesPerSecond = sampleRate;
    smp->MIDIUnityNote = 60;
    smp->Resize(frames);
    smps.push_back(smp);

    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(s, s);
    rgn->SetSample(smp);
    rgn->pDimensionRegions[0]->pSample = smp;
  }

  f.Save(path.toStdString());

  for(int s = 0; s < samples; s++)
  {
    std::vector<int16_t> data(frames);
    for(int i = 0; i < frames; i++)
      data[i] = int16_t((i * 37 + s * 911) % 30000 - 15000);
    smps[s]->SetPos(0);
    smps[s]->Write(data.data(), frames);
  }

  return path;
}

// Creates a mono 16-bit DLS file with one instrument and one region.
QString makeDlsFile(
    const QString& path, const std::string& instrumentName = "TestDlsInstrument",
    uint32_t program = 0)
{
  DLS::File f;
  f.pInfo->Name = "TestDlsBank";

  auto data = rampData();

  DLS::Sample* smp = f.AddSample();
  smp->pInfo->Name = "TestSample";
  smp->FormatTag = DLS_WAVE_FORMAT_PCM;
  smp->Channels = 1;
  smp->BitDepth = 16;
  smp->BlockAlign = 2;
  smp->FrameSize = 2;
  smp->SamplesPerSecond = RATE;
  smp->AverageBytesPerSecond = RATE * 2;
  smp->Resize(FRAMES);

  DLS::Instrument* ins = f.AddInstrument();
  ins->pInfo->Name = instrumentName;
  ins->MIDIProgram = program;

  DLS::Region* rgn = ins->AddRegion();
  rgn->SetKeyRange(40, 52);
  rgn->VelocityRange = {20, 100};
  rgn->UnityNote = 62;
  rgn->SetSample(smp);

  DLS::sample_loop_t loop{};
  loop.Size = sizeof(DLS::sample_loop_t);
  loop.LoopType = 0;
  loop.LoopStart = 10;
  loop.LoopLength = 50;
  rgn->AddSampleLoop(&loop);

  f.Save(path.toStdString());

  smp->SetPos(0);
  smp->Write(data.data(), FRAMES);

  return path;
}

// Minimal SoundFont 2 writer: one preset -> one instrument -> one mono
// 16-bit sample; libgig has no sf2 creation API so the chunks are written
// by hand.
namespace sf2writer
{
void u8(QByteArray& b, uint8_t v)
{
  b.append(char(v));
}
void u16(QByteArray& b, uint16_t v)
{
  b.append(char(v & 0xFF));
  b.append(char(v >> 8));
}
void u32(QByteArray& b, uint32_t v)
{
  u16(b, v & 0xFFFF);
  u16(b, v >> 16);
}
void fourcc(QByteArray& b, const char* f)
{
  b.append(f, 4);
}
void name20(QByteArray& b, const char* n)
{
  char buf[20]{};
  qstrncpy(buf, n, sizeof(buf));
  b.append(buf, 20);
}
QByteArray chunk(const char* id, const QByteArray& payload)
{
  QByteArray b;
  fourcc(b, id);
  u32(b, payload.size());
  b.append(payload);
  if(payload.size() % 2)
    u8(b, 0);
  return b;
}
QByteArray list(const char* type, const QByteArray& contents)
{
  QByteArray payload;
  fourcc(payload, type);
  payload.append(contents);
  return chunk("LIST", payload);
}

// SF2 generator opcodes
enum
{
  gen_instrument = 41,
  gen_keyRange = 43,
  gen_velRange = 44,
  gen_sampleID = 53,
  gen_sampleModes = 54
};

void gen(QByteArray& b, uint16_t op, uint16_t amount)
{
  u16(b, op);
  u16(b, amount);
}
void genRange(QByteArray& b, uint16_t op, uint8_t lo, uint8_t hi)
{
  u16(b, op);
  u8(b, lo);
  u8(b, hi);
}
}

// Writes a mono 16-bit PCM WAV with the ramp data
void writeWavFile(const QString& path, std::vector<int16_t> data = rampData())
{
  using namespace sf2writer;

  QByteArray fmt;
  u16(fmt, 1); // PCM
  u16(fmt, 1); // mono
  u32(fmt, RATE);
  u32(fmt, RATE * 2);
  u16(fmt, 2);  // block align
  u16(fmt, 16); // bits

  QByteArray smp;
  for(int16_t s : data)
    u16(smp, uint16_t(s));

  QByteArray contents = chunk("fmt ", fmt) + chunk("data", smp);
  QByteArray file;
  fourcc(file, "RIFF");
  u32(file, contents.size() + 4);
  fourcc(file, "WAVE");
  file.append(contents);

  QFile out(path);
  out.open(QIODevice::WriteOnly);
  out.write(file);
  out.close();
}

// Creates a Hydrogen drumkit folder: drumkit.xml + wav layers.
// One modern-format instrument with two velocity layers, one oldest-format
// instrument with a bare filename.
QString makeHydrogenKit(const QString& dirPath)
{
  QDir{}.mkpath(dirPath);
  writeWavFile(dirPath + "/kick_soft.wav");
  writeWavFile(dirPath + "/kick_hard.wav");
  writeWavFile(dirPath + "/snare.wav");

  const char* xml = R"_(<?xml version="1.0" encoding="UTF-8"?>
<drumkit_info>
  <name>TestKit</name>
  <author>tests</author>
  <info></info>
  <license>CC0</license>
  <instrumentList>
    <instrument>
      <id>0</id>
      <name>Kick</name>
      <midiOutNote>36</midiOutNote>
      <volume>0.8</volume>
      <isMuted>false</isMuted>
      <pan_L>1.0</pan_L>
      <pan_R>1.0</pan_R>
      <randomPitchFactor>0.1</randomPitchFactor>
      <applyVelocity>true</applyVelocity>
      <muteGroup>1</muteGroup>
      <sampleSelectionAlgo>ROUND_ROBIN</sampleSelectionAlgo>
      <filterActive>true</filterActive>
      <filterCutoff>0.5</filterCutoff>
      <filterResonance>0.2</filterResonance>
      <Attack>0</Attack>
      <Decay>44100</Decay>
      <Sustain>1</Sustain>
      <Release>1000</Release>
      <instrumentComponent>
        <component_id>0</component_id>
        <layer>
          <filename>kick_soft.wav</filename>
          <min>0.0</min>
          <max>0.5</max>
          <gain>1.0</gain>
          <pitch>0.0</pitch>
        </layer>
        <layer>
          <filename>kick_hard.wav</filename>
          <min>0.5</min>
          <max>1.0</max>
          <gain>0.5</gain>
          <pitch>-1.0</pitch>
        </layer>
      </instrumentComponent>
    </instrument>
    <instrument>
      <id>1</id>
      <name>Snare</name>
      <midiOutNote>38</midiOutNote>
      <volume>1.0</volume>
      <isMuted>true</isMuted>
      <pan_L>1.0</pan_L>
      <pan_R>0.5</pan_R>
      <filename>snare.wav</filename>
    </instrument>
  </instrumentList>
</drumkit_info>
)_";

  QFile out(dirPath + "/drumkit.xml");
  out.open(QIODevice::WriteOnly);
  out.write(xml);
  out.close();
  return dirPath + "/drumkit.xml";
}

QString makeSf2File(
    const QString& path, int8_t pitchCorrection = 0,
    std::vector<std::pair<uint16_t, uint16_t>> extraIGens = {})
{
  using namespace sf2writer;
  auto data = rampData();

  // INFO
  QByteArray ifil;
  u16(ifil, 2);
  u16(ifil, 1);
  QByteArray infoList = chunk("ifil", ifil) + chunk("isng", QByteArray("EMU8000", 8))
                        + chunk("INAM", QByteArray("TestSf2Bank", 12));

  // sdta: samples + mandatory >= 46 zero guard points
  QByteArray smpl;
  for(int16_t s : data)
    u16(smpl, uint16_t(s));
  for(int i = 0; i < 46; i++)
    u16(smpl, 0);
  QByteArray sdtaList = chunk("smpl", smpl);

  // pdta
  QByteArray phdr;
  name20(phdr, "TestPreset");
  u16(phdr, 0); // preset number
  u16(phdr, 0); // bank
  u16(phdr, 0); // preset bag index
  u32(phdr, 0);
  u32(phdr, 0);
  u32(phdr, 0);
  name20(phdr, "EOP");
  u16(phdr, 0);
  u16(phdr, 0);
  u16(phdr, 1); // terminal bag index
  u32(phdr, 0);
  u32(phdr, 0);
  u32(phdr, 0);

  QByteArray pbag;
  u16(pbag, 0);
  u16(pbag, 0); // zone 0 -> pgen index 0
  u16(pbag, 2);
  u16(pbag, 0); // terminal

  QByteArray pmod(10, '\0');

  QByteArray pgen;
  genRange(pgen, gen_keyRange, 0, 127);
  gen(pgen, gen_instrument, 0);
  gen(pgen, 0, 0); // terminal

  QByteArray inst;
  name20(inst, "TestInst");
  u16(inst, 0);
  name20(inst, "EOI");
  u16(inst, 1);

  QByteArray ibag;
  u16(ibag, 0);
  u16(ibag, 0);
  u16(ibag, uint16_t(4 + extraIGens.size())); // one past the last igen
  u16(ibag, 0); // terminal

  QByteArray imod(10, '\0');

  QByteArray igen;
  genRange(igen, gen_keyRange, 30, 90);
  genRange(igen, gen_velRange, 10, 100);
  gen(igen, gen_sampleModes, 1); // looping enabled
  // Extra instrument-zone generators; a later gen with the same opcode
  // overrides an earlier one, so these can also replace sampleModes
  for(const auto& [op, amount] : extraIGens)
    gen(igen, op, amount);
  gen(igen, gen_sampleID, 0);
  gen(igen, 0, 0); // terminal

  QByteArray shdr;
  name20(shdr, "TestSample");
  u32(shdr, 0);            // start
  u32(shdr, FRAMES);       // end
  u32(shdr, 10);           // start loop
  u32(shdr, 90);           // end loop
  u32(shdr, RATE);         // sample rate
  u8(shdr, 64);                       // original pitch
  u8(shdr, uint8_t(pitchCorrection)); // pitch correction, signed cents
  u16(shdr, 0);            // sample link
  u16(shdr, 1);            // mono sample
  name20(shdr, "EOS");
  u32(shdr, 0);
  u32(shdr, 0);
  u32(shdr, 0);
  u32(shdr, 0);
  u32(shdr, 0);
  u8(shdr, 0);
  u8(shdr, 0);
  u16(shdr, 0);
  u16(shdr, 0);

  QByteArray pdtaList = chunk("phdr", phdr) + chunk("pbag", pbag) + chunk("pmod", pmod)
                        + chunk("pgen", pgen) + chunk("inst", inst) + chunk("ibag", ibag)
                        + chunk("imod", imod) + chunk("igen", igen) + chunk("shdr", shdr);

  QByteArray contents
      = list("INFO", infoList) + list("sdta", sdtaList) + list("pdta", pdtaList);

  QByteArray file;
  fourcc(file, "RIFF");
  u32(file, contents.size() + 4);
  fourcc(file, "sfbk");
  file.append(contents);

  QFile out(path);
  out.open(QIODevice::WriteOnly);
  out.write(file);
  out.close();
  return path;
}

}

// One temporary directory for the whole run, like the QtTest fixture had.
static QString tmp(const QString& name)
{
static QTemporaryDir dir;
return dir.filePath(name);
}

TEST_CASE("loader: missing_files_return_null", "[deuterium]")
{
  REQUIRE(!loadGigFileMetadata("/nonexistent/dir/foo.gig"));
  REQUIRE(!loadGigFileMetadata("/nonexistent/dir/foo.dls"));
  REQUIRE(!loadGigFileMetadata("/nonexistent/dir/foo.sf2"));
  REQUIRE(!loadGigFileSamples(nullptr, RATE, {}));
}

TEST_CASE("loader: garbage_file_returns_null", "[deuterium]")
{
  const auto path = tmp("garbage.sf2");
  QFile f(path);
  f.open(QIODevice::WriteOnly);
  f.write(QByteArray(512, 'x'));
  f.close();
  REQUIRE(!loadGigFileMetadata(path));

  // A valid file with the wrong extension is recognized by content
  // sniffing (sample banks in the wild frequently carry wrong extensions)
  const auto gigAsSf2 = makeGigFile(tmp("actually_a.gig"));
  QFile::copy(gigAsSf2, tmp("wrongform.sf2"));
  auto sniffed = loadGigFileMetadata(tmp("wrongform.sf2"));
  REQUIRE(sniffed);
  REQUIRE(approxEq(sniffed->instruments.size(), std::size_t(1)));
}

TEST_CASE("loader: gig_metadata", "[deuterium]")
{
  const auto path = makeGigFile(tmp("basic.gig"));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->name, std::string("TestBank")));
  REQUIRE(approxEq(info->instruments.size(), std::size_t(1)));
  REQUIRE(approxEq(info->instruments[0].name, std::string("TestInstrument")));

  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(int(regions[0].keyLow), 36));
  REQUIRE(approxEq(int(regions[0].keyHigh), 48));
  REQUIRE(approxEq(int(regions[0].velLow), 0));
  REQUIRE(approxEq(int(regions[0].velHigh), 127));
  REQUIRE(approxEq(regions[0].sample.midiUnityNote, uint32_t(60)));
  REQUIRE(!regions[0].sample.data); // metadata only
}

// gig tuning lives in the dimension region's wsmp chunk. The sample's smpl
// chunk may disagree (e.g. WS_Guitar.gig), and its FineTune is an unsigned
// fraction of a semitone: read as cents, it clamped to +-1200 and threw
// keys octaves apart.
TEST_CASE("loader: gig_tuning_from_dimension_region", "[deuterium]")
{
  const QString path = tmp("dimrgn_tuning.gig");
  {
    gig::File f;
    f.pInfo->Name = "TestBank";
    auto data = rampData();

    gig::Sample* smp = f.AddSample();
    smp->pInfo->Name = "TestSample";
    smp->Channels = 1;
    smp->BitDepth = 16;
    smp->FrameSize = 2;
    smp->SamplesPerSecond = RATE;
    smp->MIDIUnityNote = 61;
    smp->FineTune = 0xD999999Au; // 85 cents as a semitone fraction
    smp->Resize(FRAMES);

    gig::Instrument* ins = f.AddInstrument();
    ins->pInfo->Name = "TestInstrument";
    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(40, 40);
    rgn->SetSample(smp);
    auto* dr = rgn->pDimensionRegions[0];
    dr->pSample = smp;
    dr->UnityNote = 16;
    dr->FineTune = 15;
    dr->PitchTrack = false;

    f.Save(path.toStdString());
    smp->SetPos(0);
    smp->Write(data.data(), FRAMES);
  }

  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(regions[0].sample.midiUnityNote, uint32_t(16)));
  REQUIRE(approxEq(regions[0].sample.fineTune, 15));
  REQUIRE(!regions[0].pitchTrack);
}

// A stereo gig sample sits in both zones of the sample-channel dimension;
// playing both zones would start it twice (+6 dB, two voices per note)
TEST_CASE("loader: gig_stereo_sample_channel_plays_once", "[deuterium]")
{
  const QString path = tmp("stereo_channels.gig");
  {
    gig::File f;
    f.pInfo->Name = "TestBank";
    std::vector<int16_t> data(FRAMES * 2);
    for(int i = 0; i < FRAMES * 2; i++)
      data[i] = int16_t(i * 8);

    gig::Sample* smp = f.AddSample();
    smp->pInfo->Name = "Stereo";
    smp->Channels = 2;
    smp->BitDepth = 16;
    smp->FrameSize = 4;
    smp->SamplesPerSecond = RATE;
    smp->Resize(FRAMES);

    gig::Instrument* ins = f.AddInstrument();
    ins->pInfo->Name = "TestInstrument";
    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(36, 48);
    rgn->SetSample(smp);
    gig::dimension_def_t def{};
    def.dimension = gig::dimension_samplechannel;
    def.bits = 1;
    def.zones = 2;
    rgn->AddDimension(&def);
    for(uint32_t z = 0; z < rgn->DimensionRegions; z++)
      rgn->pDimensionRegions[z]->pSample = smp;

    f.Save(path.toStdString());
    smp->SetPos(0);
    smp->Write(data.data(), FRAMES);
  }

  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  // The file's velocity response comes along
  REQUIRE(regions[0].velGainTable);
  REQUIRE((*regions[0].velGainTable)[127] >= (*regions[0].velGainTable)[1]);

  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& sample = loaded->instruments[0].regions[0].sample;
  REQUIRE(sample.data);
  REQUIRE(approxEq(sample.data->size(), std::size_t(2)));
  REQUIRE(approxEq((*sample.data)[0].size(), std::size_t(FRAMES)));
}

// DLS converters name instruments "Single-Region Instrument" and the like:
// the program number is shown instead, real names are kept
TEST_CASE("loader: dls_placeholder_instrument_names", "[deuterium]")
{
  REQUIRE(isPlaceholderInstrumentName(""));
  REQUIRE(isPlaceholderInstrumentName("Single-Region Instrument"));
  REQUIRE(isPlaceholderInstrumentName("Multi-Region Instrument"));
  REQUIRE(isPlaceholderInstrumentName("Instrument 12"));
  REQUIRE(isPlaceholderInstrumentName("Program 3"));
  REQUIRE(isPlaceholderInstrumentName("Bank 1, Program 3"));
  REQUIRE(!isPlaceholderInstrumentName("Electric Piano 1"));
  REQUIRE(!isPlaceholderInstrumentName("Instrumental pad"));

  const auto path
      = makeDlsFile(tmp("placeholder.dls"), "Single-Region Instrument", 17);
  const auto names = listInstruments(path);
  REQUIRE(approxEq(names.size(), std::size_t(1)));
  REQUIRE(approxEq(names[0], std::string("Program 17")));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->instruments[0].name, std::string("Program 17")));

  const auto named = makeDlsFile(tmp("named.dls"), "Glockenspiel", 9);
  REQUIRE(approxEq(listInstruments(named)[0], std::string("Glockenspiel")));
}

// A gig with one instrument and one region over the given sample data
// (interleaved 16-bit); `configure` sets up the instrument, region and
// dimension regions before saving.
QString makeCustomGig(
    const QString& path, int channels, const std::vector<int16_t>& data,
    const std::function<void(gig::Instrument*, gig::Region*, gig::Sample*)>& configure)
{
  const auto frames = data.size() / channels;
  gig::File f;
  f.pInfo->Name = "CustomBank";
  gig::Sample* smp = f.AddSample();
  smp->pInfo->Name = "CustomSample";
  smp->Channels = channels;
  smp->BitDepth = 16;
  smp->FrameSize = 2 * channels;
  smp->SamplesPerSecond = RATE;
  smp->Resize(frames);

  gig::Instrument* ins = f.AddInstrument();
  ins->pInfo->Name = "CustomInstrument";
  gig::Region* rgn = ins->AddRegion();
  rgn->SetKeyRange(36, 84);
  rgn->SetSample(smp);
  rgn->pDimensionRegions[0]->pSample = smp;
  configure(ins, rgn, smp);

  f.Save(path.toStdString());
  smp->SetPos(0);
  smp->Write(const_cast<int16_t*>(data.data()), frames);
  return path;
}

// Sample data is read in chunks (a single read of a compressed gig sample
// stops at the decompression buffer): a long stereo sample comes back whole,
// across the chunk boundaries
TEST_CASE("loader: gig_long_sample_read_in_chunks", "[deuterium]")
{
  constexpr int frames = 200003; // 3 chunks of 65536 and a partial one
  std::vector<int16_t> data(frames * 2);
  for(int i = 0; i < frames; i++)
  {
    data[2 * i] = int16_t((i * 7) % 30000);
    data[2 * i + 1] = int16_t(-((i * 5) % 30000));
  }
  const auto path = makeCustomGig(
      tmp("long.gig"), 2, data, [](gig::Instrument*, gig::Region*, gig::Sample*) { });
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& sample = loaded->instruments[0].regions[0].sample;
  REQUIRE(sample.data);
  REQUIRE(approxEq(sample.data->size(), std::size_t(2)));
  REQUIRE(approxEq((*sample.data)[0].size(), std::size_t(frames)));
  for(int i : {0, 65535, 65536, 65537, 131072, 196608, frames - 1})
  {
    INFO("frame " << i);
    REQUIRE(std::abs((*sample.data)[0][i] - data[2 * i] / 32768.0) < 1e-9);
    REQUIRE(std::abs((*sample.data)[1][i] - data[2 * i + 1] / 32768.0) < 1e-9);
  }
}

// The gig features the engine follows reach the regions: EG1 pre-attack and
// decay 2, the filter type / key tracking / EG2 / LFO2, the layer crossfade,
// the release triggers' decay, the bend range and the instrument fine tune
TEST_CASE("loader: gig_region_features", "[deuterium]")
{
  const auto path = makeCustomGig(
      tmp("features.gig"), 1, std::vector<int16_t>(FRAMES, 1000),
      [](gig::Instrument* ins, gig::Region* rgn, gig::Sample* smp) {
    ins->PitchbendRange = 7;
    ins->FineTune = 10;
    gig::dimension_def_t def{};
    def.dimension = gig::dimension_releasetrigger;
    def.bits = 1;
    def.zones = 2;
    rgn->AddDimension(&def);
    for(uint32_t z = 0; z < rgn->DimensionRegions; z++)
    {
      auto* dr = rgn->pDimensionRegions[z];
      dr->pSample = smp;
      dr->FineTune = 5;
      dr->EG1PreAttack = 500;
      dr->EG1InfiniteSustain = false;
      dr->EG1Decay2 = 2.0;
      dr->VCFEnabled = true;
      dr->VCFType = gig::vcf_type_highpass;
      dr->VCFKeyboardTracking = true;
      dr->VCFKeyboardTrackingBreakpoint = 60;
      dr->EG2Sustain = 500;
      dr->LFO2InternalDepth = 600;
      dr->LFO2Frequency = 2.0;
      dr->AttenuationController.type = gig::attenuation_ctrl_t::type_velocity;
      dr->Crossfade.in_start = 0;
      dr->Crossfade.in_end = 0;
      dr->Crossfade.out_start = 40;
      dr->Crossfade.out_end = 80;
      dr->ReleaseTriggerDecay = 3;
    }
  });
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(info->instruments[0].pitchbendRange == 7);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(2)));
  int releases = 0;
  for(auto& r : regions)
  {
    CHECK(r.sample.fineTune == 15);
    CHECK(std::abs(r.eg1PreAttack - 0.5) < 1e-6);
    CHECK(std::abs(r.eg1Decay2 - 2.0) < 0.1);
    CHECK(r.vcfEnabled);
    CHECK(r.vcfType == SamplerParams::FilterHighpass);
    CHECK(r.vcfKeytrackBreakpoint == 60);
    CHECK(r.vcfVelTable);
    CHECK(r.gigCutoffEnv);
    CHECK(std::abs(r.eg2Sustain - 0.5f) < 1e-6);
    CHECK(std::abs(r.gigLfo2Depth - 0.5f) < 1e-6);
    CHECK(r.velGainTable);
    CHECK(r.xfadeSource == -2);
    CHECK(int(r.xfadeOutStart) == 40);
    CHECK(int(r.xfadeOutEnd) == 80);
    if(r.releaseTrigger)
    {
      releases++;
      CHECK(std::abs(r.releaseTriggerDecay - 0.01053 * (256 >> 3)) < 1e-9);
    }
    else
      CHECK(r.releaseTriggerDecay == 0.);
  }
  CHECK(releases == 1);
  // Every region of the instrument shares the one velocity curve it uses
  CHECK(regions[0].velGainTable == regions[1].velGainTable);
}

// A loop only on the sample (smpl chunk), not on the region (wsmp): gig
// players do not loop it (Sonic Implants Fender Strat)
TEST_CASE("loader: gig_sample_level_loop_is_not_played", "[deuterium]")
{
  const auto path = makeCustomGig(
      tmp("smplloop.gig"), 1, std::vector<int16_t>(FRAMES, 1000),
      [](gig::Instrument*, gig::Region*, gig::Sample* smp) {
    smp->Loops = 1;
    smp->LoopType = gig::loop_type_normal;
    smp->LoopStart = 10;
    smp->LoopEnd = 200;
    smp->LoopSize = 190;
  });
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  CHECK_FALSE(info->instruments[0].regions[0].sample.hasLoop);
}

// Separate left / right mono samples in the sample-channel dimension both
// play (only a stereo sample shared by both zones plays once), and with a
// velocity dimension on top every region still gets its own buffer
TEST_CASE("loader: gig_separate_channel_samples_stay_aligned", "[deuterium]")
{
  const QString path = tmp("lr_vel.gig");
  {
    gig::File f;
    std::vector<gig::Sample*> smps;
    for(int i = 0; i < 4; i++)
    {
      gig::Sample* smp = f.AddSample();
      smp->Channels = 1;
      smp->BitDepth = 16;
      smp->FrameSize = 2;
      smp->SamplesPerSecond = RATE;
      smp->Resize(FRAMES);
      smps.push_back(smp);
    }
    gig::Instrument* ins = f.AddInstrument();
    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(36, 84);
    rgn->SetSample(smps[0]);
    gig::dimension_def_t ch{};
    ch.dimension = gig::dimension_samplechannel;
    ch.bits = 1;
    ch.zones = 2;
    rgn->AddDimension(&ch);
    gig::dimension_def_t vel{};
    vel.dimension = gig::dimension_velocity;
    vel.bits = 1;
    vel.zones = 2;
    rgn->AddDimension(&vel);
    // Dimension region index: bit 0 = channel, bit 1 = velocity zone
    for(uint32_t d = 0; d < rgn->DimensionRegions; d++)
      rgn->pDimensionRegions[d]->pSample = smps[d];
    f.Save(path.toStdString());
    for(int i = 0; i < 4; i++)
    {
      std::vector<int16_t> data(FRAMES, int16_t(1000 * (i + 1)));
      smps[i]->SetPos(0);
      smps[i]->Write(data.data(), FRAMES);
    }
  }
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->instruments[0].regions.size(), std::size_t(4)));
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& regions = loaded->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(4)));
  std::set<int> levels;
  for(auto& r : regions)
  {
    REQUIRE(r.sample.data);
    const int level = (int)std::lround((*r.sample.data)[0][10] * 32768.0 / 1000.0);
    levels.insert(level);
    // Low velocity zone: samples 1 and 2 (d = 0, 1), high: 3 and 4
    if(r.velHigh < 127)
      CHECK((level == 1 || level == 2));
    else
      CHECK((level == 3 || level == 4));
  }
  CHECK(levels == std::set<int>{1, 2, 3, 4});
}

TEST_CASE("loader: gig_samples", "[deuterium]")
{
  const auto path = makeGigFile(tmp("samples.gig"));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);

  auto& regions = loaded->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  auto& sample = regions[0].sample;
  REQUIRE(approxEq(sample.data->size(), std::size_t(1)));
  REQUIRE(approxEq((*sample.data)[0].size(), std::size_t(FRAMES)));

  // Values must match the known ramp within 16 bit quantization
  auto ramp = rampData();
  for(int i : {0, 1, 100, FRAMES - 1})
    REQUIRE(std::abs((*sample.data)[0][i] - ramp[i] / 32768.0) < 1e-9);
}

TEST_CASE("loader: gig_velocity_zones_non_uniform", "[deuterium]")
{
  const auto path = makeGigFile(tmp("velsplit.gig"), {40, 127});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);

  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(2)));

  // Zones must be contiguous and non-overlapping: 0-40, 41-127
  REQUIRE(approxEq(int(regions[0].velLow), 0));
  REQUIRE(approxEq(int(regions[0].velHigh), 40));
  REQUIRE(approxEq(int(regions[1].velLow), 41));
  REQUIRE(approxEq(int(regions[1].velHigh), 127));
}

TEST_CASE("loader: gig_loop_points_clamped_to_sample_length", "[deuterium]")
{
  // Loop end far beyond the actual sample data
  const auto path = makeGigFile(tmp("loop.gig"), {}, 100, 100000);
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);

  auto& sample = loaded->instruments[0].regions[0].sample;
  const auto frames = (*sample.data)[0].size();
  if(sample.hasLoop)
  {
    REQUIRE(sample.loopEnd <= frames);
    REQUIRE(sample.loopStart < sample.loopEnd);
  }
}

TEST_CASE("loader: gig_resampling_keeps_loop_valid", "[deuterium]")
{
  const auto path = makeGigFile(tmp("resample.gig"), {}, 100, 100000);
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, 96000, {});
  REQUIRE(loaded);

  auto& sample = loaded->instruments[0].regions[0].sample;
  REQUIRE(approxEq(sample.sampleRate, uint32_t(96000)));
  const auto frames = (*sample.data)[0].size();
  REQUIRE(frames > std::size_t(FRAMES)); // upsampled
  if(sample.hasLoop)
    REQUIRE(sample.loopEnd <= frames);
}

TEST_CASE("loader: truncated_gig_does_not_crash", "[deuterium]")
{
  const auto path = makeGigFile(tmp("trunc.gig"));

  QFile f(path);
  REQUIRE(f.open(QIODevice::ReadOnly));
  auto bytes = f.readAll();
  f.close();

  // Chop the file in the middle of the sample data
  const auto truncated = tmp("truncated.gig");
  QFile out(truncated);
  REQUIRE(out.open(QIODevice::WriteOnly));
  out.write(bytes.constData(), bytes.size() * 6 / 10);
  out.close();

  // Whatever the outcome (null or pruned regions), it must not crash and
  // any surviving region's loop points must stay inside the decoded data.
  auto info = loadGigFileMetadata(truncated);
  if(info)
  {
    auto loaded = loadGigFileSamples(info, RATE, {});
    if(loaded)
    {
      for(auto& r : loaded->instruments[loaded->selectedInstrument].regions)
      {
        REQUIRE((r.sample.data && !r.sample.data->empty()));
        if(r.sample.hasLoop)
          REQUIRE(r.sample.loopEnd <= (*r.sample.data)[0].size());
      }
    }
  }
}

TEST_CASE("loader: parse_instrument_path", "[deuterium]")
{
  auto plain = parseInstrumentPath("/some/file.gig");
  REQUIRE(approxEq(plain.file, QStringLiteral("/some/file.gig")));
  REQUIRE(approxEq(plain.instrument, 0));

  auto indexed = parseInstrumentPath("/some/file.sf2|3");
  REQUIRE(approxEq(indexed.file, QStringLiteral("/some/file.sf2")));
  REQUIRE(approxEq(indexed.instrument, 3));

  // Non-numeric suffix after '|' stays part of the path
  auto weird = parseInstrumentPath("/some/we|ird.gig");
  REQUIRE(approxEq(weird.file, QStringLiteral("/some/we|ird.gig")));
  REQUIRE(approxEq(weird.instrument, 0));

  // An existing file whose name contains "|<number>" is not split
  const auto trap = tmp("trap|2");
  QFile f(trap);
  REQUIRE(f.open(QIODevice::WriteOnly));
  f.write("x");
  f.close();
  auto existing = parseInstrumentPath(trap);
  REQUIRE(approxEq(existing.file, trap));
  REQUIRE(approxEq(existing.instrument, 0));
}

TEST_CASE("loader: multi_instrument_gig", "[deuterium]")
{
  const auto path
      = makeGigFile(tmp("multi.gig"), {}, 0, 0, /* instruments: */ 3);

  const auto names = listInstruments(path);
  REQUIRE(approxEq(names.size(), std::size_t(3)));
  REQUIRE(approxEq(names[0], std::string("TestInstrument")));
  REQUIRE(approxEq(names[1], std::string("TestInstrument2")));
  REQUIRE(approxEq(names[2], std::string("TestInstrument3")));

  // Loading with an explicit instrument index selects that instrument
  auto info = loadGigFileMetadata(path, 1);
  REQUIRE(info);
  REQUIRE(approxEq(info->selectedInstrument, 1));
  auto& regions = info->instruments[1].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(int(regions[0].keyLow), 37));
  REQUIRE(approxEq(int(regions[0].keyHigh), 49));

  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  REQUIRE(approxEq(loaded->instruments[1].regions.size(), std::size_t(1)));
  REQUIRE(loaded->instruments[1].regions[0].sample.data);

  // Out-of-range index falls back to instrument 0
  auto fallback = loadGigFileMetadata(path, 42);
  REQUIRE(fallback);
  REQUIRE(approxEq(fallback->selectedInstrument, 0));

  REQUIRE(approxEq(listInstruments("/nonexistent/file.gig").size(), std::size_t(0)));
}

TEST_CASE("loader: dls", "[deuterium]")
{
  const auto path = makeDlsFile(tmp("basic.dls"));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->name, std::string("TestDlsBank")));
  REQUIRE(approxEq(info->instruments.size(), std::size_t(1)));
  REQUIRE(approxEq(info->instruments[0].name, std::string("TestDlsInstrument")));

  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(int(regions[0].keyLow), 40));
  REQUIRE(approxEq(int(regions[0].keyHigh), 52));
  REQUIRE(approxEq(int(regions[0].velLow), 20));
  REQUIRE(approxEq(int(regions[0].velHigh), 100));
  REQUIRE(approxEq(regions[0].sample.midiUnityNote, uint32_t(62)));
  REQUIRE(regions[0].sample.hasLoop);
  REQUIRE(approxEq(regions[0].sample.loopStart, uint32_t(10)));
  REQUIRE(approxEq(regions[0].sample.loopEnd, uint32_t(60)));

  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& sample = loaded->instruments[0].regions[0].sample;
  REQUIRE(approxEq(sample.data->size(), std::size_t(1)));
  REQUIRE(approxEq((*sample.data)[0].size(), std::size_t(FRAMES)));

  auto ramp = rampData();
  for(int i : {0, 50, FRAMES - 1})
    REQUIRE(std::abs((*sample.data)[0][i] - ramp[i] / 32768.0) < 1e-9);
}

// A header claiming a zero (or absurd) sample rate must neither divide by
// zero nor allocate a giant resample buffer
TEST_CASE("loader: zero_sample_rate_is_survivable", "[deuterium]")
{
  const auto path = makeGigFile(tmp("zerorate.gig"), {}, 0, 0, 1, 0);
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& regions = loaded->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq((*regions[0].sample.data)[0].size(), std::size_t(FRAMES)));
  REQUIRE(approxEq(regions[0].sample.sampleRate, uint32_t(RATE)));
  for(auto s : (*regions[0].sample.data)[0])
    REQUIRE(std::isfinite(s));
}

// A gig round-robin dimension produces alternation indices instead of
// stacked duplicate regions
TEST_CASE("loader: gig_round_robin_dimension", "[deuterium]")
{
  const auto path = tmp("rr.gig");
  {
    gig::File f;
    auto data = rampData();
    gig::Sample* smp = f.AddSample();
    smp->Channels = 1;
    smp->BitDepth = 16;
    smp->FrameSize = 2;
    smp->SamplesPerSecond = RATE;
    smp->MIDIUnityNote = 60;
    smp->Resize(FRAMES);

    gig::Instrument* ins = f.AddInstrument();
    ins->pInfo->Name = "RRInstr";
    gig::Region* rgn = ins->AddRegion();
    rgn->SetKeyRange(40, 50);
    rgn->SetSample(smp);
    rgn->pDimensionRegions[0]->pSample = smp;

    gig::dimension_def_t def{};
    def.dimension = gig::dimension_roundrobin;
    def.bits = 1;
    def.zones = 2;
    rgn->AddDimension(&def);
    for(uint32_t z = 0; z < rgn->DimensionRegions; z++)
      rgn->pDimensionRegions[z]->pSample = smp;

    f.Save(path.toStdString());
    smp->SetPos(0);
    smp->Write(data.data(), FRAMES);
  }

  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(2)));
  REQUIRE(approxEq(regions[0].rrIndex, 0));
  REQUIRE(approxEq(regions[1].rrIndex, 1));
  REQUIRE(approxEq(regions[0].selectionAlgo, 1));
  // Same zone: identical key/velocity ranges
  REQUIRE(approxEq(regions[0].keyLow, regions[1].keyLow));
  REQUIRE(approxEq(regions[0].velLow, regions[1].velLow));
  REQUIRE(approxEq(regions[0].velHigh, regions[1].velHigh));

  // After phase 2: alternation groups precomputed, and both zones share
  // one deduplicated decoded sample
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& lr = loaded->instruments[0].regions;
  REQUIRE(approxEq(lr.size(), std::size_t(2)));
  REQUIRE(approxEq(int(lr[0].altCount), 2));
  REQUIRE(approxEq(lr[0].altGroup, lr[1].altGroup));
  REQUIRE(lr[0].altGroup >= 0);
  REQUIRE(lr[0].altIndex != lr[1].altIndex);
  REQUIRE(lr[0].sample.data);
  REQUIRE(approxEq(lr[0].sample.data.get(), lr[1].sample.data.get()));
}

// The gig loop is the dimension region's wsmp loop (start + length); the
// engine's loop.end is exclusive
TEST_CASE("loader: gig_loop_end_is_converted_to_exclusive", "[deuterium]")
{
  const auto path = makeGigFile(tmp("loopend.gig"), {}, 100, 200);
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& sample = info->instruments[0].regions[0].sample;
  REQUIRE(sample.hasLoop);
  REQUIRE(approxEq(sample.loopStart, uint32_t(100)));
  REQUIRE(approxEq(sample.loopEnd, uint32_t(201)));
}

TEST_CASE("loader: hydrogen_drumkit", "[deuterium]")
{
  const auto path = makeHydrogenKit(tmp("mykit"));
  REQUIRE(approxEq(formatName(path), QStringLiteral("Drumkit")));

  const auto names = listInstruments(path);
  REQUIRE(approxEq(names.size(), std::size_t(1)));
  REQUIRE(approxEq(names[0], std::string("TestKit")));

  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->name, std::string("TestKit")));
  REQUIRE(approxEq(info->instruments.size(), std::size_t(1)));

  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(3)));

  // Kick, layer 1: velocity range is half-open, so 0-0.5 -> 0..63 and the
  // boundary velocity belongs to the upper layer only
  REQUIRE(approxEq(int(regions[0].keyLow), 36));
  REQUIRE(approxEq(int(regions[0].keyHigh), 36));
  REQUIRE(regions[0].oneShot);
  REQUIRE(!regions[0].pitchTrack);
  REQUIRE(!regions[0].muted);
  REQUIRE(regions[0].applyVelocity);
  REQUIRE(approxEq(int(regions[0].velLow), 0));
  REQUIRE(approxEq(int(regions[0].velHigh), 63));
  REQUIRE(regions[0].velHigh < regions[1].velLow); // no double-trigger
  REQUIRE(regions[0].vcfEnabled);
  REQUIRE(approxEq(regions[0].randomPitch, 0.1));
  REQUIRE(approxEq(regions[0].chokeGroup, 1));
  REQUIRE(approxEq(regions[2].chokeGroup, -1));
  REQUIRE(approxEq(regions[0].selectionAlgo, 1)); // ROUND_ROBIN
  REQUIRE(approxEq(regions[2].selectionAlgo, 0));
  // ADSR: Hydrogen frames at 44.1kHz -> seconds
  REQUIRE(approxEq(regions[0].eg1Decay, 1.0));
  REQUIRE(std::abs(regions[0].eg1Release - 1000.0 / 44100.0) < 1e-9);
  REQUIRE(std::abs(regions[0].sampleAttenuation - 0.8) < 1e-9);

  // Kick, layer 2: gain and pitch offset applied
  REQUIRE(approxEq(int(regions[1].velLow), 64));
  REQUIRE(approxEq(int(regions[1].velHigh), 127));
  REQUIRE(std::abs(regions[1].sampleAttenuation - 0.4) < 1e-9);
  REQUIRE(approxEq(regions[1].pitchOffset, -1.0));

  // Snare: oldest format, muted, panned left
  REQUIRE(approxEq(int(regions[2].keyLow), 38));
  REQUIRE(regions[2].muted);
  REQUIRE(regions[2].pan < 0);
  REQUIRE(approxEq(int(regions[2].velLow), 0));
  REQUIRE(approxEq(int(regions[2].velHigh), 127));

  // Phase 2: decode the wav layers
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  auto& lregions = loaded->instruments[0].regions;
  REQUIRE(approxEq(lregions.size(), std::size_t(3)));
  for(auto& r : lregions)
  {
    REQUIRE((r.sample.data && !r.sample.data->empty()));
    REQUIRE(approxEq((*r.sample.data)[0].size(), std::size_t(FRAMES)));
  }
}

// Hand-edited kits in the wild contain nan/inf/out-of-range values; none
// of that may ever reach the audio thread.
TEST_CASE("loader: hostile_drumkit_is_sanitized", "[deuterium]")
{
  const auto dirPath = tmp("evilkit");
  QDir{}.mkpath(dirPath);
  writeWavFile(dirPath + "/hit.wav");

  const char* xml = R"_(<?xml version="1.0" encoding="UTF-8"?>
<drumkit_info>
<name>EvilKit</name>
<instrumentList>
  <instrument>
    <id>0</id>
    <name>Evil</name>
    <midiOutNote>40</midiOutNote>
    <volume>nan</volume>
    <randomPitchFactor>inf</randomPitchFactor>
    <muteGroup>3</muteGroup>
    <pan>5</pan>
    <Attack>-500000</Attack>
    <Decay>nan</Decay>
    <Sustain>7</Sustain>
    <Release>1e20</Release>
    <instrumentComponent>
      <layer>
        <filename>hit.wav</filename>
        <min>0.9</min>
        <max>0.1</max>
        <gain>1e9</gain>
        <pitch>nan</pitch>
      </layer>
    </instrumentComponent>
  </instrument>
</instrumentList>
</drumkit_info>
)_";
  QFile out(dirPath + "/drumkit.xml");
  REQUIRE(out.open(QIODevice::WriteOnly));
  out.write(xml);
  out.close();

  auto info = loadGigFileMetadata(dirPath + "/drumkit.xml");
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  auto& r = regions[0];

  // Everything finite and in range
  REQUIRE((std::isfinite(r.eg1Attack) && r.eg1Attack >= 0. && r.eg1Attack <= 60.));
  REQUIRE((std::isfinite(r.eg1Decay) && r.eg1Decay >= 0. && r.eg1Decay <= 60.));
  REQUIRE((std::isfinite(r.eg1Release) && r.eg1Release >= 0. && r.eg1Release <= 60.));
  REQUIRE((r.eg1Sustain >= 0. && r.eg1Sustain <= 1.));
  REQUIRE((std::isfinite(r.sampleAttenuation) && r.sampleAttenuation <= 8.));
  REQUIRE(std::isfinite(r.pitchOffset));
  REQUIRE(approxEq(r.pitchOffset, 0.)); // nan -> default
  REQUIRE(approxEq(r.randomPitch, 0.)); // inf -> default
  REQUIRE(approxEq(int(r.pan), 63));    // 5 -> clamped hard right
  REQUIRE(approxEq(r.chokeGroup, 3));

  // Swapped velocity bounds are reordered
  REQUIRE(r.velLow <= r.velHigh);

  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  for(auto& lr : loaded->instruments[0].regions)
    for(auto& ch : *lr.sample.data)
      for(auto s : ch)
        REQUIRE(std::isfinite(s));
}

// <midiOutNote> is only Hydrogen's MIDI output note: kits such as the
// MC-307 TR-808 set it to 60 for every instrument. That must not stack the
// whole kit on one key; instruments then map by order from 36.
TEST_CASE("loader: hydrogen_duplicate_midi_out_notes", "[deuterium]")
{
  const auto dirPath = tmp("dupnotekit");
  QDir{}.mkpath(dirPath);
  writeWavFile(dirPath + "/a.wav");
  writeWavFile(dirPath + "/b.wav");
  writeWavFile(dirPath + "/c.wav");

  const char* xml = R"_(<?xml version="1.0" encoding="UTF-8"?>
<drumkit_info xmlns="http://www.hydrogen-music.org/drumkit">
<name>DupKit</name>
<instrumentList>
  <instrument><id>0</id><name>Kick 5</name><midiOutNote>60</midiOutNote>
    <layer><filename>a.wav</filename><min>0</min><max>1</max></layer></instrument>
  <instrument><id>1</id><name>Kick 6</name><midiOutNote>60</midiOutNote>
    <layer><filename>b.wav</filename><min>0</min><max>1</max></layer></instrument>
  <instrument><id>2</id><name>Snare 3</name><midiOutNote>60</midiOutNote>
    <layer><filename>c.wav</filename><min>0</min><max>1</max></layer></instrument>
</instrumentList>
</drumkit_info>
)_";
  QFile out(dirPath + "/drumkit.xml");
  REQUIRE(out.open(QIODevice::WriteOnly));
  out.write(xml);
  out.close();

  auto info = loadGigFileMetadata(dirPath + "/drumkit.xml");
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(3)));
  for(int i = 0; i < 3; i++)
  {
    REQUIRE(approxEq(int(regions[i].keyLow), 36 + i));
    REQUIRE(approxEq(int(regions[i].keyHigh), 36 + i));
  }
  REQUIRE(approxEq(regions[2].noteLabel, std::string("Snare 3")));
}

// The shdr pitch correction is signed cents and must reach the region's
// fine tune: hardware-sampled banks (e.g. phone rips) rely on it, and
// without it adjacent key ranges end up audibly out of tune relative to
// each other.
TEST_CASE("loader: sf2_pitch_correction_applied", "[deuterium]")
{
  const auto path = makeSf2File(tmp("pitchcorr.sf2"), int8_t(-32));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(regions[0].sample.fineTune, -32.f));
}

// scaleTuning = 0 means fixed pitch across the zone (drum/SFX samples)
TEST_CASE("loader: sf2_scale_tuning", "[deuterium]")
{
  const auto path = makeSf2File(tmp("scaletune.sf2"), 0, {{56, 0}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(std::abs(info->instruments[0].regions[0].keyScale - 0.0) < 1e-9);

  const auto path2 = makeSf2File(tmp("scaletune-default.sf2"));
  auto info2 = loadGigFileMetadata(path2);
  REQUIRE(info2);
  REQUIRE(std::abs(info2->instruments[0].regions[0].keyScale - 1.0) < 1e-9);
}

// initialAttenuation is scaled by the 0.4 EMU factor like in FluidSynth:
// 200 cB in the file is an effective -8 dB, not -20 dB
TEST_CASE("loader: sf2_attenuation_emu_factor", "[deuterium]")
{
  const auto path = makeSf2File(tmp("atten.sf2"), 0, {{48, 200}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  const double expected = std::pow(10.0, -0.4 * 200.0 / 200.0);
  REQUIRE(std::abs(info->instruments[0].regions[0].sampleAttenuation - expected) < 1e-6);
}

// The decay generator's raw full-scale time is stored; the engine's dB-slope
// envelope mode (eg1DbSlope) then ends the decay at the sustain level
TEST_CASE("loader: sf2_decay_and_hold", "[deuterium]")
{
  // decay = 0 tc = 1 s, sustain = 100 cB, hold = -1200 tc = 0.5 s
  const auto path = makeSf2File(tmp("decay.sf2"), 0, {{36, 0}, {37, 100}, {35, -1200}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& r = info->instruments[0].regions[0];
  REQUIRE(r.eg1DbSlope);
  REQUIRE((r.eg1Decay > 0.99 && r.eg1Decay < 1.01));
  REQUIRE((r.eg1Hold > 0.49 && r.eg1Hold < 0.51));
  REQUIRE(std::abs(r.eg1Sustain - std::pow(10.0, -100.0 / 200.0)) < 1e-6);
}

// sampleModes 3 loops while the key is held, then plays the tail
TEST_CASE("loader: sf2_loop_until_release", "[deuterium]")
{
  const auto path = makeSf2File(tmp("loopmode3.sf2"), 0, {{54, 3}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& s = info->instruments[0].regions[0].sample;
  REQUIRE(s.hasLoop);
  REQUIRE(s.loopUntilRelease);

  const auto path2 = makeSf2File(tmp("loopmode1.sf2"));
  auto info2 = loadGigFileMetadata(path2);
  REQUIRE(info2);
  REQUIRE(info2->instruments[0].regions[0].sample.hasLoop);
  REQUIRE(!info2->instruments[0].regions[0].sample.loopUntilRelease);
}

// vibLfo / modLfo / mod-env generators reach the region; the default
// velocity->cutoff modulator amount is present; keynum pins the key
TEST_CASE("loader: sf2_modulation_generators", "[deuterium]")
{
  // gen 6 vibLfoToPitch=50, gen 13 modLfoToVolume=120 cB, gen 7
  // modEnvToPitch=1200, gen 46 keynum=70
  const auto path = makeSf2File(
      tmp("modgens.sf2"), 0, {{6, 50}, {13, 120}, {7, 1200}, {46, 70}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto& r = info->instruments[0].regions[0];
  REQUIRE(std::abs(r.vibLfoToPitch - 50.f) < 1e-6);
  REQUIRE(std::abs(r.modLfoToVol - 120.f) < 1e-6);
  REQUIRE(std::abs(r.modEnvToPitch - 1200.f) < 1e-6);
  REQUIRE(r.forcedKey == 70);
  REQUIRE(std::abs(r.velToFcCents - -2400.f) < 1e-6);

  const auto path2 = makeSf2File(tmp("nomodgens.sf2"));
  auto info2 = loadGigFileMetadata(path2);
  REQUIRE(info2);
  REQUIRE(info2->instruments[0].regions[0].forcedKey == -1);
  REQUIRE(std::abs(info2->instruments[0].regions[0].vibLfoToPitch) < 1e-6);
}

// DLS2 conditional chunks: a list whose cdl expression evaluates false must
// not load (files ship DLS1/DLS2 variants of the same content side by side)
TEST_CASE("loader: dls_cdl_evaluation", "[deuterium]")
{
  using namespace sf2writer;
  auto makeCdlFile = [](const QString& path, const QByteArray& expr) {
    QByteArray contents;
    if(!expr.isEmpty())
      contents = chunk("cdl ", expr);
    QByteArray body = list("ins ", contents);
    QByteArray file;
    fourcc(file, "RIFF");
    u32(file, body.size() + 4);
    fourcc(file, "DLS ");
    file.append(body);
    QFile out(path);
    out.open(QIODevice::WriteOnly);
    out.write(file);
    out.close();
    return path;
  };
  auto evalFile = [&](const QString& path) {
    RIFF::File riff(path.toStdString());
    RIFF::List* ins = riff.GetFirstSubList();
    REQUIRE(ins != nullptr);
    return DLS::EvaluateConditionalChunk(ins);
  };

  // Constant false / true
  QByteArray c0;
  u16(c0, 0x0010);
  u32(c0, 0);
  REQUIRE(!evalFile(makeCdlFile(tmp("cdl0.dls"), c0)));

  QByteArray c1;
  u16(c1, 0x0010);
  u32(c1, 1);
  REQUIRE(evalFile(makeCdlFile(tmp("cdl1.dls"), c1)));

  // 2 > 1  (postfix: push 2, push 1, Gt)
  QByteArray gt;
  u16(gt, 0x0010);
  u32(gt, 2);
  u16(gt, 0x0010);
  u32(gt, 1);
  u16(gt, 0x000C);
  REQUIRE(evalFile(makeCdlFile(tmp("cdlgt.dls"), gt)));

  // Query SupportsDLS2 -> true for us
  QByteArray q;
  u16(q, 0x0011);
  u32(q, 0xf14599e5);
  u16(q, 0x4689);
  u16(q, 0x11d2);
  const uint8_t tail[8] = {0xaf, 0xa6, 0x00, 0xaa, 0x00, 0x24, 0xd8, 0xb6};
  for(uint8_t byte : tail)
    u8(q, byte);
  REQUIRE(evalFile(makeCdlFile(tmp("cdlq.dls"), q)));

  // No cdl chunk at all -> loads
  REQUIRE(evalFile(makeCdlFile(tmp("cdlnone.dls"), {})));
}

TEST_CASE("loader: sf2", "[deuterium]")
{
  const auto path = makeSf2File(tmp("basic.sf2"));
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  REQUIRE(approxEq(info->instruments.size(), std::size_t(1)));
  REQUIRE(approxEq(info->instruments[0].name, std::string("TestPreset")));

  auto& regions = info->instruments[0].regions;
  REQUIRE(approxEq(regions.size(), std::size_t(1)));
  REQUIRE(approxEq(int(regions[0].keyLow), 30));
  REQUIRE(approxEq(int(regions[0].keyHigh), 90));
  REQUIRE(approxEq(int(regions[0].velLow), 10));
  REQUIRE(approxEq(int(regions[0].velHigh), 100));
  REQUIRE(approxEq(regions[0].sample.midiUnityNote, uint32_t(64)));
  REQUIRE(regions[0].sample.hasLoop);
  REQUIRE(approxEq(regions[0].sample.loopStart, uint32_t(10)));
  REQUIRE(approxEq(regions[0].sample.loopEnd, uint32_t(90)));

  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  REQUIRE(approxEq(loaded->instruments[0].regions.size(), std::size_t(1)));
  auto& sample = loaded->instruments[0].regions[0].sample;
  REQUIRE((sample.data && !sample.data->empty()));
  REQUIRE(approxEq((*sample.data)[0].size(), std::size_t(FRAMES)));

  auto ramp = rampData();
  for(int i : {0, 50, FRAMES - 1})
    REQUIRE(std::abs((*sample.data)[0][i] - ramp[i] / 32768.0) < 1e-9);
}

/////////////////////////////
// Loader caches and parallel conversion
/////////////////////////////

// Constructing a gig::File scans the compressed data of every sample in the
// bank, so parsing it once per phase and once more per instrument switch is
// what made switching instrument inside a bank slow.
TEST_CASE("loader: bank_is_parsed_once_per_file", "[deuterium]")
{
  const auto path = makeGigFile(tmp("bankcache.gig"), {}, 0, 0, 3);

  clearLoaderCaches();
  const auto before = loaderCacheStats();

  auto first = loadGigFileMetadata(path, 0);
  REQUIRE(first);
  REQUIRE(loadGigFileSamples(first, RATE, {}));

  const auto afterFirst = loaderCacheStats();
  REQUIRE(approxEq(afterFirst.bankParses - before.bankParses, uint64_t(1)));

  // Switching instrument inside the bank must not re-parse it
  for(int instrument : {1, 2})
  {
    auto info = loadGigFileMetadata(path, instrument);
    REQUIRE(info);
    REQUIRE(approxEq(info->selectedInstrument, instrument));
    auto loaded = loadGigFileSamples(info, RATE, {});
    REQUIRE(loaded);
    REQUIRE(approxEq(loaded->instruments[instrument].regions.size(), std::size_t(1)));
  }

  const auto after = loaderCacheStats();
  REQUIRE(approxEq(after.bankParses, afterFirst.bankParses));
  REQUIRE(after.bankHits - afterFirst.bankHits >= 4);
}

TEST_CASE("loader: bank_cache_invalidated_when_file_changes", "[deuterium]")
{
  const auto path = tmp("bankstale.gig");
  makeGigFile(path, {}, 0, 0, 1);

  clearLoaderCaches();
  auto first = loadGigFileMetadata(path);
  REQUIRE(first);
  REQUIRE(approxEq(first->instruments.size(), std::size_t(1)));
  const auto afterFirst = loaderCacheStats();

  QFile::remove(path);
  makeGigFile(path, {}, 0, 0, 3);

  auto second = loadGigFileMetadata(path);
  REQUIRE(second);
  REQUIRE(approxEq(second->instruments.size(), std::size_t(3)));
  REQUIRE(loaderCacheStats().bankParses > afterFirst.bankParses);
}

// A drumkit of plain PCM wavs used to run a full libav open + find_stream_info
// + avcodec_open2 + one SwrContext per channel per layer.
TEST_CASE("loader: wav_drumkit_layers_skip_libav", "[deuterium]")
{
  const auto path = makeHydrogenKit(tmp("drwavkit"));

  clearLoaderCaches();
  const auto before = loaderCacheStats();

  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);

  const auto after = loaderCacheStats();
  // kick_soft, kick_hard and snare
  REQUIRE(approxEq(after.audioDecodes - before.audioDecodes, uint64_t(3)));
  REQUIRE(approxEq(after.drwavDecodes - before.drwavDecodes, uint64_t(3)));
  REQUIRE(approxEq(after.libavDecodes, before.libavDecodes));

  auto ramp = rampData();
  for(auto& region : loaded->instruments[0].regions)
  {
    REQUIRE((region.sample.data && !region.sample.data->empty()));
    const auto& channel = (*region.sample.data)[0];
    REQUIRE(approxEq(channel.size(), std::size_t(FRAMES)));
    for(int i : {0, 50, FRAMES - 1})
      REQUIRE(std::abs(channel[i] - ramp[i] / 32768.f) < 1e-6f);
  }
}

TEST_CASE("loader: decoded_audio_is_reused_across_loads", "[deuterium]")
{
  const auto dirPath = tmp("audiocachekit");
  const auto path = makeHydrogenKit(dirPath);

  clearLoaderCaches();
  auto first = loadGigFileSamples(loadGigFileMetadata(path), RATE, {});
  REQUIRE(first);
  const auto afterFirst = loaderCacheStats();

  auto second = loadGigFileSamples(loadGigFileMetadata(path), RATE, {});
  REQUIRE(second);
  const auto afterSecond = loaderCacheStats();

  // Nothing read from disk again, and the two loads share the same buffers
  REQUIRE(approxEq(afterSecond.audioDecodes, afterFirst.audioDecodes));
  REQUIRE(afterSecond.audioHits > afterFirst.audioHits);
  for(std::size_t i = 0; i < first->instruments[0].regions.size(); i++)
    REQUIRE(approxEq(
        first->instruments[0].regions[i].sample.data.get(),
        second->instruments[0].regions[i].sample.data.get()));

  // Rewriting a layer with different content of the same length: only the
  // modification time moves, and the next load must still see the new audio
  std::vector<int16_t> inverted(FRAMES);
  for(int i = 0; i < FRAMES; i++)
    inverted[i] = int16_t(-i * 16);
  writeWavFile(dirPath + "/kick_soft.wav", inverted);

  auto third = loadGigFileSamples(loadGigFileMetadata(path), RATE, {});
  REQUIRE(third);
  auto& before = *first->instruments[0].regions[0].sample.data;
  auto& after = *third->instruments[0].regions[0].sample.data;
  REQUIRE(approxEq(before[0].size(), after[0].size()));
  REQUIRE(std::abs(after[0][50] - inverted[50] / 32768.f) < 1e-6f);
  REQUIRE(after[0][50] != before[0][50]);
}

// The conversion of the raw sample buffers fans out over several threads
// once there is enough data; the samples it produces must not depend on how
// many threads ran.
TEST_CASE("loader: parallel_conversion_matches_sequential", "[deuterium]")
{
  constexpr int frames = 40000;
  const auto few = makeMultiSampleGigFile(tmp("convseq.gig"), 2, frames);
  const auto many = makeMultiSampleGigFile(tmp("convpar.gig"), 16, frames);

  clearLoaderCaches();
  const auto before = loaderCacheStats();

  // Loaded at a rate the files are not in, so the resampler runs too
  auto sequential = loadGigFileSamples(loadGigFileMetadata(few), 48000, {});
  REQUIRE(sequential);
  const auto afterSequential = loaderCacheStats();
  REQUIRE(approxEq(afterSequential.parallelConversions, before.parallelConversions));

  auto parallel = loadGigFileSamples(loadGigFileMetadata(many), 48000, {});
  REQUIRE(parallel);
  // On a single core there is nothing to fan out to
  if(std::thread::hardware_concurrency() > 1)
    REQUIRE(
        loaderCacheStats().parallelConversions > afterSequential.parallelConversions);

  // The first two samples of both banks hold the same waveform: whatever the
  // thread count, they must convert to the same bits
  const auto& seqRegions = sequential->instruments[0].regions;
  const auto& parRegions = parallel->instruments[0].regions;
  REQUIRE(approxEq(seqRegions.size(), std::size_t(2)));
  REQUIRE(approxEq(parRegions.size(), std::size_t(16)));
  for(std::size_t r = 0; r < seqRegions.size(); r++)
  {
    REQUIRE(approxEq(seqRegions[r].keyLow, parRegions[r].keyLow));
    const auto& a = (*seqRegions[r].sample.data)[0];
    const auto& b = (*parRegions[r].sample.data)[0];
    REQUIRE(approxEq(a.size(), b.size()));
    REQUIRE(a.size() > std::size_t(frames));
    for(std::size_t i = 0; i < a.size(); i++)
      REQUIRE(a[i] == b[i]);
  }

  // Every region got its own waveform, not a neighbour's
  for(std::size_t r = 1; r < parRegions.size(); r++)
    REQUIRE((*parRegions[r].sample.data)[0][100] != (*parRegions[0].sample.data)[0][100]);
}

// A cancel that comes once every buffer has passed the check of the thread
// that converts it must still abandon the load.
TEST_CASE("loader: parallel_conversion_is_cancellable", "[deuterium]")
{
  static constexpr int buffers = 8;
  // More than the megabyte under which a single thread converts
  const auto path = makeMultiSampleGigFile(tmp("cancelpar.gig"), buffers, 100000);

  clearLoaderCaches();
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);

  static std::atomic<int> taken;
  static std::shared_ptr<std::atomic<bool>> token;
  taken = 0;
  token = std::make_shared<std::atomic<bool>>(false);

  struct Hook
  {
    Hook()
    {
      onRawBufferTaken = [] {
        if(taken.fetch_add(1) + 1 == buffers)
          token->store(true);
      };
    }
    ~Hook() { onRawBufferTaken = nullptr; }
  } hook;

  auto loaded = loadGigFileSamples(info, 48000, token);
  REQUIRE(taken == buffers);
  REQUIRE(!loaded);
}

TEST_CASE("loader: cancelled_drumkit_decodes_nothing", "[deuterium]")
{
  const auto path = makeHydrogenKit(tmp("cancelkit"));

  clearLoaderCaches();
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);

  const auto before = loaderCacheStats();
  auto token = std::make_shared<std::atomic<bool>>(true);
  REQUIRE(!loadGigFileSamples(info, RATE, token));
  const auto after = loaderCacheStats();
  REQUIRE(approxEq(after.audioDecodes, before.audioDecodes));
}


TEST_CASE("loader: bank_credits", "[deuterium]")
{
  SECTION("a drumkit names its author, license and info")
  {
    const auto kitDir = tmp("creditedkit");
    QDir{}.mkpath(kitDir);
    QFile out(kitDir + "/drumkit.xml");
    REQUIRE(out.open(QIODevice::WriteOnly));
    // Older kits spell it <licence>; the editor saves the info as rich text
    out.write(R"(<?xml version="1.0" encoding="UTF-8"?>
<drumkit_info xmlns="http://www.hydrogen-music.org/drumkit">
 <name>Classic-808</name>
 <author>Hollow Sun</author>
 <info>&lt;html>&lt;body>&lt;p>Sounds recorded by Steve Howell (Hollow Sun), Hydrogen kit created by Artemiy Pavlov (Sineshine).&lt;/p>&lt;/body>&lt;/html></info>
 <licence>Public Domain</licence>
 <instrumentList/>
</drumkit_info>)");
    out.close();

    const auto c = bankCredits(kitDir + "/drumkit.xml");
    CHECK(c.author == "Hollow Sun");
    CHECK(c.license == "Public Domain");
    CHECK(
        c.info
        == "Sounds recorded by Steve Howell (Hollow Sun), Hydrogen kit created by "
           "Artemiy Pavlov (Sineshine).");
  }

  SECTION("a kit converted by Klaatu says so")
  {
    const auto kitDir = tmp("klaatukit");
    QDir{}.mkpath(kitDir);
    QFile out(kitDir + "/drumkit.xml");
    REQUIRE(out.open(QIODevice::WriteOnly));
    out.write(R"(<?xml version="1.0" encoding="UTF-8"?>
<drumkit_info>
 <name>Moogish</name>
 <author>Klaatu</author>
 <instrumentList/>
</drumkit_info>)");
    out.close();
    CHECK(bankCredits(kitDir + "/drumkit.xml").author == "Klaatu (Hydrogen kit conversion)");
  }

  SECTION("the <license> spelling")
  {
    const auto c = bankCredits(makeHydrogenKit(tmp("licensedkit")));
    CHECK(c.author == "tests");
    CHECK(c.license == "CC0");
  }

  SECTION("a gig names its engineer and copyright")
  {
    // libgig cannot save a gig without samples: credit an existing bank.
    const auto path = makeGigFile(tmp("credited.gig"));
    {
      RIFF::File riff(path.toStdString());
      gig::File f(&riff);
      // Save() rewrites the sample and instrument tables, which load lazily
      f.GetFirstSample();
      f.GetFirstInstrument();
      f.pInfo->Engineer = "Some Engineer";
      f.pInfo->Copyright = "(c) Somebody 2001";
      f.Save();
    }

    const auto c = bankCredits(path);
    CHECK(c.author == "Some Engineer");
    CHECK(c.copyright == "(c) Somebody 2001");
  }

  SECTION("files without credits")
  {
    CHECK(bankCredits(makeSf2File(tmp("credits.sf2"))).author.isEmpty());
    CHECK(bankCredits(tmp("does-not-exist.gig")).author.isEmpty());
  }
}

// ---- Output placement: DLS2 wave links and channel sends, gig mid/side ----

namespace
{
struct DlsSend
{
  uint16_t destination;
  int32_t scale;
};

// One mono sample, one region per key from 40 up, each placed by its wave
// link (flags, phase group, channel) and by the channel sends of a region
// articulation
struct DlsPlacement
{
  bool multiChannel{};
  uint16_t phaseGroup{};
  uint32_t channel{};
  std::vector<DlsSend> sends;
};
QString makeDlsPlacementFile(const QString& path, const std::vector<DlsPlacement>& regions)
{
  {
    DLS::File f;
    DLS::Sample* smp = f.AddSample();
    smp->FormatTag = DLS_WAVE_FORMAT_PCM;
    smp->Channels = 1;
    smp->BitDepth = 16;
    smp->BlockAlign = 2;
    smp->FrameSize = 2;
    smp->SamplesPerSecond = RATE;
    smp->AverageBytesPerSecond = RATE * 2;
    smp->Resize(FRAMES);

    DLS::Instrument* ins = f.AddInstrument();
    ins->pInfo->Name = "Placement";
    for(std::size_t i = 0; i < regions.size(); i++)
    {
      DLS::Region* rgn = ins->AddRegion();
      rgn->SetKeyRange(uint16_t(40 + i), uint16_t(40 + i));
      rgn->SetSample(smp);
      rgn->MultiChannel = regions[i].multiChannel;
      rgn->PhaseMaster = regions[i].phaseGroup != 0 && regions[i].channel == 1;
      rgn->PhaseGroup = regions[i].phaseGroup;
      rgn->Channel = regions[i].channel;
    }
    f.Save(path.toStdString());
    auto data = rampData();
    smp->SetPos(0);
    smp->Write(data.data(), FRAMES);
  }

  // libgig does not create articulations: add the lar2 / art2 chunks to the
  // region lists of the saved file
  RIFF::File riff(path.toStdString());
  RIFF::List* lins = riff.GetSubList(LIST_TYPE_LINS);
  REQUIRE(lins);
  RIFF::List* ins = lins->GetFirstSubList();
  REQUIRE(ins);
  RIFF::List* lrgn = ins->GetSubList(LIST_TYPE_LRGN);
  REQUIRE(lrgn);
  std::size_t i = 0;
  for(RIFF::List* rgn = lrgn->GetFirstSubList(); rgn && i < regions.size();
      rgn = lrgn->GetNextSubList(), i++)
  {
    const auto& sends = regions[i].sends;
    if(sends.empty())
      continue;
    RIFF::List* lar2 = rgn->AddSubList(LIST_TYPE_LAR2);
    const uint32_t size = 8 + 12 * sends.size();
    RIFF::Chunk* art2 = lar2->AddSubChunk(CHUNK_ID_ART2, size);
    auto* p = static_cast<uint8_t*>(art2->LoadChunkData());
    REQUIRE(p);
    const auto put16 = [&](uint32_t off, uint16_t v) {
      p[off] = uint8_t(v);
      p[off + 1] = uint8_t(v >> 8);
    };
    const auto put32 = [&](uint32_t off, uint32_t v) {
      put16(off, uint16_t(v));
      put16(off + 2, uint16_t(v >> 16));
    };
    put32(0, 8);
    put32(4, uint32_t(sends.size()));
    for(std::size_t c = 0; c < sends.size(); c++)
    {
      const uint32_t off = 8 + 12 * c;
      put16(off, DLS::conn_src_none);
      put16(off + 2, DLS::conn_src_none);
      put16(off + 4, sends[c].destination);
      put16(off + 6, DLS::conn_trn_none);
      put32(off + 8, uint32_t(sends[c].scale));
    }
  }
  riff.Save();
  return path;
}

constexpr int32_t dlsDb(double db)
{
  return int32_t(db * 655360.);
}
}

// A stereo pair of mono regions plays left and right; a plain mono region
// stays centred. Channel bit 0 alone is also the DLS 1 "mono" value: it only
// means left within a multichannel or phase-grouped link.
TEST_CASE("loader: dls_wave_link_places_regions", "[deuterium]")
{
  const auto path = makeDlsPlacementFile(
      tmp("placement_wlnk.dls"),
      {{true, 1, 1, {}},   // 40: multichannel left, phase master
       {true, 1, 2, {}},   // 41: multichannel right
       {false, 0, 1, {}},  // 42: mono
       {false, 2, 1, {}},  // 43: left of a phase group
       {false, 2, 2, {}},  // 44: right of a phase group
       {false, 0, 2, {}},  // 45: right channel of a stereo file
       {true, 0, 4, {}}}); // 46: centre
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  const auto& regions = info->instruments[0].regions;
  REQUIRE(regions.size() == 7);
  CHECK(int(regions[0].pan) == -64);
  CHECK(int(regions[1].pan) == 63);
  CHECK(int(regions[2].pan) == 0);
  CHECK(int(regions[3].pan) == -64);
  CHECK(int(regions[4].pan) == 63);
  CHECK(int(regions[5].pan) == 63);
  CHECK(int(regions[6].pan) == 0);
}

// DLS2 channel output destinations: what a region sends to each output
// sets its image and level, played through the engine's constant-power pan
TEST_CASE("loader: dls_channel_sends_place_regions", "[deuterium]")
{
  using namespace DLS;
  const auto path = makeDlsPlacementFile(
      tmp("placement_sends.dls"),
      {{false, 0, 0, {{conn_dst_left, dlsDb(0)}}},
       {false, 0, 0, {{conn_dst_right, dlsDb(0)}}},
       {false, 0, 0, {{conn_dst_left, dlsDb(-6)}, {conn_dst_right, dlsDb(0)}}},
       {false, 0, 0, {{conn_dst_center, dlsDb(0)}}},
       {false, 0, 0, {{conn_dst_leftrear, dlsDb(0)}}},
       {false, 0, 0,
        {{conn_dst_left, dlsDb(0)}, {conn_dst_right, int32_t(0x80000000)}}}});
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  const auto& regions = info->instruments[0].regions;
  REQUIRE(regions.size() == 6);

  // What the engine sends to the left and right outputs for a region
  const auto outputs = [](const GigRegion& r) {
    const double theta = (std::clamp(r.pan / 64.0, -1., 1.) + 1.) * (M_PI / 4.);
    return std::pair{r.sampleAttenuation * std::cos(theta),
                     r.sampleAttenuation * std::sin(theta)};
  };
  const auto near = [](double a, double b) { return std::abs(a - b) < 0.03; };

  CHECK(int(regions[0].pan) == -64);
  CHECK(near(outputs(regions[0]).first, 1.));
  CHECK(int(regions[1].pan) == 63);
  CHECK(near(outputs(regions[1]).second, 1.));
  {
    const auto [l, r] = outputs(regions[2]);
    CHECK(near(l, std::pow(10., -6. / 20.)));
    CHECK(near(r, 1.));
  }
  {
    // The centre is shared between left and right at equal power
    const auto [l, r] = outputs(regions[3]);
    CHECK(int(regions[3].pan) == 0);
    CHECK(near(l, M_SQRT1_2));
    CHECK(near(r, M_SQRT1_2));
  }
  // Rear outputs fold into their side
  CHECK(int(regions[4].pan) == -64);
  // A send at the minimum gain is silence
  CHECK(int(regions[5].pan) == -64);
}

// gig MSDecode: the stereo sample holds mid and side; a region asking for
// it plays left = M + S, right = M - S. The same sample in a region that
// does not ask plays as stored.
TEST_CASE("loader: gig_mid_side_samples_are_decoded", "[deuterium]")
{
  const QString path = tmp("midside.gig");
  {
    gig::File f;
    gig::Sample* smp = f.AddSample();
    smp->Channels = 2;
    smp->BitDepth = 16;
    smp->FrameSize = 4;
    smp->SamplesPerSecond = RATE;
    smp->Resize(FRAMES);
    gig::Instrument* ins = f.AddInstrument();
    for(int i = 0; i < 2; i++)
    {
      gig::Region* rgn = ins->AddRegion();
      rgn->SetKeyRange(36 + 12 * i, 47 + 12 * i);
      rgn->SetSample(smp);
      rgn->pDimensionRegions[0]->pSample = smp;
      rgn->pDimensionRegions[0]->MSDecode = i == 0;
    }
    f.Save(path.toStdString());
    std::vector<int16_t> data(FRAMES * 2);
    for(int i = 0; i < FRAMES; i++)
    {
      data[2 * i] = 8000;     // mid
      data[2 * i + 1] = 4000; // side
    }
    smp->SetPos(0);
    smp->Write(data.data(), FRAMES);
  }
  auto info = loadGigFileMetadata(path);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  const auto& regions = loaded->instruments[0].regions;
  REQUIRE(regions.size() == 2);
  for(const auto& r : regions)
  {
    REQUIRE(r.sample.data);
    REQUIRE(r.sample.data->size() == 2);
    const double l = (*r.sample.data)[0][10] * 32768.;
    const double rr = (*r.sample.data)[1][10] * 32768.;
    if(r.keyLow == 36)
    {
      CHECK(std::abs(l - 12000.) < 1.);
      CHECK(std::abs(rr - 4000.) < 1.);
    }
    else
    {
      CHECK(std::abs(l - 8000.) < 1.);
      CHECK(std::abs(rr - 4000.) < 1.);
    }
  }
}

// ---- Samples with more than two channels ----

namespace
{
// A DLS whose one region plays a PCM sample of `channels` channels, channel
// c holding the constant (c + 1) * 1000 (in 16-bit units)
QString makeMultichannelDls(const QString& path, int channels, int bitDepth)
{
  DLS::File f;
  const int bytes = bitDepth / 8;
  DLS::Sample* smp = f.AddSample();
  smp->FormatTag = DLS_WAVE_FORMAT_PCM;
  smp->Channels = uint16_t(channels);
  smp->BitDepth = uint16_t(bitDepth);
  smp->BlockAlign = uint16_t(channels * bytes);
  smp->FrameSize = uint16_t(channels * bytes);
  smp->SamplesPerSecond = RATE;
  smp->AverageBytesPerSecond = RATE * channels * bytes;
  smp->Resize(FRAMES);
  DLS::Instrument* ins = f.AddInstrument();
  DLS::Region* rgn = ins->AddRegion();
  rgn->SetKeyRange(0, 127);
  rgn->SetSample(smp);
  f.Save(path.toStdString());

  std::vector<uint8_t> data;
  for(int i = 0; i < FRAMES; i++)
    for(int c = 0; c < channels; c++)
    {
      const int32_t v = (c + 1) * 1000 * (bitDepth == 24 ? 256 : 1);
      for(int b = 0; b < bytes; b++)
        data.push_back(uint8_t(v >> (8 * b)));
    }
  smp->SetPos(0);
  smp->Write(data.data(), FRAMES);
  return path;
}

// A 16-bit PCM wav of `channels` channels, same content
QString makeMultichannelWav(const QString& path, int channels)
{
  using namespace sf2writer;
  QByteArray fmt;
  u16(fmt, 1);
  u16(fmt, uint16_t(channels));
  u32(fmt, RATE);
  u32(fmt, RATE * 2 * channels);
  u16(fmt, uint16_t(2 * channels));
  u16(fmt, 16);
  QByteArray smp;
  for(int i = 0; i < FRAMES; i++)
    for(int c = 0; c < channels; c++)
      u16(smp, uint16_t((c + 1) * 1000));
  QByteArray contents = chunk("fmt ", fmt) + chunk("data", smp);
  QByteArray file;
  fourcc(file, "RIFF");
  u32(file, contents.size() + 4);
  fourcc(file, "WAVE");
  file.append(contents);
  QFile out(path);
  out.open(QIODevice::WriteOnly);
  out.write(file);
  out.close();
  return path;
}
}

// The voice plays the first two channels of a sample, as it does for an
// audio file: a bank sample with more channels plays those two
TEST_CASE("loader: samples_with_more_than_two_channels_play", "[deuterium]")
{
  for(auto [channels, bitDepth] : {std::pair{4, 16}, std::pair{3, 24}, std::pair{6, 8}})
  {
    INFO(channels << " channels, " << bitDepth << " bits");
    const auto path = makeMultichannelDls(
        tmp(QString("multichannel_%1_%2.dls").arg(channels).arg(bitDepth)), channels,
        bitDepth);
    auto info = loadGigFileMetadata(path);
    REQUIRE(info);
    auto loaded = loadGigFileSamples(info, RATE, {});
    REQUIRE(loaded);
    REQUIRE(loaded->instruments[0].regions.size() == 1);
    const auto& data = loaded->instruments[0].regions[0].sample.data;
    REQUIRE(data);
    REQUIRE(data->size() == 2);
    REQUIRE((*data)[0].size() == std::size_t(FRAMES));
    // 8-bit RIFF samples are unsigned: the stored byte is offset by 128
    const double unit = bitDepth == 8 ? 1. / 128. : 1. / 32768.;
    const auto expected = [&](int c) {
      if(bitDepth == 8)
        return (uint8_t((c + 1) * 1000) - 128) * unit;
      return (c + 1) * 1000 * unit;
    };
    CHECK(std::abs((*data)[0][10] - expected(0)) < 1e-6);
    CHECK(std::abs((*data)[1][10] - expected(1)) < 1e-6);
  }

  // Plain audio files already decode every channel; the voice reads the
  // first two
  const auto wav = makeMultichannelWav(tmp("multichannel.wav"), 4);
  auto info = loadGigFileMetadata(wav);
  REQUIRE(info);
  auto loaded = loadGigFileSamples(info, RATE, {});
  REQUIRE(loaded);
  const auto& data = loaded->instruments[0].regions[0].sample.data;
  REQUIRE(data);
  REQUIRE(data->size() >= 2);
  CHECK(std::abs((*data)[0][10] - 1000. / 32768.) < 1e-4);
  CHECK(std::abs((*data)[1][10] - 2000. / 32768.) < 1e-4);
}
