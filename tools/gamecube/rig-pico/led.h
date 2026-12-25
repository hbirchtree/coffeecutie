#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The board's RGB LED: off while the console is off, green while it is on,
 * blue while gdb is attached, yellow while gdb has the program stopped and
 * red once it has crashed. It blinks as Gecko bytes go by */
void led_init(void);

/* Gecko bytes from the TCP client and to it: gdb's packets among them tell
 * attached, running and stopped apart */
void led_from_client(uint8_t const* data, uint32_t n);
void led_to_client(uint8_t const* data, uint32_t n);

/* gdb is gone: the client left, or the console went off or was reset */
void led_forget(void);

/* crashed: red, over the rest */
void led_update(
    uint32_t now_ms, bool console_on, uint32_t gecko_bytes, bool crashed);
