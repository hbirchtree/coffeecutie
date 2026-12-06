/* GameCube rig: a controller on port 1 and the reset button, both driven
 * from the host over UDP (protocol.h). Core 1 speaks joybus, core 0 the
 * network through the board's W6300. */

#include "config.h"
#include "joybus.h"
#include "protocol.h"

// ethchip_conf.h first: ethchip_spi.h needs its types
#include "ethchip_conf.h"
#include "dhcp.h"
#include "ethchip_spi.h"
#include "socket.h"
#include "timer.h"

#include "hardware/gpio.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"

#include <stdio.h>
#include <string.h>

enum
{
    SOCKET_DHCP = 0,
    SOCKET_RIG  = 1,
};

static uint8_t           g_dhcp_buf[1024 * 2];
static volatile uint32_t g_ms;

static void tick_1ms(void)
{
    if(++g_ms % 1000 == 0)
        DHCP_time_handler();
}

static struct pad_state const k_rest = {
    .stick_x = 128, .stick_y = 128, .c_x = 128, .c_y = 128};

/* MAC from the flash's unique id, locally administered */
static void net_up(void)
{
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    eth_NetInfo info = {
        .mac  = {0x02, 0x47, 0x43, id.id[5], id.id[6], id.id[7]},
        .ip   = RIG_STATIC_IP,
        .sn   = RIG_STATIC_NETMASK,
        .gw   = RIG_STATIC_GATEWAY,
        .dhcp = NETINFO_STATIC,
    };

    ethchip_spi_initialize();
    ethchip_cris_initialize();
    ethchip_reset();
    ethchip_initialize();
    ethchip_check();
    ethchip_1ms_timer_initialize(tick_1ms);
    network_initialize(info);

    DHCP_init(SOCKET_DHCP, g_dhcp_buf);
    uint32_t const give_up = g_ms + 10000;
    uint8_t        state   = DHCP_RUNNING;
    while(g_ms < give_up && (state = DHCP_run()) != DHCP_IP_LEASED)
        sleep_ms(10);
    if(state == DHCP_IP_LEASED)
    {
        getIPfromDHCP(info.ip);
        getSNfromDHCP(info.sn);
        getGWfromDHCP(info.gw);
        info.dhcp = NETINFO_DHCP;
    } else
        DHCP_stop();
    network_initialize(info);
    printf(
        "rig: %u.%u.%u.%u%s, udp %u\n",
        info.ip[0], info.ip[1], info.ip[2], info.ip[3],
        info.dhcp == NETINFO_DHCP ? "" : " (static, no DHCP)",
        RIG_UDP_PORT);
}

int main(void)
{
    stdio_init_all();

    gpio_init(RIG_RESET_PIN);
    gpio_set_dir(RIG_RESET_PIN, GPIO_OUT);
    gpio_put(RIG_RESET_PIN, 0);
    gpio_init(RIG_CONSOLE_ON_PIN);
    gpio_set_dir(RIG_CONSOLE_ON_PIN, GPIO_IN);
    gpio_pull_down(RIG_CONSOLE_ON_PIN);

    multicore_launch_core1(joybus_run);
    net_up();
    socket(SOCKET_RIG, Sn_MR_UDP, RIG_UDP_PORT, SF_IO_NONBLOCK);

    uint32_t reset_until = 0, last_pad = 0;
    bool     resetting = false, pad_live = false;
    uint8_t  buf[64];
    for(;;)
    {
        uint32_t const now = g_ms;
        if(resetting && (int32_t)(now - reset_until) >= 0)
        {
            gpio_put(RIG_RESET_PIN, 0);
            resetting = false;
        }
        if(pad_live && now - last_pad > RIG_PAD_TIMEOUT_MS)
        {
            joybus_set_pad(&k_rest);
            pad_live = false;
        }
        if(getSn_RX_RSR(SOCKET_RIG) == 0)
            continue;

        uint8_t  from[16]; // the W6300 takes IPv6 too
        uint16_t port;
        uint8_t  from_len;
        int32_t const n =
            recvfrom(SOCKET_RIG, buf, sizeof(buf), from, &port, &from_len);
        if(n < (int32_t)sizeof(struct rig_header) ||
           memcmp(buf, RIG_MAGIC, 4) != 0)
            continue;
        switch(((struct rig_header const*)buf)->type)
        {
        case RIG_PAD:
            if(n >= (int32_t)sizeof(struct rig_pad))
            {
                struct rig_pad const* p = (struct rig_pad const*)buf;
                struct pad_state const pad = {
                    .buttons = p->buttons,
                    .stick_x = p->stick_x, .stick_y = p->stick_y,
                    .c_x = p->c_x, .c_y = p->c_y, .l = p->l, .r = p->r};
                joybus_set_pad(&pad);
                last_pad = now;
                pad_live = true;
            }
            break;
        case RIG_RESET:
            if(n >= (int32_t)sizeof(struct rig_reset))
            {
                uint16_t const ms = ((struct rig_reset const*)buf)->ms;
                gpio_put(RIG_RESET_PIN, 1);
                reset_until = now + (ms ? ms : 250);
                resetting   = true;
            }
            break;
        case RIG_PLUG:
            if(n >= (int32_t)sizeof(struct rig_plug))
                joybus_set_plugged(((struct rig_plug const*)buf)->plugged != 0);
            break;
        case RIG_STATUS: {
            struct joybus_stats const s = joybus_stats();
            struct rig_status out = {
                .console_on = gpio_get(RIG_CONSOLE_ON_PIN),
                .plugged    = joybus_plugged(),
                .rumble     = s.rumble,
                .resetting  = resetting,
                .polls      = s.polls,
                .since_poll = s.polls ? to_ms_since_boot(get_absolute_time()) - s.last_poll_ms : 0,
                .errors     = s.errors,
            };
            memcpy(out.header.magic, RIG_MAGIC, 4);
            out.header.type = RIG_STATUS;
            sendto(SOCKET_RIG, (uint8_t*)&out, sizeof(out), from, port, from_len);
            break;
        }
        default:
            break;
        }
    }
}
