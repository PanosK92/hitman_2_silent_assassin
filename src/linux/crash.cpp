#include "game.h"
#include "recompilation_launcher.h"
#include "release.h"
#include <SDL3/SDL.h>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hitman
{
namespace
{
std::atomic<const char*> stage = "Starting";
std::atomic<bool> dialog = true, reporting = false;
char folder[4096], report[4200];

void put(int file, const char* text)
{
    const size_t size = std::strlen(text);
    [[maybe_unused]] const ssize_t a = ::write(file, text, size);
    if (file != STDERR_FILENO)
    {
        [[maybe_unused]] const ssize_t b = ::write(STDERR_FILENO, text, size);
    }
}

// Runs on the failing thread: no guest memory access, locks or allocation before the file is written.
bool write_report(const char* reason, const char* detail)
{
    if (reporting.exchange(true))
        return false;
    ::mkdir(folder, 0755);
    std::snprintf(report, sizeof(report), "%s/crash_%lld_%d.txt", folder, static_cast<long long>(std::time(nullptr)), static_cast<int>(::getpid()));
    const int opened = ::open(report, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644), file = opened < 0 ? STDERR_FILENO : opened;
    char text[1024];
    std::snprintf(text, sizeof(text), "Hitman 2: Silent Assassin v%s for Linux\nReason: %s\nStage: %s\n", HM2_VERSION, reason, stage.load());
    put(file, text);
    put(file, detail);
    if (game)
    {
        const auto& c = current_cpu();
        std::snprintf(text, sizeof(text),
            "Guest block: 0x%08x  Last native: 0x%08x (%.120s)\n"
            "EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESP=%08x EBP=%08x ESI=%08x EDI=%08x\n",
            c.eip, game->last_native_pc, game->last_native_name ? game->last_native_name : "",
            c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7]);
        put(file, text);
    }
    put(file, "\nCall stack:\n");
    void* frames[64];
    const int count = ::backtrace(frames, 64);
    ::backtrace_symbols_fd(frames, count, file);
    if (opened >= 0)
        ::close(opened);
    std::fprintf(stderr, "Crash report: %s\n", opened < 0 ? "could not be saved" : report);
    if (dialog)
    {
        const std::string message = std::string("The game stopped: ") + reason + (opened < 0 ? "" : std::string("\n\nA report was saved to:\n") + report) +
            "\n\nPlease attach it to an issue at github.com/PanosK92/hitman_2_silent_assassin/issues";
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Hitman 2: Silent Assassin", message.c_str(), nullptr);
    }
    reporting = false;
    return opened >= 0;
}

void on_signal(int number, siginfo_t* info, void*)
{
    const char* name = number == SIGSEGV ? "invalid memory access" : number == SIGABRT ? "aborted" : number == SIGFPE ? "arithmetic error" : number == SIGILL ? "invalid instruction" : "bus error";
    char detail[96];
    std::snprintf(detail, sizeof(detail), "Address: %p  Code: %d\n", info ? info->si_addr : nullptr, info ? info->si_code : 0);
    write_report(name, detail);
    ::_exit(128 + number);
}
}

void install_crash_report()
{
    std::snprintf(folder, sizeof(folder), "%s", (recompilation_launcher::executable().parent_path() / "crashdumps").c_str());
    // The first backtrace loads a library; do that now rather than inside a broken program.
    void* frame[1];
    ::backtrace(frame, 1);
    // A guest stack overflow leaves no room, so the handler brings its own stack.
    static char stack[256 * 1024];
    stack_t alternative{};
    alternative.ss_sp = stack;
    alternative.ss_size = sizeof(stack);
    ::sigaltstack(&alternative, nullptr);
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    ::sigemptyset(&action.sa_mask);
    for (const int number : {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGBUS})
        ::sigaction(number, &action, nullptr);
    // A window or pipe that goes away is an error to handle, not a reason to end.
    ::signal(SIGPIPE, SIG_IGN);
    std::set_terminate([]
    {
        std::string text = "No exception\n";
        try
        {
            if (const auto problem = std::current_exception())
                std::rethrow_exception(problem);
        }
        catch (const std::exception& problem)
        {
            text = std::string(problem.what()) + "\n";
        }
        catch (...)
        {
            text = "Unknown exception\n";
        }
        write_report("unhandled error", text.c_str());
        ::_exit(3);
    });
}

void set_crash_dialog_enabled(bool enabled)
{
    dialog = enabled;
}

void write_crash_report(const std::string& text)
{
    write_report("the game reported an error", text.c_str());
}

void crash_context(const char* message)
{
    stage = message;
}

void set_crash_d3d12_device(void*)
{
}

void enable_d3d12_dred()
{
}

bool verify_crash_report()
{
    dialog = false;
    return write_report("diagnostic test", "Crash reporter diagnostic test. No crash occurred.\n");
}
}
