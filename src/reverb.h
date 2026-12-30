#pragma once
#include <cstdint>
#include <vector>

// The room effect of EAX 3.0, which the original left to the sound card.

// EAXLISTENERPROPERTIES. Levels are in hundredths of a decibel, times in seconds.
struct Eax_room
{
    uint32_t environment = 0;
    float size = 7.5f, diffusion = 1;
    int32_t room = -10000, room_hf = -100, room_lf = 0;
    float decay_time = 1.49f, decay_hf_ratio = 0.83f, decay_lf_ratio = 1;
    int32_t reflections = -2602;
    float reflections_delay = 0.007f, reflections_pan[3] = {};
    int32_t reverb = 200;
    float reverb_delay = 0.011f, reverb_pan[3] = {};
    float echo_time = 0.25f, echo_depth = 0, modulation_time = 0.25f, modulation_depth = 0;
    float air_absorption_hf = -5, hf_reference = 5000, lf_reference = 250, room_rolloff = 0;
    uint32_t flags = 0x3f;
};
static_assert(sizeof(Eax_room) == 112);

// EAXBUFFERPROPERTIES.
struct Eax_source
{
    int32_t direct = 0, direct_hf = 0, room = 0, room_hf = 0;
    int32_t obstruction = 0;
    float obstruction_lf_ratio = 0;
    int32_t occlusion = 0;
    float occlusion_lf_ratio = 0.25f, occlusion_room_ratio = 1.5f, occlusion_direct_ratio = 1;
    int32_t exclusion = 0;
    float exclusion_lf_ratio = 1;
    int32_t outside_volume_hf = 0;
    float doppler = 1, rolloff = 0, room_rolloff = 0, air_absorption = 1;
    uint32_t flags = 7; // 1 direct HF, 2 room and 4 room HF follow from the distance
};
static_assert(sizeof(Eax_source) == 72);

// Two gains around a one-pole split: what a wall or distance leaves of low and high sound.
struct Shelf
{
    float low = 1, high = 1, state = 0;
    float low_step = 0, high_step = 0;
    // Reaches the new gains over `frames`, free of clicks; 0 takes them at once.
    void aim(float new_low, float new_high, int frames)
    {
        low_step = frames ? (new_low - low) / frames : 0;
        high_step = frames ? (new_high - high) / frames : 0;
        if (!frames)
        {
            low = new_low;
            high = new_high;
            state = 0;
        }
    }
    float run(float in, float split)
    {
        low += low_step;
        high += high_step;
        state += split * (in - state);
        return state * low + (in - state) * high;
    }
};

float split_of(float frequency, int rate);

class Reverb
{
public:
    explicit Reverb(int output_rate);
    void set(const Eax_room& room);
    // Adds the room's answer to `in`, one channel, to the stereo frames in `out`.
    void run(const float* in, float* out, int frames);

private:
    static constexpr int line_count = 8;
    struct Line
    {
        std::vector<float> samples;
        uint32_t length = 1, at = 0;
        float gain_low = 0, gain_middle = 0, gain_high = 0, low = 0, high = 0;
    };
    struct Smear // an all-pass filter
    {
        std::vector<float> samples;
        uint32_t at = 0;
    };

    int rate;
    std::vector<float> delay;
    uint32_t delay_at = 0;
    uint32_t early_taps[8] = {}, late_tap = 0;
    float early_gain = 0, late_gain = 0, early_now = 0, late_now = 0;
    float split = 0.3f, line_split_low = 0, line_split_high = 0, smear_gain = 0;
    Shelf input;
    Smear smears[4];
    Line lines[line_count];
};
