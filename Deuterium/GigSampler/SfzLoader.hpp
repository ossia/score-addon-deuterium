#pragma once
#include <Deuterium/GigSampler/GigLoader.hpp>

#include <QString>

#include <memory>
#include <vector>

namespace Deuterium::Gig
{

// Whether this build reads SFZ: the sfizioso parser needs Abseil, which
// in-tree builds get from libossia
bool sfzSupported() noexcept;

struct SfzParseOptions
{
  // Keep the regions whose sample file is missing: listing only needs to
  // know there is something to play, collecting a bank wants every file
  bool keepMissingSamples{false};
};

struct SfzParseResult
{
  std::shared_ptr<GigFileInfo> info;
  // The files read: the .sfz itself, then what it #includes and the ARIA
  // .bank.xml that defined its variables, if any (absolute)
  std::vector<QString> sfzFiles;
  // Regions dropped for naming a sample file that does not exist
  int missingSamples{};
};

// Phase 1 for SFZ: parses an .sfz and everything it #includes with the
// sfizioso parser, and turns its <global> / <master> / <group> / <region>
// blocks into one instrument. Samples are named by absolute path in
// sample.sourceFile; what only the sample file knows (its own loop, its
// rate) is left in sample.deferred for phase 2. info is null when the file
// does not parse or has nothing to play.
SfzParseResult parseSfz(const QString& filePath, const SfzParseOptions& options = {});

}
