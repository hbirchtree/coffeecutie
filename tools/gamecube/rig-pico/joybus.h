#pragma once

#include <stdbool.h>
#include <stdint.h>

/* What the pad shows the console; see protocol.h for the button bits */
struct pad_state
{
    uint16_t buttons;
    uint8_t  stick_x, stick_y, c_x, c_y, l, r;
};

struct joybus_stats
{
    uint32_t polls, errors;
    uint32_t last_poll_ms;
    bool     rumble;
};

/* Core 1: answers the console as a standard controller, forever */
void joybus_run(void);

void joybus_set_pad(struct pad_state const* pad);
void joybus_set_plugged(bool plugged);
bool joybus_plugged(void);
struct joybus_stats joybus_stats(void);
