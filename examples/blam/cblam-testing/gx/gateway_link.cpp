#include "gx/gateway_link.h"

#include "gx/wire_order.h"

#include "game_events.h"
#include "selected_version.h"

#include <GameNetworkingSockets/steam/isteamnetworkingsockets.h>
#include <coffee/components/entity_container.h>
#include <coffee/core/CDebug>
#include <gc_gateway/protocol.h>

#include <network.h>
#include <ogc/lwp_watchdog.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <vector>

using Coffee::cDebug;
using Coffee::cWarning;
using libc_types::i32;
using libc_types::u8;

namespace gw = gc_gateway;

using status_callback = void (*)(SteamNetConnectionStatusChangedCallback_t*);

namespace {

u16 le(u16 v)
{
    return __builtin_bswap16(v);
}
u32 le(u32 v)
{
    return __builtin_bswap32(v);
}

i64 now_us()
{
    return ticks_to_microsecs(gettime());
}

constexpr i64 ms = 1000;

/* A message sits after room for its framing, eight bytes in, so it is aligned
 * for its fields both as it is sent and as it is read */
struct packet_t
{
    std::unique_ptr<u8[]> data;
    u32                   size{0};
    u32                   seq{0};

    packet_t() = default;
    packet_t(void const* from, u32 bytes)
        : data(std::make_unique_for_overwrite<u8[]>(bytes))
        , size(bytes)
    {
        std::memcpy(data.get(), from, bytes);
    }
};

struct link_t
{
    static constexpr i64 hello_every     = 2000 * ms;
    static constexpr i64 keepalive_every = 1000 * ms;
    static constexpr i64 silence         = 15000 * ms;
    static constexpr u32 held_window     = 64;

    int                       socket{-1};
    sockaddr_in               gateway{};
    std::optional<gx::link::config_t> config;
    std::string               server;

    HSteamNetConnection             connection{0};
    ESteamNetworkingConnectionState state{k_ESteamNetworkingConnectionState_None};
    SteamNetConnectionInfo_t        info;
    status_callback                 on_status{nullptr};
    std::deque<SteamNetConnectionStatusChangedCallback_t> events;

    bool greeted{false}; /*!< The gateway has answered our hello */
    bool away{false};    /*!< Loading a map */
    bool resuming{false};
    u32  away_frames{0};
    i64  last_rx{0}, hello_at{0}, ping_at{0}, keepalive_at{0}, resent_at{0};
    i32  ping_ms{0};

    std::deque<packet_t>    unacked;
    u32                     tx_seq{0}, rx_seq{0};
    bool                    ack_due{false};
    std::map<u32, packet_t> early;
    std::deque<packet_t>    inbox;
    std::deque<i64>         inbox_times;
    u32                     rx{0}, tx{0}, tx_failed{0};

    void change(ESteamNetworkingConnectionState to, int reason = 0, char const* why = "")
    {
        if(state == to)
            return;
        info.m_eState     = to;
        info.m_eEndReason = reason;
        std::snprintf(info.m_szEndDebug, sizeof(info.m_szEndDebug), "%s", why);
        SteamNetConnectionStatusChangedCallback_t ev;
        ev.m_hConn     = connection;
        ev.m_info      = info;
        ev.m_eOldState = std::exchange(state, to);
        events.push_back(ev);
    }

    void send(u16 kind, void const* head, u32 head_size, void const* body = nullptr, u32 body_size = 0)
    {
        alignas(8) u8 buf[gw::max_datagram];
        u32 const     size = sizeof(gw::header_t) + head_size + body_size;
        if(socket < 0 || size > sizeof(buf))
            return;
        gw::header_t const header{le(gw::magic), le(kind), 0};
        std::memcpy(buf, &header, sizeof(header));
        if(head_size)
            std::memcpy(buf + sizeof(header), head, head_size);
        if(body_size)
            std::memcpy(buf + sizeof(header) + head_size, body, body_size);
        tx++;
        if(net_sendto(socket, buf, size, 0, reinterpret_cast<sockaddr*>(&gateway), sizeof(gateway)) < 0)
            tx_failed++;
    }

    void send_reliable(packet_t const& p)
    {
        gw::reliable_t const seq{le(p.seq)};
        send(gw::reliable_message, &seq, sizeof(seq), p.data.get(), p.size);
    }

    /* Numbers start over with a hello, on both sides */
    void hello()
    {
        hello_at = now_us();
        rx_seq   = 0;
        early.clear();
        ack_due = false;
        tx_seq  = 0;
        for(auto& p : unacked)
            p.seq = tx_seq++;
        gw::hello_t to{};
        std::strncpy(to.server, server.c_str(), sizeof(to.server) - 1);
        send(gw::hello, &to, sizeof(to));
    }

    /* Nothing acknowledges these, so they go out a few times */
    void part(gw::kind_t how)
    {
        for(u32 i = 0; i < 3; i++)
            send(how, nullptr, 0);
    }

    void reset()
    {
        unacked.clear();
        early.clear();
        inbox.clear();
        inbox_times.clear();
        greeted = away = resuming = false;
        tx_seq = rx_seq = 0;
    }

    void take(packet_t&& p)
    {
        if(!gx::from_wire(p.data.get(), p.size))
        {
            cDebug("net: a message of {} bytes makes no sense", p.size);
            return;
        }
        inbox.push_back(std::move(p));
        inbox_times.push_back(now_us());
    }

    void status_is(u32 st)
    {
        i64 const now = now_us();
        if(keepalive_at && now > keepalive_at)
            ping_ms = std::max<i32>(1, (now - std::exchange(keepalive_at, 0)) / ms);
        if(!greeted)
        {
            greeted = true;
            for(auto const& p : unacked)
                send_reliable(p);
        }
        if(st == gw::status_t::connected)
        {
            resuming = false;
            change(k_ESteamNetworkingConnectionState_Connected);
        } else if(resuming || st == gw::status_t::closed)
        {
            bool const was_in = state == k_ESteamNetworkingConnectionState_Connected;
            change(
                was_in ? k_ESteamNetworkingConnectionState_ClosedByPeer
                       : k_ESteamNetworkingConnectionState_ProblemDetectedLocally,
                0,
                resuming ? "our place wasn't kept" : "the gateway has no connection to the server");
        }
    }

    void acked(u32 next)
    {
        while(!unacked.empty() && unacked.front().seq < next)
            unacked.pop_front();
    }

    void send_ack()
    {
        gw::ack_t const ack{le(rx_seq)};
        send(gw::ack, &ack, sizeof(ack));
        ack_due = false;
    }

    void handle(u8 const* data, u32 size)
    {
        gw::header_t header;
        if(size < sizeof(header))
            return;
        std::memcpy(&header, data, sizeof(header));
        if(le(header.magic) != gw::magic)
            return;
        data += sizeof(header);
        size -= sizeof(header);
        u32 first = 0;
        if(size >= sizeof(first))
            std::memcpy(&first, data, sizeof(first));
        first = le(first);

        /* From before we left: its numbers are the old ones */
        if(away)
        {
            if(le(header.kind) == gw::ack)
                acked(first);
            return;
        }

        switch(le(header.kind))
        {
        case gw::status:
            status_is(first);
            break;
        case gw::ack:
            acked(first);
            break;
        case gw::message:
            if(greeted)
                take({data, size});
            break;
        case gw::reliable_message: {
            if(!greeted || size < sizeof(first))
                break;
            ack_due         = true;
            u32 const ahead = first - rx_seq;
            if(ahead >= held_window || early.contains(first))
                break;
            early.emplace(first, packet_t(data + sizeof(first), size - sizeof(first)));
            for(auto next = early.find(rx_seq); next != early.end(); next = early.find(rx_seq))
            {
                take(std::move(next->second));
                early.erase(next);
                rx_seq++;
            }
            break;
        }
        default:
            break;
        }
    }

    void receive(bool drop = false)
    {
        alignas(8) u8 buf[gw::max_datagram + 64];
        while(socket >= 0)
        {
            sockaddr_in from{};
            socklen_t   from_len = sizeof(from);
            i32 const   got      = net_recvfrom(
                socket, buf, sizeof(buf), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &from_len);
            if(got <= 0)
                break;
            if(drop || from.sin_addr.s_addr != gateway.sin_addr.s_addr)
                continue;
            rx++;
            last_rx = now_us();
            handle(buf, got);
        }
    }

    void tend()
    {
        /* Frames hardly pass while one loads: it came to nothing */
        if(away && ++away_frames > 1000)
            come_back();
        if(!connection || away || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally ||
           state == k_ESteamNetworkingConnectionState_ClosedByPeer)
            return;
        i64 const now = now_us();
        if(ack_due)
            send_ack();
        if(!greeted)
        {
            if(now - hello_at > hello_every)
                hello();
        } else if(now - resent_at > gw::resend_ms * ms)
        {
            resent_at = now;
            u32 n     = 0;
            for(auto const& p : unacked)
                if(n++ < gw::reliable_window)
                    send_reliable(p);
        }
        if(greeted && now - ping_at > keepalive_every)
        {
            ping_at = keepalive_at = now;
            send(gw::keepalive, nullptr, 0);
        }
        if(now - last_rx > silence)
            change(
                k_ESteamNetworkingConnectionState_ProblemDetectedLocally,
                k_ESteamNetConnectionEnd_Misc_Timeout,
                "the gateway doesn't answer");
    }

    void leave_for_a_map()
    {
        if(!connection || away)
            return;
        cDebug("net: loading a map, the gateway keeps our place");
        for(auto const& p : unacked)
            send_reliable(p);
        /* What it doesn't know we have comes again, and may be the order to load */
        for(u32 i = 0; i < 3; i++)
            send_ack();
        part(gw::loading);
        away        = true;
        away_frames = 0;
        greeted     = false;
    }

    void come_back()
    {
        if(!connection || !away)
            return;
        receive();
        away     = false;
        resuming = true;
        last_rx  = now_us();
        hello();
    }
} g_link;

bool parse_address(std::string const& text, u16 port, sockaddr_in& out)
{
    auto const colon = text.find(':');
    out              = {};
    out.sin_family   = AF_INET;
    out.sin_len      = sizeof(out);
    out.sin_port     = htons(
        colon == std::string::npos ? port : static_cast<u16>(std::strtoul(text.c_str() + colon + 1, nullptr, 10)));
    out.sin_addr.s_addr = inet_addr(text.substr(0, colon).c_str());
    return out.sin_addr.s_addr != INADDR_NONE;
}

} // namespace

bool SteamNetworkingIPAddr::ParseString(char const* text)
{
    sockaddr_in to{};
    if(!parse_address(text, 0, to))
        return false;
    ip   = ntohl(to.sin_addr.s_addr);
    port = ntohs(to.sin_port);
    return true;
}

void SteamNetworkingIPAddr::ToString(char* out, size_t size, bool with_port) const
{
    int const at = std::snprintf(
        out, size, "%u.%u.%u.%u", unsigned(ip >> 24), unsigned(ip >> 16 & 0xFF), unsigned(ip >> 8 & 0xFF), unsigned(ip & 0xFF));
    if(with_port && at > 0 && size_t(at) < size)
        std::snprintf(out + at, size - at, ":%u", unsigned(port));
}

HSteamNetConnection ISteamNetworkingSockets::ConnectByIPAddress(
    SteamNetworkingIPAddr const& server, int count, SteamNetworkingConfigValue_t const* options)
{
    if(!g_link.config || g_link.connection)
        return k_HSteamNetConnection_Invalid;
    if(g_link.socket < 0)
    {
        g_link.socket = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_len    = sizeof(local);
        local.sin_port   = htons(gw::default_port);
        if(g_link.socket < 0 || net_bind(g_link.socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0)
            cWarning("net: no socket to reach the gateway with");
    }
    if(g_link.socket < 0)
        return k_HSteamNetConnection_Invalid;

    for(int i = 0; i < count; i++)
        if(options[i].key == k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged)
            g_link.on_status = reinterpret_cast<status_callback>(options[i].ptr);

    static u32 handles = 0;
    g_link.reset();
    g_link.receive(true);
    g_link.connection        = ++handles;
    g_link.state             = k_ESteamNetworkingConnectionState_None;
    g_link.info              = {};
    g_link.info.m_addrRemote = server;
    g_link.server.clear();
    if(server.ip)
    {
        char name[32];
        server.ToString(name, sizeof(name), true);
        g_link.server = name;
    }
    std::snprintf(g_link.info.m_szConnectionDescription, sizeof(g_link.info.m_szConnectionDescription), "GC gateway");
    g_link.last_rx = now_us();
    g_link.change(k_ESteamNetworkingConnectionState_Connecting);
    g_link.hello();
    return g_link.connection;
}

bool ISteamNetworkingSockets::CloseConnection(HSteamNetConnection connection, int, char const*, bool)
{
    if(!connection || connection != g_link.connection)
        return false;
    for(auto const& p : g_link.unacked)
        g_link.send_reliable(p);
    g_link.part(gw::goodbye);
    g_link.reset();
    g_link.connection = 0;
    g_link.state      = k_ESteamNetworkingConnectionState_None;
    return true;
}

void ISteamNetworkingSockets::SendMessages(int count, SteamNetworkingMessage_t* const* messages, i64*, bool)
{
    constexpr u32 room = gw::max_datagram - sizeof(gw::header_t) - sizeof(gw::reliable_t);
    for(int i = 0; i < count; i++)
    {
        auto const& m = *messages[i];
        if(m.m_conn != g_link.connection || !g_link.connection)
            continue;
        packet_t p(m.GetData(), m.GetSize());
        if(p.size > room || !gx::to_wire(p.data.get(), p.size))
        {
            cDebug("net: can't send a message of {} bytes", p.size);
            continue;
        }
        if(m.m_nFlags & k_nSteamNetworkingSend_Reliable)
        {
            p.seq = g_link.tx_seq++;
            if(g_link.greeted && g_link.unacked.size() < gw::reliable_window)
                g_link.send_reliable(p);
            g_link.unacked.push_back(std::move(p));
        } else if(g_link.greeted)
            g_link.send(gw::message, nullptr, 0, p.data.get(), p.size);
    }
    /* The last of a batch frees what they share */
    for(int i = 0; i < count; i++)
        messages[i]->Release();
}

int ISteamNetworkingSockets::ReceiveMessagesOnConnection(
    HSteamNetConnection connection, SteamNetworkingMessage_t** out, int max)
{
    if(!connection || connection != g_link.connection || g_link.away)
        return 0;
    if(g_link.inbox.empty())
        g_link.receive();
    int got = 0;
    for(; got < max && !g_link.inbox.empty(); got++)
    {
        auto* m               = new SteamNetworkingMessage_t;
        m->m_cbSize           = g_link.inbox.front().size;
        m->m_pData            = g_link.inbox.front().data.release();
        m->m_conn             = connection;
        m->m_usecTimeReceived = g_link.inbox_times.front();
        m->m_pfnFreeData      = [](SteamNetworkingMessage_t* msg) { delete[] static_cast<u8*>(msg->m_pData); };
        g_link.inbox.pop_front();
        g_link.inbox_times.pop_front();
        out[got] = m;
    }
    return got;
}

bool ISteamNetworkingSockets::GetConnectionInfo(HSteamNetConnection connection, SteamNetConnectionInfo_t* out)
{
    if(!connection || connection != g_link.connection)
        return false;
    *out = g_link.info;
    return true;
}

int ISteamNetworkingSockets::GetConnectionRealTimeStatus(
    HSteamNetConnection connection, SteamNetConnectionRealTimeStatus_t* out, int, void*)
{
    if(!connection || connection != g_link.connection)
        return k_EResultFail;
    *out        = {};
    out->m_nPing = g_link.ping_ms;
    return k_EResultOK;
}

void ISteamNetworkingSockets::RunCallbacks()
{
    g_link.tend();
    while(!g_link.events.empty())
    {
        auto ev = g_link.events.front();
        g_link.events.pop_front();
        if(g_link.on_status)
            g_link.on_status(&ev);
    }
}

i64 ISteamNetworkingUtils::GetLocalTimestamp()
{
    return now_us();
}

ISteamNetworkingSockets* SteamNetworkingSockets()
{
    static ISteamNetworkingSockets sockets;
    return &sockets;
}

ISteamNetworkingUtils* SteamNetworkingUtils()
{
    static ISteamNetworkingUtils utils;
    return &utils;
}

namespace gx::link {

bool configure(std::string const& line)
{
    auto const words = line.substr(0, line.find_first_of("\r\n"));
    auto const space = words.find(' ');
    config_t   config{
          .gateway = words.substr(0, space),
          .server  = space == std::string::npos ? std::string() : words.substr(space + 1),
    };
    if(!parse_address(config.gateway, gw::default_port, g_link.gateway))
    {
        cWarning("net: \"{}\" isn't a gateway's address", config.gateway);
        return false;
    }
    char ip[16] = {}, mask[16] = {}, router[16] = {};
    if(if_config(ip, mask, router, true, 20) < 0)
    {
        cWarning("net: no broadband adapter, or no address for it");
        return false;
    }
    cDebug("net: up as {}, gateway {}", ip, config.gateway);
    g_link.config = config;
    return true;
}

std::optional<std::string> server()
{
    if(!g_link.config)
        return std::nullopt;
    return g_link.config->server.empty() ? "0.0.0.0:0" : g_link.config->server;
}

void alloc_link(compo::EntityContainer& e)
{
    auto& bus = e.subsystem_cast<GameEventBus>();
    /* After Networking, whose word on the map goes out first */
    bus.addEventFunction<MapLoadEvent>(200, [](GameEvent&, MapLoadEvent* load) {
        if(load->file)
            g_link.leave_for_a_map();
    });
    bus.addEventData({0, [](GameEvent& ev, const void*) {
                          if(ev.type == GameEvent::MapAllLoaded)
                              g_link.come_back();
                      }});
}

} // namespace gx::link
