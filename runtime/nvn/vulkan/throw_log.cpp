// A C++ exception nobody catches ends the process as "no function at 0 (get_terminate)" (LASRecompAndroid #21): a crash that names
// nothing. This terminate handler logs "[throw]" with the exception's type, its what() and the stack as it stands - terminate runs at
// the throw when no handler exists, so the frames still show the throwing function - then aborts as before. (Lives with the other C++
// of the backend only so that every build already compiles it.) LARECOMP_NO_THROW_LOG=1: not installed.
#include <cxxabi.h>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <typeinfo>

extern "C" void plat_print_backtrace(void);

static void throw_terminate(void) {
    const char *type = "?";
    char *dem = nullptr;
    std::type_info *ti = abi::__cxa_current_exception_type();
    if (ti) {
        int st = 0;
        dem = abi::__cxa_demangle(ti->name(), nullptr, nullptr, &st);
        type = dem && !st ? dem : ti->name();
    }
    char what[256] = "";
    try {
        if (ti) throw;
    } catch (const std::exception &e) {
        snprintf(what, sizeof what, "%s", e.what());
    } catch (...) {
    }
    fprintf(stderr, "[throw] uncaught C++ exception, type %s%s%s%s - the stack, newest first:\n", type, *what ? ", what(): \"" : "", what,
            *what ? "\"" : "");
    fflush(stderr);
    plat_print_backtrace();
    fflush(stderr);
    std::abort();
}

static struct ThrowLogInstall {
    ThrowLogInstall() {
        if (!getenv("LARECOMP_NO_THROW_LOG")) std::set_terminate(throw_terminate);
    }
} g_throw_log_install;
