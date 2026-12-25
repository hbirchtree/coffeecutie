/* See crash.h. libogc prints " Exception (DSI) occurred!" and the like; its
 * stub answers gdb with $S<signal> or $T<signal>... */

#include "crash.h"

static char const k_dump[] = "Exception (";

static int hex(uint8_t c)
{
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
}

/* SIGILL, SIGFPE, SIGBUS and SIGSEGV: not SIGTRAP, a breakpoint or Ctrl-C */
static bool fault(uint8_t signal)
{
    return signal == 4 || signal == 8 || signal == 10 || signal == 11;
}

static bool feed(struct crash_watch* w, uint8_t c)
{
    if(c == (uint8_t)k_dump[w->dump])
    {
        if(++w->dump == sizeof(k_dump) - 1)
        {
            w->dump = 0;
            return true;
        }
    } else
        w->dump = c == (uint8_t)k_dump[0];

    int const digit = hex(c);
    switch(w->packet)
    {
    case 1:
        w->packet = c == 'S' || c == 'T' ? 2 : 0;
        break;
    case 2:
        w->signal = (uint8_t)digit;
        w->packet = digit < 0 ? 0 : 3;
        break;
    case 3:
        w->packet = 0;
        if(digit >= 0 && fault((uint8_t)(w->signal << 4 | digit)))
            return true;
        break;
    default:
        break;
    }
    if(c == '$')
        w->packet = 1;
    return false;
}

bool crash_watch(struct crash_watch* w, uint8_t const* data, uint32_t n)
{
    bool seen = false;
    for(uint32_t i = 0; i < n; i++)
        seen |= feed(w, data[i]);
    return seen;
}
