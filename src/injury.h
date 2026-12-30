#pragma once
#include "game.h"

void injury_install(Cpu& c);
void injury_scene(const std::string& name);
void injury_reset();
bool injury_guard(Cpu& c, uint32_t actor);
void injury_hit(Cpu& c, uint32_t actor, bool leg, bool left);
