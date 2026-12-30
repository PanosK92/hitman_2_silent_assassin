#include "reverb.h"
#include <algorithm>
#include <cmath>

namespace
{
constexpr float pi = 3.14159265f;

float level(int32_t hundredths_db)
{
    return hundredths_db <= -10000 ? 0.0f : std::pow(10.0f, hundredths_db / 2000.0f);
}

// What is left after `seconds` of a sound that falls by 60 dB in `decay`.
float after(float seconds, float decay)
{
    return std::pow(10.0f, -3 * seconds / std::max(decay, 0.05f));
}

// Milliseconds without common factors, so that the echoes do not line up.
constexpr float line_times[] = {29.7f, 34.3f, 39.1f, 43.7f, 50.9f, 57.1f, 63.7f, 71.3f};
constexpr float smear_times[] = {1.7f, 3.1f, 5.3f, 8.9f};
constexpr float early_times[] = {0, 3.1f, 7.3f, 12.7f, 1.3f, 4.9f, 9.1f, 15.1f}; // left, then right
constexpr float early_gains[] = {0.62f, 0.5f, 0.46f, 0.38f};
constexpr float longest_line = 1.6f; // times the figures above
}

float split_of(float frequency, int rate)
{
    return 1 - std::exp(-2 * pi * std::min(frequency, rate * 0.45f) / rate);
}

Reverb::Reverb(int output_rate) : rate(output_rate)
{
    delay.assign((size_t)(rate * 0.6f), 0.0f);
    for (int i = 0; i < line_count; ++i)
        lines[i].samples.assign((size_t)(line_times[i] * longest_line * rate / 1000) + 2, 0.0f);
    for (int i = 0; i < 4; ++i)
        smears[i].samples.assign((size_t)(smear_times[i] * rate / 1000) + 1, 0.0f);
}

void Reverb::set(const Eax_room& room)
{
    auto samples = [&](float seconds) { return (uint32_t)std::lround(std::max(seconds, 0.0f) * rate); };
    const float size = std::clamp(room.size / 7.5f, 0.5f, longest_line);
    const float reflections_delay = std::clamp(room.reflections_delay, 0.0f, 0.3f), reverb_delay = std::clamp(room.reverb_delay, 0.0f, 0.1f);
    for (int i = 0; i < 8; ++i)
        early_taps[i] = 1 + samples(reflections_delay + early_times[i] * size / 1000);
    late_tap = 1 + samples(reflections_delay + reverb_delay);

    input.low = 1;
    input.high = level(room.room_hf);
    split = split_of(room.hf_reference / 2, rate);
    line_split_low = split_of(room.lf_reference, rate);
    line_split_high = split_of(room.hf_reference / 2, rate);
    smear_gain = 0.65f * std::clamp(room.diffusion, 0.0f, 1.0f);

    const float decay = std::clamp(room.decay_time, 0.1f, 20.0f);
    float left = 0;
    for (int i = 0; i < line_count; ++i)
    {
        Line& line = lines[i];
        line.length = std::clamp(samples(line_times[i] * size / 1000), 1u, (uint32_t)line.samples.size() - 1);
        const float seconds = (float)line.length / rate;
        line.gain_middle = after(seconds, decay);
        line.gain_low = after(seconds, std::min(decay * room.decay_lf_ratio, 20.0f));
        line.gain_high = after(seconds, std::min(decay * room.decay_hf_ratio, 20.0f));
        left += line.gain_middle * line.gain_middle / line_count;
    }
    early_gain = level(room.room) * level(room.reflections);
    // A long echo must not be louder than a short one of the same level: divide by the energy the lines add up.
    late_gain = level(room.room) * level(room.reverb) * std::sqrt(1 - left);
}

void Reverb::run(const float* in, float* out, int frames)
{
    const float early_step = (early_gain - early_now) / frames, late_step = (late_gain - late_now) / frames;
    const uint32_t size = (uint32_t)delay.size();
    auto tap = [&](uint32_t back) { return delay[(delay_at + size - back) % size]; };
    for (int i = 0; i < frames; ++i)
    {
        early_now += early_step;
        late_now += late_step;
        delay[delay_at] = input.run(in[i], split) + 1e-18f; // keeps the tail out of slow denormal numbers
        delay_at = (delay_at + 1) % size;

        float early[2] = {};
        for (int side = 0; side < 2; ++side)
        {
            for (int n = 0; n < 4; ++n)
                early[side] += tap(early_taps[side * 4 + n]) * early_gains[n];
        }

        float fed = tap(late_tap);
        for (Smear& smear : smears)
        {
            float& kept = smear.samples[smear.at];
            const float before = kept;
            kept = fed + before * smear_gain;
            fed = before - kept * smear_gain;
            smear.at = (smear.at + 1) % (uint32_t)smear.samples.size();
        }

        float values[line_count], sum = 0;
        for (int n = 0; n < line_count; ++n)
        {
            Line& line = lines[n];
            const uint32_t room = (uint32_t)line.samples.size();
            const float value = line.samples[(line.at + room - line.length) % room];
            line.low += line_split_low * (value - line.low);
            line.high += line_split_high * (value - line.high);
            values[n] = line.low * line.gain_low + (line.high - line.low) * line.gain_middle + (value - line.high) * line.gain_high;
            sum += values[n];
        }
        float late[2] = {};
        for (int n = 0; n < line_count; ++n)
        {
            Line& line = lines[n];
            late[n & 1] += n & 2 ? -values[n] : values[n];
            line.samples[line.at] = values[n] - sum * (2.0f / line_count) + fed * 0.35355339f; // one over the root of eight
            line.at = (line.at + 1) % (uint32_t)line.samples.size();
        }
        out[2 * i] += early[0] * early_now + late[0] * late_now;
        out[2 * i + 1] += early[1] * early_now + late[1] * late_now;
    }
}
