#pragma once

/* Wiring, see README.md. GP16-21 are the W6300's, GP23-25 the board's */
#define RIG_PAD_DATA_PIN    2 /* controller port pin 2, data */
#define RIG_RESET_PIN       3 /* reset optocoupler's LED (through its resistor) */
#define RIG_CONSOLE_ON_PIN  4 /* controller port pin 6 (3.43 V) through 10 kΩ */

/* Commands from the host, see protocol.h */
#define RIG_UDP_PORT 27900

/* Used when DHCP gets no answer */
#define RIG_STATIC_IP      {192, 168, 1, 230}
#define RIG_STATIC_NETMASK {255, 255, 255, 0}
#define RIG_STATIC_GATEWAY {192, 168, 1, 1}

/* The pad goes back to rest when the host goes quiet for this long */
#define RIG_PAD_TIMEOUT_MS 1000
