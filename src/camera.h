#pragma once
#include "game.h"

// The launcher's camera options, for the camera that follows the player. Called once hitman2.exe is in memory.
void camera_install(Cpu& c);
uint32_t camera_box_page(Cpu& c, uint32_t pc);
uint32_t camera_basis_page(Cpu& c, uint32_t pc);
uint32_t camera_node_page(Cpu& c, uint32_t pc);
// Active flight or the descent immediately after switching it off.
bool camera_flight_protected();
// Horizontal angle from the player's facing to the camera aim, in radians.
float camera_orbit_offset(uint32_t player);
// The same for the views RenderD3D.dll draws, once that is in memory.
void camera_watch_views(Cpu& c);

// The camera of the view being drawn, on the game's thread: its place in the world, and the world's directions of what the
// viewer sees as right, up and ahead.
struct Camera_view
{
    bool known = false;
    float position[3] = {};
    float axes[3][3] = {};
};
Camera_view camera_view();
