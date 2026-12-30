// Leaves everything up to the knee as it is, so the picture keeps its original look, and bends the rest under the limit.
float3 tone_map(float3 colour, float brightest)
{
    const float knee = lerp(0.75, 1, saturate((brightest - 1) * 2));
    const float range = max(brightest - knee, 1e-3);
    const float peak = max(colour.r, max(colour.g, colour.b));
    if (peak <= knee)
        return colour;
    // Each channel alone turns bright colours white; the peak alone keeps their hue. In between looks natural.
    const float3 separate = min(colour, knee) + range * (1 - exp(-max(colour - knee, 0) / range));
    const float together = knee + range * (1 - exp(-(peak - knee) / range));
    return lerp(separate, colour * together / peak, 0.6);
}
