#pragma once

#include <stdbool.h>
#include <stdint.h>

/* A USB Gecko in memory card slot B, its bytes on TCP (RIG_GECKO_PORT). It
 * only listens until told to answer. */

enum
{
    GECKO_TRACE = 16,
};

struct gecko_stats
{
    uint32_t transfers;  /* seen on the bus */
    uint32_t from_gc;    /* bytes the console sent */
    uint32_t to_gc;      /* bytes queued for it */
    uint32_t lost;       /* bytes no client took in time */
    uint32_t overruns;   /* transfers left out of the trace, too many at once */
    uint32_t trace[GECKO_TRACE]; /* the latest, oldest first: the bits below
                                  * a leading 1; 0 for none yet. Repeats of
                                  * one are left out */
};

void gecko_init(void);
void gecko_answer(bool answer);
bool gecko_answers(void);
struct gecko_stats gecko_stats(void);

/* Whether a program has crashed, by what it sent (crash.h), since the last
 * one asked for the Gecko or this was told to forget */
bool gecko_crashed(void);
void gecko_forget_crash(void);

/* What the console has been sent and has yet to read is dropped */
void gecko_flush(void);

/* Often: takes in what the console sent. The ring holds 8192 transfers,
 * a few milliseconds at its fastest */
void gecko_poll(void);

/* Bytes from the console. Up to max in a row, consumed once taken */
uint32_t gecko_peek(uint8_t const** data, uint32_t max);
void     gecko_take(uint32_t n);

/* Bytes to the console: how many fit, then them */
uint32_t gecko_room(void);
void     gecko_put(uint8_t const* data, uint32_t n);
