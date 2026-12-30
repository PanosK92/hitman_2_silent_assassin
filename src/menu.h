#pragma once
#include "game.h"

// Changes to the game's own menus. Called once hitman2.exe is in memory.
void menu_install(Cpu& c);

// Extra width on each side of the original 640 x 480 main menu.
float menu_margin();

constexpr unsigned pointer_side = 256;
std::vector<uint8_t> menu_pointer(bool outline);
