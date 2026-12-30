#include "release.h"
#include "release_identity.h"
#include "game.h"
#include <cstdio>

namespace hitman
{
inline constexpr auto k_issues_url = L"https://github.com/" RELEASE_REPO L"/issues";
inline constexpr auto k_new_issue_url = L"https://github.com/" RELEASE_REPO L"/issues/new?template=crash.yml";

// Called on the failing thread, before the reporter flushes the baseline.
// No guest memory access, locks or dynamic allocation on this path.
static void guest_context(char* text, size_t capacity)
{
    if (!game)
    {
        std::snprintf(text, capacity, "Guest not running.\n");
        return;
    }
    const auto& c = current_cpu();
    std::snprintf(text, capacity,
        "Guest block: 0x%08x  Last native: 0x%08x (%.120s)\n"
        "EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESP=%08x EBP=%08x ESI=%08x EDI=%08x\n",
        c.eip, game->last_native_pc, game->last_native_name ? game->last_native_name : "",
        c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7]);
}
}

#define RELEASE_GUEST_CONTEXT guest_context
#include "release/crash.inl"

bool hitman::verify_crash_report()
{
    set_crash_dialog_enabled(false);
    return submit_report(nullptr, "Crash reporter diagnostic test. No crash occurred.\n");
}
