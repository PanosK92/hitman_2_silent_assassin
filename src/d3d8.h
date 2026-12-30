#pragma once
#include "game.h"
#include <string>

void d3d8_register();
// The game's name for a texture it has just made and filled.
void d3d8_name_texture(Cpu& c, uint32_t guest, const std::string& name);
// The game opens a file. For a scene it sets the size the game believes its screen has.
void d3d8_enter_scene(Cpu& c, const std::string& file);
