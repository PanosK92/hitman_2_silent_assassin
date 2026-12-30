#pragma once
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// One option: its default and what it accepts, either a list of values or a range.
struct Setting
{
    const char* section;
    const char* key;
    const char* initial;
    const char* help;
    std::vector<std::string> choices;
    double low = 0, high = 0;
};

// Every option the player has, in the launcher's order. The game's own options menu is not used.
const std::vector<Setting>& settings_list();

// The player's choices, kept in cache/settings.ini beside the executable.
struct Settings
{
    std::filesystem::path executable; // the original hitman2.exe, inside the player's install
    std::map<std::string, std::string> values;
    const std::string& operator[](const std::string& key) const
    {
        return values.at(key);
    }
};

std::filesystem::path settings_file();
Settings settings_read(const std::filesystem::path& file);
// Refuses a value settings_read would refuse.
void settings_write(const std::filesystem::path& file, const Settings& settings);

// The choices as lines of the game's hitman2.ini; one without a value is taken out, which is how the game turns it off.
using Ini_entries = std::vector<std::pair<std::string, std::optional<std::string>>>;
Ini_entries settings_game_entries(const Settings& settings);

// The original executable in the Steam library that holds the game (app 6850); empty when Steam does not have it.
std::filesystem::path steam_find_game();
