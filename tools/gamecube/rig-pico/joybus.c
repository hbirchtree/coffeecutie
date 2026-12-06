/* A standard GameCube controller on the console's port, through joybus.pio.
 * The console sends a command and a stop bit; the reply follows after about
 * 2 us. Commands: 0x00 / 0xFF ask what's plugged in, 0x41 and 0x42 00 00
 * for the sticks' rest positions, 0x40 mm rr polls (mode mm, rumble in rr
 * bit 0). */

#include "joybus.h"

#include "config.h"
#include "joybus.pio.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include <string.h>

static PIO const   g_pio = pio0;
static uint        g_sm;
static uint        g_offset;
static spin_lock_t* g_lock;

static struct pad_state g_pad = {
    .stick_x = 128, .stick_y = 128, .c_x = 128, .c_y = 128};
static volatile bool g_plugged = true;
static struct joybus_stats g_stats;

void joybus_set_pad(struct pad_state const* pad)
{
    uint32_t const irq = spin_lock_blocking(g_lock);
    g_pad              = *pad;
    spin_unlock(g_lock, irq);
}

void joybus_set_plugged(bool plugged)
{
    g_plugged = plugged;
}

bool joybus_plugged(void)
{
    return g_plugged;
}

struct joybus_stats joybus_stats(void)
{
    uint32_t const irq = spin_lock_blocking(g_lock);
    struct joybus_stats out = g_stats;
    spin_unlock(g_lock, irq);
    return out;
}

static void count(bool poll)
{
    uint32_t const irq = spin_lock_blocking(g_lock);
    if(poll)
    {
        g_stats.polls++;
        g_stats.last_poll_ms = to_ms_since_boot(get_absolute_time());
    } else
        g_stats.errors++;
    spin_unlock(g_lock, irq);
}

static bool line(void)
{
    return gpio_get(RIG_PAD_DATA_PIN);
}

/* Back to receiving once the line has rested high, the half-read bits gone */
static void resync(void)
{
    absolute_time_t quiet = make_timeout_time_us(200);
    while(!time_reached(quiet))
        if(!line())
            quiet = make_timeout_time_us(200);
    pio_sm_set_enabled(g_pio, g_sm, false);
    pio_sm_clear_fifos(g_pio, g_sm);
    pio_sm_restart(g_pio, g_sm);
    pio_sm_exec(g_pio, g_sm, pio_encode_jmp(g_offset + joybus_offset_receive));
    pio_sm_set_enabled(g_pio, g_sm, true);
}

/* A command byte, or -1 when the console stops mid-command */
static int next_byte(uint32_t timeout_us)
{
    absolute_time_t const until = make_timeout_time_us(timeout_us);
    while(pio_sm_is_rx_fifo_empty(g_pio, g_sm))
        if(timeout_us && time_reached(until))
            return -1;
    return (int)(pio_sm_get(g_pio, g_sm) & 0xFF);
}

/* After the console's stop bit: its 1-bit leftover cleared, the reply sent */
static bool reply(uint8_t const* data, uint32_t n)
{
    // The last bit can still be low as its byte arrives
    absolute_time_t const until = make_timeout_time_us(20);
    while(!line())
        if(time_reached(until))
            return false;
    while(line()) // the stop bit falls...
        if(time_reached(until))
            return false;
    while(!line()) // ...and rises
        if(time_reached(until))
            return false;
    busy_wait_us_32(2);

    pio_sm_exec(g_pio, g_sm, pio_encode_mov(pio_isr, pio_null));
    pio_sm_put(g_pio, g_sm, n * 8 - 1);
    pio_sm_exec(g_pio, g_sm, pio_encode_jmp(g_offset + joybus_offset_transmit));
    for(uint32_t i = 0; i < n; i++)
        pio_sm_put_blocking(g_pio, g_sm, (uint32_t)(uint8_t)~data[i] << 24);
    return true;
}

static void pad_bytes(uint8_t out[8])
{
    uint32_t const irq = spin_lock_blocking(g_lock);
    struct pad_state const p = g_pad;
    spin_unlock(g_lock, irq);
    out[0] = p.buttons & 0x1F;
    out[1] = 0x80 | ((p.buttons >> 8) & 0x7F);
    out[2] = p.stick_x;
    out[3] = p.stick_y;
    out[4] = p.c_x;
    out[5] = p.c_y;
    out[6] = p.l;
    out[7] = p.r;
}

static void init(void)
{
    g_lock   = spin_lock_init(spin_lock_claim_unused(true));
    g_offset = pio_add_program(g_pio, &joybus_program);
    g_sm     = pio_claim_unused_sm(g_pio, true);

    uint const pin = RIG_PAD_DATA_PIN;
    pio_gpio_init(g_pio, pin);
    // Driven only ever low; the console holds the line up
    gpio_disable_pulls(pin);
    pio_sm_set_pins_with_mask(g_pio, g_sm, 0, 1u << pin);
    pio_sm_set_consecutive_pindirs(g_pio, g_sm, pin, 1, false);

    pio_sm_config c = joybus_program_get_default_config(g_offset);
    sm_config_set_in_pins(&c, pin);
    sm_config_set_set_pins(&c, pin, 1);
    sm_config_set_out_pins(&c, pin, 1);
    sm_config_set_in_shift(&c, false, true, 8);
    sm_config_set_out_shift(&c, false, true, 8);
    sm_config_set_clkdiv(&c, (float)clock_get_hz(clk_sys) / 4000000.f);
    pio_sm_init(g_pio, g_sm, g_offset + joybus_offset_receive, &c);
    pio_sm_set_enabled(g_pio, g_sm, true);
}

void joybus_run(void)
{
    // A standard controller, no origin asked for yet
    static uint8_t const id[3] = {0x09, 0x00, 0x03};
    // Buttons up, sticks centred, triggers out
    static uint8_t const origin[10] = {0x00, 0x80, 128, 128, 128, 128, 0, 0, 0, 0};

    init();
    for(;;)
    {
        int const cmd = next_byte(0);
        if(!g_plugged)
        {
            resync();
            continue;
        }
        bool ok = false;
        switch(cmd)
        {
        case 0x00:
        case 0xFF:
            ok = reply(id, sizeof(id));
            break;
        case 0x41:
            ok = reply(origin, sizeof(origin));
            break;
        case 0x42: // libogc's PAD_Init sends it with two more bytes
            if(next_byte(100) < 0 || next_byte(100) < 0)
                break;
            ok = reply(origin, sizeof(origin));
            break;
        case 0x40: {
            int const mode   = next_byte(100);
            int const rumble = next_byte(100);
            if(mode < 0 || rumble < 0)
                break;
            uint8_t state[8];
            pad_bytes(state);
            ok = reply(state, sizeof(state));
            if(ok)
            {
                g_stats.rumble = rumble & 1;
                count(true);
            }
            break;
        }
        default:
            break;
        }
        if(!ok)
        {
            count(false);
            resync();
        }
    }
}
