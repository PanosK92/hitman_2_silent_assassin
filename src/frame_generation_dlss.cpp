#include "frame_generation_backend.h"
#include "upscaling.h"
#include "game.h"
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_security.h>
#include <DirectXMath.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <stdexcept>

// DLSS Frame Generation through NVIDIA Streamline, hooked by hand as SDL owns the device. Reflex comes with it.
namespace frame_generation
{
namespace
{
const sl::ViewportHandle viewport(0u);

const char* describe(sl::Result result)
{
    switch (result)
    {
    case sl::Result::eErrorOSDisabledHWS:
        return "turn on Hardware-accelerated GPU scheduling in Windows graphics settings";
    case sl::Result::eErrorDriverOutOfDate:
        return "update the NVIDIA driver";
    case sl::Result::eErrorOSOutOfDate:
        return "update Windows";
    case sl::Result::eErrorAdapterNotSupported:
    case sl::Result::eErrorNoSupportedAdapterFound:
    case sl::Result::eErrorFeatureNotSupported:
        return "DLSS frame generation needs a GeForce RTX 40 or 50 series GPU";
    default:
        return "Streamline error";
    }
}

void log_message(sl::LogType type, const char* message)
{
    if (message && (verbose() || type == sl::LogType::eError))
    {
        std::string text = message;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        log_line("Streamline: %s", text.c_str());
    }
}

sl::float4x4 matrix(const DirectX::XMMATRIX& from)
{
    static_assert(sizeof(sl::float4x4) == sizeof(DirectX::XMFLOAT4X4));
    DirectX::XMFLOAT4X4 stored;
    DirectX::XMStoreFloat4x4(&stored, from);
    sl::float4x4 result;
    std::memcpy(&result, &stored, sizeof(result));
    return result;
}

sl::float3 vector(const float (&from)[3])
{
    return {from[0], from[1], from[2]};
}

class Dlss final : public Backend
{
    PFun_slInit* init = nullptr;
    PFun_slIsFeatureSupported* is_supported = nullptr;
    PFun_slSetD3DDevice* set_device = nullptr;
    PFun_slUpgradeInterface* upgrade = nullptr;
    PFun_slGetFeatureFunction* feature_function = nullptr;
    PFun_slGetNewFrameToken* new_token = nullptr;
    PFun_slSetConstants* set_constants = nullptr;
    PFun_slSetTagForFrame* set_tags = nullptr;
    PFun_slFreeResources* free_resources = nullptr;
    PFun_slDLSSGSetOptions* set_options = nullptr;
    PFun_slDLSSGGetState* get_state = nullptr;
    PFun_slReflexSetOptions* reflex_options = nullptr;
    PFun_slReflexSleep* reflex_sleep = nullptr;
    PFun_slPCLSetMarker* set_marker = nullptr;

    ID3D12Device* device = nullptr;
    sl::FrameToken* token = nullptr;
    uint32_t frame_index = 0;
    bool prepared = false, submitting = false, logged_error = false;
    sl::DLSSGOptions options;
    unsigned most_added = 1;
    unsigned last_added = 0; // 0 until this swapchain has generated anything
    sl::DLSSGStatus last_status = sl::DLSSGStatus::eOk;

    bool check(sl::Result result, const char* step)
    {
        if (result == sl::Result::eOk)
            return true;
        if (!logged_error)
        {
            log_line("DLSS frame generation: %s failed (%d, %s)", step, (int)result, describe(result));
            logged_error = true;
        }
        return false;
    }

    template<typename Function> bool feature(sl::Feature id, const char* name, Function*& function)
    {
        void* address = nullptr;
        const bool found = check(feature_function(id, name, address), name);
        function = reinterpret_cast<Function*>(address);
        return found && function;
    }

    void mark(sl::PCLMarker marker)
    {
        if (token)
            set_marker(marker, *token);
    }

    void begin_submission()
    {
        if (!submitting)
        {
            submitting = true;
            mark(sl::PCLMarker::eSimulationEnd);
            mark(sl::PCLMarker::eRenderSubmitStart);
        }
    }

    void apply(sl::DLSSGMode mode, unsigned added)
    {
        if (options.mode == mode && options.numFramesToGenerate == added)
            return;
        options.mode = mode;
        options.numFramesToGenerate = added;
        // Menus and films pause generation often, so keep its memory.
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        if (only_generated())
            options.flags = options.flags | sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
        if (!check(set_options(viewport, options), "slDLSSGSetOptions"))
        {
            options.mode = sl::DLSSGMode::eOff;
            return;
        }
        if (mode != sl::DLSSGMode::eOff && last_added != added)
        {
            last_added = added;
            log_line("DLSS frame generation ready: x%u of up to x%u", added + 1, most_added + 1);
        }
    }

    void turn_off()
    {
        apply(sl::DLSSGMode::eOff, options.numFramesToGenerate);
        prepared = false;
        if (!last_added)
            return;
        free_resources(sl::kFeatureDLSS_G, viewport);
        last_added = 0;
        if (token)
        {
            // Empty tags drop the references Streamline holds on our textures.
            const sl::ResourceTag tags[] =
            {
                {nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent},
                {nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent},
                {nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent},
            };
            set_tags(*token, viewport, tags, 3, nullptr);
        }
    }

    void read_state(bool presented)
    {
        sl::DLSSGState state;
        if (get_state(viewport, state, nullptr) != sl::Result::eOk)
            return;
        most_added = std::max(1u, state.numFramesToGenerateMax);
        if (!presented || options.mode == sl::DLSSGMode::eOff)
            return;
        if (state.numFramesActuallyPresented > 1)
            generated_count += state.numFramesActuallyPresented - 1;
        if (state.status != last_status)
        {
            last_status = state.status;
            if (state.status != sl::DLSSGStatus::eOk)
                log_line("DLSS frame generation paused by the driver: status 0x%x", (unsigned)state.status);
        }
    }

public:
    const char* name() const override
    {
        return "DLSS";
    }

    void load(const LUID& adapter) override
    {
        const auto path = upscaling_file(110, L"sl.interposer.dll");
        const auto directory = path.parent_path();
        upscaling_file(111, L"sl.common.dll");
        upscaling_file(112, L"sl.dlss_g.dll");
        upscaling_file(113, L"sl.reflex.dll");
        upscaling_file(114, L"sl.pcl.dll");
        upscaling_file(115, L"nvngx_dlssg.dll");
        upscaling_file(116, L"streamline-license.txt");
        upscaling_file(117, L"streamline-3rd-party-licenses.md");
        upscaling_file(118, L"reflex-license.txt");
        if (!sl::security::verifyEmbeddedSignature(path.c_str()))
            throw std::runtime_error("sl.interposer.dll is not signed by NVIDIA");
        const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        const auto find = [&](auto& function, const char* name)
        {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(module ? GetProcAddress(module, name) : nullptr);
            return function != nullptr;
        };
        if (!find(init, "slInit") || !find(is_supported, "slIsFeatureSupported") || !find(set_device, "slSetD3DDevice") ||
            !find(upgrade, "slUpgradeInterface") || !find(feature_function, "slGetFeatureFunction") || !find(new_token, "slGetNewFrameToken") ||
            !find(set_constants, "slSetConstants") || !find(set_tags, "slSetTagForFrame") || !find(free_resources, "slFreeResources"))
            throw std::runtime_error("Streamline could not be loaded");

        const wchar_t* plugins = directory.c_str();
        const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        sl::Preferences preferences;
        preferences.pathsToPlugins = &plugins;
        preferences.numPathsToPlugins = 1;
        preferences.pathToLogsAndData = directory.c_str();
        preferences.logMessageCallback = log_message;
        // Only the swapchain is hooked, and only with the plugins that ship with the game.
        preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        preferences.featuresToLoad = features;
        preferences.numFeaturesToLoad = (uint32_t)std::size(features);
        preferences.engine = sl::EngineType::eCustom;
        preferences.engineVersion = "1.0";
        preferences.projectId = ngx_project;
        preferences.renderAPI = sl::RenderAPI::eD3D12;
        const sl::Result started = init(preferences, sl::kSDKVersion);
        if (started != sl::Result::eOk)
            throw std::runtime_error(describe(started));
        LUID id = adapter;
        sl::AdapterInfo info;
        info.deviceLUID = reinterpret_cast<uint8_t*>(&id);
        info.deviceLUIDSizeInBytes = sizeof(id);
        const sl::Result supported = is_supported(sl::kFeatureDLSS_G, info);
        if (supported != sl::Result::eOk)
            throw std::runtime_error(describe(supported));
    }

    IDXGISwapChain3* create_swapchain(const Swapchain_request& request) override
    {
        if (!device)
        {
            if (!check(set_device(request.device), "slSetD3DDevice") ||
                !feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", set_options) || !feature(sl::kFeatureDLSS_G, "slDLSSGGetState", get_state) ||
                !feature(sl::kFeatureReflex, "slReflexSetOptions", reflex_options) || !feature(sl::kFeatureReflex, "slReflexSleep", reflex_sleep) ||
                !feature(sl::kFeaturePCL, "slPCLSetMarker", set_marker))
                return nullptr;
            device = request.device;
            sl::ReflexOptions reflex;
            reflex.mode = sl::ReflexMode::eLowLatency;
            check(reflex_options(reflex), "slReflexSetOptions");
        }
        IDXGIFactory4* factory = request.factory;
        factory->AddRef();
        IDXGISwapChain1* base = nullptr;
        IDXGISwapChain3* created = nullptr;
        if (check(upgrade(reinterpret_cast<void**>(&factory)), "slUpgradeInterface"))
        {
            const HRESULT result = factory->CreateSwapChainForHwnd(request.queue, request.window, request.desc, request.fullscreen, nullptr, &base);
            if (FAILED(result) || FAILED(base->QueryInterface(IID_PPV_ARGS(&created))))
            {
                log_line("DLSS frame generation: creating the swapchain failed (0x%08lx)", (unsigned long)result);
                created = nullptr;
            }
        }
        if (base)
            base->Release();
        factory->Release();
        if (created)
            read_state(false);
        return created;
    }

    void destroy_swapchain(IDXGISwapChain3* closing) override
    {
        turn_off();
        token = nullptr;
        closing->Release();
    }

    void before_resize() override
    {
        turn_off();
    }

    void begin_frame() override
    {
        ++frame_index;
        submitting = prepared = false;
        if (!check(new_token(token, &frame_index), "slGetNewFrameToken"))
        {
            token = nullptr;
            return;
        }
        reflex_sleep(*token);
        mark(sl::PCLMarker::eSimulationStart);
    }

    bool prepare(SDL_GPUCommandBuffer*, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const Output&, const Frame& frame) override
    {
        if (!token)
            return false;
        begin_submission();
        using namespace DirectX;
        const XMMATRIX view_to_clip = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(frame.view_to_clip));
        const XMMATRIX to_previous = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(frame.clip_to_previous_clip));
        sl::Constants constants;
        constants.cameraViewToClip = matrix(view_to_clip);
        constants.clipToCameraView = matrix(XMMatrixInverse(nullptr, view_to_clip));
        constants.clipToLensClip = matrix(XMMatrixIdentity());
        constants.clipToPrevClip = matrix(to_previous);
        constants.prevClipToClip = matrix(XMMatrixInverse(nullptr, to_previous));
        constants.jitterOffset = {frame.jitter[0], frame.jitter[1]};
        constants.mvecScale = {1.f / frame.width, 1.f / frame.height};
        constants.cameraPinholeOffset = {0, 0};
        constants.cameraPos = vector(frame.position);
        constants.cameraUp = vector(frame.up);
        constants.cameraRight = vector(frame.right);
        constants.cameraFwd = vector(frame.forward);
        constants.cameraNear = frame.near_plane;
        constants.cameraFar = frame.far_plane;
        constants.cameraFOV = frame.field_of_view;
        constants.cameraAspectRatio = frame.aspect;
        constants.depthInverted = sl::Boolean::eFalse;
        constants.cameraMotionIncluded = sl::Boolean::eTrue;
        constants.motionVectors3D = sl::Boolean::eFalse;
        constants.reset = frame.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        if (!check(set_constants(constants, *token, viewport), "slSetConstants"))
            return false;
        sl::Resource depth_resource(sl::ResourceType::eTex2d, bridge.resource(depth), (uint32_t)sampled_state);
        sl::Resource motion_resource(sl::ResourceType::eTex2d, bridge.resource(motion), (uint32_t)sampled_state);
        const sl::Extent extent = {0, 0, frame.width, frame.height};
        const sl::ResourceTag tags[] =
        {
            {&depth_resource, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            {&motion_resource, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent},
        };
        prepared = check(set_tags(*token, viewport, tags, 2, nullptr), "slSetTagForFrame");
        return prepared;
    }

    unsigned end_frame(ID3D12Resource* plain, const SDL_Rect& place, const Output&, unsigned multiplier, float) override
    {
        if (token && prepared && plain)
        {
            sl::Resource image(sl::ResourceType::eTex2d, plain, (uint32_t)sampled_state);
            const sl::Extent extent = {(uint32_t)place.y, (uint32_t)place.x, (uint32_t)place.w, (uint32_t)place.h};
            const sl::ResourceTag tags[] =
            {
                {&image, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent},
                {nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &extent},
            };
            if (check(set_tags(*token, viewport, tags, 2, nullptr), "slSetTagForFrame"))
            {
                // Not NVIDIA's dynamic mode, which expects Reflex to be the only frame limiter.
                apply(sl::DLSSGMode::eOn, std::clamp(multiplier - 1, 1u, most_added));
                return options.mode == sl::DLSSGMode::eOn ? options.numFramesToGenerate + 1 : 1;
            }
        }
        apply(sl::DLSSGMode::eOff, options.numFramesToGenerate);
        return 1;
    }

    void before_present(std::unique_lock<std::mutex>&) override
    {
        begin_submission();
        mark(sl::PCLMarker::eRenderSubmitEnd);
        mark(sl::PCLMarker::ePresentStart);
    }

    void after_present() override
    {
        mark(sl::PCLMarker::ePresentEnd);
        read_state(true);
    }
};
}

std::unique_ptr<Backend> create_dlss()
{
    return std::make_unique<Dlss>();
}
}
