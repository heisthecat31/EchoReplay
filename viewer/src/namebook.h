#pragma once
// Who an account is, learned from this PC's own recordings.
//
// A recording whose recorder could not listen to the network holds the players' account ids but none of their
// names. The same accounts turn up by name in other recordings, so the book reads those: newest to the opened
// recording's date first, in the background, and only while somebody is still nameless. What it learns is kept in
// %LOCALAPPDATA%\EchoReplayViewer\names.tsv. Nothing is looked up online or sent anywhere.

#include <stdint.h>

#include <filesystem>
#include <string>
#include <vector>

#include "replay.h"

namespace erv::namebook {

void Init(const std::filesystem::path& store, std::vector<std::filesystem::path> folders);
void SetFolders(std::vector<std::filesystem::path> folders);
// Learns the names this recording holds, then looks for the ones it lacks.
void Opened(const Replay&);
// Writes the names found so far into the replay (its unnamed players, people and voices). True when one changed.
bool Apply(Replay&);
// While looking: files read / files to read. False when idle.
bool Looking(int& done, int& total);
void Shutdown();

}  // namespace erv::namebook
