#include "frame_generation_backend.h"
#include "upscaling.h"
#include "game.h"
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell_d3d12.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <stdexcept>

// XeSS Frame Generation, with the Xe Low Latency library it requires.
namespace frame_generation
{
namespace
{
void log_message(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    if (message && (verbose() || level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR))
        log_line("XeSS frame generation: %s", message);
}

class Xess final : public Backend
{
    decltype(&xefgSwapChainD3D12CreateContext) create = nullptr;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) init = nullptr;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) get_swapchain = nullptr;
    decltype(&xefgSwapChainD3D12TagFrameResource) tag_resource = nullptr;
    decltype(&xefgSwapChainGetProperties) get_properties = nullptr;
    decltype(&xefgSwapChainTagFrameConstants) set_constants = nullptr;
    decltype(&xefgSwapChainSetEnabled) enable = nullptr;
    decltype(&xefgSwapChainSetPresentId) set_present_id = nullptr;
    decltype(&xefgSwapChainGetLastPresentStatus) last_status = nullptr;
    decltype(&xefgSwapChainSetLoggingCallback) set_logging = nullptr;
    decltype(&xefgSwapChainDestroy) destroy = nullptr;
    decltype(&xefgSwapChainSetLatencyReduction) set_latency = nullptr;
    decltype(&xefgSwapChainSetNumInterpolatedFrames) set_count = nullptr;
    decltype(&xefgSwapChainSetUiCompositionState) set_composition = nullptr;
    decltype(&xellD3D12CreateContext) xell_create = nullptr;
    decltype(&xellDestroyContext) xell_destroy = nullptr;
    decltype(&xellSetSleepMode) xell_mode = nullptr;
    decltype(&xellSleep) xell_sleep = nullptr;
    decltype(&xellAddMarkerData) xell_mark = nullptr;

    xefg_swapchain_handle_t context = nullptr;
    xell_context_handle_t latency = nullptr;
    uint32_t frame_id = 0;
    unsigned most_added = 1, added = 0;
    bool enabled = false, prepared = false, submitting = false, logged_error = false;

    bool check(xefg_swapchain_result_t result, const char* step)
    {
        if (result >= XEFG_SWAPCHAIN_RESULT_SUCCESS)
            return true;
        if (!logged_error)
        {
            log_line("XeSS frame generation: %s failed (%d)", step, (int)result);
            logged_error = true;
        }
        return false;
    }

    void mark(xell_latency_marker_type_t marker)
    {
        xell_mark(latency, frame_id, marker);
    }

    void begin_submission()
    {
        if (!submitting)
        {
            submitting = true;
            mark(XELL_SIMULATION_END);
            mark(XELL_RENDERSUBMIT_START);
        }
    }

    void set_enabled(bool value)
    {
        if (enabled != value && check(enable(context, value), "switching"))
            enabled = value;
    }

    bool tag(xefg_swapchain_resource_type_t type, ID3D12Resource* resource, const SDL_Rect& area)
    {
        xefg_swapchain_d3d12_resource_data_t data = {};
        data.type = type;
        data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        data.resourceBase = {(uint32_t)area.x, (uint32_t)area.y};
        data.resourceSize = {(uint32_t)area.w, (uint32_t)area.h};
        data.pResource = resource;
        data.incomingState = sampled_state;
        return check(tag_resource(context, nullptr, frame_id, &data), "handing over a texture");
    }

    void destroy_contexts()
    {
        // XeSS uses XeLL, so XeLL goes last.
        if (context)
            check(destroy(context), "shutting down");
        if (latency)
            xell_destroy(latency);
        context = nullptr;
        latency = nullptr;
        enabled = prepared = false;
        added = 0;
    }

public:
    const char* name() const override
    {
        return "XeSS";
    }

    void load(const LUID&) override
    {
        const auto open = [](const std::filesystem::path& file)
        {
            return LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        };
        const auto find = [](HMODULE module, auto& function, const char* name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(module ? GetProcAddress(module, name) : nullptr);
            return function != nullptr;
        };
        upscaling_file(104, L"xess-license.txt");
        const HMODULE xell = open(upscaling_file(120, L"libxell.dll"));
        const HMODULE xefg = open(upscaling_file(121, L"libxess_fg.dll"));
        if (!find(xefg, create, "xefgSwapChainD3D12CreateContext") || !find(xefg, init, "xefgSwapChainD3D12InitFromSwapChainDesc") ||
            !find(xefg, get_swapchain, "xefgSwapChainD3D12GetSwapChainPtr") || !find(xefg, tag_resource, "xefgSwapChainD3D12TagFrameResource") ||
            !find(xefg, get_properties, "xefgSwapChainGetProperties") || !find(xefg, set_constants, "xefgSwapChainTagFrameConstants") ||
            !find(xefg, enable, "xefgSwapChainSetEnabled") || !find(xefg, set_present_id, "xefgSwapChainSetPresentId") ||
            !find(xefg, last_status, "xefgSwapChainGetLastPresentStatus") || !find(xefg, set_logging, "xefgSwapChainSetLoggingCallback") ||
            !find(xefg, destroy, "xefgSwapChainDestroy") || !find(xefg, set_latency, "xefgSwapChainSetLatencyReduction") ||
            !find(xefg, set_count, "xefgSwapChainSetNumInterpolatedFrames") || !find(xefg, set_composition, "xefgSwapChainSetUiCompositionState") ||
            !find(xell, xell_create, "xellD3D12CreateContext") || !find(xell, xell_destroy, "xellDestroyContext") ||
            !find(xell, xell_mode, "xellSetSleepMode") || !find(xell, xell_sleep, "xellSleep") || !find(xell, xell_mark, "xellAddMarkerData"))
            throw std::runtime_error("the XeSS frame generation runtime could not be loaded");
    }

    IDXGISwapChain3* create_swapchain(const Swapchain_request& request) override
    {
        const auto created = create(request.device, &context);
        if (created < XEFG_SWAPCHAIN_RESULT_SUCCESS)
        {
            log_line("XeSS frame generation unavailable: %s (%d)",
                     created == XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DRIVER ? "update the graphics driver" : "this GPU cannot run it", (int)created);
            context = nullptr;
            return nullptr;
        }
        set_logging(context, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, log_message, nullptr);
        xell_sleep_params_t sleep = {};
        sleep.bLowLatencyMode = 1;
        const auto low_latency = xell_create(request.device, &latency);
        if (low_latency != XELL_RESULT_SUCCESS || xell_mode(latency, &sleep) != XELL_RESULT_SUCCESS)
        {
            log_line("XeSS frame generation unavailable: Xe Low Latency failed (%d)", (int)low_latency);
            destroy_contexts();
            return nullptr;
        }
        xefg_swapchain_properties_t properties = {};
        if (get_properties(context, &properties) >= XEFG_SWAPCHAIN_RESULT_SUCCESS)
            most_added = std::max(1u, properties.maxSupportedInterpolations);
        xefg_swapchain_d3d12_init_params_t params = {};
        params.maxInterpolatedFrames = most_added;
        params.uiMode = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
        IDXGISwapChain3* made = nullptr;
        if (!check(set_latency(context, latency), "setting up latency") ||
            !check(init(context, request.window, request.desc, request.fullscreen, request.queue, request.factory, &params), "creating the swapchain") ||
            !check(get_swapchain(context, IID_PPV_ARGS(&made)), "reaching the swapchain"))
        {
            destroy_contexts();
            return nullptr;
        }
        // Lifts the HUD from the finished picture instead of interpolating it, which keeps it sharp.
        check(set_composition(context, XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED), "HUD composition");
        return made;
    }

    void destroy_swapchain(IDXGISwapChain3* closing) override
    {
        set_enabled(false);
        closing->Release();
        destroy_contexts();
    }

    void before_resize() override
    {
        set_enabled(false);
        prepared = false;
    }

    void begin_frame() override
    {
        ++frame_id;
        submitting = prepared = false;
        xell_sleep(latency, frame_id);
        mark(XELL_SIMULATION_START);
    }

    bool prepare(SDL_GPUCommandBuffer*, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const Output&, const Frame& frame) override
    {
        begin_submission();
        xefg_swapchain_frame_constant_data_t constants = {};
        for (int i = 0; i < 3; ++i)
        {
            constants.viewMatrix[i * 4] = frame.right[i];
            constants.viewMatrix[i * 4 + 1] = frame.up[i];
            constants.viewMatrix[i * 4 + 2] = frame.forward[i];
            constants.viewMatrix[12] -= frame.right[i] * frame.position[i];
            constants.viewMatrix[13] -= frame.up[i] * frame.position[i];
            constants.viewMatrix[14] -= frame.forward[i] * frame.position[i];
        }
        constants.viewMatrix[15] = 1;
        std::memcpy(constants.projectionMatrix, frame.view_to_clip, sizeof(frame.view_to_clip));
        constants.jitterOffsetX = frame.jitter[0];
        constants.jitterOffsetY = frame.jitter[1];
        constants.motionVectorScaleX = constants.motionVectorScaleY = 1;
        constants.resetHistory = frame.reset;
        constants.frameRenderTime = std::clamp(frame.milliseconds, 0.5f, 250.f);
        const SDL_Rect area = {0, 0, (int)frame.width, (int)frame.height};
        prepared = check(set_constants(context, frame_id, &constants), "handing over the camera") &&
                   tag(XEFG_SWAPCHAIN_RES_DEPTH, bridge.resource(depth), area) &&
                   tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, bridge.resource(motion), area);
        return prepared;
    }

    unsigned end_frame(ID3D12Resource* plain, const SDL_Rect& place, const Output&, unsigned multiplier, float) override
    {
        if (!prepared || !plain || !tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, plain, place) || !tag(XEFG_SWAPCHAIN_RES_BACKBUFFER, nullptr, place))
        {
            set_enabled(false);
            return 1;
        }
        const unsigned chosen = std::clamp(multiplier - 1, 1u, most_added);
        if (chosen != added && check(set_count(context, chosen), "changing the multiplier"))
        {
            added = chosen;
            log_line("XeSS frame generation ready: x%u of up to x%u", added + 1, most_added + 1);
        }
        set_enabled(true);
        return enabled ? added + 1 : 1;
    }

    void before_present(std::unique_lock<std::mutex>&) override
    {
        begin_submission();
        mark(XELL_RENDERSUBMIT_END);
        mark(XELL_PRESENT_START);
        check(set_present_id(context, frame_id), "numbering the present");
    }

    void after_present() override
    {
        mark(XELL_PRESENT_END);
        xefg_swapchain_present_status_t status = {};
        if (!enabled || last_status(context, &status) < XEFG_SWAPCHAIN_RESULT_SUCCESS)
            return;
        if (status.framesPresented > 1)
            generated_count += status.framesPresented - 1;
        check(status.frameGenResult, "interpolation");
    }
};
}

std::unique_ptr<Backend> create_xess()
{
    return std::make_unique<Xess>();
}
}
