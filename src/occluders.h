#pragma once
#include "game.h"

// The solid geometry of the whole level, for the shadow maps and Aether. The engine draws only the rooms the camera can see
// through their portals, so a roof or a wall in the next room would let the sun through.

// Game thread, before the level is drawn from a camera.
void occluders_collect(Cpu& c);
// Another level is about to load.
void occluders_reset();
