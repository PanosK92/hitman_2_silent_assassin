#pragma once
struct Cpu;
struct Gpu_geometry;
void animations_install(Cpu& c);
void animations_reset();

// Collect opaque world strips for the next pose only when the local ground cache expires.
bool animations_collecting();
void animations_surface(const Gpu_geometry& mesh, bool cached, const float* world_view);
void animations_present();
