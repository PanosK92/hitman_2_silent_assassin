// Both passes use the same view and sun, even if the inventory has opened another camera.
cbuffer Settings : register(b0, WORLD_UNIFORM_SPACE)
{
    float4 projection; // x scale, y scale, x offset, y offset
    float2 size;
    float occluded;
    float wide;
    float view;
    float screen_shadows;
    float path_traced;
    float volumetric;
    row_major float4x4 shadow_maps[shadow_cascades];
    float4 shadow_light;
    float4 shadow_texels;
    float4 sun;
    float4 up; // in view space
};

// Clear outdoor air in centimetres. One extinction length is 1.5 km,
// about 4% attenuation at the end of the 64 m shadow march.
static const float air_range = 6400;
static const float extinction_length = 150000;
