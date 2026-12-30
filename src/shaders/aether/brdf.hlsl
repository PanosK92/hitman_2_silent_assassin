/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

float3 F_Schlick(float3 f0, float3 f90, float v_dot_h)
{
    return f0 + (f90 - f0) * pow5(1.0 - v_dot_h);
}

float F_Schlick(float f0, float f90, float v_dot_h)
{
    return f0 + (f90 - f0) * pow5(1.0 - v_dot_h);
}

float D_GGX_Alpha(float roughness)
{
    float gloss = 1.0 - roughness;
    return sqrt(2.0 / (1.0 + exp2(18.0 * gloss)));
}

// walter et al. 2007 - attempt to provide ggx/trowbridge-reitz ndf, takes alpha^2
float D_GGX(float n_dot_h, float a2)
{
    float d = n_dot_h * n_dot_h * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d + FLT_MIN);
}

float V_SmithGGX(float n_dot_v, float n_dot_l, float a2)
{
    float ggxv = n_dot_l * sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
    float ggxl = n_dot_v * sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
    return 0.5 / max(ggxv + ggxl, FLT_MIN);
}

// Sunlight already includes N.L / pi and visibility. Resolve Frostbite
// diffuse and GGX towards the previous vertex before depositing a probe ray.
float3 probe_reflected_sun(float3 normal, float3 albedo, float metallic, float roughness, float3 diffuse,
    float3 light_dir, float3 view_dir, float3 sunlight, float min_alpha)
{
    float nl = saturate(dot(normal, light_dir));
    float nv = saturate(dot(normal, view_dir));
    if (nl <= 0.0f || nv <= 0.0f)
        return 0.0f;

    float3 h = normalize(light_dir + view_dir);
    float nh = saturate(dot(normal, h));
    float vh = saturate(dot(view_dir, h));
    float f90 = roughness * (0.5f + 2.0f * vh * vh);
    float scatter = F_Schlick(1.0f, f90, nl) * F_Schlick(1.0f, f90, nv) * lerp(1.0f, 1.0f / 1.51f, roughness);

    // A lobe narrower than a directional cell aliases into isolated bright probes.
    float alpha = max(D_GGX_Alpha(roughness), min_alpha);
    float a2 = alpha * alpha;
    float3 f = F_Schlick(lerp(0.04f, albedo, metallic), 1.0f, vh);
    float3 specular = f * (PI * D_GGX(nh, a2) * V_SmithGGX(nv, nl, a2));
    return sunlight * (diffuse * scatter + specular);
}
