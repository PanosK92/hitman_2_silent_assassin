#pragma once
#include "frame_generation.h"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <memory>
#include <mutex>

namespace frame_generation
{
using Native_callback = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);

// Entry points of the patched SDL3.dll; see tools/patch_sdl.py.
struct Sdl_bridge
{
    bool(SDLCALL* read_textures)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, Native_callback, void*) = nullptr;
    void*(SDLCALL* texture_resource)(SDL_GPUTexture*) = nullptr;

    ID3D12Resource* resource(SDL_GPUTexture* texture) const
    {
        return texture ? static_cast<ID3D12Resource*>(texture_resource(texture)) : nullptr;
    }
};

struct Swapchain_request
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGIFactory4* factory = nullptr;
    HWND window = nullptr;
    DXGI_SWAP_CHAIN_DESC1* desc = nullptr;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen = nullptr;
};

struct Output
{
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// SDL keeps sampled textures in this state between passes and at Present.
constexpr D3D12_RESOURCE_STATES sampled_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

// One vendor's frame generator. The shared code serialises every call.
class Backend
{
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    // Loads the runtime before the graphics device exists. Throws if it cannot run.
    virtual void load(const LUID& adapter) = 0;
    // Null falls back to a plain swapchain.
    virtual IDXGISwapChain3* create_swapchain(const Swapchain_request& request) = 0;
    // Releases the caller's reference and everything built on it.
    virtual void destroy_swapchain(IDXGISwapChain3* swapchain) = 0;
    virtual void before_resize() = 0;
    virtual void begin_frame() {}
    virtual bool prepare(SDL_GPUCommandBuffer* buffer, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const Output& output, const Frame& frame) = 0;
    // Sets up the coming present. Null `plain` stops generation. Returns the pictures shown for each one drawn.
    virtual unsigned end_frame(ID3D12Resource* plain, const SDL_Rect& place, const Output& output, unsigned multiplier, float brightest_nits) = 0;
    // May release the lock while it waits.
    virtual void before_present(std::unique_lock<std::mutex>& lock) = 0;
    virtual void after_present() {}

    Sdl_bridge bridge;
};

std::unique_ptr<Backend> create_dlss();
std::unique_ptr<Backend> create_xess();
std::unique_ptr<Backend> create_fsr();

// Pictures added that reached the display. Safe on any thread.
extern std::atomic<uint64_t> generated_count;

// HM2_FRAMEGEN_LOG prints everything the vendors report instead of only errors.
bool verbose();

// HM2_FRAMEGEN_ONLY hides the drawn pictures, to judge the generated ones. DLSS and FSR only.
bool only_generated();
}
