#pragma once

// The files of the .rc scripts, by name or by number. tools/embed_resources.py writes the list, which ends with an empty entry.
struct Embedded_file
{
    const char* name;
    int id;
    const unsigned char* data;
    const unsigned char* end;
};
extern const Embedded_file embedded_files[];
