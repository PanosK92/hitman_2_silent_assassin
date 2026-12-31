#include "upscaling.h"
#include "game.h"
#include "upscale_prepare_dxil.h"
#include <windows.h>
#include <d3d12.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_d3d.h>
#include <xess/xess_d3d12.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>

namespace
{
std::atomic<const char*> provider_status = "";
using Device = void*(SDLCALL*)(SDL_GPUDevice*);
using Dispatch = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);
using Compute = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, Dispatch, void*);
namespace fs = std::filesystem;

template<typename T> T function(HMODULE module, const char* name)
{
    FARPROC address = module ? GetProcAddress(module, name) : nullptr;
    if (!address)
        throw std::runtime_error(std::string("Missing runtime function ") + name);
    return reinterpret_cast<T>(address);
}

void check(bool success, const char* step, unsigned code)
{
    if (!success)
        throw std::runtime_error(std::string(step) + " failed, code " + std::to_string(code));
}
void ngx(NVSDK_NGX_Result result) { check(NVSDK_NGX_SUCCEED(result), "NVIDIA NGX", result); }
void intel(xess_result_t result) { check(result >= 0, "Intel XeSS", result); }
void amd(ffxReturnCode_t result) { check(result == FFX_API_RETURN_OK, "AMD FSR", result); }

float halton(unsigned index, unsigned base)
{
    float value = -0.5f, weight = 1;
    while (index)
    {
        weight /= base;
        value += weight * (index % base);
        index /= base;
    }
    return value;
}
}

// Only extract the selected runtime. Compare the full contents to the pinned
// resource before loading, even when a previous build used the same file name.
fs::path upscaling_file(int id, const wchar_t* filename)
{
    const fs::path directory = game->cache / "upscaling";
    for (const auto& path : {game->cache, directory})
    {
        fs::create_directory(path);
        if (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
            throw std::runtime_error("Upscaling cache redirected");
    }
    const fs::path file = directory / filename;
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));
    DWORD size = resource ? SizeofResource(nullptr, resource) : 0;
    const auto* bytes = size ? static_cast<const char*>(LockResource(LoadResource(nullptr, resource))) : nullptr;
    if (!bytes)
        throw std::runtime_error("Missing upscaling resource");
    if (fs::exists(file) && !(GetFileAttributesW(file.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) && fs::file_size(file) == size)
    {
        std::ifstream stream(file, std::ios::binary);
        char block[16384];
        DWORD offset = 0;
        while (offset < size)
        {
            DWORD count = std::min<DWORD>(sizeof(block), size - offset);
            if (!stream.read(block, count) || memcmp(block, bytes + offset, count))
                break;
            offset += count;
        }
        if (offset == size)
            return file;
    }
    const auto temp = file.wstring() + L"." + std::to_wstring(GetCurrentProcessId());
    HANDLE output = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot create upscaling cache file");
    DWORD count = 0;
    const bool saved = WriteFile(output, bytes, size, &count, nullptr) && count == size;
    CloseHandle(output);
    if (!saved || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Cannot update upscaling cache file");
    }
    return file;
}

struct Upscaler::Context
{
    SDL_GPUDevice* gpu = nullptr;
    ID3D12Device* device = nullptr;
    Compute compute = nullptr;
    SDL_GPUComputePipeline* prepare = nullptr;
    SDL_GPUSampler* sampler = nullptr;
    SDL_GPUTexture* images[4] = {};
    unsigned width = 0, height = 0, output_width = 0, output_height = 0, frame = 0;
    std::array<float, 2> jitter = {}, previous_jitter = {};
    Uint64 last = 0;
    float milliseconds = 0, fov = 0;
    bool reset = true, started = false;
    std::string provider_name, quality_name;
    HMODULE module = nullptr;
    xess_context_handle_t xe = nullptr;
    decltype(&xessD3D12Execute) execute = nullptr;
    decltype(&xessDestroyContext) destroy = nullptr;
    ffxContext fsr = nullptr;
    PfnFfxDestroyContext destroy_fsr = nullptr;
    PfnFfxDispatch dispatch_fsr = nullptr;
    ffxCreateBackendDX12Desc backend = {};
    ffxCreateContextDescUpscaleVersion version = {};
    ffxCreateContextDescUpscale settings = {};
    bool initialized = false;
    NVSDK_NGX_Parameter* parameters = nullptr;
    NVSDK_NGX_Handle* dlss = nullptr;
    NVSDK_NGX_PerfQuality_Value quality = NVSDK_NGX_PerfQuality_Value_MaxQuality;

    ~Context()
    {
        if (gpu)
            SDL_WaitForGPUIdle(gpu);
        if (xe)
            destroy(xe);
        if (fsr)
            destroy_fsr(&fsr, nullptr);
        if (dlss)
            NVSDK_NGX_D3D12_ReleaseFeature(dlss);
        if (parameters)
            NVSDK_NGX_D3D12_DestroyParameters(parameters);
        if (initialized)
            NVSDK_NGX_D3D12_Shutdown1(device);
        if (module)
            FreeLibrary(module);
        for (auto* image : images)
            if (image)
                SDL_ReleaseGPUTexture(gpu, image);
        if (prepare)
            SDL_ReleaseGPUComputePipeline(gpu, prepare);
        if (sampler)
            SDL_ReleaseGPUSampler(gpu, sampler);
    }

    void init(const std::string& provider, const std::string& mode)
    {
        HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
        device = static_cast<ID3D12Device*>(function<Device>(sdl, "SDL_DC2_GetD3D12Device_v1")(gpu));
        compute = function<Compute>(sdl, "SDL_DC2_RunD3D12Compute_v1");
        if (!device)
            throw std::runtime_error("DirectX 12 required");
        constexpr DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
        if ((mode == "ultra_quality_plus" && provider != "xess") || (mode == "ultra_quality" && provider == "fsr"))
            throw std::runtime_error("Selected quality mode is unsupported by this upscaler");
        if (provider == "xess")
        {
            upscaling_file(104, L"xess-license.txt");
            module = LoadLibraryExW(upscaling_file(103, L"libxess.dll").c_str(), nullptr, flags);
            destroy = function<decltype(destroy)>(module, "xessDestroyContext");
            execute = function<decltype(execute)>(module, "xessD3D12Execute");
            intel(function<decltype(&xessD3D12CreateContext)>(module, "xessD3D12CreateContext")(device, &xe));
            xess_d3d12_init_params_t options = {};
            options.outputResolution = {output_width, output_height};
            options.qualitySetting = mode == "native_aa" ? XESS_QUALITY_SETTING_AA :
                                     mode == "ultra_quality_plus" ? XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS :
                                     mode == "ultra_quality" ? XESS_QUALITY_SETTING_ULTRA_QUALITY :
                                     mode == "ultra_performance" ? XESS_QUALITY_SETTING_ULTRA_PERFORMANCE :
                                     mode == "performance" ? XESS_QUALITY_SETTING_PERFORMANCE :
                                     mode == "balanced" ? XESS_QUALITY_SETTING_BALANCED : XESS_QUALITY_SETTING_QUALITY;
            options.initFlags = XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
            options.creationNodeMask = options.visibleNodeMask = 1;
            intel(function<decltype(&xessD3D12Init)>(module, "xessD3D12Init")(xe, &options));
            xess_2d_t optimal = {}, minimum = {}, maximum = {};
            auto resolution = function<decltype(&xessGetOptimalInputResolution)>(module, "xessGetOptimalInputResolution");
            intel(resolution(xe, &options.outputResolution, options.qualitySetting, &optimal, &minimum, &maximum));
            width = optimal.x;
            height = optimal.y;
        }
        else if (provider == "fsr")
        {
            upscaling_file(106, L"fsr-license.md");
            module = LoadLibraryExW(upscaling_file(105, L"amd_fidelityfx_upscaler_dx12.dll").c_str(), nullptr, flags);
            destroy_fsr = function<PfnFfxDestroyContext>(module, "ffxDestroyContext");
            dispatch_fsr = function<PfnFfxDispatch>(module, "ffxDispatch");
            const float ratio = mode == "native_aa" ? 1.f : mode == "ultra_performance" ? 3.f :
                                mode == "performance" ? 2.f : mode == "balanced" ? 1.7f : 1.5f;
            width = unsigned(output_width / ratio);
            height = unsigned(output_height / ratio);
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device = device;
            version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend.header};
            version.version = FFX_UPSCALER_VERSION;
            settings.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &version.header};
            settings.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            settings.maxRenderSize = {width, height};
            settings.maxUpscaleSize = {output_width, output_height};
            amd(function<PfnFfxCreateContext>(module, "ffxCreateContext")(&fsr, &settings.header, nullptr));
            ffxQueryGetProviderVersion selected = {};
            selected.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
            if (function<PfnFfxQuery>(module, "ffxQuery")(&fsr, &selected.header) == FFX_API_RETURN_OK && selected.versionName)
                log_line("FSR selected %s", selected.versionName);
        }
        else
        {
            upscaling_file(102, L"dlss-license.txt");
            auto directory = upscaling_file(101, L"nvngx_dlss.dll").parent_path();
            const wchar_t* path = directory.c_str();
            NVSDK_NGX_FeatureCommonInfo info = {};
            info.PathListInfo = {&path, 1};
            ngx(NVSDK_NGX_D3D12_Init_with_ProjectID(ngx_project, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                     "1.0", path, device, &info));
            initialized = true;
            ngx(NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters));
            int supported = 0;
            ngx(parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &supported));
            if (!supported)
                throw std::runtime_error("DLSS requires a supported RTX GPU and driver");
            quality = mode == "native_aa" ? NVSDK_NGX_PerfQuality_Value_DLAA :
                      mode == "ultra_quality" ? NVSDK_NGX_PerfQuality_Value_UltraQuality :
                      mode == "ultra_performance" ? NVSDK_NGX_PerfQuality_Value_UltraPerformance :
                      mode == "performance" ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
                      mode == "balanced" ? NVSDK_NGX_PerfQuality_Value_Balanced : NVSDK_NGX_PerfQuality_Value_MaxQuality;
            unsigned max_w, max_h, min_w, min_h;
            float sharpness;
            ngx(NGX_DLSS_GET_OPTIMAL_SETTINGS(parameters, output_width, output_height, quality, &width, &height,
                                              &max_w, &max_h, &min_w, &min_h, &sharpness));
        }
    }

    // DLSS creates its shaders and private resources on the first command list.
    // Record that work while the screen is built, before any playable frame.
    static bool SDLCALL create_dlss(void*, void* command, void**, Uint32, void* user)
    {
        auto& p = *static_cast<Context*>(user);
        auto* list = static_cast<ID3D12GraphicsCommandList*>(command);
        try
        {
            NVSDK_NGX_DLSS_Create_Params options = {};
            options.Feature.InWidth = p.width;
            options.Feature.InHeight = p.height;
            options.Feature.InTargetWidth = p.output_width;
            options.Feature.InTargetHeight = p.output_height;
            options.Feature.InPerfQualityValue = p.quality;
            options.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                           NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                                           NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
            ngx(NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &p.dlss, p.parameters, &options));
            return true;
        }
        catch (const std::exception& error)
        {
            return SDL_SetError("%s", error.what());
        }
    }

    static bool SDLCALL dispatch(void*, void* command, void** textures, Uint32, void* user)
    {
        auto& p = *static_cast<Context*>(user);
        auto* list = static_cast<ID3D12GraphicsCommandList*>(command);
        auto* colour = static_cast<ID3D12Resource*>(textures[0]);
        auto* depth = static_cast<ID3D12Resource*>(textures[1]);
        auto* motion = static_cast<ID3D12Resource*>(textures[2]);
        auto* output = static_cast<ID3D12Resource*>(textures[3]);
        try
        {
            if (p.xe)
            {
                xess_d3d12_execute_params_t frame = {};
                frame.pColorTexture = colour;
                frame.pDepthTexture = depth;
                frame.pVelocityTexture = motion;
                frame.pOutputTexture = output;
                frame.jitterOffsetX = p.jitter[0];
                frame.jitterOffsetY = p.jitter[1];
                frame.exposureScale = 1;
                frame.resetHistory = p.reset;
                frame.inputWidth = p.width;
                frame.inputHeight = p.height;
                intel(p.execute(p.xe, list, &frame));
            }
            else if (p.fsr)
            {
                ffxDispatchDescUpscale frame = {};
                frame.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                frame.commandList = list;
                frame.color = ffxApiGetResourceDX12(colour);
                frame.depth = ffxApiGetResourceDX12(depth);
                frame.motionVectors = ffxApiGetResourceDX12(motion);
                frame.output = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                frame.jitterOffset = {p.jitter[0], p.jitter[1]};
                frame.motionVectorScale = {1, 1};
                frame.renderSize = {p.width, p.height};
                frame.upscaleSize = {p.output_width, p.output_height};
                frame.frameTimeDelta = p.milliseconds;
                frame.preExposure = 1;
                frame.reset = p.reset;
                frame.cameraNear = 0.1f;
                frame.cameraFar = 10000;
                frame.cameraFovAngleVertical = p.fov;
                frame.viewSpaceToMetersFactor = 1;
                amd(p.dispatch_fsr(&p.fsr, &frame.header));
            }
            else
            {
                NVSDK_NGX_D3D12_DLSS_Eval_Params frame = {};
                frame.Feature.pInColor = colour;
                frame.pInDepth = depth;
                frame.pInMotionVectors = motion;
                frame.Feature.pInOutput = output;
                frame.InJitterOffsetX = p.jitter[0];
                frame.InJitterOffsetY = p.jitter[1];
                frame.InRenderSubrectDimensions = {p.width, p.height};
                frame.InMVScaleX = frame.InMVScaleY = 1;
                frame.InReset = p.reset;
                frame.InPreExposure = frame.InExposureScale = 1;
                frame.InFrameTimeDeltaInMsec = p.milliseconds;
                ngx(NGX_D3D12_EVALUATE_DLSS_EXT(list, p.dlss, p.parameters, &frame));
            }
            return true;
        }
        catch (const std::exception& error)
        {
            log_line("Upscaling dispatch: %s", error.what());
            return false;
        }
    }
};

const char* Upscaler::status()
{
    return provider_status.load();
}

Upscaler::Upscaler() : context(std::make_unique<Context>()) {}
Upscaler::~Upscaler() = default;

std::unique_ptr<Upscaler> Upscaler::create(SDL_GPUDevice* device, uint32_t output_width, uint32_t output_height,
                                             std::unique_ptr<Upscaler> previous, bool prepare, bool active)
{
    const auto& provider = game->options.upscaler;
    const auto& quality = game->options.upscaler_quality;
    if (provider == "off")
    {
        if (!previous || !previous->failed)
            provider_status = "";
        return {};
    }
    const char* status = active ? (provider == "dlss" ? " - DLSS" : provider == "xess" ? " - XeSS" : " - FSR")
                                : " - Upscaling requires advanced renderer (native)";
    if (!prepare)
    {
        provider_status = status;
        return {};
    }
    if (previous)
    {
        auto& p = *previous->context;
        if (!previous->failed && p.gpu == device && p.provider_name == provider && p.quality_name == quality &&
            p.output_width == output_width && p.output_height == output_height)
        {
            provider_status = status;
            p.last = 0;
            p.started = false;
            previous->jitter = {};
            previous->next_frame(true);
            return previous;
        }
        previous.reset();
    }
    try
    {
        if (!(SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL))
            throw std::runtime_error("Requires DirectX 12");
        auto result = std::make_unique<Upscaler>();
        auto& p = *result->context;
        p.gpu = device;
        p.output_width = output_width;
        p.output_height = output_height;
        p.provider_name = provider;
        p.quality_name = quality;
        p.init(provider, quality);
        if (!p.width || !p.height || p.width > output_width || p.height > output_height)
            throw std::runtime_error("Invalid render size");
        result->width = p.width;
        result->height = p.height;
        SDL_GPUComputePipelineCreateInfo info = {};
        info.code = upscale_prepare_dxil;
        info.code_size = sizeof(upscale_prepare_dxil);
        info.format = SDL_GPU_SHADERFORMAT_DXIL;
        info.entrypoint = "main";
        info.num_samplers = 3;
        info.num_readwrite_storage_textures = 3;
        info.num_uniform_buffers = 1;
        info.threadcount_x = info.threadcount_y = 8;
        info.threadcount_z = 1;
        p.prepare = SDL_CreateGPUComputePipeline(device, &info);
        SDL_GPUSamplerCreateInfo sampler = {};
        p.sampler = SDL_CreateGPUSampler(device, &sampler);
        if (!p.prepare || !p.sampler)
            throw std::runtime_error(SDL_GetError());
        for (int i = 0; i < 4; i++)
        {
            SDL_GPUTextureCreateInfo image = {};
            image.type = SDL_GPU_TEXTURETYPE_2D;
            image.format = i == 1 ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT :
                           i == 2 ? SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT : SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
            image.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            image.width = i == 3 ? output_width : p.width;
            image.height = i == 3 ? output_height : p.height;
            image.layer_count_or_depth = image.num_levels = 1;
            p.images[i] = SDL_CreateGPUTexture(device, &image);
            if (!p.images[i])
                throw std::runtime_error(SDL_GetError());
        }
        if (p.initialized)
        {
            SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
            if (!buffer)
                throw std::runtime_error(SDL_GetError());
            const bool ready = p.compute(buffer, p.images, 4, Context::create_dlss, &p);
            if (!SDL_SubmitGPUCommandBuffer(buffer) || !ready)
                throw std::runtime_error(SDL_GetError());
        }
        result->next_frame(true);
        provider_status = status;
        log_line("Upscaling %s %s: %ux%u to %ux%u", provider.c_str(), game->options.upscaler_quality.c_str(),
                 p.width, p.height, output_width, output_height);
        return result;
    }
    catch (const std::exception& error)
    {
        provider_status = active ? " - Upscaling unavailable (native)" : status;
        log_line("Upscaling %s unavailable: %s. Using native resolution.", provider.c_str(), error.what());
        return {};
    }
}

void Upscaler::next_frame(bool reset)
{
    auto& p = *context;
    if (reset)
        p.frame = 0;
    p.previous_jitter = jitter;
    const float ratio = float(p.output_width) / width;
    const unsigned phases = std::max(1u, unsigned(8 * ratio * ratio));
    const unsigned index = p.frame++ % phases + 1;
    jitter = {halton(index, 2), halton(index, 3)};
}

Upscaler::Inputs Upscaler::inputs() const
{
    return {context->images[1], context->images[2], context->milliseconds};
}

SDL_GPUTexture* Upscaler::resolve(SDL_GPUCommandBuffer* buffer, SDL_GPUTexture* colour, SDL_GPUTexture* geometry, SDL_GPUTexture* motion,
                                  const float* projection, const float* previous_projection, const float* previous_from_view,
                                  bool reset)
{
    auto& p = *context;
    struct Settings
    {
        float transform[16], projection[4], previous[4], size[2], delta[2];
    } settings = {};
    std::copy_n(previous_from_view, 16, settings.transform);
    std::copy_n(projection, 4, settings.projection);
    std::copy_n(previous_projection, 4, settings.previous);
    settings.size[0] = float(width);
    settings.size[1] = float(height);
    for (int i = 0; i < 2; ++i)
        settings.delta[i] = jitter[i] - p.previous_jitter[i];
    SDL_GPUStorageTextureReadWriteBinding writes[3] = {};
    for (int i = 0; i < 3; ++i)
        writes[i].texture = p.images[i];
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(buffer, writes, 3, nullptr, 0);
    SDL_BindGPUComputePipeline(pass, p.prepare);
    SDL_GPUTextureSamplerBinding inputs[] = {{colour, p.sampler}, {geometry, p.sampler}, {motion, p.sampler}};
    SDL_BindGPUComputeSamplers(pass, 0, inputs, 3);
    SDL_PushGPUComputeUniformData(buffer, 0, &settings, sizeof(settings));
    SDL_DispatchGPUCompute(pass, (width + 7) / 8, (height + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    const Uint64 now = SDL_GetTicksNS();
    p.milliseconds = p.last ? float(now - p.last) / 1e6f : 16.67f;
    p.last = now;
    p.jitter = jitter;
    p.fov = 2 * std::atan(1 / std::abs(projection[1]));
    p.reset = reset || p.frame == 1 || p.milliseconds > 250;
    if (!p.compute(buffer, p.images, 4, Context::dispatch, &p))
    {
        failed = true;
        provider_status = " - Upscaling failed (native)";
        log_line("Upscaling %s failed. Returning to native resolution. %s", game->options.upscaler.c_str(), SDL_GetError());
        return nullptr;
    }
    if (!p.started)
    {
        p.started = true;
        log_line("Upscaling %s dispatched", game->options.upscaler.c_str());
    }
    return p.images[3];
}
