#pragma once

/* UDP datagrams to RIG_UDP_PORT, little-endian. Every one starts with
 * "GCR1" and a type; status goes back to the sender. */

#include <stdint.h>

#define RIG_MAGIC "GCR1"

enum rig_type
{
    RIG_PAD    = 1, /* rig_pad: the pad as it is now */
    RIG_RESET  = 2, /* rig_reset: hold the reset button */
    RIG_STATUS = 3, /* no body: answered with rig_status */
    RIG_PLUG   = 4, /* rig_plug: the pad plugged in or not */
    RIG_GECKO  = 5, /* rig_gecko: answered with rig_gecko_status */
};

/* Buttons as the console's poll reply carries them, byte 0 low, byte 1 high */
enum rig_button
{
    RIG_A     = 0x0001,
    RIG_B     = 0x0002,
    RIG_X     = 0x0004,
    RIG_Y     = 0x0008,
    RIG_START = 0x0010,
    RIG_LEFT  = 0x0100,
    RIG_RIGHT = 0x0200,
    RIG_DOWN  = 0x0400,
    RIG_UP    = 0x0800,
    RIG_Z     = 0x1000,
    RIG_R     = 0x2000,
    RIG_L     = 0x4000,
};

struct __attribute__((packed)) rig_header
{
    char    magic[4];
    uint8_t type;
};

/* Sticks 0-255 with 128 at rest, triggers 0-255 */
struct __attribute__((packed)) rig_pad
{
    struct rig_header header;
    uint16_t          buttons;
    uint8_t           stick_x, stick_y, c_x, c_y, l, r;
};

struct __attribute__((packed)) rig_reset
{
    struct rig_header header;
    uint16_t          ms;
};

struct __attribute__((packed)) rig_plug
{
    struct rig_header header;
    uint8_t           plugged;
};

struct __attribute__((packed)) rig_status
{
    struct rig_header header;
    uint8_t           console_on; /* port's 3.43 V present */
    uint8_t           plugged;
    uint8_t           rumble;
    uint8_t           resetting;
    uint32_t          polls;      /* poll commands answered */
    uint32_t          since_poll; /* ms since the last one */
    uint32_t          errors;     /* commands not understood */
    uint8_t           crashed;    /* a program crashed, as far as the Gecko
                                   * shows (crash.h); until the next starts */
};

enum rig_gecko_mode
{
    RIG_GECKO_ASK    = 0, /* as it is */
    RIG_GECKO_LISTEN = 1, /* only record the bus, drive nothing */
    RIG_GECKO_ANSWER = 2, /* be a USB Gecko */
};

struct __attribute__((packed)) rig_gecko
{
    struct rig_header header;
    uint8_t           mode;
};

struct __attribute__((packed)) rig_gecko_status
{
    struct rig_header header;
    uint8_t           answers;
    uint8_t           client;    /* connected over TCP */
    uint32_t          transfers; /* the rest as struct gecko_stats */
    uint32_t          from_gc, to_gc, lost, overruns;
    uint32_t          trace[16];
};
