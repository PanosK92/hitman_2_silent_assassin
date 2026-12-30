#include "audio.h"
#include "imports.h"
#include "memory.h"
#include "reverb.h"
#include "x86_ops.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// DirectSound 8 as the game uses it (ZSynthDS, 0x005f2850): buffers in guest memory that it locks and fills, 3D
// buffers placed in the world and one listener. The mixer reads them on the audio thread, resamples to the output
// rate and moves each play position. Each 3D buffer also has the property set of EAX 3.0, through which the game describes
// the room and what stands between a sound and the listener; reverb.cpp is the room.
namespace
{
constexpr int output_rate = 44100;
constexpr uint32_t dserr_invalidparam = 0x80070057u;
constexpr uint32_t dsbcaps_primary = 0x1, dsbcaps_control_3d = 0x10, dsbcaps_mute_at_maximum = 0x20000;

struct Vector
{
    float x = 0, y = 0, z = 0;
};

float dot(const Vector& a, const Vector& b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vector operator-(const Vector& a, const Vector& b)
{
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

// The fields of DS3DBUFFER after its size, in its order.
struct Placement
{
    Vector position, velocity;
    uint32_t inside_angle = 360, outside_angle = 360;
    Vector cone_direction = {0, 0, 1};
    int32_t outside_volume = 0;
    float minimum = 1, maximum = 1e9f;
    uint32_t mode = 0; // 0 in the world, 1 relative to the listener, 2 not placed
};
static_assert(sizeof(Placement) == 60);

// The fields of DS3DLISTENER after its size, in its order.
struct Ears
{
    Vector position, velocity, front = {0, 0, 1}, top = {0, 1, 0};
    float metres_per_unit = 1, rolloff = 1, doppler = 1;
};
static_assert(sizeof(Ears) == 60);

struct Sound_data
{
    uint32_t memory = 0;
    uint32_t bytes = 0;
};

struct Buffer : Com_object
{
    std::shared_ptr<Sound_data> data; // shared by duplicates; none for the primary buffer
    uint32_t flags = 0;
    int channels = 2;
    int bits = 16;
    uint32_t rate = 22050;
    uint32_t original_rate = 22050;
    uint32_t block = 4;
    int volume = 0;
    int pan = 0;
    bool playing = false;
    bool looping = false;
    double position = 0; // in sample frames
    Placement placement, deferred_placement;
    uint32_t guest_3d = 0, guest_properties = 0;
    Eax_source eax;
    Shelf direct_shelf, room_shelf;
    float gain[2] = {-1, -1}; // what the last block ended with; negative before the first
    void destroyed() override;
};

struct Direct_sound : Com_object
{
};

std::mutex mix_lock;
std::vector<Buffer*> buffers;
Ears ears, deferred_ears;
uint32_t vtable_sound = 0, vtable_buffer = 0, vtable_buffer_3d = 0, vtable_listener = 0, vtable_properties = 0;
Eax_room room;
Reverb reverb(output_rate);
bool room_used = false; // the game has described a room
Direct_sound* direct_sound = nullptr;

SDL_AudioStream* stream = nullptr;
std::atomic<bool> muted = false, running = false;
std::thread clock_thread;
std::FILE* recording = nullptr;

void Buffer::destroyed()
{
    std::lock_guard<std::mutex> hold(mix_lock);
    playing = false;
    buffers.erase(std::remove(buffers.begin(), buffers.end(), this), buffers.end());
    if (data && data.use_count() == 1)
        heap_free(data->memory);
    data.reset();
}

float gain_of(int hundredths_db)
{
    return hundredths_db <= -10000 ? 0.0f : std::pow(10.0f, hundredths_db / 2000.0f);
}

float sample_at(const Buffer* b, const uint8_t* memory, uint32_t frame, int channel)
{
    const uint32_t offset = frame * b->block + (uint32_t)(channel * b->bits / 8);
    if (b->bits == 16)
        return (int16_t)(memory[offset] | (memory[offset + 1] << 8)) / 32768.0f;
    return ((int)memory[offset] - 128) / 128.0f;
}

bool placed(const Buffer* b)
{
    return (b->flags & dsbcaps_control_3d) && b->placement.mode != 2;
}

// What EAX leaves of a buffer on its way to the listener and into the room, for low and high sound. Returns the level of the
// second, which does not fall with the distance as the first does but by how much of the echo is gone by then.
float shape(Buffer* b, int frames)
{
    const Eax_source& eax = b->eax;
    const Placement& at = b->placement;
    const Vector away = at.mode == 1 ? at.position : at.position - ears.position;
    const float beyond = std::max(std::min(std::sqrt(dot(away, away)), std::max(at.maximum, at.minimum)) - at.minimum, 0.0f);
    const float metres = beyond * ears.metres_per_unit;
    const float air = eax.flags & 1 ? room.air_absorption_hf * eax.air_absorption * metres : 0;
    const float occluded = eax.occlusion * eax.occlusion_direct_ratio;
    const float direct_low = gain_of((int)(eax.direct + eax.obstruction * eax.obstruction_lf_ratio + occluded * eax.occlusion_lf_ratio));
    const float direct_high = gain_of((int)(eax.direct + eax.direct_hf + eax.obstruction + occluded + air));
    const float occluded_room = eax.occlusion * eax.occlusion_room_ratio;
    const float room_low = gain_of((int)(eax.room + occluded_room * eax.occlusion_lf_ratio + eax.exclusion * eax.exclusion_lf_ratio));
    const float room_high = gain_of((int)(eax.room + eax.room_hf + occluded_room + eax.exclusion + (eax.flags & 4 ? air : 0)));
    b->direct_shelf.aim(direct_low, direct_high, frames);
    b->room_shelf.aim(room_low, room_high, frames);
    float level = gain_of(b->volume);
    const float rolloff = room.room_rolloff + eax.room_rolloff;
    if (rolloff > 0 && at.minimum > 0)
        level *= at.minimum / (at.minimum + rolloff * beyond);
    if (eax.flags & 2)
        level *= std::pow(10.0f, -3 * metres / (340 * std::max(room.decay_time, 0.1f)));
    return level;
}

// The gain on each side and the pitch of a buffer where it stands.
void place(const Buffer* b, float* gain, double& pitch)
{
    const float volume = gain_of(b->volume);
    gain[0] = volume * (b->pan > 0 ? gain_of(-b->pan) : 1.0f);
    gain[1] = volume * (b->pan < 0 ? gain_of(b->pan) : 1.0f);
    pitch = 1;
    const Placement& at = b->placement;
    if (!(b->flags & dsbcaps_control_3d) || at.mode == 2)
        return;
    const bool relative = at.mode == 1;
    const Vector away = relative ? at.position : at.position - ears.position;
    const Vector front = relative ? Vector{0, 0, 1} : ears.front, top = relative ? Vector{0, 1, 0} : ears.top;
    const float distance = std::sqrt(dot(away, away));
    float level = volume;
    if (distance > at.minimum)
    {
        if (distance >= at.maximum && (b->flags & dsbcaps_mute_at_maximum))
            level = 0;
        else
            level *= at.minimum / (at.minimum + (ears.rolloff + (room_used ? b->eax.rolloff : 0)) * (std::min(distance, std::max(at.maximum, at.minimum)) - at.minimum));
    }
    if (at.outside_angle < 360 || at.inside_angle < 360)
    {
        const float length = std::sqrt(dot(at.cone_direction, at.cone_direction)) * distance;
        const float angle = length > 0 ? std::acos(std::clamp(-dot(away, at.cone_direction) / length, -1.0f, 1.0f)) * 360 / 3.14159265f : 0;
        const float span = (float)at.outside_angle - (float)at.inside_angle;
        const float outside = std::clamp(span > 0 ? (angle - at.inside_angle) / span : angle > at.inside_angle ? 1.0f : 0.0f, 0.0f, 1.0f);
        level *= gain_of((int)(at.outside_volume * outside));
    }
    // Left-handed world: right is top x front.
    const Vector right = {top.y * front.z - top.z * front.y, top.z * front.x - top.x * front.z, top.x * front.y - top.y * front.x};
    const float length = std::sqrt(dot(right, right)) * distance;
    const float side = length > 0 ? std::clamp(dot(away, right) / length, -1.0f, 1.0f) : 0;
    gain[0] = level * std::sqrt((1 - side) / 2);
    gain[1] = level * std::sqrt((1 + side) / 2);
    const float doppler = ears.doppler * (room_used ? b->eax.doppler : 1);
    if (distance > 0 && doppler > 0)
    {
        const float scale = doppler * ears.metres_per_unit / distance;
        const float listener = relative ? 0 : dot(ears.velocity, away) * scale, source = dot(at.velocity, away) * scale;
        pitch = std::clamp((340.0 + listener) / std::max(340.0 + source, 1.0), 0.25, 4.0);
    }
}

// Mixes `frames` stereo frames of every playing buffer into `out`, or only moves the positions when it is null.
void mix(float* out, int frames)
{
    if (out)
        std::fill(out, out + frames * 2, 0.0f);
    std::lock_guard<std::mutex> hold(mix_lock);
    std::vector<float> sent(out && room_used ? frames : 0);
    const float split = split_of(room.hf_reference / 2, output_rate);
    for (Buffer* b : buffers)
    {
        if (!b->playing || !b->data)
            continue;
        const uint32_t total = b->data->bytes / b->block;
        if (!total)
            continue;
        float gain[2];
        double pitch;
        place(b, gain, pitch);
        const double step = b->rate * pitch / output_rate;
        // A changed gain is reached over the block, which keeps moving sounds free of clicks.
        const bool fresh = b->gain[0] < 0;
        float now[2], change[2];
        for (int side = 0; side < 2; ++side)
        {
            now[side] = b->gain[side] < 0 ? gain[side] : b->gain[side];
            change[side] = (gain[side] - now[side]) / frames;
            b->gain[side] = gain[side];
        }
        const bool in_room = !sent.empty() && placed(b);
        const float send = in_room ? shape(b, fresh ? 0 : frames) : 0;
        const uint8_t* memory = game->c.host(b->data->memory);
        double position = b->position;
        for (int i = 0; i < frames; ++i)
        {
            if (position >= total)
            {
                if (!b->looping)
                {
                    b->playing = false;
                    position = 0;
                    break;
                }
                position = std::fmod(position, (double)total);
            }
            if (out)
            {
                const uint32_t f0 = (uint32_t)position;
                const uint32_t f1 = f0 + 1 < total ? f0 + 1 : (b->looping ? 0 : f0);
                const float t = (float)(position - f0);
                float left = sample_at(b, memory, f0, 0) * (1 - t) + sample_at(b, memory, f1, 0) * t;
                if (in_room) // a 3D buffer has one channel
                {
                    sent[i] += b->room_shelf.run(left, split) * send;
                    left = b->direct_shelf.run(left, split);
                }
                const float right = b->channels == 2 ? sample_at(b, memory, f0, 1) * (1 - t) + sample_at(b, memory, f1, 1) * t : left;
                out[2 * i] += left * now[0];
                out[2 * i + 1] += right * now[1];
                now[0] += change[0];
                now[1] += change[1];
            }
            position += step;
        }
        b->position = position;
    }
    if (!sent.empty())
        reverb.run(sent.data(), out, frames);
    if (out)
    {
        for (int i = 0; i < frames * 2; ++i)
            out[i] = std::clamp(out[i], -1.0f, 1.0f);
    }
}

void SDLCALL feed(void*, SDL_AudioStream* s, int additional, int)
{
    const int frames = additional / 8;
    if (frames <= 0)
        return;
    std::vector<float> samples((size_t)frames * 2);
    mix(samples.data(), frames);
    if (recording)
    {
        std::fwrite(samples.data(), 8, frames, recording);
        std::fflush(recording);
    }
    if (muted)
        std::fill(samples.begin(), samples.end(), 0.0f);
    SDL_PutAudioStreamData(s, samples.data(), frames * 8);
}

void run_clock()
{
    uint64_t last = SDL_GetTicksNS();
    double carried = 0;
    while (running)
    {
        SDL_Delay(5);
        const uint64_t now = SDL_GetTicksNS();
        carried += (now - last) * (double)output_rate / 1e9;
        last = now;
        const int frames = (int)carried;
        carried -= frames;
        if (frames)
            mix(nullptr, frames);
    }
}

uint32_t ok_1(Cpu& c)
{
    return ret_stdcall(c, S_OK, 1);
}

uint32_t ok_2(Cpu& c)
{
    return ret_stdcall(c, S_OK, 2);
}

// IDirectSound8

void add_buffer(Buffer* b)
{
    com_wrap(b, vtable_buffer);
    std::lock_guard<std::mutex> hold(mix_lock);
    buffers.push_back(b);
}

uint32_t create_sound_buffer(Cpu& c)
{
    const uint32_t desc = arg(c, 1);
    Buffer* b = new Buffer;
    b->flags = c.rd32(desc + 4);
    if (!(b->flags & dsbcaps_primary))
    {
        const uint32_t format = c.rd32(desc + 16);
        if (!format)
            fatal("CreateSoundBuffer without a format");
        if (c.rd16(format) != 1)
            fatal("Sound buffers in format %u have no native implementation yet", c.rd16(format));
        b->channels = c.rd16(format + 2);
        b->rate = b->original_rate = c.rd32(format + 4);
        b->block = c.rd16(format + 12);
        b->bits = c.rd16(format + 14);
        if ((b->bits != 8 && b->bits != 16) || b->channels < 1 || b->channels > 2 || b->block != (uint32_t)(b->channels * b->bits / 8))
            fatal("Sound buffer with %d channels of %d bits in blocks of %u", b->channels, b->bits, b->block);
        if ((b->flags & dsbcaps_control_3d) && b->channels != 1)
        {
            log_line("CreateSoundBuffer: a 3D buffer has to be mono");
            delete b;
            return ret_stdcall(c, dserr_invalidparam, 4);
        }
        b->data = std::make_shared<Sound_data>();
        b->data->bytes = c.rd32(desc + 8);
        b->data->memory = heap_alloc(b->data->bytes + 16, true);
        if (b->bits == 8)
            std::memset(c.host(b->data->memory), 0x80, b->data->bytes);
    }
    add_buffer(b);
    c.wr32(arg(c, 2), b->guest);
    return ret_stdcall(c, S_OK, 4);
}

uint32_t duplicate_sound_buffer(Cpu& c)
{
    const Buffer* from = dynamic_cast<Buffer*>(com_lookup(arg(c, 1)));
    if (!from || !from->data)
        return ret_stdcall(c, dserr_invalidparam, 3);
    Buffer* b = new Buffer;
    b->data = from->data;
    b->flags = from->flags;
    b->channels = from->channels;
    b->bits = from->bits;
    b->rate = from->rate;
    b->original_rate = from->original_rate;
    b->block = from->block;
    b->volume = from->volume;
    b->pan = from->pan;
    b->placement = b->deferred_placement = from->placement;
    b->eax = from->eax;
    add_buffer(b);
    c.wr32(arg(c, 2), b->guest);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t sound_get_caps(Cpu& c)
{
    const uint32_t caps = arg(c, 1);
    std::memset(c.host(caps + 4), 0, c.rd32(caps) - 4);
    c.wr32(caps + 4, 0xf5f); // mono, stereo, 8 and 16 bit, primary and secondary, any rate; no buffers in hardware
    c.wr32(caps + 8, 100);
    c.wr32(caps + 12, 100000);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t sound_set_cooperative_level(Cpu& c)
{
    return ret_stdcall(c, S_OK, 3);
}

// IDirectSoundBuffer

uint32_t buffer_query_interface(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    const Guid iid = guest_guid(arg(c, 1));
    if (iid.data1 == 0x279afa86u && (b->flags & dsbcaps_control_3d) && b->data) // IID_IDirectSound3DBuffer
    {
        if (!b->guest_3d)
            b->guest_3d = com_wrap_interface(b, vtable_buffer_3d);
    }
    else if (iid.data1 == 0x279afa84u && (b->flags & dsbcaps_control_3d) && !b->data) // IID_IDirectSound3DListener
    {
        if (!b->guest_3d)
            b->guest_3d = com_wrap_interface(b, vtable_listener);
    }
    else if (iid.data1 == 0x31efac30u && (b->flags & dsbcaps_control_3d)) // IID_IKsPropertySet, the way to EAX
    {
        if (!b->guest_properties)
            b->guest_properties = com_wrap_interface(b, vtable_properties);
        ++b->references;
        c.wr32(arg(c, 2), b->guest_properties);
        return ret_stdcall(c, S_OK, 3);
    }
    else
        fatal("IDirectSoundBuffer::QueryInterface for %s has no native implementation yet", guid_text(iid).c_str());
    ++b->references;
    c.wr32(arg(c, 2), b->guest_3d);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t buffer_get_caps(Cpu& c)
{
    const Buffer* b = com_this<Buffer>(c);
    const uint32_t caps = arg(c, 1);
    c.wr32(caps + 4, b->flags | 0x8); // located in software
    c.wr32(caps + 8, b->data ? b->data->bytes : 0);
    c.wr32(caps + 12, 0);
    c.wr32(caps + 16, 0);
    return ret_stdcall(c, S_OK, 2);
}

// The play position in bytes, and how far ahead of it the game may write.
uint32_t play_byte(const Buffer* b)
{
    return (uint32_t)b->position % std::max(b->data->bytes / b->block, 1u) * b->block;
}

uint32_t write_byte(const Buffer* b)
{
    return b->playing ? (play_byte(b) + b->rate * 15 / 1000 * b->block) % b->data->bytes : play_byte(b);
}

uint32_t buffer_get_current_position(Cpu& c)
{
    const Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    if (arg(c, 1))
        c.wr32(arg(c, 1), b->data ? play_byte(b) : 0);
    if (arg(c, 2))
        c.wr32(arg(c, 2), b->data ? write_byte(b) : 0);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t buffer_get_volume(Cpu& c)
{
    c.wr32(arg(c, 1), (uint32_t)com_this<Buffer>(c)->volume);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_get_pan(Cpu& c)
{
    c.wr32(arg(c, 1), (uint32_t)com_this<Buffer>(c)->pan);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_get_frequency(Cpu& c)
{
    c.wr32(arg(c, 1), com_this<Buffer>(c)->rate);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_get_status(Cpu& c)
{
    const Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    c.wr32(arg(c, 1), (b->playing ? 1u : 0u) | (b->playing && b->looping ? 4u : 0u));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_lock(Cpu& c)
{
    const Buffer* b = com_this<Buffer>(c);
    if (!b->data)
        fatal("Locking the primary sound buffer has no native implementation yet");
    const uint32_t size = b->data->bytes, flags = arg(c, 7);
    uint32_t offset = arg(c, 1), bytes = arg(c, 2);
    if (flags & 0x1) // DSBLOCK_FROMWRITECURSOR
    {
        std::lock_guard<std::mutex> hold(mix_lock);
        offset = write_byte(b);
    }
    if (flags & 0x2) // DSBLOCK_ENTIREBUFFER
        bytes = size;
    if (offset >= size || bytes > size)
        return ret_stdcall(c, dserr_invalidparam, 8);
    const uint32_t first = std::min(bytes, size - offset);
    c.wr32(arg(c, 3), b->data->memory + offset);
    c.wr32(arg(c, 4), first);
    if (arg(c, 5))
        c.wr32(arg(c, 5), bytes > first ? b->data->memory : 0);
    if (arg(c, 6))
        c.wr32(arg(c, 6), bytes - first);
    return ret_stdcall(c, S_OK, 8);
}

uint32_t buffer_unlock(Cpu& c)
{
    return ret_stdcall(c, S_OK, 5);
}

uint32_t buffer_play(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    if (!b->playing)
        b->gain[0] = b->gain[1] = -1;
    b->playing = true;
    b->looping = (arg(c, 3) & 1) != 0;
    return ret_stdcall(c, S_OK, 4);
}

uint32_t buffer_stop(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    b->playing = false;
    return ret_stdcall(c, S_OK, 1);
}

uint32_t buffer_set_current_position(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    b->position = (double)(arg(c, 1) / b->block);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_set_format(Cpu& c)
{
    // The primary buffer's format is the device's; the mixer has its own.
    if (com_this<Buffer>(c)->data)
        fatal("SetFormat on a secondary sound buffer");
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_set_volume(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    b->volume = std::clamp((int)arg(c, 1), -10000, 0);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_set_pan(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    b->pan = std::clamp((int)arg(c, 1), -10000, 10000);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_set_frequency(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    b->rate = arg(c, 1) ? arg(c, 1) : b->original_rate;
    return ret_stdcall(c, S_OK, 2);
}

// IDirectSound3DBuffer and IDirectSound3DListener. Deferred settings wait for CommitDeferredSettings.

uint32_t buffer_3d_get_all_parameters(Cpu& c)
{
    const Buffer* b = com_this<Buffer>(c);
    std::memcpy(c.host(arg(c, 1) + 4), &b->placement, sizeof(Placement));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t buffer_3d_set_all_parameters(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    std::lock_guard<std::mutex> hold(mix_lock);
    std::memcpy(&b->deferred_placement, c.host(arg(c, 1) + 4), sizeof(Placement));
    if (!arg(c, 2))
        b->placement = b->deferred_placement;
    return ret_stdcall(c, S_OK, 3);
}

uint32_t listener_get_all_parameters(Cpu& c)
{
    std::memcpy(c.host(arg(c, 1) + 4), &ears, sizeof(Ears));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t listener_set_all_parameters(Cpu& c)
{
    std::lock_guard<std::mutex> hold(mix_lock);
    std::memcpy(&deferred_ears, c.host(arg(c, 1) + 4), sizeof(Ears));
    if (!arg(c, 2))
        ears = deferred_ears;
    return ret_stdcall(c, S_OK, 3);
}

uint32_t listener_commit(Cpu& c)
{
    std::lock_guard<std::mutex> hold(mix_lock);
    ears = deferred_ears;
    for (Buffer* b : buffers)
        b->placement = b->deferred_placement;
    return ret_stdcall(c, S_OK, 1);
}

// IKsPropertySet with EAX 3.0's listener and buffer properties, as the game uses them (0x005fa860-0x005faef8): all of them
// at once, a room's level and its size. Bit 31 of a property asks to wait for the next commit; ours takes them at once.

constexpr uint32_t eax_listener = 0xa8fa6882u, eax_buffer = 0xa8fa6881u;
constexpr uint32_t set_unsupported = 0x80070492u; // E_PROP_ID_UNSUPPORTED

// The value a property names, or null for one we do not have.
void* eax_value(Buffer* b, const Guid& set, uint32_t property, uint32_t& bytes)
{
    property &= 0x7fffffffu;
    if (set.data1 == eax_buffer && property == 1)
    {
        bytes = sizeof(Eax_source);
        return &b->eax;
    }
    if (set.data1 != eax_listener)
        return nullptr;
    bytes = property == 1 ? (uint32_t)sizeof(Eax_room) : 4;
    switch (property)
    {
    case 1: return &room;
    case 3: return &room.size;
    case 5: return &room.room;
    default: return nullptr;
    }
}

uint32_t properties_get(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    uint32_t bytes = 0;
    const void* value = eax_value(b, guest_guid(arg(c, 1)), arg(c, 2), bytes);
    if (!value || arg(c, 6) < bytes)
        return ret_stdcall(c, set_unsupported, 8);
    std::memcpy(c.host(arg(c, 5)), value, bytes);
    if (arg(c, 7))
        c.wr32(arg(c, 7), bytes);
    return ret_stdcall(c, S_OK, 8);
}

uint32_t properties_set(Cpu& c)
{
    Buffer* b = com_this<Buffer>(c);
    const Guid set = guest_guid(arg(c, 1));
    if ((arg(c, 2) & 0x7fffffffu) == 0) // only commits
        return ret_stdcall(c, S_OK, 7);
    uint32_t bytes = 0;
    std::unique_lock<std::mutex> hold(mix_lock);
    if (set.data1 == eax_listener && (arg(c, 2) & 0x7fffffffu) == 2 && arg(c, 6) >= 4 && c.rd32(arg(c, 5)) == 0)
    {
        // Environment 0, the generic room; the game describes every other one in full.
        room = Eax_room{};
        room.room = -1000;
        reverb.set(room);
        return ret_stdcall(c, S_OK, 7);
    }
    void* value = eax_value(b, set, arg(c, 2), bytes);
    if (!value || arg(c, 6) < bytes)
    {
        hold.unlock();
        log_line("EAX property %u of %s, %u bytes, first %08X: reported as unsupported", arg(c, 2) & 0x7fffffffu, guid_text(set).c_str(), arg(c, 6), arg(c, 6) >= 4 ? c.rd32(arg(c, 5)) : 0);
        return ret_stdcall(c, set_unsupported, 7);
    }
    const Eax_room before = room;
    if (set.data1 == eax_buffer)
    {
        std::memcpy(value, c.host(arg(c, 5)), bytes);
        return ret_stdcall(c, S_OK, 7);
    }
    std::memcpy(value, c.host(arg(c, 5)), bytes);
    if (set.data1 == eax_listener && (!room_used || std::memcmp(&before, &room, sizeof(room)) != 0))
    {
        room_used = true;
        reverb.set(room);
        if (before.environment != room.environment || before.decay_time != room.decay_time)
        {
            const Eax_room after = room;
            hold.unlock(); // A log flush must never hold up the audio callback.
            log_line("EAX room %u: size %.1f m, level %d, decay %.2f s, reflections %d, reverb %d, echo %.2f, modulation %.2f", after.environment, after.size, after.room, after.decay_time, after.reflections, after.reverb, after.echo_depth, after.modulation_depth);
        }
    }
    return ret_stdcall(c, S_OK, 7);
}

uint32_t properties_query_support(Cpu& c)
{
    uint32_t bytes = 0;
    if (!eax_value(com_this<Buffer>(c), guest_guid(arg(c, 1)), arg(c, 2), bytes))
        return ret_stdcall(c, set_unsupported, 4);
    c.wr32(arg(c, 3), 3); // can be read and set
    return ret_stdcall(c, S_OK, 4);
}

// DSOUND.dll and EAX.DLL

uint32_t DirectSoundEnumerateA(Cpu& c)
{
    const uint32_t callback = arg(c, 0), context = arg(c, 1);
    static const uint32_t text = []
    {
        const char name[] = "Primary Sound Driver";
        const uint32_t at = heap_alloc(sizeof(name) + 1, true);
        std::memcpy(game->c.host(at), name, sizeof(name));
        return at;
    }();
    call_guest(callback, {0, text, text + (uint32_t)sizeof("Primary Sound Driver"), context}, true);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t EAXDirectSoundCreate8(Cpu& c)
{
    if (!direct_sound)
    {
        direct_sound = new Direct_sound;
        com_wrap(direct_sound, vtable_sound);
        log_line("Sound: %d Hz stereo, 3D buffers, EAX 3.0", output_rate);
    }
    else
        ++direct_sound->references;
    c.wr32(arg(c, 1), direct_sound->guest);
    return ret_stdcall(c, S_OK, 3);
}
}

uint32_t page_005ec000(Cpu& c, uint32_t pc);

// 0x5ec020 fills a stream buffer from two planes of decoded floats. The
// two _ftol calls per stereo frame kept the sound thread holding the guest
// lock for milliseconds. Batch the conversion between decoder calls.
uint32_t audio_stream_page(Cpu& c, uint32_t pc)
{
    if (pc != 0x5ec0da)
        return page_005ec000(c, pc);

    const uint32_t sp = c.r[4], decoder = c.r[6];
    const uint32_t written = c.rd32(sp + 0x24), bytes = c.rd32(written), size = c.rd32(sp + 0x20);
    const uint32_t first = c.rd32(decoder + 0x2d), end = c.rd32(decoder + 0x35);
    const uint32_t frames = std::min(end - first, (size - bytes) / 4);
    if (frames < 2 || bytes > size || first >= end || (size - bytes) % 4)
        return page_005ec000(c, pc);

    // Leave the final pair to the original loop. It sets up both exits
    // (more decoder input or a full output buffer) and the exact x87 state.
    const uint32_t count = frames - 1, offset = c.rd32(sp + 0x14);
    const uint32_t left = c.r[3], right = c.rd32(sp + 0x18), output = c.rd32(decoder + 0x2310);
    const double scale = c.rdf32(0x65d840);
    const uint16_t control = c.fcw;
    c.fcw |= 0xc00; // _ftol at 0x5a01ac truncates and returns the low 32 bits in EAX.
    auto sample = [&](uint32_t address)
    {
        const double value = c.fround(c.rdf32(address) * scale);
        const int32_t integer = int32_t(fpu_to_int64(c, value));
        return uint16_t(std::clamp(integer, -32768, 32767));
    };
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t src = (first + i) * 4, dst = output + (offset + i) * 4;
        c.wr16(dst, sample(left + src));
        c.wr16(dst + 2, sample(right + src));
    }
    c.fcw = control;
    c.wr32(written, bytes + count * 4);
    c.wr32(sp + 0x14, offset + count);
    c.wr32(decoder + 0x2d, first + count);
    c.r[5] = 0;
    return page_005ec000(c, 0x5ec0a2);
}

uint32_t page_0061e000(Cpu& c, uint32_t pc);

// 0x61e8eb adds a decoded Vorbis vector across the channel planes, then
// calls 0x61e5c0 again for each subsequent vector. Decode consecutive
// entries from the same codebook while they fit in a single read.
uint32_t audio_residue_page(Cpu& c, uint32_t pc)
{
    if (pc != 0x61e8eb || c.r[0] == 0xffffffffu)
        return page_0061e000(c, pc);

    const uint32_t sp = c.r[4], book = c.r[5], bits = c.rd32(sp + 0x20);
    const uint32_t channels = c.rd32(sp + 0x1c), end = c.rd32(sp + 0x18), dimension = c.rd32(book);
    const uint32_t planes = c.rd32(sp + 0x10), vectors = c.rd32(book + 0xc), tree = c.rd32(book + 0x14);
    const uint32_t width = c.rd32(tree + 8), size = c.rd32(bits + 0x10);
    if (width > 24 || !dimension || !channels)
        return page_0061e000(c, pc);
    const uint32_t mask = c.rd32(0x6a2f10 + width * 4);
    uint32_t entry = c.r[0], channel = c.r[6], frame = c.r[7];
    uint32_t offset = c.rd32(bits), bit = c.rd32(bits + 4), data = c.rd32(bits + 0xc);
    // The final vector and any short packet go through the original loop,
    // including its original end-of-stream handling.
    while (frame < end && (end - frame) * channels > channel + dimension && offset + 4 <= size)
    {
        const uint32_t word = c.rd32(data) >> bit;
        const uint32_t index = (word & mask) * 4;
        int32_t node = int32_t(c.rd32(c.rd32(tree) + index));
        uint32_t used = c.rd32(c.rd32(tree + 4) + index);
        while (node > 0 && bit + used < 32)
        {
            const uint32_t branch = (word >> used++) & 1;
            node = int32_t(c.rd32(c.rd32(tree + 0xc + branch * 4) + node * 4));
        }
        if (node > 0)
            break;
        bit += used;
        data += bit / 8;
        offset += bit / 8;
        bit %= 8;
        const uint32_t src = vectors + entry * dimension * 4;
        for (uint32_t i = 0; i < dimension; ++i)
        {
            const uint32_t dst = c.rd32(planes + channel * 4) + frame * 4;
            c.wrf32(dst, c.rdf32(src + i * 4) + c.rdf32(dst));
            if (++channel == channels)
            {
                channel = 0;
                ++frame;
            }
        }
        entry = 0u - uint32_t(node);
    }
    c.wr32(bits, offset);
    c.wr32(bits + 4, bit);
    c.wr32(bits + 0xc, data);
    c.r[0] = entry;
    c.r[6] = channel;
    c.r[7] = frame;
    return page_0061e000(c, pc);
}

void dsound_register()
{
    vtable_sound = com_vtable("IDirectSound8",
                              {"QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer", "SetCooperativeLevel", "Compact", "GetSpeakerConfig",
                               "SetSpeakerConfig", "Initialize", "VerifyCertification"},
                              {{"AddRef", com_add_ref}, {"Release", com_release}, {"CreateSoundBuffer", create_sound_buffer}, {"GetCaps", sound_get_caps},
                               {"DuplicateSoundBuffer", duplicate_sound_buffer}, {"SetCooperativeLevel", sound_set_cooperative_level}, {"SetSpeakerConfig", ok_2}});
    vtable_buffer = com_vtable("IDirectSoundBuffer",
                               {"QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat", "GetVolume", "GetPan", "GetFrequency", "GetStatus", "Initialize", "Lock",
                                "Play", "SetCurrentPosition", "SetFormat", "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock", "Restore"},
                               {{"QueryInterface", buffer_query_interface}, {"AddRef", com_add_ref}, {"Release", com_release}, {"GetCaps", buffer_get_caps},
                                {"GetCurrentPosition", buffer_get_current_position}, {"GetVolume", buffer_get_volume}, {"GetPan", buffer_get_pan}, {"GetFrequency", buffer_get_frequency},
                                {"GetStatus", buffer_get_status}, {"Lock", buffer_lock}, {"Play", buffer_play}, {"SetCurrentPosition", buffer_set_current_position},
                                {"SetFormat", buffer_set_format}, {"SetVolume", buffer_set_volume}, {"SetPan", buffer_set_pan}, {"SetFrequency", buffer_set_frequency},
                                {"Stop", buffer_stop}, {"Unlock", buffer_unlock}, {"Restore", ok_1}});
    vtable_buffer_3d = com_vtable("IDirectSound3DBuffer",
                                  {"QueryInterface", "AddRef", "Release", "GetAllParameters", "GetConeAngles", "GetConeOrientation", "GetConeOutsideVolume", "GetMaxDistance", "GetMinDistance",
                                   "GetMode", "GetPosition", "GetVelocity", "SetAllParameters", "SetConeAngles", "SetConeOrientation", "SetConeOutsideVolume", "SetMaxDistance", "SetMinDistance",
                                   "SetMode", "SetPosition", "SetVelocity"},
                                  {{"AddRef", com_add_ref}, {"Release", com_release}, {"GetAllParameters", buffer_3d_get_all_parameters}, {"SetAllParameters", buffer_3d_set_all_parameters}});
    vtable_listener = com_vtable("IDirectSound3DListener",
                                 {"QueryInterface", "AddRef", "Release", "GetAllParameters", "GetDistanceFactor", "GetDopplerFactor", "GetOrientation", "GetPosition", "GetRolloffFactor",
                                  "GetVelocity", "SetAllParameters", "SetDistanceFactor", "SetDopplerFactor", "SetOrientation", "SetPosition", "SetRolloffFactor", "SetVelocity",
                                  "CommitDeferredSettings"},
                                 {{"AddRef", com_add_ref}, {"Release", com_release}, {"GetAllParameters", listener_get_all_parameters}, {"SetAllParameters", listener_set_all_parameters},
                                  {"CommitDeferredSettings", listener_commit}});
    vtable_properties = com_vtable("IKsPropertySet", {"QueryInterface", "AddRef", "Release", "Get", "Set", "QuerySupport"},
                                   {{"AddRef", com_add_ref}, {"Release", com_release}, {"Get", properties_get}, {"Set", properties_set}, {"QuerySupport", properties_query_support}});
    static const Import_entry entries[] =
    {
        {"DSOUND.dll", "#2", DirectSoundEnumerateA},
        {"EAX.DLL", "#6", EAXDirectSoundCreate8},
    };
    import_register(entries, std::size(entries));
}

void audio_start(bool mute)
{
    muted = mute;
    // HM2_RECORD_SOUND keeps the mix, also of a muted run, as raw 44100 Hz stereo floats.
    if (SDL_getenv("HM2_RECORD_SOUND"))
        recording = _wfopen((game->cache / "sound.f32").c_str(), L"wb");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
    const SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, output_rate};
    if (SDL_InitSubSystem(SDL_INIT_AUDIO))
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, nullptr);
    if (stream)
    {
        SDL_ResumeAudioStreamDevice(stream);
        return;
    }
    log_line("No audio device (%s); sounds play silently on a clock", SDL_GetError());
    running = true;
    clock_thread = std::thread(run_clock);
}

void audio_stop()
{
    if (stream)
        SDL_DestroyAudioStream(stream);
    stream = nullptr;
    running = false;
    if (clock_thread.joinable())
        clock_thread.join();
}
