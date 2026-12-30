#pragma once
#include "game.h"
#include "gpu.h"

void impacts_install(Cpu& c);
void impacts_reset();
void impacts_present();
void impacts_skin(Cpu& c, uint32_t destination, uint32_t count, uint32_t source);
bool impacts_section(uint32_t start);
void impacts_draw(uint32_t start, Gpu_draw& draw, Gpu_geometry geometry);
void impacts_pieces(const Gpu_draw& draw);
