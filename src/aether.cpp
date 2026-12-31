#include "aether.h"
#include "terrain.h"
#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include "camera.h"
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <future>
#include <SDL3/SDL_cpuinfo.h>
#include <stdexcept>
#include "rt_gi_probe_place_dxil.h"
#include "rt_gi_probe_trace_dxil.h"
#include "rt_gi_probe_filter_dxil.h"
#include "rt_gi_integrate_dxil.h"
#include "rt_gi_temporal_dxil.h"
#include "rt_gi_denoise_dxil.h"

namespace
{
using Microsoft::WRL::ComPtr;
using Resource = ComPtr<ID3D12Resource>;
using Device = void*(SDLCALL*)(SDL_GPUDevice*);
using Dispatch = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);
using Compute = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, Dispatch, void*);

void check(HRESULT result)
{
    if (FAILED(result))
        throw std::runtime_error("D3D12 error " + std::to_string(result));
}

struct Vertex
{
    float xyz[3];
    uint32_t colour;
};

struct Camera
{
    float eye[4], axes[3][4], projection[4];
};

struct Constants
{
    Camera current, previous;
    float sun[4];
    uint32_t x, y, adaptive, frame, phase, motion, first_lamp, lamp_count;
};

enum Pass { place, trace, filter, integrate, temporal, denoise, pass_count };
constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto acceleration = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
constexpr uint32_t descriptors = 15, steps = 12;

struct Image
{
    Resource image;
    D3D12_RESOURCE_STATES state = write;
};

// Descriptor tables and upload data must stay intact until the GPU has consumed this frame.
struct Slot
{
    ComPtr<ID3D12DescriptorHeap> heap;
    Resource upload, completion, blas, tlas, scratch;
    uint64_t* completed = nullptr;
    uint64_t serial = 0;
};

struct Scene final : Aether
{
    SDL_GPUDevice* gpu;
    Compute compute;
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12RootSignature> signature;
    ComPtr<ID3D12PipelineState> pipeline[pass_count];
    uint32_t width, height, atlas_y, stride;
    Slot slots[3];
    Image radiance[2], coverage[2], work[2], past[2], raw, smooth;
    Resource probes[2], grid, cache;
    std::vector<Vertex> vertices;
    size_t vertex_count = 0;
    // Keep the scratch array sized to its high-water mark. Each append
    // overwrites whole triangles, so no per-draw value initialization.
    Vertex* append(size_t count)
    {
        const size_t first = vertex_count;
        vertex_count += count;
        if (vertices.size() < vertex_count)
            vertices.resize(vertex_count);
        return vertices.data() + first;
    }

    std::vector<Vertex> transformed, extra;
    struct Scene_lamp : Lamp
    {
        uint32_t fixture = 0, bounds[3] = {};
    };
    std::vector<Scene_lamp> lamps;
    Constants constants = {};
    uint32_t scene_level = 0, cursor = 0;
    bool disabled = false, staged = false;

    ~Scene() override
    {
        if (cursor)
            SDL_WaitForGPUIdle(gpu);
    }

    Resource allocate(uint64_t bytes, D3D12_RESOURCE_STATES state, D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_DEFAULT, uint32_t rows = 0)
    {
        D3D12_HEAP_PROPERTIES heap = {type};
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = rows ? D3D12_RESOURCE_DIMENSION_TEXTURE2D : D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = rows ? rows : 1;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Format = rows ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_UNKNOWN;
        desc.Layout = rows ? D3D12_TEXTURE_LAYOUT_UNKNOWN : D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (type == D3D12_HEAP_TYPE_DEFAULT)
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Resource resource;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)));
        return resource;
    }

    static constexpr uint32_t initial_vertices = 3 * 320 * 1024;

    void prepare_pipelines(bool standby)
    {
        D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 2, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 0, 0, 9}};
        D3D12_ROOT_PARAMETER params[4] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = sizeof(Constants) / 4;
        params[1].ParameterType = params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor.ShaderRegister = 1;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {2, ranges};
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC desc = {4, params, 1, &sampler};
        ComPtr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
        check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)));
        const D3D12_SHADER_BYTECODE shaders[] = {
            {rt_gi_probe_place_dxil, sizeof(rt_gi_probe_place_dxil)}, {rt_gi_probe_trace_dxil, sizeof(rt_gi_probe_trace_dxil)},
            {rt_gi_probe_filter_dxil, sizeof(rt_gi_probe_filter_dxil)}, {rt_gi_integrate_dxil, sizeof(rt_gi_integrate_dxil)},
            {rt_gi_temporal_dxil, sizeof(rt_gi_temporal_dxil)}, {rt_gi_denoise_dxil, sizeof(rt_gi_denoise_dxil)}};
        for (int i = 0; i < pass_count; ++i)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC state = {signature.Get(), shaders[i]};
            check(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline[i])));
        }

        // The first DXR sizing query can compile driver kernels. A classic
        // launch warming GI releases the temporary upload here, without
        // allocating any acceleration structures or history.
        if (standby)
        {
            Slot warm;
            D3D12_RAYTRACING_GEOMETRY_DESC geometry = {};
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom = {}, top = {};
            prepare(warm, initial_vertices, 64, geometry, bottom, top, true);
        }
    }

    bool initialize(uint32_t w, uint32_t h) override
    {
        width = w;
        height = h;
        try
        {
            setup();
            return true;
        }
        catch (const std::exception& error)
        {
            log_line("Aether GI unavailable: %s", error.what());
            return false;
        }
    }

    void setup()
    {
        constants.x = (width + 15) / 16;
        constants.y = (height + 15) / 16;
        atlas_y = constants.y + (constants.y + 1) / 2;
        constants.adaptive = (atlas_y - constants.y) * constants.x;
        for (auto& p : probes)
            p = allocate(constants.x * atlas_y * 32, write);
        grid = allocate((4 + 8 * constants.x * constants.y) * 4, write);
        cache = allocate((1u << 19) * 6 * 4, write);
        for (Image* image : {&radiance[0], &radiance[1], &coverage[0], &coverage[1], &work[0], &work[1]})
            image->image = allocate(constants.x * 8, write, D3D12_HEAP_TYPE_DEFAULT, atlas_y * 8);
        for (Image* image : {&past[0], &past[1], &raw, &smooth})
            image->image = allocate(width, write, D3D12_HEAP_TYPE_DEFAULT, height);
        stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // Prepare each in-flight slot for a typical outdoor view at screen creation.
        vertices.resize(initial_vertices);
        for (auto& slot : slots)
        {
            D3D12_RAYTRACING_GEOMETRY_DESC geometry = {};
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom = {}, top = {};
            prepare(slot, initial_vertices, 64, geometry, bottom, top);
            // Commit host upload pages now rather than faulting them in over
            // the first three frames as each slot is used for the first time.
            void* data = nullptr;
            D3D12_RANGE empty = {};
            check(slot.upload->Map(0, &empty, &data));
            std::memset(data, 0, slot.upload->GetDesc().Width);
            slot.upload->Unmap(0, nullptr);
            D3D12_DESCRIPTOR_HEAP_DESC heap = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, descriptors * steps, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            check(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&slot.heap)));
            slot.completion = allocate(8, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_HEAP_TYPE_READBACK);
            check(slot.completion->Map(0, nullptr, reinterpret_cast<void**>(&slot.completed)));
        }
    }

    // Aether builds its own triangle list. Use the same relaxed corners,
    // shared-edge Phong curve and every other row of terrain.hlsl. Otherwise a
    // probe on the smoothed slope can start inside the old angular rock.
    void add_terrain(std::span<const Terrain_patch> patches, const float* m, uint32_t colour, uint32_t properties)
    {
        using namespace DirectX;
        const XMMATRIX view = XMMatrixSet(m[0],m[1],m[2],0, m[4],m[5],m[6],0, m[8],m[9],m[10],0, m[12],m[13],m[14],1);
        Vertex* out = append(patches.size() * 48);
        for (const Terrain_patch& patch : patches)
        {
            XMVECTOR p[3], n[3], curve[3] = {};
            for (int i = 0; i < 3; ++i)
            {
                const auto& v = patch.corners[i];
                p[i] = XMVectorSet(v.position[0], v.position[1], v.position[2], 0);
                n[i] = XMVector3Normalize(XMVectorSet(v.normal[0], v.normal[1], v.normal[2], 0));
            }
            for (int i = 0; i < 3; ++i)
            {
                if (!(patch.edges & (1u << i)))
                    continue;
                const int j = (i + 1) % 3;
                const XMVECTOR d = p[j] - p[i], bend = XMVector3Dot(d, n[j]) * n[j] - XMVector3Dot(d, n[i]) * n[i];
                const float t = std::clamp((XMVectorGetX(XMVector3Dot(n[i], n[j])) - 0.15f) * 2, 0.f, 1.f);
                curve[i] = bend * (t * t * (3 - 2 * t) * (900 / std::max(900.f, XMVectorGetX(XMVector3Length(bend)))));
            }
            Vertex corners[15];
            int at = 0;
            for (int row = 0; row <= 4; ++row)
            {
                for (int col = 0; col <= row; ++col)
                {
                    const float a = (4 - row) * 0.25f, b = (row - col) * 0.25f, c = col * 0.25f;
                    const XMVECTOR pos = p[0] * a + p[1] * b + p[2] * c + curve[0] * (a*b) + curve[1] * (b*c) + curve[2] * (c*a);
                    XMFLOAT3 v;
                    XMStoreFloat3(&v, XMVector3Transform(pos, view) * 0.01f);
                    corners[at++] = {{v.x, v.y, v.z}, colour};
                }
            }
            auto emit = [&](int a, int b, int c)
            {
                out[0] = corners[a];
                out[1] = corners[b];
                out[1].colour = properties;
                out[2] = corners[c];
                out[2].colour = 0;
                out += 3;
            };
            int top = 0;
            for (int row = 0; row < 4; ++row)
                for (int col = 0; col <= row; ++col, ++top)
                {
                    const int bottom = top + row + 1;
                    emit(top, bottom, bottom + 1);
                    if (col < row)
                        emit(top, bottom + 1, top + 1);
                }
        }
    }

    void add_lamps(const std::vector<Lamp>& sources, std::span<const Lamp_fixture> fixtures) override
    {
        for (const Lamp& lamp : sources)
        {
            // A room's geometry reuses a lamp across many draws.
            const bool known = std::any_of(lamps.begin(), lamps.end(), [&](const Lamp& other)
            {
                for (int i = 0; i < 3; ++i)
                    if (std::abs(other.centre[i] - lamp.centre[i]) > 1.f || other.colour[i] != lamp.colour[i])
                        return false;
                return other.radius == lamp.radius;
            });
            if (known)
                continue;
            Scene_lamp& light = lamps.emplace_back(Scene_lamp{lamp});
            // Glacier can put the point just above the shade. Match it to
            // the nearest diffuser, never to a distant prop of the same model.
            float best = 25.f * 25.f;
            for (const auto& fixture : fixtures)
            {
                float distance2 = 0;
                for (int i = 0; i < 3; ++i)
                {
                    const float p = lamp.centre[i];
                    const float d = p - std::clamp(p, fixture.low[i], fixture.high[i]);
                    distance2 += d * d;
                }
                if (distance2 >= best)
                    continue;
                best = distance2;
                light.fixture = fixture.object;
                float radius = 0.f;
                for (int i = 0; i < 3; ++i)
                {
                    using DirectX::PackedVector::XMConvertFloatToHalf;
                    radius = std::max(radius, (fixture.high[i] - fixture.low[i]) * 0.5f);
                    const auto low = XMConvertFloatToHalf((fixture.low[i] - lamp.centre[i]) * 0.01f);
                    const auto high = XMConvertFloatToHalf((fixture.high[i] - lamp.centre[i]) * 0.01f);
                    light.bounds[i] = low | (uint32_t(high) << 16);
                }
                // A single falloff for the whole shade. A per-ray radius
                // jumps at the silhouette and projects a bright outline.
                light.inner = std::min(lamp.radius, lamp.inner + std::min(radius, 80.f));
            }
        }
    }

    static bool expand(const Geometry& draw, std::vector<Vertex>& transformed, Vertex* out)
    {
        const auto& [m, points, indices, colour, properties, emission, patches, positions] = draw;
        const size_t count = positions.empty() ? points.size() : positions.size();
        if (transformed.size() < count)
            transformed.resize(count);
        using namespace DirectX;
        const XMMATRIX view = XMMatrixSet(m[0],m[1],m[2],0, m[4],m[5],m[6],0, m[8],m[9],m[10],0, m[12],m[13],m[14],1);
        const XMVECTOR scale = XMVectorReplicate(0.01f);
        auto transform = [&](size_t i, const float* p)
        {
            const XMVECTOR v = (view.r[0] * p[0] + view.r[1] * p[1] + view.r[2] * p[2] + view.r[3]) * scale;
            XMFLOAT3 xyz;
            XMStoreFloat3(&xyz, v);
            transformed[i] = {{xyz.x, xyz.y, xyz.z}, colour};
        };
        if (positions.empty())
        {
            for (size_t i = 0; i < count; ++i)
                transform(i, points[i].position);
        }
        else
        {
            for (size_t i = 0; i < count; ++i)
                transform(i, positions[i].data());
        }
        for (size_t i = 0; i < indices.size(); i += 3)
        {
            const uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
            if (std::max({a, b, c}) >= count)
                return false;
            out[0] = transformed[a];
            out[1] = transformed[b];
            out[1].colour = properties;
            out[2] = transformed[c];
            out[2].colour = emission;
            out += 3;
        }
        return true;
    }

    void add_batch(std::span<const Geometry> draws) override
    {
        if (disabled)
            return;
        staged = false;
        // Reserve both output ranges before starting either writer. Each
        // range uses private transform scratch and keeps guest index order.
        static const bool parallel = SDL_GetNumLogicalCPUCores() > 8;
        size_t count = 0;
        if (parallel)
        {
            for (const auto& d : draws)
            {
                if (!d.patches.empty() || d.indices.size() % 3)
                {
                    count = 0;
                    break;
                }
                count += d.indices.size();
            }
        }
        if (count >= 600000 && draws.size() > 1)
        {
            size_t split = 0, offset = 0;
            while (offset < count / 2)
                offset += draws[split++].indices.size();
            auto run = [](std::span<const Geometry> group, std::vector<Vertex>& scratch, Vertex* out)
            {
                for (const auto& d : group)
                {
                    if (!expand(d, scratch, out))
                        return false;
                    out += d.indices.size();
                }
                return true;
            };
            Vertex* out = append(count);
            auto second = std::async(std::launch::async | std::launch::deferred, run, draws.subspan(split), std::ref(extra), out + offset);
            const bool valid = run(draws.first(split), transformed, out);
            if (second.get() && valid)
                return;
            // Preserve per-draw rejection on malformed input.
            vertex_count -= count;
        }
        for (const auto& d : draws)
        {
            if (d.indices.size() % 3)
                continue;
            if (!d.patches.empty())
                add_terrain(d.patches, d.view, d.colour, d.properties);
            else if (!expand(d, transformed, append(d.indices.size())))
                vertex_count -= d.indices.size();
        }
    }

    static void barrier(ID3D12GraphicsCommandList4* list)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1, &b);
    }

    // One BLAS in eye space. The instance restores the camera transform, so the cache,
    // intersections and probe histories stay in the same world even when the camera moves.
    void prepare(Slot& slot, uint32_t count, uint32_t lights, D3D12_RAYTRACING_GEOMETRY_DESC& geometry,
                 D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& bottom, D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& top,
                 bool query_only = false)
    {
        auto grow = [&](Resource& r, uint64_t size, D3D12_RESOURCE_STATES state)
        {
            if (!r || r->GetDesc().Width < size)
            {
                // Allow some headroom when a larger draw comes into view.
                const uint64_t bytes = (size + (r ? size / 4 : 0) + 1048575) & ~1048575ull;
                r = allocate(bytes, state, state == D3D12_RESOURCE_STATE_GENERIC_READ ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT);
            }
        };
        grow(slot.upload, (count + lights * 3) * sizeof(Vertex) + 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexCount = count;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexBuffer = {slot.upload->GetGPUVirtualAddress() + 256, sizeof(Vertex)};
        bottom.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        bottom.Inputs.pGeometryDescs = &geometry;
        top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        top.Inputs.InstanceDescs = slot.upload->GetGPUVirtualAddress();
        top.Inputs.NumDescs = bottom.Inputs.NumDescs = 1;
        bottom.Inputs.Flags = top.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO b = {}, t = {};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom.Inputs, &b);
        device->GetRaytracingAccelerationStructurePrebuildInfo(&top.Inputs, &t);
        if (query_only)
            return;
        grow(slot.blas, b.ResultDataMaxSizeInBytes, acceleration);
        grow(slot.tlas, t.ResultDataMaxSizeInBytes, acceleration);
        grow(slot.scratch, std::max(b.ScratchDataSizeInBytes, t.ScratchDataSizeInBytes), write);
        bottom.DestAccelerationStructureData = slot.blas->GetGPUVirtualAddress();
        top.DestAccelerationStructureData = slot.tlas->GetGPUVirtualAddress();
        top.ScratchAccelerationStructureData = bottom.ScratchAccelerationStructureData = slot.scratch->GetGPUVirtualAddress();
    }

    // The expansion worker can also copy the triangle stream while the
    // renderer is recording shadow draws. Never touch an in-flight slot.
    void stage_vertices() override
    {
        staged = false;
        Slot& slot = slots[cursor % 3];
        if (disabled || !vertex_count || (slot.serial && *slot.completed != slot.serial))
            return;
        const size_t bytes = vertex_count * sizeof(Vertex);
        if (256 + bytes + lamps.size() * 3 * sizeof(Vertex) > slot.upload->GetDesc().Width)
            return;
        uint8_t* data = nullptr;
        D3D12_RANGE empty = {};
        if (FAILED(slot.upload->Map(0, &empty, reinterpret_cast<void**>(&data))))
            return;
        std::memcpy(data + 256, vertices.data(), bytes);
        D3D12_RANGE written = {256, 256 + bytes};
        slot.upload->Unmap(0, &written);
        staged = true;
    }

    void build(ID3D12GraphicsCommandList4* list, Slot& slot)
    {
        const uint64_t bytes = vertex_count * sizeof(Vertex);
        constants.first_lamp = uint32_t(vertex_count / 3);
        constants.lamp_count = uint32_t(lamps.size());
        D3D12_RAYTRACING_GEOMETRY_DESC geometry = {};
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom = {}, top = {};
        prepare(slot, uint32_t(vertex_count), constants.lamp_count, geometry, bottom, top);
        D3D12_RAYTRACING_INSTANCE_DESC instance = {};
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
                instance.Transform[i][j] = constants.current.axes[j][i];
            instance.Transform[i][3] = constants.current.eye[i];
        }
        instance.InstanceMask = 255;
        instance.AccelerationStructure = bottom.DestAccelerationStructureData;
        uint8_t* data = nullptr;
        D3D12_RANGE empty = {};
        check(slot.upload->Map(0, &empty, reinterpret_cast<void**>(&data)));
        std::memcpy(data, &instance, sizeof(instance));
        ++slot.serial;
        std::memcpy(data + 128, &slot.serial, 8);
        // Fall back here if the slot was busy or needed a larger upload.
        if (!staged)
            std::memcpy(data + 256, vertices.data(), bytes);
        staged = false;
        // Append lamps after the BLAS vertex range. The structured view has
        // the same three float3 + uint fields for each 48-byte record.
        auto* output = reinterpret_cast<Vertex*>(data + 256 + bytes);
        for (const Scene_lamp& lamp : lamps)
        {
            Vertex record[3] = {};
            for (int i = 0; i < 3; ++i)
            {
                record[0].xyz[i] = lamp.centre[i] * 0.01f;
                record[1].xyz[i] = std::pow(std::max(0.f, lamp.colour[i]), 2.2f);
                record[i].colour = lamp.bounds[i];
            }
            record[2].xyz[0] = lamp.inner * 0.01f;
            record[2].xyz[1] = lamp.radius * 0.01f;
            record[2].xyz[2] = float(lamp.fixture);
            std::memcpy(output, record, sizeof(record));
            output += 3;
        }
        slot.upload->Unmap(0, nullptr);
        list->BuildRaytracingAccelerationStructure(&bottom, 0, nullptr);
        barrier(list);
        list->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
        barrier(list);
    }

    void record(ID3D12GraphicsCommandList4* list, void** textures)
    {
        auto input = [&](uint32_t i) { return static_cast<ID3D12Resource*>(textures[i]); };
        Slot& slot = slots[cursor % 3];
        build(list, slot);
        list->SetComputeRootSignature(signature.Get());
        list->SetComputeRootShaderResourceView(1, slot.tlas->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(2, slot.upload->GetGPUVirtualAddress() + 256);
        ID3D12DescriptorHeap* heaps[] = {slot.heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        auto cpu = slot.heap->GetCPUDescriptorHandleForHeapStart();
        auto table = slot.heap->GetGPUDescriptorHandleForHeapStart();
        uint32_t now = cursor & 1, last = now ^ 1;
        auto use = [&](Image& image, D3D12_RESOURCE_STATES state)
        {
            if (image.state != state)
            {
                D3D12_RESOURCE_BARRIER transition = {};
                transition.Transition = {image.image.Get(), 0, image.state, state};
                list->ResourceBarrier(1, &transition);
                image.state = state;
            }
            return image.image.Get();
        };
        auto dispatch = [&](Pass pass, uint32_t phase, Image* output = nullptr, Image* source = nullptr, Image* second = nullptr)
        {
            auto srv = [&](ID3D12Resource* texture)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
                view.Format = texture ? texture->GetDesc().Format : DXGI_FORMAT_R16G16B16A16_FLOAT;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(texture, &view, cpu);
                cpu.ptr += stride;
            };
            auto uav = [&](ID3D12Resource* resource, uint32_t element = 0)
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
                if (element)
                {
                    view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    view.Buffer.StructureByteStride = element;
                    view.Buffer.NumElements = (UINT)(resource->GetDesc().Width / element);
                }
                else
                {
                    view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                }
                device->CreateUnorderedAccessView(resource, nullptr, &view, cpu);
                cpu.ptr += stride;
            };
            for (int i = 0; i < 5; ++i)
                srv(i == 4 && !constants.motion ? nullptr : input(i));
            srv(source ? use(*source, read) : nullptr);
            srv(second ? use(*second, read) : nullptr);
            srv(pass == trace ? use(coverage[last], read) : nullptr);
            srv(pass == trace ? use(radiance[last], read) : nullptr);
            uav(output ? use(*output, write) : pass == denoise ? input(5) : nullptr);
            uav(pass == trace ? use(coverage[now], write) : nullptr);
            uav(probes[now].Get(), 32);
            uav(probes[last].Get(), 32);
            uav(grid.Get(), 4);
            uav(cache.Get(), 4);
            constants.phase = phase;
            list->SetPipelineState(pipeline[pass].Get());
            list->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &constants, 0);
            list->SetComputeRootDescriptorTable(3, table);
            table.ptr += descriptors * stride;
            if (pass == place)
                list->Dispatch(((constants.x << phase) + 7) / 8, ((constants.y << phase) + 7) / 8, 1);
            else if (pass == trace || pass == filter)
                list->Dispatch(constants.x, atlas_y, 1);
            else
                list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            barrier(list);
        };
        dispatch(place, 0);
        dispatch(place, 1);
        dispatch(trace, 0, &radiance[now]);
        dispatch(filter, 0, &work[0], &radiance[now]);
        dispatch(filter, 1, &work[1], &work[0]);
        dispatch(filter, 2, &work[0], &work[1]);
        dispatch(filter, 3, &work[1], &work[0], &coverage[now]);
        dispatch(integrate, 0, &raw, &work[1]);
        dispatch(temporal, 0, &past[now], &raw, &past[last]);
        dispatch(denoise, 1, &smooth, &past[now]);
        dispatch(denoise, 2, &raw, &smooth);
        dispatch(denoise, 4, nullptr, &raw);
        list->CopyBufferRegion(slot.completion.Get(), 0, slot.upload.Get(), 128, 8);
        ++cursor;
    }

    static bool SDLCALL callback(void*, void* commands, void** textures, Uint32 count, void* user)
    {
        try
        {
            ComPtr<ID3D12GraphicsCommandList4> list;
            check(static_cast<ID3D12GraphicsCommandList*>(commands)->QueryInterface(IID_PPV_ARGS(&list)));
            if (count != 6)
                return false;
            static_cast<Scene*>(user)->record(list.Get(), textures);
            return true;
        }
        catch (const std::exception& error)
        {
            log_line("Aether GI dispatch failed: %s", error.what());
            return false;
        }
    }

    bool render(SDL_GPUCommandBuffer* commands, SDL_GPUTexture* geometry, SDL_GPUTexture* previous, SDL_GPUTexture* albedo,
                SDL_GPUTexture* light, SDL_GPUTexture* motion, SDL_GPUTexture* output, const float* projection,
                const Camera_view& camera, const float* direction, float strength, float ambient, uint32_t level) override
    {
        Slot& slot = slots[cursor % 3];
        if (disabled || !camera.known || !vertex_count || !projection[0] || !projection[1] ||
            (slot.serial && *slot.completed != slot.serial))
        {
            lamps.clear();
            vertex_count = 0;
            constants.frame = 0;
            return false;
        }
        constants.previous = constants.current;
        Camera& view = constants.current;
        for (int i = 0; i < 3; ++i)
        {
            view.eye[i] = camera.position[i] * 0.01f;
            std::copy_n(camera.axes[i], 3, view.axes[i]);
            constants.sun[i] = direction[i];
        }
        view.eye[3] = 2 * std::atan(1 / std::abs(projection[1]));
        view.axes[0][3] = ambient;
        std::copy_n(projection, 4, view.projection);
        constants.sun[3] = strength;
        constants.motion = motion != nullptr;
        if (scene_level != level)
        {
            constants.frame = 0;
            scene_level = level;
        }
        if (!constants.frame)
            constants.previous = view;
        SDL_GPUTexture* textures[] = {geometry, previous, albedo, light, motion ? motion : albedo, output};
        bool ok = compute(commands, textures, 6, callback, this);
        if (!ok)
        {
            log_line("Aether GI disabled: %s", SDL_GetError());
            disabled = true;
        }
        else if (!constants.frame++)
            log_line("Aether GI: DXR, %u triangles, %ux%u probes + %u adaptive, motion %s", (unsigned)vertex_count/3, constants.x, constants.y, constants.adaptive, motion ? "object" : "camera");
        lamps.clear();
        vertex_count = 0;
        return ok;
    }
};
}

std::unique_ptr<Aether> Aether::prepare_pipelines(SDL_GPUDevice* gpu, bool standby)
{
    try
    {
        auto scene = std::make_unique<Scene>();
        scene->gpu = gpu;


        HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
        if (!sdl)
            throw std::runtime_error("requires the bundled SDL3 runtime");
        auto get = reinterpret_cast<Device>(GetProcAddress(sdl, "SDL_DC2_GetD3D12Device_v1"));
        scene->compute = reinterpret_cast<Compute>(GetProcAddress(sdl, "SDL_DC2_RunD3D12Compute_v1"));
        if (!get || !scene->compute || SDL_strcmp(SDL_GetGPUDeviceDriver(gpu), "direct3d12") != 0)
            throw std::runtime_error("requires Direct3D 12 and the bundled SDL3 runtime");
        auto device = static_cast<ID3D12Device*>(get(gpu));
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
        D3D12_FEATURE_DATA_SHADER_MODEL shader = {D3D_SHADER_MODEL_6_5};
        if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&scene->device))) ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
            options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader, sizeof(shader))) || shader.HighestShaderModel < D3D_SHADER_MODEL_6_5)
            throw std::runtime_error("requires DXR 1.1 and shader model 6.5");
        scene->prepare_pipelines(standby);
        return scene;
    }
    catch (const std::exception& error)
    {
        log_line("Aether GI unavailable: %s", error.what());
        return {};
    }
}

