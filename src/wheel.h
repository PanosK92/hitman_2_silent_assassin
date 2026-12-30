#pragma once
#include <cstdint>

struct Cpu;
struct Gpu_texture;

void wheel_prepare(int width, int height);
bool wheel_open();
void wheel_cancel();
bool wheel_action(uint32_t caller, bool& down);
void wheel_update(Cpu& c, uint32_t hud);
void wheel_present(Gpu_texture* target, uint32_t width, uint32_t height);
