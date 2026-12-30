/* The 64-bit atomics the 750 has no instructions for: one core, so keeping
 * interrupts and with them thread switches out is enough */
#include <cstdint>

#include <ogc/irq.h>

namespace {

struct uninterrupted
{
    u32 level = IRQ_Disable();
    ~uninterrupted()
    {
        IRQ_Restore(level);
    }
};

} // namespace

extern "C" {

std::uint64_t coffee_atomic_load_8(void const volatile* from, int) __asm__("__atomic_load_8");
void          coffee_atomic_store_8(void volatile* to, std::uint64_t value, int) __asm__("__atomic_store_8");
std::uint64_t coffee_atomic_exchange_8(void volatile* to, std::uint64_t value, int) __asm__("__atomic_exchange_8");
std::uint64_t coffee_atomic_fetch_add_8(void volatile* to, std::uint64_t value, int) __asm__("__atomic_fetch_add_8");
bool          coffee_atomic_compare_exchange_8(
             void volatile* to, void* expected, std::uint64_t desired, bool, int, int) __asm__("__atomic_compare_exchange_8");

std::uint64_t coffee_atomic_load_8(void const volatile* from, int)
{
    uninterrupted _;
    return *static_cast<std::uint64_t const volatile*>(from);
}

void coffee_atomic_store_8(void volatile* to, std::uint64_t value, int)
{
    uninterrupted _;
    *static_cast<std::uint64_t volatile*>(to) = value;
}

std::uint64_t coffee_atomic_exchange_8(void volatile* to, std::uint64_t value, int)
{
    uninterrupted _;
    auto* const   at  = static_cast<std::uint64_t volatile*>(to);
    auto const    old = *at;
    *at               = value;
    return old;
}

std::uint64_t coffee_atomic_fetch_add_8(void volatile* to, std::uint64_t value, int)
{
    uninterrupted _;
    auto* const   at  = static_cast<std::uint64_t volatile*>(to);
    auto const    old = *at;
    *at               = old + value;
    return old;
}

bool coffee_atomic_compare_exchange_8(void volatile* to, void* expected, std::uint64_t desired, bool, int, int)
{
    uninterrupted _;
    auto* const   at   = static_cast<std::uint64_t volatile*>(to);
    auto* const   want = static_cast<std::uint64_t*>(expected);
    auto const    old  = *at;
    if(old != *want)
    {
        *want = old;
        return false;
    }
    *at = desired;
    return true;
}
}
