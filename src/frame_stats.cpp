#include "frame_stats.h"
#include "upscaling.h"
#include "frame_generation.h"
#include "game.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdio>
#include <mutex>

namespace
{
constexpr uint64_t title_interval_ns = 500000000;

// Published by the timestamp patch in the bundled SDL build (tools/patch_sdl.py): GPU time of every finished
// command buffer, cumulative. Its present count stays 0 here, as the window's picture is a blit without a render
// pass, so the time is divided by the pictures shown.
constexpr const char* gpu_timing = "dc2.gpu.timing";
constexpr const char* gpu_elapsed_ns = "dc2.gpu.elapsed_ns";

SDL_Window* window = nullptr;
SDL_PropertiesID gpu = 0;

// SDL's performance clock is based on QueryPerformanceCounter on Windows.
// Only the thread producing pictures starts a sample. Any explicit waits on
// other guest threads leave that sample alone.
thread_local uint64_t work_start = 0, wait_start = 0;

struct Cpu_samples
{
    uint64_t total_ns = 0, peak_ns = 0, count = 0;
};
Cpu_samples samples;
std::mutex sample_lock;

// The main thread's, since the title last changed.
struct Title_stats
{
    uint64_t last_title = 0;
    uint64_t pictures = 0;
    uint64_t gpu_elapsed = 0;
    uint64_t generated = 0;
};
Title_stats stats;

}

void frame_stats_start(SDL_Window* shown, SDL_GPUDevice* device)
{
    window = shown;
    gpu = SDL_GetGPUDeviceProperties(device);
    if (!SDL_GetBooleanProperty(gpu, gpu_timing, false))
        log_line("GPU frame times are unavailable on this SDL build");
}

void frame_stats_picture()
{
    if (!work_start)
        return;
    const uint64_t work = SDL_GetTicksNS() - work_start;
    work_start = 0;
    std::lock_guard<std::mutex> hold(sample_lock);
    samples.total_ns += work;
    samples.peak_ns = std::max(samples.peak_ns, work);
    ++samples.count;
}

void frame_stats_resume()
{
    work_start = SDL_GetTicksNS();
}

void frame_stats_wait(bool waiting)
{
    if (!work_start)
        return;
    if (waiting)
        wait_start = SDL_GetTicksNS();
    else if (wait_start)
    {
        work_start += SDL_GetTicksNS() - wait_start;
        wait_start = 0;
    }
}

void frame_stats_shown()
{
    const uint64_t now = SDL_GetTicksNS();
    ++stats.pictures;
    if (stats.last_title && now - stats.last_title < title_interval_ns)
        return;
    Cpu_samples cpu;
    {
        std::lock_guard<std::mutex> hold(sample_lock);
        cpu = samples;
        samples = {};
    }
    const uint64_t elapsed = (uint64_t)SDL_GetNumberProperty(gpu, gpu_elapsed_ns, 0);
    const uint64_t generated = frame_generation::generated_frames();
    if (stats.last_title)
    {
        const double pictures = (double)stats.pictures;
        const double frame_ms = (double)(now - stats.last_title) / pictures / 1e6;
        const double cpu_ms = cpu.count ? (double)cpu.total_ns / cpu.count / 1e6 : 0;
        char gpu_text[32] = "n/a";
        if (SDL_GetBooleanProperty(gpu, gpu_timing, false) && elapsed > stats.gpu_elapsed)
            std::snprintf(gpu_text, sizeof(gpu_text), "%.2f ms", (double)(elapsed - stats.gpu_elapsed) / pictures / 1e6);
        char title[320], rate[64];
        std::snprintf(rate, sizeof(rate), "%.0f FPS", 1000.0 / frame_ms);
        if (generated > stats.generated)
            std::snprintf(rate, sizeof(rate), "%.0f FPS, %.0f drawn", 1000.0 / frame_ms * (pictures + (double)(generated - stats.generated)) / pictures, 1000.0 / frame_ms);
        std::snprintf(title, sizeof(title), "%s \xE2\x80\x94 %s - %.2f ms (CPU %.2f ms, peak %.1f, GPU %s)%s%s", window_title, rate, frame_ms, cpu_ms, cpu.peak_ns / 1e6, gpu_text, Upscaler::status(), frame_generation::status().c_str());
        SDL_SetWindowTitle(window, title);
    }
    stats = {now, 0, elapsed, generated};
}
