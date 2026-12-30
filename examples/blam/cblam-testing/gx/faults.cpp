/* Logs where exceptions are thrown and where the CPU faults, with the way
 * there. Linked with --wrap=__cxa_throw */
#include "gx/faults.h"

#include <cxxabi.h>
#include <typeinfo>

#include <fmt/format.h>
#include <malloc.h>

#include <ogc/system.h>
#include <tuxedo/ppc/context.h>
#include <tuxedo/ppc/exception.h>

/* Each frame starts with the caller's, whose second word is where to return */
static void log_callers(unsigned frame)
{
    for(int i = 0; i < 16 && frame - 0x80000000u < 0x01800000u && !(frame & 3); i++)
    {
        auto const* words = reinterpret_cast<unsigned const*>(frame);
        SYS_Report(" %08x", words[1]);
        frame = words[0];
    }
    SYS_Report("\n");
}

extern "C" {

[[noreturn]] void __real___cxa_throw(void* object, std::type_info* type, void (*destroy)(void*));

[[noreturn]] void __wrap___cxa_throw(void* object, std::type_info* type, void (*destroy)(void*))
{
    SYS_Report("throw %s, %u KiB free, from", type->name(), gx::free_memory() / 1024);
    log_callers(reinterpret_cast<unsigned>(__builtin_frame_address(0)));
    __real___cxa_throw(object, type, destroy);
}
}

static PPCExcptPanicFn g_panic;

static void log_fault(unsigned id, PPCContext* ctx)
{
    unsigned address = 0;
    __asm__("mfdar %0" : "=r"(address));
    SYS_Report("CPU fault %u, data at %x, from %08x %08x", id, address, ctx->pc, ctx->lr);
    log_callers(ctx->gpr[1]);
    g_panic(id, ctx);
}

namespace gx {

unsigned free_memory()
{
    return SYS_GetArena1Size() + mallinfo().fordblks;
}

void report_memory(char const* what)
{
    fmt::print("memory after {}: {} KiB used, {} KiB free\n", what, mallinfo().uordblks / 1024, free_memory() / 1024);
}

void log_faults()
{
    g_panic            = PPCExcptCurPanicFn;
    PPCExcptCurPanicFn = log_fault;
}

} // namespace gx
