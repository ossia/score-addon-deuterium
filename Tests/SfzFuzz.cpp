// Mutation fuzzer for the SFZ loader and the playback of what it loads.
//
// Seeds are .sfz files found under the given folders. Each iteration takes
// one, mutates its text (bytes, truncation, lines of opcodes with extreme or
// malformed values, headers, includes, defines), writes it next to the seed
// so that its sample paths still resolve, then loads it like score does and
// plays it through the executor with random MIDI. Meant to run with UBSan
// (DEUTERIUM_SANITIZE_TOOLS), and under valgrind.
//
//   Deuterium_SfzFuzz [--iterations N] [--seed S] [--no-play] <folders...>
//
// The mutated file of the iteration in progress is left as
// <seed folder>/.deuterium-fuzz.sfz: on a crash it is the reproducer.

#include <Deuterium/GigSampler/Executor/Component.cpp>
#include <Deuterium/GigSampler/SfzLoader.hpp>

#include <ossia/dataflow/exec_state_facade.hpp>

#include <QCoreApplication>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>

#include <libremidi/ump_events.hpp>

#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Deuterium::Gig;
using Deuterium::Gig::Executor::gigsampler_node;

namespace
{
constexpr double rate = 48000.;
constexpr int frames = 256;

const char* const opcodes[] = {
    "sample", "lokey", "hikey", "key", "pitch_keycenter", "lovel", "hivel",
    "volume", "amplitude", "pan", "transpose", "tune", "pitch_keytrack",
    "pitch_random", "bend_up", "bend_down", "amp_veltrack", "amp_velcurve_1",
    "amp_velcurve_127", "amp_velcurve_64", "rt_decay", "ampeg_delay",
    "ampeg_attack", "ampeg_hold", "ampeg_decay", "ampeg_sustain",
    "ampeg_release", "ampeg_start", "loop_mode", "loop_start", "loop_end",
    "loopstart", "loopend", "offset", "end", "fil_type", "cutoff", "resonance",
    "fil_keytrack", "fil_keycenter", "fil_veltrack", "pitchlfo_depth",
    "pitchlfo_freq", "amplfo_depth", "amplfo_freq", "fillfo_depth",
    "fillfo_freq", "lfo01_freq", "lfo01_pitch", "lfo02_volume", "lfo3_cutoff",
    "pitcheg_depth", "pitcheg_attack", "fileg_depth", "fileg_decay",
    "fileg_sustain", "trigger", "group", "off_by", "off_mode", "off_time",
    "lorand", "hirand", "seq_length", "seq_position", "sw_last", "sw_lolast",
    "sw_hilast", "sw_default", "sw_lokey", "sw_hikey", "sw_down", "locc1",
    "hicc1", "locc64", "hicc127", "locc200", "lohdcc7", "hihdcc7",
    "on_locc64", "xfin_lovel", "xfin_hivel", "xfout_lovel", "xfout_hivel",
    "xfin_locc1", "xfin_hicc1", "xfout_locc1", "xfout_hicc1", "xfin_locc300",
    "set_cc1", "set_cc64", "set_hdcc7", "set_cc999", "label_key60",
    "default_path", "note_offset", "octave_offset", "polyphony", "direction",
    "count", "delay", "width", "position", "output", "", "=", "lokey ",
};

const char* const values[] = {
    "0", "1", "-1", "127", "128", "255", "-128", "60", "c4", "C#-1", "g9",
    "a10", "db4", "x", "", " ", "1e30", "-1e30", "1e-30", "nan", "inf", "-inf",
    "0.5", "99999999999999999999", "-99999999999999999999", "2147483647",
    "-2147483648", "4294967296", "loop_continuous", "loop_sustain",
    "one_shot", "no_loop", "release", "release_key", "first", "legato",
    "attack", "fast", "normal", "time", "lpf_2p", "hpf_1p", "bpf_2p",
    "brf_2p", "pkf_2p", "lsh", "sample", "$undefined", "$", "$$x",
    "*sine", "*silence", "*noise", "../../../../../../etc/passwd",
    "/dev/zero", "missing.wav", "\\\\", "a\\b.wav", "100%", "1,5", "0x10",
};

const char* const headers[] = {
    "<region>", "<group>", "<master>", "<global>", "<control>", "<curve>",
    "<effect>", "<sample>", "<midi>", "<>", "<region", "region>", "<<region>>",
    "<unknown_header>",
};

struct Mutator
{
  std::mt19937 rng;
  explicit Mutator(uint32_t seed)
      : rng{seed}
  {
  }

  int pick(int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng); }
  template <std::size_t N>
  const char* pick(const char* const (&a)[N])
  {
    return a[pick(int(N))];
  }

  std::string opcodeLine()
  {
    std::string l;
    for(int i = 0, n = 1 + pick(4); i < n; i++)
      l += std::string(pick(opcodes)) + "=" + pick(values) + " ";
    return l;
  }

  void mutate(std::string& s)
  {
    const int ops = 1 + pick(8);
    for(int k = 0; k < ops; k++)
    {
      const std::size_t pos = s.empty() ? 0 : std::size_t(pick(int(s.size()) + 1));
      switch(pick(11))
      {
        case 0: // flip a byte
          if(!s.empty())
            s[std::min(pos, s.size() - 1)] = char(pick(256));
          break;
        case 1: // truncate
          s.resize(pos);
          break;
        case 2: // delete a range
          s.erase(pos, std::size_t(pick(200)));
          break;
        case 3: // duplicate a range
        {
          const auto len = std::min<std::size_t>(std::size_t(pick(400)), s.size() - std::min(pos, s.size()));
          s.insert(pos, s.substr(std::min(pos, s.size()), len));
          break;
        }
        case 4:
        case 5:
        case 6: // opcodes with odd values
          s.insert(pos, "\n" + opcodeLine() + "\n");
          break;
        case 7: // headers
          s.insert(pos, std::string("\n") + pick(headers) + " " + opcodeLine() + "\n");
          break;
        case 8: // includes: of itself, missing, absurd
        {
          const char* incs[] = {
              "#include \".deuterium-fuzz.sfz\"", "#include \"nope.sfz\"",
              "#include \"\"", "#include", "#include \"/\"",
              "#include \"$undefined.sfz\""};
          s.insert(pos, std::string("\n") + incs[pick(6)] + "\n");
          break;
        }
        case 9: // defines
        {
          const char* defs[] = {
              "#define $x 1", "#define $x", "#define", "#define $ 1",
              "#define $sample_dir ..", "#define $undefined $undefined"};
          s.insert(pos, std::string("\n") + defs[pick(6)] + "\n");
          break;
        }
        case 10: // comments left open
          s.insert(pos, pick(2) ? "/*" : "//");
          break;
      }
    }
  }
};

void play(const std::shared_ptr<GigFileInfo>& info, Mutator& m)
{
  ossia::execution_state st;
  st.sampleRate = rate;
  st.bufferSize = frames;
  auto node = std::make_shared<gigsampler_node>(st);
  node->reload(std::shared_ptr<GigFileInfo>{info}, rate);

  int64_t date = 0;
  for(int block = 0; block < 60; block++)
  {
    for(int e = 0, n = m.pick(6); e < n; e++)
    {
      const auto ch = uint8_t(m.pick(3));
      const auto note = uint8_t(m.pick(128));
      switch(m.pick(6))
      {
        case 0:
        case 1:
          node->midi_in->data.messages.push_back(
              libremidi::from_midi1::note_on(ch, note, uint8_t(m.pick(128))));
          break;
        case 2:
          node->midi_in->data.messages.push_back(
              libremidi::from_midi1::note_off(ch, note, 0));
          break;
        case 3:
        {
          const uint8_t ccs[] = {1, 7, 10, 64, 70, 100, 107, 118, 120, 121, 123};
          node->midi_in->data.messages.push_back(libremidi::from_midi1::control_change(
              ch, ccs[m.pick(11)], uint8_t(m.pick(128))));
          break;
        }
        case 4:
          node->midi_in->data.messages.push_back(
              libremidi::from_midi1::pitch_bend(ch, uint16_t(m.pick(16384))));
          break;
        case 5: // the low keys, where keyswitches live
          node->midi_in->data.messages.push_back(libremidi::from_midi1::note_on(
              ch, uint8_t(m.pick(48)), uint8_t(1 + m.pick(127))));
          break;
      }
    }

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
    {
      for(double v : c)
        if(!std::isfinite(v))
        {
          std::fprintf(stderr, "non-finite output\n");
          std::abort();
        }
      std::fill(c.begin(), c.end(), 0.);
    }
  }
}
}

int main(int argc, char** argv)
{
  QCoreApplication app{argc, argv};
  int iterations = 2000;
  uint32_t seed = std::random_device{}();
  bool doPlay = true;
  QStringList dirs;
  const auto args = app.arguments();
  for(int i = 1; i < args.size(); i++)
  {
    if(args[i] == "--iterations" && i + 1 < args.size())
      iterations = args[++i].toInt();
    else if(args[i] == "--seed" && i + 1 < args.size())
      seed = args[++i].toUInt();
    else if(args[i] == "--no-play")
      doPlay = false;
    else
      dirs.push_back(args[i]);
  }

  QStringList seeds;
  for(const auto& d : dirs)
  {
    QDirIterator it{d, {"*.sfz", "*.SFZ"}, QDir::Files, QDirIterator::Subdirectories};
    while(it.hasNext())
    {
      const auto f = it.next();
      if(!f.endsWith(".deuterium-fuzz.sfz") && QFileInfo{f}.size() < 512 * 1024)
        seeds.push_back(f);
    }
  }
  if(seeds.empty())
  {
    std::fprintf(stderr, "no .sfz seeds\n");
    return 1;
  }
  seeds.sort();
  std::printf("%d seeds, %d iterations, seed %u\n", int(seeds.size()), iterations, seed);
  std::fflush(stdout);

  Mutator m{seed};
  int loaded = 0, played = 0;
  for(int it = 0; it < iterations; it++)
  {
    const auto& src = seeds[m.pick(int(seeds.size()))];
    QFile in{src};
    if(!in.open(QIODevice::ReadOnly))
      continue;
    std::string text = in.readAll().toStdString();
    m.mutate(text);

    const auto out = QFileInfo{src}.absoluteDir().filePath(".deuterium-fuzz.sfz");
    {
      QFile f{out};
      if(!f.open(QIODevice::WriteOnly))
        continue;
      f.write(text.data(), qint64(text.size()));
    }

    // What the library, collection and loading do with a file
    (void)listInstrumentNames(out);
    (void)externalSampleFiles(out);
    auto meta = loadGigFileMetadata(out);
    if(meta)
    {
      loaded++;
      // Keep the iterations short: big banks are parsed, not decoded
      if(doPlay && meta->instruments[0].regions.size() < 400)
      {
        if(auto full = loadGigFileSamples(meta, int(rate), nullptr))
        {
          play(full, m);
          played++;
        }
      }
    }
    if((it + 1) % 100 == 0)
    {
      std::printf("%d iterations, %d loaded, %d played\n", it + 1, loaded, played);
      std::fflush(stdout);
    }
  }
  for(const auto& d : seeds)
    QFile::remove(QFileInfo{d}.absoluteDir().filePath(".deuterium-fuzz.sfz"));
  std::printf("done: %d loaded, %d played\n", loaded, played);
  return 0;
}
