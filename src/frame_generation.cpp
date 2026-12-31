#include "frame_generation_backend.h"
#include "game.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <wrl/client.h>

namespace frame_generation
{
std::atomic<uint64_t> generated_count = 0;

bool verbose()
{
    static const bool chosen = SDL_getenv("HM2_FRAMEGEN_LOG") != nullptr;
    return chosen;
}

bool only_generated()
{
    static const bool chosen = SDL_getenv("HM2_FRAMEGEN_ONLY") != nullptr;
    return chosen;
}

namespace
{
using Create_hook = void*(SDLCALL*)(void*, void*, void*, void*, void*, void*);
using Swapchain_hook = void(SDLCALL*)(void*);
using Destroy_hook = bool(SDLCALL*)(void*);
using Presented_hook = void(SDLCALL*)(void*, long);
using Set_hooks = void(SDLCALL*)(Create_hook, Swapchain_hook, Swapchain_hook, Destroy_hook, Swapchain_hook, Presented_hook);

std::mutex state_lock;
std::unique_ptr<Backend> backend;
IDXGISwapChain3* swapchain = nullptr; // SDL's
std::atomic<bool> running = false;
Output output;
unsigned wanted = 0; // pictures shown for each one drawn, 0 for automatic
unsigned showing = 1;
int rendered_limit = 0;
double refresh = 60;
bool begun = false;
bool skip_first = false;

// SDL also takes the first high-performance adapter.
bool find_adapter(DXGI_ADAPTER_DESC1& desc)
{
    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
           SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))) &&
           SUCCEEDED(adapter->GetDesc1(&desc));
}

double monitor_refresh(HWND window)
{
    MONITORINFOEXW monitor = {};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        return mode.dmDisplayFrequency;
    return 60;
}

// Automatic fills the display from the FPS limit, or from 60 FPS without one.
unsigned multiplier()
{
    if (wanted)
        return wanted;
    const double rendered = rendered_limit > 0 ? rendered_limit : 60;
    return (unsigned)std::clamp(std::ceil(refresh / rendered - 0.1), 2.0, 6.0);
}

void read_output()
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    if (SUCCEEDED(swapchain->GetDesc1(&desc)))
        output = {desc.Width, desc.Height, desc.Format};
}

void begin()
{
    if (!begun)
    {
        begun = true;
        backend->begin_frame();
    }
}

void* SDLCALL create_swapchain(void* device, void* queue, void* factory, void* window, void* desc, void* fullscreen)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (!backend || swapchain)
        return nullptr;
    Swapchain_request request;
    request.device = static_cast<ID3D12Device*>(device);
    request.queue = static_cast<ID3D12CommandQueue*>(queue);
    request.factory = static_cast<IDXGIFactory4*>(factory);
    request.window = static_cast<HWND>(window);
    request.desc = static_cast<DXGI_SWAP_CHAIN_DESC1*>(desc);
    request.fullscreen = static_cast<DXGI_SWAP_CHAIN_FULLSCREEN_DESC*>(fullscreen);
    // SDL claims the window in SDR. With HDR on, that swapchain is replaced at once, so leave it plain.
    if (std::exchange(skip_first, false))
        return nullptr;
    swapchain = backend->create_swapchain(request);
    if (!swapchain)
        return nullptr;
    refresh = monitor_refresh(request.window);
    begun = false;
    showing = 1;
    read_output();
    running = true;
    log_line("%s frame generation: %ux%u %s window, %.0f Hz monitor, x%u%s", backend->name(), output.width, output.height,
             output.format == DXGI_FORMAT_R10G10B10A2_UNORM ? "HDR10" : "SDR", refresh, multiplier(), wanted ? "" : " (auto)");
    return swapchain;
}

void SDLCALL before_resize(void* changed)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (swapchain && swapchain == changed)
        backend->before_resize();
}

void SDLCALL after_resize(void* changed)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (swapchain && swapchain == changed)
        read_output();
}

bool SDLCALL destroy_swapchain(void* closing)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (!swapchain || swapchain != closing)
        return false;
    running = false;
    backend->destroy_swapchain(swapchain);
    swapchain = nullptr;
    begun = false;
    return true;
}

void SDLCALL before_present(void* shown)
{
    std::unique_lock<std::mutex> hold(state_lock);
    if (swapchain && swapchain == shown)
    {
        begin();
        backend->before_present(hold);
    }
}

void SDLCALL after_present(void* shown, long)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (swapchain && swapchain == shown)
    {
        backend->after_present();
        begun = false;
    }
}
}

unsigned maximum_multiplier(const std::string& upscaler)
{
    if (upscaler == "off")
        return 1;
    static const DXGI_ADAPTER_DESC1 adapter = []
    {
        DXGI_ADAPTER_DESC1 desc = {};
        find_adapter(desc);
        return desc;
    }();
    if (upscaler == "fsr")
        return 2;
    if (upscaler == "xess")
        return adapter.VendorId == 0x8086 ? 4 : 2;
    if (adapter.VendorId != 0x10de)
        return 1;
    const std::wstring name = adapter.Description;
    const auto named = [&](const wchar_t* text) { return name.find(text) != std::wstring::npos; };
    // Workstation cards reuse the older numbers, so their architecture comes first.
    if (named(L"RTX 40") || named(L"Ada Generation"))
        return 2;
    if (named(L"RTX 20") || named(L"RTX 30") || named(L"RTX A") || named(L"GTX") || named(L"Quadro"))
        return 1;
    return 6;
}

void start(const std::string& upscaler, const std::string& choice, int frame_limit, bool hdr)
{
    if (choice == "off")
        return;
    std::lock_guard<std::mutex> hold(state_lock);
    try
    {
        if (upscaler == "off")
            throw std::runtime_error("choose an upscaler first");
        const HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
        const auto find = [&](auto& function, const char* name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(sdl ? GetProcAddress(sdl, name) : nullptr);
            if (!function)
                throw std::runtime_error("SDL3.dll is not the one tools/build_sdl.ps1 makes");
        };
        DXGI_ADAPTER_DESC1 adapter = {};
        if (!find_adapter(adapter))
            throw std::runtime_error("no Direct3D 12 adapter was found");
        auto loading = upscaler == "dlss" ? create_dlss() : upscaler == "xess" ? create_xess() : create_fsr();
        Set_hooks set_hooks = nullptr;
        find(set_hooks, "SDL_HM2_SetD3D12SwapchainHooks_v1");
        find(loading->bridge.read_textures, "SDL_HM2_ReadD3D12Textures_v1");
        find(loading->bridge.texture_resource, "SDL_HM2_GetD3D12Resource_v1");
        loading->load(adapter.AdapterLuid);
        backend = std::move(loading);
        wanted = choice == "auto" ? 0 : (unsigned)std::stoul(choice);
        rendered_limit = frame_limit;
        skip_first = hdr;
        set_hooks(create_swapchain, before_resize, after_resize, destroy_swapchain, before_present, after_present);
    }
    catch (const std::exception& problem)
    {
        log_line("Frame generation unavailable: %s", problem.what());
    }
}

bool active()
{
    return running;
}

void begin_frame()
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (swapchain)
        begin();
}

void prepare(SDL_GPUCommandBuffer* buffer, const Frame* frame, SDL_GPUTexture* depth, SDL_GPUTexture* motion,
             SDL_GPUTexture* plain, const uint32_t place[4], float brightest_nits)
{
    std::lock_guard<std::mutex> hold(state_lock);
    if (!swapchain)
        return;
    begin();
    const bool ready = frame && depth && motion && plain && backend->prepare(buffer, depth, motion, output, *frame);
    const SDL_Rect area = {(int)place[0], (int)place[1], (int)place[2], (int)place[3]};
    showing = backend->end_frame(ready ? backend->bridge.resource(plain) : nullptr, area, output, multiplier(), brightest_nits);
}

uint64_t generated_frames()
{
    return generated_count;
}

std::string status()
{
    std::lock_guard<std::mutex> hold(state_lock);
    return swapchain && showing > 1 ? " x" + std::to_string(showing) : "";
}
}
