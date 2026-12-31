#pragma once

inline constexpr int retry_vulkan_exit = 0x4832564b; // H2VK

int run_launcher();
// Checks the launcher's configuration without showing it and prints the game it found.
int verify_launcher();
// Deletes the whole cache, including saves and settings, after the launcher has asked.
int clear_player_data();
