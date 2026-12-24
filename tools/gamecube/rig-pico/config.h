#pragma once

/* Wiring, see README.md. GP16-21 are the W6300's, GP23-25 the board's */
#define RIG_PAD_DATA_PIN    2 /* controller port pin 2, data */
#define RIG_RESET_PIN       3 /* reset optocoupler's LED (through its resistor) */
#define RIG_CONSOLE_ON_PIN  4 /* controller port pin 6 (3.43 V) through 10 kΩ */

/* The memory card slot's EXI bus. GP6-9 carry signals between state machines,
 * and GP11 too on a GC2SD: leave them unconnected */
#if RIG_CARD
/* The rig as a card in slot B */
#define RIG_EXI_CLK_PIN 14   /* slot pin 11 */
#define RIG_EXI_CS_PIN 13    /* slot pin 9 */
#define RIG_EXI_DATA_PIN 10  /* slot pin 5: what the console sends */
#define RIG_EXI_REPLY_PIN 12 /* slot pin 7, through 47 Ω */
#else
/* Off a microSD breakout in a GC2SD */
#define RIG_EXI_CLK_PIN     10 /* breakout CLK */
#define RIG_EXI_CS_PIN 11      /* made up by exi_frame: the GC2SD has none */
#define RIG_EXI_DATA_PIN    12 /* breakout CMD: what the console sends */
#define RIG_EXI_REPLY_PIN   13 /* breakout DAT0, through 47 Ω */
#endif
#define RIG_EXI_SYNC_PIN    6

#define RIG_LED_PIN 25 /* the board's WS2812 RGB LED */

/* Over the rated 150: what pico-gecko's programs are timed for */
#define RIG_SYS_CLOCK_KHZ 250000
#define RIG_ETH_SPI_HZ    37500000 /* at most */

/* Commands from the host, see protocol.h */
#define RIG_UDP_PORT 27900
/* TCP: a Gecko's bytes both ways, for gdb or nc */
#define RIG_GECKO_PORT 2828

/* Used when DHCP gets no answer */
#define RIG_STATIC_IP      {192, 168, 1, 230}
#define RIG_STATIC_NETMASK {255, 255, 255, 0}
#define RIG_STATIC_GATEWAY {192, 168, 1, 1}

/* The pad goes back to rest when the host goes quiet for this long */
#define RIG_PAD_TIMEOUT_MS 1000
