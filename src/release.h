#pragma once

#include <string>

namespace hitman
{
void begin_updates();
void end_updates();
void verify_release();

bool verify_crash_report();
void install_crash_report();
void set_crash_dialog_enabled(bool enabled);
void write_crash_report(const std::string& text);
void crash_context(const char* message);
void set_crash_d3d12_device(void* device);
void enable_d3d12_dred();
}
