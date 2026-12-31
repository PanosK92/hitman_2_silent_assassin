#pragma once
#include <cstdint>

struct Video_memory
{
    uint64_t Budget = 0, CurrentUsage = 0;
};

// What the driver lets this program use of the named GPU's own memory. False when it does not say.
bool video_memory(const char* device_name, Video_memory& memory);
