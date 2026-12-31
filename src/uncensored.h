#pragma once
#include "game.h"
#include <filesystem>

// Steam's 1.02 edits the three Gurdwara missions. The Uncensored option runs them from the original scene files
// carried inside the executable and unpacked into the cache.
std::filesystem::path uncensored_folder();
// Whether that folder holds everything the option needs.
bool uncensored_ready(const std::filesystem::path& folder);
// The file that stands in for one of the install's, or an empty path. Takes every path the game reads from the install, in order.
std::filesystem::path uncensored_file(const std::filesystem::path& relative);
// Takes every file of the player's own that the game opens. A save only fits the version of the mission it was made in, so
// it is marked with that version and loads with it, whatever the option says by then.
void uncensored_save(const std::filesystem::path& own, bool writing);
void uncensored_install(std::vector<PageFunction>& pages);
