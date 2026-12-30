#pragma once
#include "gpu.h"

void focus_camera(const Gpu_draw& draw);
void focus_present(Gpu_texture* target, uint32_t width, uint32_t height);

bool hud_graphics();
void hud_batch(Gpu_texture* target, uint32_t w, uint32_t h, Gpu_texture* image, const std::vector<Gpu_vertex>& vertices, const std::vector<uint32_t>& indices);

// Consume the original gameplay HUD update at presentation.
bool hud_active_frame();
