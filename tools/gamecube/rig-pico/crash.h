#pragma once

#include <stdbool.h>
#include <stdint.h>

/* What a crashing libogc program says over the Gecko, whatever the program:
 * libogc's exception dump, or its gdb stub stopping on a fault */
struct crash_watch
{
    uint8_t dump;   /* how much of the dump's first words have been seen */
    uint8_t packet; /* where in a gdb stop reply */
    uint8_t signal;
};

/* True if these bytes from the console have one in them */
bool crash_watch(struct crash_watch* w, uint8_t const* data, uint32_t n);
