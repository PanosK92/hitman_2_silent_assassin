// Direct3D 8's lighting, for the vertex stage (as the original) and for the fragment stage (the HDR scene).
struct Light
{
    float4 diffuse;
    float4 specular;
    float4 ambient;
    float4 position;    // view space; w: type (1 point, 2 spot, 3 directional)
    float4 direction;   // view space, normalised; w: range
    float4 attenuation; // constant, linear, quadratic, falloff
    float4 cone;        // cos(theta / 2), cos(phi / 2), 1 for the level's own fill light
};

// Matches Gpu_lighting.
struct Lighting
{
    uint4 use;     // lighting, light count, local viewer, specular
    uint4 sources; // diffuse, specular, ambient, emissive: 0 material, 1 vertex diffuse, 2 vertex specular
    float4 material_diffuse;
    float4 material_ambient;
    float4 material_specular;
    float4 material_emissive;
    float4 scene_ambient; // w: specular power
    Light lights[8];
};

float4 choose(uint source, float4 material, float4 diffuse, float4 specular)
{
    return source == 1 ? diffuse : source == 2 ? specular : material;
}

// How much of a light arrives at a place, and the way to it.
float light_strength(Light light, float3 view_position, out float3 to_light)
{
    to_light = -light.direction.xyz;
    if (light.position.w == 3)
        return 1;
    const float3 offset = light.position.xyz - view_position;
    const float distance = length(offset);
    to_light = offset / max(distance, 1e-20);
    float strength = distance > light.direction.w ? 0 : 1 / max(light.attenuation.x + light.attenuation.y * distance + light.attenuation.z * distance * distance, 1e-20);
    if (light.position.w == 2)
    {
        const float angle = dot(-to_light, light.direction.xyz);
        const float inside = saturate((angle - light.cone.y) / max(light.cone.x - light.cone.y, 1e-6));
        strength *= angle > light.cone.x ? 1 : pow(inside, light.attenuation.w);
    }
    return strength;
}

// The colours of a lit surface, from its vertex colours. Nothing is cut at 1; that is the caller's choice. The sums stay
// in the game's own colour space, because it uses lights with negative colours, which linear light has no form for.
void light_surface(Lighting lighting, float3 view_position, float3 normal, inout float4 vertex_diffuse, inout float4 vertex_specular)
{
    const float4 diffuse = choose(lighting.sources.x, lighting.material_diffuse, vertex_diffuse, vertex_specular);
    const float4 specular = choose(lighting.sources.y, lighting.material_specular, vertex_diffuse, vertex_specular);
    const float4 ambient = choose(lighting.sources.z, lighting.material_ambient, vertex_diffuse, vertex_specular);
    const float4 emissive = choose(lighting.sources.w, lighting.material_emissive, vertex_diffuse, vertex_specular);
    float3 lit = emissive.rgb + ambient.rgb * lighting.scene_ambient.rgb, shine = 0;
    const float3 viewer = lighting.use.z ? normalize(-view_position) : float3(0, 0, -1);
    for (uint i = 0; i < lighting.use.y; ++i)
    {
        const Light light = lighting.lights[i];
        float3 to_light;
        const float strength = light_strength(light, view_position, to_light);
        const float facing = saturate(dot(normal, to_light));
        lit += strength * (ambient.rgb * light.ambient.rgb + diffuse.rgb * light.diffuse.rgb * facing);
        if (lighting.use.w && facing > 0)
            shine += strength * specular.rgb * light.specular.rgb * pow(saturate(dot(normal, normalize(to_light + viewer))), max(lighting.scene_ambient.w, 1e-6));
    }
    vertex_diffuse = float4(max(lit, 0), diffuse.a);
    vertex_specular = float4(max(shine, 0), specular.a);
}
