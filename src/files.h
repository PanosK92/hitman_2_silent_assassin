#pragma once
#include "game.h"

// The game's file system. The guest sees its install directory as C:\HITMAN2. Reads look in the player's own files
// (Game::userdata) first and then in the install; everything written, renamed or deleted stays in userdata. No host
// path inside the install is ever opened for writing.
constexpr const char* guest_install = "C:\\HITMAN2";
constexpr const char* guest_program = "C:\\HITMAN2\\hitman2.exe";

void files_register();
// A file below a folder. The game does not mind upper and lower case, and Linux does, so there this finds the name as the disk has it.
#ifdef _WIN32
inline std::filesystem::path host_path(const std::filesystem::path& root, const std::filesystem::path& relative)
{
    return root / relative;
}
#else
std::filesystem::path host_path(const std::filesystem::path& root, const std::filesystem::path& relative);
#endif
// Puts the chosen drawing size and the launcher's options into the player's own copy of hitman2.ini, which the game reads instead of the install's.
// The game always runs its windowed path, which takes any size: its fullscreen one (RenderD3D 0x100197b0) snaps to 4:3 modes
// up to 1600x1200. The host decides whether the window fills the monitor.
void files_set_options(int width, int height);
// Closes a file or search handle; false when the handle is neither.
bool file_close(uint32_t handle);
