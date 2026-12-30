#pragma once
#include "game.h"

// Structured exceptions (RaiseException, RtlUnwind), which carry the game's C++ throw and catch. Handlers run as
// ordinary guest code between native steps, never inside a nested native call: a catch block does not return to the
// throw, so a nested call would never end.
void seh_register();
