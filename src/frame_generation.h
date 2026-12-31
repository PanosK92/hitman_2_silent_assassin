#pragma once
#include <SDL3/SDL.h>
#include <cstdint>
#include <string>

// Vendor frame generation on Direct3D 12. The upscaler in use decides whose runs: DLSS, XeSS or FSR. Each replaces the
// window's swapchain with its own and shows extra pictures between the ones the game draws.
namespace frame_generation
{
// One drawn world, in metres, with matrices for row vectors. Depth runs from 0 at the near plane to 1 at the far one.
struct Frame
{
    uint32_t width = 0, height = 0; // of depth and motion
    float jitter[2] = {};           // in pixels
    float milliseconds = 16.67f;    // since the last one
    float near_plane = 0.1f, far_plane = 10000;
    float field_of_view = 1, aspect = 1; // vertical, in radians
    float view_to_clip[16] = {};         // without jitter
    float clip_to_previous_clip[16] = {};
    float position[3] = {}, right[3] = {1, 0, 0}, up[3] = {0, 1, 0}, forward[3] = {0, 0, 1};
    bool reset = false; // nothing from the last picture carries over
};

// The most pictures shown for each one drawn that the upscaler offers on this PC's GPU, or 1 without frame generation.
// The driver has the last word once the game runs.
unsigned maximum_multiplier(const std::string& upscaler);

// Loads the vendor's runtime. Call before the graphics device is created. `choice` is off, auto or 2 to 6.
void start(const std::string& upscaler, const std::string& choice, int frame_limit, bool hdr);

// Whether a vendor swapchain runs the window. Safe on any thread.
bool active();

// The rest belongs to the main thread.

// Starts the latency tracking of the next picture. The vendor may sleep here to keep its queue short.
void begin_frame();

// Hands over what the coming present needs: R32 depth and R16G16 motion in pixels, and the picture without its HUD in the
// window's size and format, which fills `place`. Without a frame, only the picture itself is shown.
void prepare(SDL_GPUCommandBuffer* buffer, const Frame* frame, SDL_GPUTexture* depth, SDL_GPUTexture* motion,
             SDL_GPUTexture* plain, const uint32_t place[4], float brightest_nits);

// Pictures the vendors have added so far.
uint64_t generated_frames();

// For the window title, such as " x4", or empty while nothing is generated.
std::string status();
}
