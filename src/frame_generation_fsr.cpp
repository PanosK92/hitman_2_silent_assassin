#include "frame_generation_backend.h"
#include "upscaling.h"
#include "game.h"
#include <ffx_api_loader.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <tuple>
#include <utility>

// FSR Frame Generation from the FidelityFX SDK. AMD offers one added picture.
namespace frame_generation
{
namespace
{
class Fsr final : public Backend
{
    struct Shape
    {
        uint32_t width = 0, height = 0, render_width = 0, render_height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool operator==(const Shape&) const = default;
    };

    ffxFunctions ffx = {};
    ID3D12Device* device = nullptr;
    IDXGISwapChain4* made = nullptr;
    ffxContext swapchain_context = nullptr, context = nullptr;
    Shape created;
    uint64_t frame_id = 0;
    bool enabled = false, prepared = false, logged_create_error = false;

    // AMD's callbacks run on its pacing thread and only read these.
    std::atomic<bool> logged_dispatch_error = false, reset_history = true;
    std::atomic<uint32_t> transfer = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    std::atomic<float> brightest = 300;

    // The swapchain waits inside Present until the last drawn picture is composed. Its callback signals the end of that, so
    // the game can sleep meanwhile.
    std::mutex composition_lock;
    std::condition_variable composed;
    uint64_t composed_id = 0, pending_id = 0;

    struct Prepare_data
    {
        Fsr* self;
        const Frame* frame;
    };

    void dispatch_failed(const char* step, ffxReturnCode_t result)
    {
        if (!logged_dispatch_error.exchange(true))
            log_line("FSR frame generation: %s failed (%u)", step, (unsigned)result);
    }

    static ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user)
    {
        auto& self = *static_cast<Fsr*>(user);
        params->backbufferTransferFunction = self.transfer;
        params->minMaxLuminance[0] = 0;
        params->minMaxLuminance[1] = self.brightest;
        params->reset = self.reset_history.exchange(false);
        const ffxReturnCode_t result = self.ffx.Dispatch(&self.context, &params->header);
        if (result == FFX_API_RETURN_OK)
            generated_count += params->numGeneratedFrames;
        else
            self.dispatch_failed("generating", result);
        return result;
    }

    // The HUD is already in the picture, so there is nothing to blend over it.
    static ffxReturnCode_t compose(ffxCallbackDescFrameGenerationPresent* frame, void* user)
    {
        if (!frame->commandList || !frame->currentBackBuffer.resource || !frame->outputSwapChainBuffer.resource)
            return FFX_API_RETURN_ERROR_PARAMETER;
        auto* commands = static_cast<ID3D12GraphicsCommandList*>(frame->commandList);
        auto* source = static_cast<ID3D12Resource*>(frame->currentBackBuffer.resource);
        auto* target = static_cast<ID3D12Resource*>(frame->outputSwapChainBuffer.resource);
        const auto state = frame->currentBackBuffer.state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_PRESENT;
        D3D12_RESOURCE_BARRIER copy[2] = {};
        copy[0].Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        copy[1].Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
        commands->ResourceBarrier(2, copy);
        commands->CopyResource(target, source);
        for (auto& barrier : copy)
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        commands->ResourceBarrier(2, copy);
        if (!frame->isGeneratedFrame)
        {
            auto& self = *static_cast<Fsr*>(user);
            {
                std::lock_guard<std::mutex> hold(self.composition_lock);
                self.composed_id = frame->frameID;
            }
            self.composed.notify_one();
        }
        return FFX_API_RETURN_OK;
    }

    static bool SDLCALL record_prepare(void*, void* list, void** resources, Uint32, void* user)
    {
        const auto& data = *static_cast<const Prepare_data*>(user);
        auto& self = *data.self;
        const Frame& frame = *data.frame;
        ffxDispatchDescFrameGenerationPrepareV2 desc = {};
        desc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        std::memcpy(desc.cameraPosition, frame.position, sizeof(frame.position));
        std::memcpy(desc.cameraUp, frame.up, sizeof(frame.up));
        std::memcpy(desc.cameraRight, frame.right, sizeof(frame.right));
        std::memcpy(desc.cameraForward, frame.forward, sizeof(frame.forward));
        desc.reset = self.reset_history;
        desc.frameID = self.frame_id;
        desc.commandList = list;
        desc.renderSize = {frame.width, frame.height};
        desc.jitterOffset = {frame.jitter[0], frame.jitter[1]};
        desc.motionVectorScale = {1, 1};
        desc.frameTimeDelta = std::clamp(frame.milliseconds, 0.5f, 250.f);
        desc.cameraNear = frame.near_plane;
        desc.cameraFar = frame.far_plane;
        desc.cameraFovAngleVertical = frame.field_of_view;
        desc.viewSpaceToMetersFactor = 1;
        desc.depth = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[0]), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        desc.motionVectors = ffxApiGetResourceDX12(static_cast<ID3D12Resource*>(resources[1]), FFX_API_RESOURCE_STATE_COMPUTE_READ);
        const ffxReturnCode_t result = self.ffx.Dispatch(&self.context, &desc.header);
        if (result != FFX_API_RETURN_OK)
            self.dispatch_failed("preparing", result);
        return result == FFX_API_RETURN_OK;
    }

    void configure(ID3D12Resource* plain, const SDL_Rect& place)
    {
        const bool enable = plain != nullptr;
        // Turning off what is off can still wait for the presentation queue.
        if (!context || (!enable && !enabled))
            return;
        ffxConfigureDescFrameGeneration config = {};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = made;
        config.presentCallback = enable ? compose : nullptr;
        config.presentCallbackUserContext = enable ? this : nullptr;
        config.frameGenerationCallback = enable ? generate : nullptr;
        config.frameGenerationCallbackUserContext = enable ? this : nullptr;
        config.frameGenerationEnabled = enable;
        config.HUDLessColor = enable ? ffxApiGetResourceDX12(plain, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) : FfxApiResource{};
        config.generationRect = {place.x, place.y, place.w, place.h};
        config.onlyPresentGenerated = only_generated();
        config.frameID = frame_id;
        const ffxReturnCode_t result = ffx.Configure(&context, &config.header);
        if (result == FFX_API_RETURN_OK)
            enabled = enable;
        else
            dispatch_failed("configuring", result);
        if (!enable || result != FFX_API_RETURN_OK)
            pending_id = 0;
    }

    void destroy_context()
    {
        if (!context)
            return;
        configure(nullptr, {});
        ffx.DestroyContext(&context, nullptr);
        context = nullptr;
        enabled = prepared = false;
        reset_history = true;
    }

    bool create_context(const Shape& shape)
    {
        const bool hdr = shape.format == DXGI_FORMAT_R10G10B10A2_UNORM;
        ffxCreateBackendDX12Desc backend_desc = {};
        backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend_desc.device = device;
        ffxCreateContextDescFrameGenerationVersion version = {};
        version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend_desc.header};
        version.version = FFX_FRAMEGENERATION_VERSION;
        ffxCreateContextDescFrameGeneration desc = {};
        desc.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &version.header};
        desc.flags = hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
        desc.displaySize = {shape.width, shape.height};
        desc.maxRenderSize = {shape.render_width, shape.render_height};
        desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(shape.format);
        const ffxReturnCode_t result = ffx.CreateContext(&context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK)
        {
            context = nullptr;
            if (!std::exchange(logged_create_error, true))
                log_line("FSR frame generation could not start (%u)", (unsigned)result);
            return false;
        }
        created = shape;
        logged_create_error = false;
        logged_dispatch_error = false;
        reset_history = true;
        transfer = hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        ffxQueryGetProviderVersion selected = {};
        selected.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const bool named = ffx.Query(&context, &selected.header) == FFX_API_RETURN_OK && selected.versionName;
        log_line("FSR frame generation ready: x2, provider %s", named ? selected.versionName : "unknown");
        return true;
    }

public:
    const char* name() const override
    {
        return "FSR";
    }

    void load(const LUID&) override
    {
        upscaling_file(106, L"fsr-license.md");
        const HMODULE module = LoadLibraryExW(upscaling_file(122, L"amd_fidelityfx_framegeneration_dx12.dll").c_str(), nullptr,
                                              LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module)
            ffxLoadFunctions(&ffx, module);
        if (!module || !ffx.CreateContext || !ffx.DestroyContext || !ffx.Configure || !ffx.Query || !ffx.Dispatch)
            throw std::runtime_error("the FSR frame generation runtime could not be loaded");
    }

    IDXGISwapChain3* create_swapchain(const Swapchain_request& request) override
    {
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 desc = {};
        desc.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, &version.header};
        desc.swapchain = &made;
        desc.hwnd = request.window;
        desc.desc = request.desc;
        desc.fullscreenDesc = request.fullscreen;
        desc.dxgiFactory = request.factory;
        desc.gameQueue = request.queue;
        const ffxReturnCode_t result = ffx.CreateContext(&swapchain_context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK || !made)
        {
            log_line("FSR frame generation: creating the swapchain failed (%u)", (unsigned)result);
            swapchain_context = nullptr;
            made = nullptr;
            return nullptr;
        }
        device = request.device;
        frame_id = pending_id = composed_id = 0;
        prepared = enabled = false;
        return made;
    }

    void destroy_swapchain(IDXGISwapChain3*) override
    {
        destroy_context();
        made->Release();
        made = nullptr;
        ffx.DestroyContext(&swapchain_context, nullptr);
        swapchain_context = nullptr;
    }

    void before_resize() override
    {
        destroy_context();
    }

    bool prepare(SDL_GPUCommandBuffer* buffer, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const Output& output, const Frame& frame) override
    {
        const Shape shape = {output.width, output.height, frame.width, frame.height, output.format};
        if (context && !(shape == created))
            destroy_context();
        if (!context && !create_context(shape))
            return false;
        ++frame_id;
        if (frame.reset)
            reset_history = true;
        Prepare_data data = {this, &frame};
        SDL_GPUTexture* textures[] = {depth, motion};
        prepared = bridge.read_textures(buffer, textures, 2, record_prepare, &data);
        return prepared;
    }

    unsigned end_frame(ID3D12Resource* plain, const SDL_Rect& place, const Output&, unsigned, float brightest_nits) override
    {
        brightest = std::clamp(brightest_nits, 80.f, 10000.f);
        configure(prepared ? plain : nullptr, place);
        prepared = false;
        return enabled ? 2 : 1;
    }

    void before_present(std::unique_lock<std::mutex>& lock) override
    {
        if (!enabled)
            return;
        const uint64_t previous = std::exchange(pending_id, frame_id);
        if (!previous)
            return;
        // SDL has queued this picture. Sleep until the last drawn one is composed; AMD still enforces its own fences.
        lock.unlock();
        std::unique_lock<std::mutex> hold(composition_lock);
        if (composed_id && !composed.wait_for(hold, std::chrono::milliseconds(32), [&] { return composed_id >= previous; }))
            composed_id = 0; // One was dropped. Wait again once the next arrives.
    }
};
}

std::unique_ptr<Backend> create_fsr()
{
    return std::make_unique<Fsr>();
}
}
