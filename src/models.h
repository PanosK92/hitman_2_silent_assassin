#pragma once
#include "gpu.h"
#include "textures.h"
#include <bitset>
#include <future>
#include <istream>
#include <map>
#include <unordered_map>

// A render primitive may consist of several material sections at each LOD.
// Replace one section and consume its siblings, preserving the guest's
// object transforms, including separate slides, barrels and suppressors.
class Model_pack
{
public:
    void start(const char* folder, bool cutout = false);
    void finish_loading();
    void release();
    bool replaces_group(const Cpu& c, uint32_t offset) const;
    bool draw(const Gpu_draw& source, uint32_t count, const void* vertices, bool& original, bool first_strip = true) const;
    void draw_sling(const Gpu_draw& source, uint32_t start) const;
    void remember_stock(Gpu_geometry geometry, const void* vertices, Gpu_texture* texture, std::shared_ptr<int>& lifetime);

private:
    // The baked material of one or more meshes, queued once at device creation.
    struct Sheet
    {
        std::shared_ptr<Texture_file> pending;
        Gpu_texture* atlas = nullptr;
        bool separate_properties = false;
    };
    // One detail level. The first is the whole model, and each has only the vertices it uses.
    struct Level : Gpu_mesh
    {
        float error = 0; // furthest distance from the whole model, in its own units
        std::vector<uint32_t> strand_indices;
        void order_strand();
    };
    struct Mesh
    {
        Sheet* sheet = nullptr;
        std::string name;
        float center[3] = {};
        bool opaque = false, detail = false, syringe = false, rosary = false;
        float radius = 0;
        std::vector<Level> levels;
        void optimize(bool simplify);
        void bind(Gpu_draw& draw, bool weapon) const;
        const Level& level(const Gpu_draw& draw) const;
    };
    struct Section
    {
        const Mesh* mesh;
        bool emit;
    };
    const Section* lookup(uint32_t count, const void* vertices) const;
    const Mesh* group(const Cpu& c, uint32_t offset) const;
    bool enabled(const Mesh& mesh) const;
    struct Stock
    {
        std::weak_ptr<int> lifetime;
        Gpu_texture* texture;
        std::vector<Gpu_vertex> vertices;
        std::vector<uint32_t> indices;
    };
    std::map<const Mesh*, std::map<uint64_t, Stock>> stock;
    std::string label;
    bool masked = false;
    std::map<std::string, Sheet> sheets;
    std::bitset<4096> counts;
    // The section signature already hashes the geometry. Fold the upper
    // bits into the table index without hashing all eight bytes again.
    struct Section_hash
    {
        size_t operator()(uint64_t key) const noexcept { return size_t(key ^ (key >> 32)); }
    };
    std::unordered_map<uint64_t, Section, Section_hash> sections;
    std::vector<std::unique_ptr<Mesh>> meshes;
    Gpu_mesh_buffers* buffers = nullptr;
    std::future<void> optimizing;
    bool read(const std::filesystem::path& path, std::istream& in);
};

void sling_skin(Cpu& c, uint32_t destination);
