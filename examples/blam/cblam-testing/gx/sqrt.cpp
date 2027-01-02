/* The C library's square root works bit by bit; the Gekko can estimate one */
#include <limits>

namespace {

inline float root(float x)
{
    if(!(x > 0.f))
        return x == 0.f ? x : std::numeric_limits<float>::quiet_NaN();
    if(x == std::numeric_limits<float>::infinity())
        return x;
    double const value = x;
    double       over;
    __asm__("frsqrte %0,%1" : "=f"(over) : "f"(value));
    /* Good to 12 bits, twice as many each time */
    for(int i = 0; i < 2; i++)
        over *= 1.5 - .5 * value * over * over;
    return static_cast<float>(value * over);
}

} // namespace

extern "C" float sqrtf(float x)
{
    return root(x);
}

extern "C" float __ieee754_sqrtf(float x)
{
    return root(x);
}
