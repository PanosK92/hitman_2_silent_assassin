#pragma once
#include "game.h"
#include <span>

// The geometry of the whole level, for the shadow maps and Aether. The engine draws only the rooms the camera can see
// through their portals, so a roof or a wall in the next room would let the sun through.

// Game thread, before the level is drawn from a camera.
void occluders_collect(Cpu& c);
// What the engine has to draw even out of sight: bodies, for their pose, and one object of each shape with holes in its
// texture, once, for that texture. In the renderer's world.
struct Posed_occluder
{
    uint32_t node;
    float turn[9], position[3], centre[3], radius; // the images of x, y and z first
    bool anywhere; // wherever it stands
};
std::span<const Posed_occluder> occluders_posed();
// Another level is about to load.
void occluders_reset();
