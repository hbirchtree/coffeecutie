/* See led.h. gdb's packets are $<type>...#<two hex digits>; only the type is
 * looked at. */

#include "led.h"

#include "config.h"
#include "ws2812.pio.h"

#include "hardware/pio.h"

enum
{
    BLINK_MS       = 30,
    BLINK_EVERY_MS = 150,
    PACKET_MAX     = 4096, /* longer is a log line with a $ in it */
};

/* Red first, as Waveshare's example for the board sends it */
#define RGB(r, g, b) \
    ((uint32_t)(r) << 24 | (uint32_t)(g) << 16 | (uint32_t)(b) << 8)

static PIO const g_pio = pio1; /* pio0 and pio2 are full */
static uint      g_sm;
static uint32_t  g_shown = ~0u;
static bool      g_attached, g_stopped;

struct packets
{
    uint8_t  state; /* 0 between packets, 1 in one, 2 and 3 its checksum */
    char     type;
    uint16_t length;
};
static struct packets g_from_client, g_to_client;

/* The type of a packet that ends with c, else 0 */
static char packet(struct packets* p, uint8_t c)
{
    if(c == '$')
    {
        *p = (struct packets){.state = 1};
        return 0;
    }
    switch(p->state)
    {
    case 1:
        if(c == '#')
            p->state = 2;
        else if(c == '\n' || ++p->length > PACKET_MAX)
            p->state = 0;
        else if(!p->type)
            p->type = (char)c;
        return 0;
    case 2:
    case 3: {
        bool const hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        p->state = hex && p->state == 2 ? 3 : 0;
        return hex && p->state == 0 ? p->type : 0;
    }
    default:
        return 0;
    }
}

void led_init(void)
{
    g_sm            = pio_claim_unused_sm(g_pio, true);
    uint const code = pio_add_program(g_pio, &ws2812_program);
    ws2812_program_init(g_pio, g_sm, code, RIG_LED_PIN, 800000, false);
}

void led_from_client(uint8_t const* data, uint32_t n)
{
    for(uint32_t i = 0; i < n; i++)
        switch(packet(&g_from_client, data[i]))
        {
        case 0:
            break;
        case 'D': // detach
        case 'k': // kill
            led_forget();
            break;
        case 'c': // continue, step
        case 'C':
        case 's':
        case 'S':
            g_attached = true;
            g_stopped  = false;
            break;
        default:
            g_attached = true;
            break;
        }
}

void led_to_client(uint8_t const* data, uint32_t n)
{
    for(uint32_t i = 0; i < n; i++)
        switch(packet(&g_to_client, data[i]))
        {
        case 'S': // why it stopped
        case 'T':
            g_stopped = g_attached;
            break;
        case 'W': // exited
        case 'X':
            g_stopped = false;
            break;
        default:
            break;
        }
}

void led_forget(void)
{
    g_attached = g_stopped = false;
}

void led_update(uint32_t now, bool on, uint32_t bytes, bool crashed)
{
    static uint32_t last_bytes, blink_until, next_blink;
    if(bytes != last_bytes)
    {
        last_bytes = bytes;
        if((int32_t)(now - next_blink) >= 0)
        {
            blink_until = now + BLINK_MS;
            next_blink  = now + BLINK_EVERY_MS;
        }
    }
    uint32_t rgb = !on          ? 0
                   : crashed    ? RGB(64, 0, 0)
                   : g_stopped  ? RGB(48, 32, 0)
                   : g_attached ? RGB(0, 0, 64)
                                : RGB(0, 40, 0);
    if((int32_t)(blink_until - now) > 0)
        rgb = 0;
    if(rgb != g_shown && !pio_sm_is_tx_fifo_full(g_pio, g_sm))
    {
        pio_sm_put(g_pio, g_sm, rgb);
        g_shown = rgb;
    }
}
