/* Logs where exceptions are thrown and where the CPU faults, with the way
 * there. Linked with --wrap=__cxa_throw */
#include "gx/faults.h"

#include <atomic>
#include <cxxabi.h>
#include <new>
#include <typeinfo>

#include <LinearMath/btAlignedAllocator.h>
#include <fmt/format.h>
#include <malloc.h>

#include <ogc/lwp.h>
#include <ogc/system.h>
#include <tuxedo/ppc/context.h>
#include <tuxedo/ppc/exception.h>

/* Each frame starts with the caller's, whose second word is where to return */
static void log_callers(unsigned frame)
{
    for(int i = 0; i < 16 && frame - 0x80000000u < 0x01800000u && !(frame & 3); i++)
    {
        auto const* words = reinterpret_cast<unsigned const*>(frame);
        fmt::print(" {:08x}", words[1]);
        frame = words[0];
    }
    fmt::print("\n");
}

extern "C" {

[[noreturn]] void __real___cxa_throw(void* object, std::type_info* type, void (*destroy)(void*));

[[noreturn]] void __wrap___cxa_throw(void* object, std::type_info* type, void (*destroy)(void*))
{
    fmt::print("throw {}, {} KiB free, from", type->name(), gx::free_memory() / 1024);
    log_callers(reinterpret_cast<unsigned>(__builtin_frame_address(0)));
    __real___cxa_throw(object, type, destroy);
}
}

static PPCExcptPanicFn g_panic;

constexpr unsigned cushion = 192 * 1024;
static std::atomic<void*>    g_cushion;
static std::function<bool()> g_give_up;
static lwp_t                 g_main;

/* What operator new calls when it finds no room, before it tries again */
static void give_cushion()
{
    auto* block = g_cushion.exchange(nullptr);
    if(!block && !(g_give_up && LWP_GetSelf() == g_main && g_give_up()))
        throw std::bad_alloc();
    free(block);
    fmt::print("memory: {} KiB free and none that fits, for", gx::free_memory() / 1024);
    log_callers(reinterpret_cast<unsigned>(__builtin_frame_address(0)));
}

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

bool hold_cushion()
{
    if(!g_cushion)
        g_cushion = malloc(cushion);
    return g_cushion;
}

void on_no_room(std::function<bool()> give_up)
{
    g_main    = LWP_GetSelf();
    g_give_up = std::move(give_up);
}

static unsigned largest_piece()
{
    unsigned have = 0;
    for(unsigned step = 8 * 1024 * 1024; step >= 1024; step /= 2)
        if(void* volatile piece = malloc(have + step))
        {
            free(piece);
            have += step;
        }
    return have;
}

void report_memory(char const* what)
{
    fmt::print(
        "memory after {}: {} KiB used, {} KiB free, {} KiB in one piece\n", what, mallinfo().uordblks / 1024,
        free_memory() / 1024, largest_piece() / 1024);
}

void log_faults()
{
    std::set_new_handler(give_cushion);
    /* Bullet takes no memory for an answer, and writes to it */
    btAlignedAllocSetCustom([](size_t size) { return operator new(size); }, [](void* block) { operator delete(block); });
    g_panic            = PPCExcptCurPanicFn;
    PPCExcptCurPanicFn = log_fault;
}

} // namespace gx
