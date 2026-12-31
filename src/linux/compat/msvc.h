#pragma once
// Included ahead of every source file: the Microsoft compiler's own words, in GCC's.
#define __forceinline inline __attribute__((always_inline))
#define __declspec(what) __attribute__((what))

// Its C library declares these in <cstdio> and <cstring>.
#include <cstdio>
FILE* _wfopen(const char* path, const wchar_t* mode);
int _stricmp(const char* a, const char* b);
