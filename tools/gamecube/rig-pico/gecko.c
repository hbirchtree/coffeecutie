/* The console's end of a USB Gecko, through gecko.pio: pico-gecko's programs
 * on pio1 and pio2, and beside joybus on pio0 the recorder of every
 * transfer. DMA takes what comes in to rings that are read here. */

#include "gecko.h"

#include "config.h"
#include "crash.h"
#include "gecko.pio.h"

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"

enum
{
    FROM_BITS = 14, /* bytes the console sends */
    FROM_SIZE = 1 << FROM_BITS,
    SEEN_BITS = 15, /* its transfers */
    SEEN_SIZE = (1 << SEEN_BITS) / 4,
    TO_SIZE   = 2048,
    /* The DMAs' counts restart here; a multiple of both rings */
    RING_COUNT = 1 << 27,
};

_Static_assert(
    EXI_CLK == RIG_EXI_CLK_PIN && EXI_DATA == RIG_EXI_DATA_PIN &&
        EXI_CS == RIG_EXI_CS_PIN && EXI_REPLY == RIG_EXI_REPLY_PIN &&
        EXI_BIT3 == RIG_EXI_SYNC_PIN,
    "gecko.pio has its own pin numbers");

/* pico-gecko's state machines, and where they start */
struct program
{
    PIO  pio;
    uint sm, start;
};
enum
{
    COMMAND,
    SEND,
    RECEIVE,
    ID,
    CHECKS,
    PROGRAMS,
};
static struct program g_programs[PROGRAMS];
static bool           g_answer;

static uint8_t  g_from[FROM_SIZE] __attribute__((aligned(FROM_SIZE)));
static uint32_t g_seen[SEEN_SIZE] __attribute__((aligned(1 << SEEN_BITS)));
static uint     g_from_dma, g_seen_dma;
static uint32_t g_from_at, g_seen_at;

static uint8_t  g_to[TO_SIZE];
static uint32_t g_to_in, g_to_out;

static struct gecko_stats g_stats;
static uint32_t           g_trace_at;

static struct crash_watch g_watch;
static bool               g_crashed;

/* What a program sends first: is there a Gecko? */
#define GECKO_ID_CHECK (1u << 16 | 0x9000)

/* Into a ring of 1 << ring_bits bytes, for ever */
static uint dma_from_fifo(
    PIO pio, uint sm, void volatile* to, enum dma_channel_transfer_size size,
    uint ring_bits)
{
    uint const         ch = dma_claim_unused_channel(true);
    dma_channel_config c  = dma_channel_get_default_config(ch);
    channel_config_set_transfer_data_size(&c, size);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_ring(&c, true, ring_bits);
    channel_config_set_dreq(&c, pio_get_dreq(pio, sm, false));
    dma_channel_configure(
        ch, &c, to, &pio->rxf[sm],
        dma_encode_transfer_count_with_self_trigger(RING_COUNT), true);
    return ch;
}

static void start(
    struct program* p, PIO pio, pio_program_t const* code, uint first,
    pio_sm_config (*defaults)(uint), uint out, uint outs,
    enum pio_fifo_join join, uint autopush)
{
    p->pio            = pio;
    p->sm             = pio_claim_unused_sm(pio, true);
    uint const offset = pio_add_program(pio, code);
    p->start          = offset + first;

    pio_sm_set_consecutive_pindirs(pio, p->sm, out, outs, true);
    pio_sm_config c = defaults(offset);
    sm_config_set_in_pins(&c, EXI_DATA);
    sm_config_set_jmp_pin(&c, EXI_DATA);
    sm_config_set_out_pins(&c, out, outs);
    sm_config_set_set_pins(&c, out, outs);
    sm_config_set_sideset_pins(&c, out);
    sm_config_set_in_shift(&c, false, autopush != 0, autopush ? autopush : 32);
    sm_config_set_out_shift(&c, false, false, 8);
    sm_config_set_fifo_join(&c, join);
    pio_sm_init(pio, p->sm, p->start, &c);
}

static void record(void)
{
    PIO const pio = pio0;

    uint const    sm     = pio_claim_unused_sm(pio, true);
    uint const    offset = pio_add_program(pio, &exi_capture_program);
    pio_sm_config c      = exi_capture_program_get_default_config(offset);
    sm_config_set_in_pins(&c, EXI_DATA);
    sm_config_set_in_shift(&c, false, false, 32);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    pio_sm_init(pio, sm, offset, &c);
    g_seen_dma = dma_from_fifo(
        pio, sm, g_seen, DMA_SIZE_32, SEEN_BITS);

    uint const frame = pio_claim_unused_sm(pio, true);
#if RIG_CARD
    uint const at = pio_add_program(pio, &exi_cs_program);
    c             = exi_cs_program_get_default_config(at);
#else
    uint const at = pio_add_program(pio, &exi_frame_program);
    pio_gpio_init(pio, EXI_CS);
    pio_sm_set_consecutive_pindirs(pio, frame, EXI_CS, 1, true);
    c = exi_frame_program_get_default_config(at);
    sm_config_set_in_pins(&c, EXI_CLK);
    sm_config_set_in_pin_count(&c, 1);
    sm_config_set_sideset_pins(&c, EXI_CS);
#endif
    pio_sm_init(pio, frame, at, &c);
    pio_sm_put(pio, frame, pio_encode_jmp(offset + exi_capture_offset_start));
    pio_sm_exec(pio, frame, pio_encode_pull(false, true));

    // The pushed jmp to the recorder, then one to command, and over again
    struct program const* command = &g_programs[COMMAND];
    static uint32_t       again;
    again = pio_encode_jmp(command->start);
    uint const         first  = dma_claim_unused_channel(true);
    uint const         second = dma_claim_unused_channel(true);
    dma_channel_config d      = dma_channel_get_default_config(second);
    channel_config_set_read_increment(&d, false);
    channel_config_set_high_priority(&d, true);
    channel_config_set_chain_to(&d, first);
    dma_channel_configure(
        second, &d, &command->pio->sm[command->sm].instr, &again, 1, false);
    d = dma_channel_get_default_config(first);
    channel_config_set_read_increment(&d, false);
    channel_config_set_high_priority(&d, true);
    channel_config_set_dreq(&d, pio_get_dreq(pio, frame, false));
    channel_config_set_chain_to(&d, second);
    dma_channel_configure(
        first, &d, &pio->sm[sm].instr, &pio->rxf[frame], 1, true);
    pio_set_sm_mask_enabled(pio, 1u << sm | 1u << frame, true);
}

void gecko_init(void)
{
    gpio_init_mask(1u << EXI_CLK | 1u << EXI_DATA);
    gpio_disable_pulls(EXI_CLK);
    gpio_disable_pulls(EXI_DATA);
#if RIG_CARD
    gpio_init(EXI_CS);
    gpio_pull_up(EXI_CS); // deselected while the console is off
#endif
    gpio_init(RIG_EXI_REPLY_PIN); // an input until told to answer
    gpio_disable_pulls(RIG_EXI_REPLY_PIN);
    for(uint i = 0; i < 4; i++)
        pio_gpio_init(pio1, RIG_EXI_SYNC_PIN + i);

#define START(which, pio, name, first, ...) \
    start(&g_programs[which], pio, &name##_program, first, \
          name##_program_get_default_config, __VA_ARGS__)
    START(COMMAND, pio1, command, 0, RIG_EXI_SYNC_PIN, 4, PIO_FIFO_JOIN_NONE, 0);
    // From its pull: there's no byte to send yet
    START(SEND, pio2, exitx, exitx_offset_refill, RIG_EXI_REPLY_PIN, 1, PIO_FIFO_JOIN_TX, 0);
    START(RECEIVE, pio2, exirx, exirx_offset_start, RIG_EXI_REPLY_PIN, 1, PIO_FIFO_JOIN_RX, 8);
    START(ID, pio2, exi9, 0, RIG_EXI_REPLY_PIN, 1, PIO_FIFO_JOIN_NONE, 0);
    START(CHECKS, pio2, exicd, 0, RIG_EXI_REPLY_PIN, 1, PIO_FIFO_JOIN_NONE, 0);
#undef START
    g_from_dma = dma_from_fifo(
        pio2, g_programs[RECEIVE].sm, g_from, DMA_SIZE_8, FROM_BITS);
    record();
    gecko_flush();
}

void gecko_answer(bool answer)
{
    g_answer = answer;
    if(answer)
        pio_gpio_init(pio2, RIG_EXI_REPLY_PIN);
    else
        gpio_init(RIG_EXI_REPLY_PIN);
    gpio_set_slew_rate(RIG_EXI_REPLY_PIN, GPIO_SLEW_RATE_FAST);
    gpio_set_drive_strength(RIG_EXI_REPLY_PIN, GPIO_DRIVE_STRENGTH_8MA);
    gecko_flush();
}

bool gecko_answers(void)
{
    return g_answer;
}

struct gecko_stats gecko_stats(void)
{
    struct gecko_stats out = g_stats;
    for(uint32_t i = 0; i < GECKO_TRACE; i++)
        out.trace[i] = g_stats.trace[(g_trace_at + i) % GECKO_TRACE];
    return out;
}

bool gecko_crashed(void)
{
    return g_crashed;
}

void gecko_forget_crash(void)
{
    g_crashed = false;
    g_watch   = (struct crash_watch){0};
}

void gecko_flush(void)
{
    g_to_out = g_to_in;
    for(uint i = 0; i < PROGRAMS; i++)
    {
        struct program const* p = &g_programs[i];
        pio_sm_set_enabled(p->pio, p->sm, false);
        if(i != RECEIVE) // its DMA has those
            pio_sm_clear_fifos(p->pio, p->sm);
        pio_sm_restart(p->pio, p->sm);
        pio_sm_exec(p->pio, p->sm, pio_encode_set(pio_pins, 0));
        pio_sm_exec(p->pio, p->sm, pio_encode_jmp(p->start));
    }
    for(uint i = 0; i < PROGRAMS; i++)
        pio_sm_set_enabled(g_programs[i].pio, g_programs[i].sm, true);
}

/* How many a ring has been given, modulo RING_COUNT */
static uint32_t given(uint dma)
{
    uint32_t const left = dma_channel_hw_addr(dma)->transfer_count & 0x0FFFFFFF;
    // The last one counted may still be on its way to memory
    busy_wait_at_least_cycles(32);
    return (RING_COUNT - left) % RING_COUNT;
}

static void saw(uint32_t word)
{
    g_stats.transfers++;
    if(word == GECKO_ID_CHECK)
        gecko_forget_crash(); // the next program
    if(word == g_stats.trace[(g_trace_at + GECKO_TRACE - 1) % GECKO_TRACE])
        return;
    g_stats.trace[g_trace_at] = word;
    g_trace_at                = (g_trace_at + 1) % GECKO_TRACE;
}

void gecko_poll(void)
{
    uint32_t const at    = given(g_seen_dma);
    uint32_t       fresh = (at - g_seen_at) % RING_COUNT;
    if(fresh > SEEN_SIZE)
    {
        g_stats.overruns += fresh - SEEN_SIZE / 2;
        g_seen_at = (at - SEEN_SIZE / 2) % RING_COUNT;
    }
    for(; g_seen_at != at; g_seen_at = (g_seen_at + 1) % RING_COUNT)
        saw(((uint32_t volatile*)g_seen)[g_seen_at % SEEN_SIZE]);

    struct program const* send = &g_programs[SEND];
    while(g_answer && g_to_out != g_to_in &&
          !pio_sm_is_tx_fifo_full(send->pio, send->sm))
        pio_sm_put(
            send->pio, send->sm, (uint32_t)g_to[g_to_out++ % TO_SIZE] << 24);

    static uint32_t last;
    uint32_t const  in = given(g_from_dma);
    if(g_answer)
    {
        uint32_t fresh = (in - last) % RING_COUNT;
        g_stats.from_gc += fresh;
        if(fresh > FROM_SIZE)
            fresh = FROM_SIZE;
        for(uint32_t at = (in - fresh) % RING_COUNT; at != in;)
        {
            uint32_t const i    = at % FROM_SIZE;
            uint32_t const left = (in - at) % RING_COUNT;
            uint32_t const run  = FROM_SIZE - i < left ? FROM_SIZE - i : left;
            g_crashed |= crash_watch(&g_watch, &g_from[i], run);
            at = (at + run) % RING_COUNT;
        }
    } else
        g_from_at = in; // nothing was promised
    last                 = in;
    uint32_t const held = (in - g_from_at) % RING_COUNT;
    if(held > FROM_SIZE)
    {
        g_stats.lost += held - FROM_SIZE; // the oldest go
        g_from_at = (in - FROM_SIZE) % RING_COUNT;
    }
}

uint32_t gecko_peek(uint8_t const** data, uint32_t max)
{
    uint32_t const at = g_from_at % FROM_SIZE;
    uint32_t       n  = (given(g_from_dma) - g_from_at) % RING_COUNT;
    if(n > FROM_SIZE - at)
        n = FROM_SIZE - at;
    *data = &g_from[at];
    return n < max ? n : max;
}

void gecko_take(uint32_t n)
{
    g_from_at = (g_from_at + n) % RING_COUNT;
}

uint32_t gecko_room(void)
{
    return g_answer ? TO_SIZE - (g_to_in - g_to_out) : 0;
}

void gecko_put(uint8_t const* data, uint32_t n)
{
    g_stats.to_gc += n;
    while(n--)
        g_to[g_to_in++ % TO_SIZE] = *data++;
}
