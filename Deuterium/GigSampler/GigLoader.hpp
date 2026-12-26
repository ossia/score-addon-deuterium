#pragma once
#include <ossia/dataflow/nodes/media.hpp>

#include <array>
#include <atomic>
#include <bitset>
#include <memory>
#include <string>
#include <vector>

namespace Deuterium::Gig
{

struct GigSample
{
  // Decoded audio, shared between all regions that reference the same
  // source sample (null until phase 2 populated it)
  std::shared_ptr<ossia::audio_array> data;
  // For samples stored outside the bank file (e.g. Hydrogen drumkit layers):
  // absolute path of the audio file to decode in phase 2
  std::string sourceFile;
  uint32_t sampleRate{44100};
  uint32_t midiUnityNote{60};
  int32_t fineTune{0}; // cents
  bool hasLoop{false};
  uint32_t loopStart{0};
  uint32_t loopEnd{0};
  int loopType{0}; // 0=forward, 1=bidirectional, 2=backward
  // SF2 sampleModes 3 / DLS release loops: loop while the note is held,
  // then play through the rest of the sample
  bool loopUntilRelease{false};

  // What a bank that names its samples by file (SFZ) leaves to the sample
  // file, resolved when phase 2 opens it. Frames count in the file's own
  // rate; -1 = not given by the bank.
  struct Deferred
  {
    // The bank sets no loop mode: the sample's own loop (wav smpl chunk)
    // plays if it has one
    bool loopFromFile{false};
    // Loop points the bank gives; a looping region without them loops what
    // the file says, or else the whole sample
    int64_t loopStart{-1};
    int64_t loopEnd{-1}; // inclusive, as SFZ counts it
    // Last frame to play (SFZ end=), inclusive
    int64_t end{-1};
    // pitch_keycenter=sample: the root key is the file's smpl unity note
    bool unityFromFile{false};
  };
  Deferred deferred;
};

struct GigRegion
{
  uint8_t keyLow{0};
  uint8_t keyHigh{127};
  uint8_t velLow{0};
  uint8_t velHigh{127};

  // EG1 (amplitude)
  double eg1Delay{0.0};
  double eg1Attack{0.0};
  double eg1Hold{0.0};
  double eg1Decay{0.0};
  double eg1Sustain{1.0};
  double eg1Release{0.05};
  // dB-slope (EMU) time semantics: decay time is for a full 96 dB fall and
  // ends at the sustain level (SF2/DLS); false = time-to-sustain semantics
  // (gig, Hydrogen, user knobs)
  bool eg1DbSlope{false};
  // Hold scaling per key (SF2 keynumToVolEnvHold), timecents/key rel. key 60
  float keynumToHold{0.f};

  // Filter
  bool vcfEnabled{false};
  uint8_t vcfCutoff{127};
  uint8_t vcfResonance{0};
  // File-specified resonance in centibels (SF2 initialFilterQ / DLS filter Q);
  // < 0 = not set, use the vcfResonance byte. The engine applies the SF2
  // -3.01 dB convention and passband gain compensation for this path.
  float vcfQCb{-1.f};

  // Playback
  bool pitchTrack{true};
  double keyScale{1.0}; // semitones of pitch per key step (SF2 scaleTuning/100)
  int8_t pan{0};        // -64..63
  double sampleAttenuation{1.0};
  uint32_t sampleStartOffset{0};

  // Vol env decay scaling per key (SF2 keynumToVolEnvDecay, timecents/key
  // relative to key 60); 0 = none
  float keynumToDecay{0.f};

  // File-specified vibrato (SF2 vibLfo); toPitch in cents, 0 = none
  float vibLfoToPitch{0.f};
  float vibLfoFreq{4.f};   // Hz
  float vibLfoDelay{0.f};  // seconds

  // File-specified modLfo (SF2): tremolo / filter wobble / pitch
  float modLfoToPitch{0.f}; // cents, 0 = none
  float modLfoToFc{0.f};    // cents
  float modLfoToVol{0.f};   // centibels
  float modLfoFreq{4.f};    // Hz
  float modLfoDelay{0.f};   // seconds

  // File-specified modulation envelope (SF2 EG2) -> pitch / cutoff
  float modEnvToPitch{0.f}; // cents, 0 = none
  float modEnvToFc{0.f};    // cents
  float eg2Delay{0.f}, eg2Attack{0.f}, eg2Hold{0.f}, eg2Decay{0.f};
  float eg2Sustain{1.f}; // 0..1 fraction of the envelope peak
  float eg2Release{0.f};

  // Exact filter cutoff when the file specifies one (Hz); < 0 = use the
  // quantized vcfCutoff byte (gig / Hydrogen paths)
  float vcfCutoffHz{-1.f};
  // On top of vcfCutoffHz (SFZ fil_keytrack / fil_keycenter / fil_veltrack):
  // cents of cutoff per key away from the center key, and cents at full
  // velocity
  float vcfKeytrackCents{0.f};
  int vcfKeycenter{60};
  float vcfVeltrackCents{0.f};

  // SF2 default velocity->cutoff modulator amount in cents (0 = disabled;
  // banks can override it, including to 0); applies for velocities >= 64
  float velToFcCents{0.f};

  // Instrument-zone key / velocity overrides (SF2 gens 46/47); -1 = none.
  // Zone matching and note-off use the played values, pitch and velocity
  // response use these.
  int forcedKey{-1};
  int forcedVelocity{-1};

  // Trailing frames cut off the sample end (SF2 endAddrsOffset, stored
  // positive); rescaled with the loop points when resampling
  uint32_t sampleEndOffset{0};

  // Drum-style behavior (Hydrogen kits; also expressible by other formats)
  bool oneShot{false};       // ignore note-off, play until the sample ends
  bool muted{false};         // region loaded but never triggered
  bool applyVelocity{true};  // velocity scales the gain
  double pitchOffset{0.0};   // constant pitch offset, in semitones
  double randomPitch{0.0};   // per-hit random pitch, +/- this many semitones
  int chokeGroup{-1};        // regions sharing a group cut each other off
                             // (Hydrogen muteGroup, SF2 exclusiveClass,
                             //  DLS/gig KeyGroup); -1 = none
  // Which group's strikes cut this region's voices, when it is not its own
  // chokeGroup (SFZ off_by: a region can be cut by another group than the
  // one it cuts); kChokedByOwnGroup = chokeGroup, kNeverChoked = none
  static constexpr int kChokedByOwnGroup = -1;
  static constexpr int kNeverChoked = -2;
  int chokedBy{kChokedByOwnGroup};
  // Fade of a cut voice, in seconds; < 0 = the engine's default
  float chokeFade{-1.f};
  bool releaseTrigger{false}; // triggered on note-off instead of note-on
  int rrIndex{-1};           // alternation index within its zone (gig
                             // round-robin/random dimensions); -1 = none
  int selectionAlgo{0};      // how same-zone alternatives are picked:
                             // 0 = all/velocity, 1 = round-robin, 2 = random

  // gig: the file's own velocity -> gain response (0..1 per velocity);
  // null = the Vel curve control's built-in curves
  std::shared_ptr<const std::array<float, 128>> velGainTable;
  // gig EG1: attack start level (0..1), and the fall from the sustain level
  // to silence while the key is held (seconds; < 0 = sustain held)
  double eg1PreAttack{0.0};
  double eg1Decay2{-1.0};
  // gig release triggers: gain lost per second the note was held (0 = none)
  double releaseTriggerDecay{0.0};
  // SFZ rt_decay: the same, in dB per second
  double releaseTriggerDecayDb{0.0};

  // SFZ keyswitches: the region plays only while the last keyswitch struck
  // (GigInstrument::keyswitches) is within [swLow, swHigh]; -1 = always
  int swLow{-1};
  int swHigh{-1};

  // SFZ locc / hicc: the region plays only while each controller is within
  // its range, read on the channel of the note when it is struck
  struct CcCondition
  {
    uint8_t cc{};
    uint8_t low{};
    uint8_t high{127};
  };
  std::vector<CcCondition> ccConditions;

  // Regions only alternate (round-robin / random) with the regions of the
  // same zone and the same family; -1 = all of the zone's regions. SFZ sets
  // the header block a region came from, so that layered groups each pick
  // their own alternative and keyswitched articulations do not mix.
  int altFamily{-1};

  // gig filter, on top of vcfEnabled / vcfCutoff: the SamplerParams filter
  // type to use, the per-velocity cutoff factor, keyboard tracking around a
  // breakpoint key, and EG2 / LFO2 scaling the cutoff (in 0..127 units)
  int vcfType{2}; // SamplerParams::FilterLowpass
  std::shared_ptr<const std::array<float, 128>> vcfVelTable;
  int vcfKeytrackBreakpoint{-1}; // < 0 = no keyboard tracking
  bool gigCutoffEnv{false};      // EG2 (eg2* fields) scales the cutoff
  float eg2PreAttack{0.f};       // 0..1
  float gigLfo2Depth{0.f};       // 0..1 of the cutoff taken away at the peak
  float gigLfo2Freq{1.f};        // Hz

  // gig layer crossfade: gain from a controller value through the
  // in/out ramps; xfadeSource -1 = none, -2 = velocity, else a CC number
  int xfadeSource{-1};
  bool xfadeInvert{false};
  uint8_t xfadeInStart{0}, xfadeInEnd{0}, xfadeOutStart{0}, xfadeOutEnd{0};

  // Display name of the sound, for formats that have one (Hydrogen drum
  // names); shown on the trigger pads
  std::string noteLabel;

  // Precomputed alternation grouping (regions sharing the exact same key and
  // velocity zone), so the audio thread never has to group; see
  // assignAlternationGroups()
  int altGroup{-1};
  uint8_t altIndex{0};
  uint8_t altCount{1};

  GigSample sample;
};

struct GigInstrument
{
  std::string name;
  int32_t attenuation{0};
  int pitchbendRange{-1}; // semitones; < 0 = the bank does not say
  std::vector<GigRegion> regions;

  // SFZ: the keys that switch articulations, and the one active on load
  // (-1 = none until a keyswitch is struck)
  std::bitset<128> keyswitches;
  int defaultKeyswitch{-1};
  // Controller values the instrument starts from (SFZ set_ccN), on every
  // channel: {cc, value}
  std::vector<std::pair<uint8_t, uint8_t>> ccDefaults;
};

struct GigFileInfo
{
  std::string name;
  std::string filePath;
  std::vector<GigInstrument> instruments;
  int selectedInstrument{0};
};

// The process customData is either a plain file path, or
// "<path>|<instrument index>" to select a specific instrument (gig/dls) or
// preset (sf2) of a multi-instrument file.
struct ParsedInstrumentPath
{
  QString file;
  int instrument{0};
};
ParsedInstrumentPath parseInstrumentPath(const QString& data);

// Lists the names of all instruments (gig/dls) or presets (sf2) of a file,
// without loading any sample data. Returns an empty list on error.
std::vector<std::string> listInstruments(const QString& filePath);

// Where listInstrumentNames() got its names from
struct InstrumentNamesSource
{
  // Read from the name chunks alone, without parsing the bank
  bool direct{false};
  // When a gig, dls or sf2 file had to be parsed after all: what was
  // unexpected in it (static string)
  const char* whyNotDirect{nullptr};
};

// Same result as listInstruments(), for enumerating many files: the names of
// gig, dls and sf2 banks are read straight from the chunks that hold them
// whenever the file is laid out as expected, instead of parsing the whole
// bank. For listing a library, not for loading an instrument.
std::vector<std::string> listInstrumentNames(
    const QString& filePath, InstrumentNamesSource* source = nullptr);

// Whether an instrument name says nothing about the instrument: empty, the
// placeholders DLS converters write ("Single-Region Instrument",
// "Instrument 3"...), or the "Program N" labels listInstruments() gives
// those instead
bool isPlaceholderInstrumentName(const std::string& name);

// Keeps what a bank file said within what playback can take: finite
// envelope times and gains, sane tunings. Every loader runs its regions
// through it.
void sanitizeRegion(GigRegion& r);

// Human-readable format family of a sample file, determined by content
// sniffing with the extension as fallback: "GIG", "DLS", "SF2", "KORG",
// "SFZ", "Drumkit" or "Audio".
QString formatName(const QString& filePath);

// What a bank file says about who made it, read from its own metadata:
// Hydrogen's <author>, <info> and <license> (or <licence>), the INFO chunk of
// GIG, DLS and SF2 files. Fields the file does not have stay empty.
struct BankCredits
{
  QString author;
  QString license;
  QString copyright;
  QString info; // plain text
};
BankCredits bankCredits(const QString& filePath);

// The audio files a bank names outside of itself -- the layers of a Hydrogen
// drumkit, the .KSF samples of a KORG .KMP, the samples and #included .sfz
// files of an SFZ -- relative to the bank's folder.
// Empty for self-contained banks (GIG, DLS, SF2) and plain audio files.
std::vector<QString> externalSampleFiles(const QString& filePath);

// Phase 1: Fast metadata parse (GUI-safe).
// Returns a GigFileInfo with all region/instrument metadata populated
// but with empty sample data arrays.
std::shared_ptr<GigFileInfo>
loadGigFileMetadata(const QString& filePath, int instrumentIndex = 0);

// Phase 2: Load and convert all sample data (slow, run on worker thread).
// Fills in sample.data for every region of the selected instrument.
// Checks cancelled token periodically and aborts early if set.
// Returns a new GigFileInfo with fully populated sample data.
std::shared_ptr<GigFileInfo> loadGigFileSamples(
    const std::shared_ptr<GigFileInfo>& metadata,
    int targetRate,
    const std::shared_ptr<std::atomic<bool>>& cancelled);

// Monotonic counters for the two loader caches (parsed bank files, decoded
// external audio files). The tests read them to check that a cache hits and
// that it is invalidated when the file on disk changes.
struct LoaderCacheStats
{
  uint64_t bankParses{};   // bank files handed to libgig
  uint64_t bankHits{};     // bank parses served from the cache
  uint64_t audioDecodes{}; // audio files read from disk
  uint64_t audioHits{};    // audio decodes served from the cache
  uint64_t drwavDecodes{}; // of the decodes, the ones that took the mmap path
  uint64_t libavDecodes{}; // of the decodes, the ones that went through libav
  uint64_t parallelConversions{}; // sample conversions that fanned out
};
LoaderCacheStats loaderCacheStats();

// Drops everything both caches hold. Only needed by the tests: the caches
// are bounded and invalidate themselves on mtime/size changes.
void clearLoaderCaches();

// Only for the tests, null otherwise: called for each raw buffer that is
// converted, by the thread that took it, once this thread has checked the
// cancel token. To be set while nothing loads.
extern void (*onRawBufferTaken)();

}
