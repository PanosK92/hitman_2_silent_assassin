#pragma once

struct SDL_Window;
struct SDL_GPUDevice;

// The window title shows rolling frame times every half second, in the form of the other recompilations:
// "hitman_2_silent_assassin — 60 FPS - 16.68 ms (CPU 4.20 ms, peak 5.1, GPU 0.31 ms)". CPU is the game thread's work
// per submitted picture, excluding explicit waits, with the most one picture took since the last title. GPU is per picture too, from
// the timing counters of the bundled SDL3 build, for Direct3D 12 and Vulkan.
constexpr const char* window_title = "hitman_2_silent_assassin";

void frame_stats_start(SDL_Window* window, SDL_GPUDevice* device);
// Game thread: a picture is finished.
void frame_stats_picture();
// Game thread: it starts on the next picture; what it did since the last one was waiting.
void frame_stats_resume();
// Pause or continue a running sample around a blocking wait.
void frame_stats_wait(bool waiting);
// Main thread: a picture reached the window.
void frame_stats_shown();
