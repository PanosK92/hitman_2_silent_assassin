"""Patch SDL 3.4.18 for the port. Usage: patch_sdl.py <SDL source folder>

- GPU timestamps, published as the device properties dc2.gpu.timing and dc2.gpu.elapsed_ns.
- SDL_DC2_*: the Direct3D 12 device and native compute calls the upscalers and Aether use.
- SDL_HM2_*: swapchain hooks and the read-only pass that vendor frame generation needs.

SDL keeps owning every resource and its state. The changed files stay under SDL's zlib license.
"""

import sys
from pathlib import Path

root = Path(sys.argv[1])
marker = "// Hitman 2 port patches v1; original SDL license below.\n"


def edit(relative, changes):
    path = root / relative
    text = path.read_text(encoding="utf-8")
    if text.startswith(marker):
        return
    for old, new in changes:
        if text.count(old) != 1:
            raise RuntimeError(f"{relative}: expected one anchor {old[:75]!r}, found {text.count(old)}")
        text = text.replace(old, new, 1)
    path.write_text(marker + text, encoding="utf-8", newline="\n")


close_commands = """    // Notify the command buffer that we have completed recording
    res = ID3D12GraphicsCommandList_Close(d3d12CommandBuffer->graphicsCommandList);
#if !(defined(SDL_PLATFORM_XBOXONE) || defined(SDL_PLATFORM_XBOXSERIES))
    D3D12_INTERNAL_DrainInfoQueueMessages(renderer);
#endif
    CHECK_D3D12_ERROR_AND_RETURN("Failed to close command list!", false);
"""

d3d12_timing = [
    ("struct D3D12Renderer\n{", "struct D3D12Renderer\n{\n    Uint64 hm2Frequency, hm2Nanoseconds;"),
    (
        "    ID3D12GraphicsCommandList *graphicsCommandList;",
        "    ID3D12GraphicsCommandList *graphicsCommandList;\n    ID3D12QueryHeap *hm2Queries;\n    ID3D12Resource *hm2Readback;\n    Uint64 *hm2Timestamps;",
    ),
    (
        "    if (commandBuffer->graphicsCommandList) {",
        """    if (commandBuffer->hm2Queries) {
        ID3D12QueryHeap_Release(commandBuffer->hm2Queries);
    }
    if (commandBuffer->hm2Timestamps) {
        D3D12_RANGE written = { 0, 0 };
        ID3D12Resource_Unmap(commandBuffer->hm2Readback, 0, &written);
    }
    if (commandBuffer->hm2Readback) {
        ID3D12Resource_Release(commandBuffer->hm2Readback);
    }
    if (commandBuffer->graphicsCommandList) {""",
    ),
    (
        "    commandBuffer->graphicsCommandList = commandList;",
        """    commandBuffer->graphicsCommandList = commandList;
    if (renderer->hm2Frequency) {
        static const IID queryIID = { 0x0d9658ae, 0xed45, 0x469e, { 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4 } };
        D3D12_QUERY_HEAP_DESC query = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
        D3D12_HEAP_PROPERTIES heap;
        D3D12_RESOURCE_DESC desc;
        SDL_zero(heap);
        SDL_zero(desc);
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 2 * sizeof(Uint64);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        res = ID3D12Device_CreateQueryHeap(renderer->device, &query, &queryIID, (void **)&commandBuffer->hm2Queries);
        if (SUCCEEDED(res)) {
            res = ID3D12Device_CreateCommittedResource(renderer->device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, D3D_GUID(D3D_IID_ID3D12Resource), (void **)&commandBuffer->hm2Readback);
        }
        if (SUCCEEDED(res)) {
            D3D12_RANGE range = { 0, 2 * sizeof(Uint64) };
            res = ID3D12Resource_Map(commandBuffer->hm2Readback, 0, &range, (void **)&commandBuffer->hm2Timestamps);
        }
        if (FAILED(res)) {
            renderer->hm2Frequency = 0;
            SDL_SetBooleanProperty(renderer->props, "dc2.gpu.timing", false);
        }
    }""",
    ),
    (
        "    commandBuffer->autoReleaseFence = true;\n\n    return (SDL_GPUCommandBuffer *)commandBuffer;",
        """    commandBuffer->autoReleaseFence = true;
    if (renderer->hm2Frequency && commandBuffer->hm2Timestamps) {
        ID3D12GraphicsCommandList_EndQuery(commandBuffer->graphicsCommandList, commandBuffer->hm2Queries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    }

    return (SDL_GPUCommandBuffer *)commandBuffer;""",
    ),
    (
        close_commands + "\n    res = ID3D12GraphicsCommandList_QueryInterface(",
        """    if (renderer->hm2Frequency && d3d12CommandBuffer->hm2Timestamps) {
        ID3D12GraphicsCommandList_EndQuery(d3d12CommandBuffer->graphicsCommandList, d3d12CommandBuffer->hm2Queries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        ID3D12GraphicsCommandList_ResolveQueryData(d3d12CommandBuffer->graphicsCommandList, d3d12CommandBuffer->hm2Queries,
            D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, d3d12CommandBuffer->hm2Readback, 0);
    }
"""
        + close_commands
        + "\n    res = ID3D12GraphicsCommandList_QueryInterface(",
    ),
    (
        "    // Perform deferred texture data copies",
        """    // The fence of this command buffer has signaled, unless it was cancelled.
    if (!cancel && renderer->hm2Frequency && commandBuffer->hm2Timestamps) {
        const Uint64 ticks = commandBuffer->hm2Timestamps[1] - commandBuffer->hm2Timestamps[0];
        renderer->hm2Nanoseconds += (Uint64)((double)ticks * 1.0e9 / (double)renderer->hm2Frequency);
        SDL_SetNumberProperty(renderer->props, "dc2.gpu.elapsed_ns", renderer->hm2Nanoseconds);
    }
    // Perform deferred texture data copies""",
    ),
    (
        "    // Create the SDL_GPU Device",
        """    if (SUCCEEDED(ID3D12CommandQueue_GetTimestampFrequency(renderer->commandQueue, &renderer->hm2Frequency)) && renderer->hm2Frequency) {
        SDL_SetBooleanProperty(renderer->props, "dc2.gpu.timing", true);
    }
    // Create the SDL_GPU Device""",
    ),
]

bridge = r"""// Native Direct3D 12 calls, made outside SDL passes. SDL tracks every texture through the submission.
// The exports bypass SDL's dynamic API, so they carry a version of their own.
typedef bool (SDLCALL *HM2NativeCallback)(void *device, void *commandList, void **resources, Uint32 count, void *userdata);
typedef void *(SDLCALL *HM2SwapchainCreateHook)(void *device, void *queue, void *factory, void *window, void *desc, void *fullscreenDesc);
typedef void (SDLCALL *HM2SwapchainHook)(void *swapchain);
typedef bool (SDLCALL *HM2SwapchainDestroyHook)(void *swapchain);
typedef void (SDLCALL *HM2AfterPresentHook)(void *swapchain, long result);

static HM2SwapchainCreateHook hm2_swapchain_create = NULL;
static HM2SwapchainHook hm2_swapchain_before_resize = NULL;
static HM2SwapchainHook hm2_swapchain_after_resize = NULL;
static HM2SwapchainDestroyHook hm2_swapchain_destroy = NULL;
static HM2SwapchainHook hm2_before_present = NULL;
static HM2AfterPresentHook hm2_after_present = NULL;

__declspec(dllexport) void * SDLCALL SDL_DC2_GetD3D12Device_v1(SDL_GPUDevice *device)
{
    if (!device || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") != 0) {
        return NULL;
    }
    return ((D3D12Renderer *)device->driverData)->device;
}

static bool HM2_RunNative(SDL_GPUCommandBuffer *command, SDL_GPUTexture **textures, Uint32 count, bool writes_last,
    HM2NativeCallback callback, void *userdata)
{
    D3D12CommandBuffer *cmd = (D3D12CommandBuffer *)command;
    void *resources[8];
    D3D12Texture *tracked[8];
    if (!command || !textures || !callback || !count || count > 8) {
        return SDL_SetError("Invalid native Direct3D 12 call");
    }
    for (Uint32 i = 0; i < count; ++i) {
        const bool written = writes_last && i + 1 == count;
        tracked[i] = ((D3D12TextureContainer *)textures[i])->activeTexture;
        resources[i] = tracked[i]->resource;
        // Several read slots may share a texture. Transition it once.
        for (Uint32 j = 0; !written && j < i; ++j) {
            if (resources[i] == resources[j]) {
                tracked[i] = NULL;
                break;
            }
        }
        if (tracked[i]) {
            D3D12_INTERNAL_TrackTexture(cmd, tracked[i]);
            D3D12_INTERNAL_TextureTransitionFromDefaultUsage(cmd,
                written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
        }
    }
    const bool ok = callback(cmd->renderer->device, cmd->graphicsCommandList, resources, count, userdata);
    for (Uint32 i = 0; i < count; ++i) {
        if (tracked[i]) {
            D3D12_INTERNAL_TextureTransitionToDefaultUsage(cmd,
                writes_last && i + 1 == count ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, tracked[i]);
        }
    }
    // The callback may change the descriptor heaps and pipeline. The next SDL pass binds its own pipeline.
    if (cmd->gpuDescriptorHeaps[0] && cmd->gpuDescriptorHeaps[1]) {
        ID3D12DescriptorHeap *heaps[2] = { cmd->gpuDescriptorHeaps[0]->handle, cmd->gpuDescriptorHeaps[1]->handle };
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd->graphicsCommandList, 2, heaps);
    }
    cmd->currentGraphicsPipeline = NULL;
    cmd->currentComputePipeline = NULL;
    return ok;
}

// The last texture is written, the others are read.
__declspec(dllexport) bool SDLCALL SDL_DC2_RunD3D12Compute_v1(SDL_GPUCommandBuffer *command, SDL_GPUTexture **textures, Uint32 count,
    HM2NativeCallback callback, void *userdata)
{
    return HM2_RunNative(command, textures, count, true, callback, userdata);
}

// Every texture is read.
__declspec(dllexport) bool SDLCALL SDL_HM2_ReadD3D12Textures_v1(SDL_GPUCommandBuffer *command, SDL_GPUTexture **textures, Uint32 count,
    HM2NativeCallback callback, void *userdata)
{
    return HM2_RunNative(command, textures, count, false, callback, userdata);
}

__declspec(dllexport) void * SDLCALL SDL_HM2_GetD3D12Resource_v1(SDL_GPUTexture *texture)
{
    return texture ? ((D3D12TextureContainer *)texture)->activeTexture->resource : NULL;
}

// Install before the window is claimed. A create hook that returns null leaves the plain swapchain.
__declspec(dllexport) void SDLCALL SDL_HM2_SetD3D12SwapchainHooks_v1(HM2SwapchainCreateHook create, HM2SwapchainHook before_resize,
    HM2SwapchainHook after_resize, HM2SwapchainDestroyHook destroy, HM2SwapchainHook before_present, HM2AfterPresentHook after_present)
{
    hm2_swapchain_create = create;
    hm2_swapchain_before_resize = before_resize;
    hm2_swapchain_after_resize = after_resize;
    hm2_swapchain_destroy = destroy;
    hm2_before_present = before_present;
    hm2_after_present = after_present;
}

"""

write_descriptors = "static void D3D12_INTERNAL_WriteGPUDescriptors("

d3d12_frame_generation = [
    (write_descriptors, bridge + write_descriptors),
    (
        """    HRESULT res = IDXGISwapChain_ResizeBuffers(
        windowData->swapchain,
        0, // Keep buffer count the same
        0, // use client window width
        0, // use client window height
        DXGI_FORMAT_UNKNOWN, // Keep the old format
        renderer->supportsTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    CHECK_D3D12_ERROR_AND_RETURN("Could not resize swapchain buffers", false);""",
        """    HRESULT res;
    if (hm2_swapchain_before_resize) {
        // Vendor swapchains do not all accept the "keep the current value" arguments.
        DXGI_SWAP_CHAIN_DESC1 current;
        RECT client;
        HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(windowData->window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        hm2_swapchain_before_resize(windowData->swapchain);
        res = IDXGISwapChain3_GetDesc1(windowData->swapchain, &current);
        CHECK_D3D12_ERROR_AND_RETURN("Could not query the swapchain before resizing", false);
        if (hwnd && GetClientRect(hwnd, &client)) {
            current.Width = (UINT)SDL_max(client.right - client.left, 1);
            current.Height = (UINT)SDL_max(client.bottom - client.top, 1);
        }
        res = IDXGISwapChain_ResizeBuffers(windowData->swapchain, windowData->swapchainTextureCount, current.Width, current.Height, current.Format, current.Flags);
    } else {
        res = IDXGISwapChain_ResizeBuffers(
            windowData->swapchain,
            0, // Keep buffer count the same
            0, // use client window width
            0, // use client window height
            DXGI_FORMAT_UNKNOWN, // Keep the old format
            renderer->supportsTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    }
    CHECK_D3D12_ERROR_AND_RETURN("Could not resize swapchain buffers", false);
    if (hm2_swapchain_after_resize) {
        if (windowData->swapchainComposition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
            IDXGISwapChain3_SetColorSpace1(windowData->swapchain, SwapchainCompositionToColorSpace[windowData->swapchainComposition]);
        }
        hm2_swapchain_after_resize(windowData->swapchain);
    }""",
    ),
    (
        "    IDXGISwapChain_Release(windowData->swapchain);\n    windowData->swapchain = NULL;",
        """    if (!hm2_swapchain_destroy || !hm2_swapchain_destroy(windowData->swapchain)) {
        IDXGISwapChain_Release(windowData->swapchain);
    }
    windowData->swapchain = NULL;""",
    ),
    (
        """    res = IDXGIFactory4_CreateSwapChainForHwnd(
        renderer->factory,
        (IUnknown *)renderer->commandQueue,
        dxgiHandle,
        &swapchainDesc,
        &fullscreenDesc,
        NULL,
        &swapchain);
    CHECK_D3D12_ERROR_AND_RETURN("Could not create swapchain", false);

    res = IDXGISwapChain1_QueryInterface(
        swapchain,
        D3D_GUID(D3D_IID_IDXGISwapChain3),
        (void **)&swapchain3);
    IDXGISwapChain1_Release(swapchain);
    CHECK_D3D12_ERROR_AND_RETURN("Could not create IDXGISwapChain3", false);
""",
        """    swapchain3 = NULL;
    if (hm2_swapchain_create) {
        DXGI_SWAP_CHAIN_DESC1 hookedDesc = swapchainDesc;
        RECT client;
        if (GetClientRect(dxgiHandle, &client)) {
            hookedDesc.Width = (UINT)SDL_max(client.right - client.left, 1);
            hookedDesc.Height = (UINT)SDL_max(client.bottom - client.top, 1);
        }
        swapchain3 = (IDXGISwapChain3 *)hm2_swapchain_create(renderer->device, renderer->commandQueue, renderer->factory, dxgiHandle, &hookedDesc, &fullscreenDesc);
    }
    if (!swapchain3) {
        res = IDXGIFactory4_CreateSwapChainForHwnd(
            renderer->factory,
            (IUnknown *)renderer->commandQueue,
            dxgiHandle,
            &swapchainDesc,
            &fullscreenDesc,
            NULL,
            &swapchain);
        CHECK_D3D12_ERROR_AND_RETURN("Could not create swapchain", false);

        res = IDXGISwapChain1_QueryInterface(
            swapchain,
            D3D_GUID(D3D_IID_IDXGISwapChain3),
            (void **)&swapchain3);
        IDXGISwapChain1_Release(swapchain);
        CHECK_D3D12_ERROR_AND_RETURN("Could not create IDXGISwapChain3", false);
    }
""",
    ),
]

edit("src/gpu/d3d12/SDL_gpu_d3d12.c", d3d12_timing + d3d12_frame_generation)

# The present call and the error check that follows it.
path = root / "src/gpu/d3d12/SDL_gpu_d3d12.c"
text = path.read_text(encoding="utf-8")
if "hm2_before_present(windowData->swapchain)" not in text:
    start = text.index("        res = IDXGISwapChain_Present(")
    end = text.index(");\n", start) + len(");\n")
    text = (
        text[:start]
        + "        if (hm2_before_present) {\n            hm2_before_present(windowData->swapchain);\n        }\n"
        + text[start:end]
        + "        if (hm2_after_present) {\n            hm2_after_present(windowData->swapchain, (long)res);\n        }\n"
        + text[end:]
    )
    path.write_text(text, encoding="utf-8", newline="\n")

edit(
    "src/gpu/vulkan/SDL_gpu_vulkan_vkfuncs.h",
    [
        (
            "VULKAN_DEVICE_FUNCTION(vkGetSwapchainImagesKHR)",
            """VULKAN_DEVICE_FUNCTION(vkGetSwapchainImagesKHR)
VULKAN_DEVICE_FUNCTION(vkCreateQueryPool)
VULKAN_DEVICE_FUNCTION(vkDestroyQueryPool)
VULKAN_DEVICE_FUNCTION(vkCmdResetQueryPool)
VULKAN_DEVICE_FUNCTION(vkCmdWriteTimestamp)
VULKAN_DEVICE_FUNCTION(vkGetQueryPoolResults)""",
        )
    ],
)
edit(
    "src/gpu/vulkan/SDL_gpu_vulkan.c",
    [
        ("struct VulkanRenderer\n{", "struct VulkanRenderer\n{\n    Uint64 hm2Nanoseconds, hm2TimestampMask;"),
        (
            "    VkCommandBuffer commandBuffer;\n    VulkanCommandPool *commandPool;",
            "    VkCommandBuffer commandBuffer;\n    VkQueryPool hm2Queries;\n    VulkanCommandPool *commandPool;",
        ),
        (
            "        commandBuffer = commandPool->inactiveCommandBuffers[i];",
            """        commandBuffer = commandPool->inactiveCommandBuffers[i];
        if (commandBuffer->hm2Queries) {
            renderer->vkDestroyQueryPool(renderer->logicalDevice, commandBuffer->hm2Queries, NULL);
        }""",
        ),
        (
            "    commandBuffer->commandBuffer = commandBufferHandle;",
            """    commandBuffer->commandBuffer = commandBufferHandle;
    commandBuffer->hm2Queries = VK_NULL_HANDLE;
    if (renderer->hm2TimestampMask) {
        VkQueryPoolCreateInfo query;
        SDL_zero(query);
        query.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        query.queryType = VK_QUERY_TYPE_TIMESTAMP;
        query.queryCount = 2;
        if (renderer->vkCreateQueryPool(renderer->logicalDevice, &query, NULL, &commandBuffer->hm2Queries) != VK_SUCCESS) {
            renderer->hm2TimestampMask = 0;
            SDL_SetBooleanProperty(renderer->props, "dc2.gpu.timing", false);
        }
    }""",
        ),
        (
            "    CHECK_VULKAN_ERROR_AND_RETURN(result, vkBeginCommandBuffer, false);",
            """    CHECK_VULKAN_ERROR_AND_RETURN(result, vkBeginCommandBuffer, false);
    if (commandBuffer->hm2Queries) {
        renderer->vkCmdResetQueryPool(commandBuffer->commandBuffer, commandBuffer->hm2Queries, 0, 2);
        renderer->vkCmdWriteTimestamp(commandBuffer->commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, commandBuffer->hm2Queries, 0);
    }""",
        ),
        (
            "    VkResult result = renderer->vkEndCommandBuffer(",
            """    if (commandBuffer->hm2Queries) {
        renderer->vkCmdWriteTimestamp(commandBuffer->commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, commandBuffer->hm2Queries, 1);
    }
    VkResult result = renderer->vkEndCommandBuffer(""",
        ),
        (
            "    if (commandBuffer->autoReleaseFence) {",
            """    if (!cancel && renderer->hm2TimestampMask && commandBuffer->hm2Queries) {
        Uint64 timestamps[2];
        if (renderer->vkGetQueryPoolResults(renderer->logicalDevice, commandBuffer->hm2Queries, 0, 2,
                sizeof(timestamps), timestamps, sizeof(Uint64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const Uint64 ticks = (timestamps[1] - timestamps[0]) & renderer->hm2TimestampMask;
            renderer->hm2Nanoseconds += (Uint64)((double)ticks * renderer->physicalDeviceProperties.properties.limits.timestampPeriod);
            SDL_SetNumberProperty(renderer->props, "dc2.gpu.elapsed_ns", renderer->hm2Nanoseconds);
        } else {
            SDL_SetBooleanProperty(renderer->props, "dc2.gpu.timing", false);
        }
    }
    if (commandBuffer->autoReleaseFence) {""",
        ),
        (
            "    renderer->props = SDL_CreateProperties();",
            """    renderer->props = SDL_CreateProperties();
    {
        Uint32 count = 0;
        renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, NULL);
        VkQueueFamilyProperties *families = SDL_calloc(count, sizeof(*families));
        if (families) {
            renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, families);
            const Uint32 bits = families[renderer->queueFamilyIndex].timestampValidBits;
            renderer->hm2TimestampMask = bits == 64 ? ~(Uint64)0 : bits ? (((Uint64)1 << bits) - 1) : 0;
            SDL_free(families);
        }
        SDL_SetBooleanProperty(renderer->props, "dc2.gpu.timing", renderer->hm2TimestampMask != 0);
    }""",
        ),
    ],
)
print("SDL patched")
