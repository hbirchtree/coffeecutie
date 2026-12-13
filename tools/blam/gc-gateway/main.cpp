/* Joins BlamGraphics servers over GameNetworkingSockets for consoles that
 * can't run GNS themselves (GameCube): each console talks plain UDP to this
 * process (see gc_gateway/protocol.h) and gets one GNS client connection,
 * whose messages are passed through untouched in both directions. */

#include <coffee/core/CApplication>
#include <coffee/core/CDebug>
#include <coffee/core/coffee.h>
#include <coffee/core/coffee_args.h>

#include <gc_gateway/protocol.h>
#include <network/password_auth.h>
#include <peripherals/stl/base64.h>

#include <GameNetworkingSockets/steam/isteamnetworkingsockets.h>
#include <GameNetworkingSockets/steam/isteamnetworkingutils.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>

#if defined(COFFEE_WINDOWS)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace Coffee;
namespace gw     = gc_gateway;
using clock_type = std::chrono::steady_clock;

namespace {

/* MessageBase from BlamGraphics' networking.cpp: type, request, flags,
 * num_values, then num_values values of one size */
constexpr u32 message_base_size = 16;
constexpr u32 message_multiple  = 0x2;
/* MessageBase::ClientAuth and ::AuthChallenge, the two answered here */
constexpr u32 message_client_auth    = 42;
constexpr u32 message_auth_challenge = 44;
/* MessageBase::GameEvent carrying GameEvent::MapLoadByName */
constexpr u32 message_game_event     = 5;
constexpr u32 event_map_load_by_name = 1;
/* network_events.h's protocol_version */
constexpr u32 protocol_version = 1;

struct session_t
{
    sockaddr_in            addr{};
    HSteamNetConnection    conn{k_HSteamNetConnection_Invalid};
    gw::status_t::state_t  state{gw::status_t::closed};
    bool                   pinned{false}; /* to the default server, by its key */
    clock_type::time_point last_seen{};
    u64                    rx{0};
    mutable u64            tx{0};

    /* Reliable messages to the console, the oldest unacknowledged first */
    struct pending_t
    {
        u32                    seq;
        std::vector<u8>        datagram;
        clock_type::time_point sent{};
    };

    std::deque<pending_t> out;
    u32                   next_out{0}; // sequence the next one gets
    u32                   next_in{0};  // sequence expected from the console

    std::string server; /* asked for, as the console named it */
    /* Loading a map: its place is kept until then */
    std::optional<clock_type::time_point> held_until;
    /* Back from it: a hello repeated before this is the same one */
    clock_type::time_point back_until{};
};

constexpr auto   hold_time  = std::chrono::minutes(3);
constexpr auto   back_time  = std::chrono::seconds(5);
constexpr size_t hold_queue = 4096; /* messages; past it the place goes */

#if defined(COFFEE_WINDOWS)
using socket_t                    = SOCKET;
constexpr socket_t invalid_socket = INVALID_SOCKET;
constexpr int      recv_flags     = 0; /* FIONBIO set on the socket instead */
#else
using socket_t                    = int;
constexpr socket_t invalid_socket = -1;
constexpr int      recv_flags     = MSG_DONTWAIT;
#endif

socket_t                           g_socket = invalid_socket;
ISteamNetworkingSockets*           g_gns    = nullptr;
std::string                        g_default_server;
std::string                        g_server_key; /* base64, the default server's */
std::vector<u8>                    g_server_key_raw;
std::optional<password_auth::bytes_t> g_password_key;
std::map<u64, session_t>           g_sessions;
std::map<HSteamNetConnection, u64> g_by_conn;

u64 key_of(sockaddr_in const& addr)
{
    return (static_cast<u64>(addr.sin_addr.s_addr) << 16) | addr.sin_port;
}

std::string name_of(sockaddr_in const& addr)
{
    char ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
    return std::string(ip) + ":" + std::to_string(ntohs(addr.sin_port));
}

void send_datagram(
    session_t const& s, u16 kind, u16 flags, void const* data, u32 size)
{
    std::vector<u8> buf(sizeof(gw::header_t) + size);
    gw::header_t    hdr{gw::magic, kind, flags};
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if(size)
        std::memcpy(buf.data() + sizeof(hdr), data, size);
    s.tx++;
    sendto(
        g_socket,
        reinterpret_cast<char const*>(buf.data()),
        buf.size(),
        0,
        reinterpret_cast<sockaddr const*>(&s.addr),
        sizeof(s.addr));
}

void send_status(session_t const& s)
{
    gw::status_t st{s.state};
    send_datagram(s, gw::status, gw::none, &st, sizeof(st));
}

/* Batched server messages can be far larger than a datagram; split them into
 * smaller batches of the same type, which the receiver handles the same */
/* Reliable ones queue up for pump_reliable(), with room for their sequence */
void emit(session_t& s, u8 const* data, u32 size, bool reliable)
{
    if(!reliable)
    {
        if(!s.held_until)
            send_datagram(s, gw::message, gw::none, data, size);
        return;
    }
    std::vector<u8> datagram(
        sizeof(gw::header_t) + sizeof(gw::reliable_t) + size);
    gw::header_t const   hdr{gw::magic, gw::reliable_message, gw::none};
    gw::reliable_t const rel{s.next_out};
    std::memcpy(datagram.data(), &hdr, sizeof(hdr));
    std::memcpy(datagram.data() + sizeof(hdr), &rel, sizeof(rel));
    std::memcpy(datagram.data() + sizeof(hdr) + sizeof(rel), data, size);
    s.out.push_back({s.next_out++, std::move(datagram)});
}

/* Send what the window allows, resend what went unacknowledged too long */
void pump_reliable(session_t& s)
{
    if(s.held_until)
        return; // nobody is listening
    // A few a pump: a whole window at once overruns the console's buffers
    constexpr u32 per_pump = 8;
    auto const    now      = clock_type::now();
    u32           n = 0, sent = 0;
    for(auto& p : s.out)
    {
        if(n++ == gw::reliable_window || sent == per_pump)
            break;
        if(p.sent != clock_type::time_point{} &&
           now - p.sent < std::chrono::milliseconds(gw::resend_ms))
            continue;
        sent++;
        s.tx++;
        sendto(
            g_socket,
            reinterpret_cast<char const*>(p.datagram.data()),
            p.datagram.size(),
            0,
            reinterpret_cast<sockaddr const*>(&s.addr),
            sizeof(s.addr));
        p.sent = now;
    }
}

/* The server's challenge is answered here: with our protocol, and a password
 * proof bound to the key pinned for it, so the password never crosses the
 * plain UDP leg to the console */
bool answer_challenge(session_t const& s, u8 const* data, u32 size)
{
    password_auth::bytes_t nonce;
    u32                    type = 0;
    if(size != message_base_size + nonce.size())
        return false;
    std::memcpy(&type, data, sizeof(type));
    if(type != message_auth_challenge)
        return false;
    std::memcpy(nonce.data(), data + message_base_size, nonce.size());
    auto const proof = s.pinned && g_password_key
                           ? password_auth::prove(*g_password_key, nonce, g_server_key_raw)
                           : std::nullopt;
    /* ClientAuth: the proof, whether one is given, then the protocol */
    constexpr u32 head[4] = {message_client_auth, 0, 0, 1};
    u32 const     tail[2] = {proof ? 1u : 0u, protocol_version};
    std::array<u8, message_base_size + sizeof(password_auth::bytes_t) + sizeof(tail)> answer{};
    std::memcpy(answer.data(), head, sizeof(head));
    if(proof)
        std::memcpy(answer.data() + message_base_size, proof->data(), proof->size());
    std::memcpy(answer.data() + message_base_size + sizeof(password_auth::bytes_t), tail, sizeof(tail));
    g_gns->SendMessageToConnection(
        s.conn, answer.data(), answer.size(), k_nSteamNetworkingSend_Reliable, nullptr);
    return true;
}

void forward_to_console(session_t& s, u8 const* data, u32 size, bool reliable)
{
    constexpr u32 room =
        gw::max_datagram - sizeof(gw::header_t) - sizeof(gw::reliable_t);
    if(size <= room)
        return emit(s, data, size, reliable);

    u32 num_values = 0;
    u32 flags      = 0;
    if(size > message_base_size)
    {
        std::memcpy(&flags, data + 8, sizeof(flags));
        std::memcpy(&num_values, data + 12, sizeof(num_values));
    }
    u32 const value_size =
        num_values ? (size - message_base_size) / num_values : 0;
    if(num_values < 2 || value_size * num_values != size - message_base_size ||
       value_size > room - message_base_size)
    {
        cWarning("Dropping {} byte message, it doesn't split", size);
        return;
    }
    u32 const       per_datagram = (room - message_base_size) / value_size;
    std::vector<u8> chunk(room);
    for(u32 first = 0; first < num_values; first += per_datagram)
    {
        u32 const count = std::min(per_datagram, num_values - first);
        u32 const chunk_flags =
            (flags & ~message_multiple) | (count > 1 ? message_multiple : 0);
        std::memcpy(chunk.data(), data, message_base_size);
        std::memcpy(chunk.data() + 8, &chunk_flags, sizeof(chunk_flags));
        std::memcpy(chunk.data() + 12, &count, sizeof(count));
        std::memcpy(
            chunk.data() + message_base_size,
            data + message_base_size + first * value_size,
            count * value_size);
        emit(s, chunk.data(), message_base_size + count * value_size, reliable);
    }
}

void close_session(session_t& s)
{
    if(s.conn != k_HSteamNetConnection_Invalid)
    {
        g_gns->CloseConnection(s.conn, 0, "console left", false);
        g_by_conn.erase(s.conn);
    }
    s.conn  = k_HSteamNetConnection_Invalid;
    s.state = gw::status_t::closed;
    s.held_until.reset();
    s.back_until = {};
}

void on_status_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    auto it = g_by_conn.find(info->m_hConn);
    if(it == g_by_conn.end())
        return;
    session_t& s = g_sessions[it->second];
    switch(info->m_info.m_eState)
    {
    case k_ESteamNetworkingConnectionState_Connecting:
    case k_ESteamNetworkingConnectionState_FindingRoute:
        s.state = gw::status_t::connecting;
        break;
    case k_ESteamNetworkingConnectionState_Connected:
        s.state = gw::status_t::connected;
        cDebug("{} joined the server", name_of(s.addr));
        break;
    case k_ESteamNetworkingConnectionState_ClosedByPeer:
    case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
        cDebug(
            "{} lost the server: {}",
            name_of(s.addr),
            info->m_info.m_szEndDebug);
        close_session(s);
        break;
    default:
        return;
    }
    send_status(s);
}

void connect_session(session_t& s, std::string const& server)
{
    close_session(s);
    s.out.clear();
    s.next_out = s.next_in = 0;
    s.server               = server;
    SteamNetworkingIPAddr addr;
    if(!addr.ParseString(server.c_str()))
    {
        cWarning(
            "{} asked for a bad server address: {}", name_of(s.addr), server);
        return send_status(s);
    }
    std::array<SteamNetworkingConfigValue_t, 2> config;
    config[0].SetPtr(
        k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
        reinterpret_cast<void*>(&on_status_changed));
    /* The key is the default server's; a server a console names has none */
    s.pinned = !g_server_key.empty() && server == g_default_server;
    if(s.pinned)
        config[1].SetString(k_ESteamNetworkingConfig_PinnedRootCertPublicKey, g_server_key.c_str());
    s.conn = g_gns->ConnectByIPAddress(addr, s.pinned ? 2 : 1, config.data());
    if(s.conn == k_HSteamNetConnection_Invalid)
        return send_status(s);
    s.state           = gw::status_t::connecting;
    g_by_conn[s.conn] = key_of(s.addr);
    cDebug("{} -> {}", name_of(s.addr), server);
    send_status(s);
}

/* Whether a queued datagram is the server's order to load a map */
bool is_map_order(std::vector<u8> const& datagram)
{
    constexpr size_t head = sizeof(gw::header_t) + sizeof(gw::reliable_t);
    u32              type = 0, event = 0;
    if(datagram.size() < head + message_base_size + sizeof(event))
        return false;
    std::memcpy(&type, datagram.data() + head, sizeof(type));
    std::memcpy(
        &event, datagram.data() + head + message_base_size, sizeof(event));
    return type == message_game_event && event == event_map_load_by_name;
}

/* The console restarts to load a map. What came before the order is about
 * the old one; with the order already acknowledged, all that's left is new */
void hold_session(session_t& s)
{
    if(s.held_until || s.conn == k_HSteamNetConnection_Invalid)
        return;
    cDebug("{} loads a map, keeping its place", name_of(s.addr));
    s.held_until = clock_type::now() + hold_time;
    for(size_t i = s.out.size(); i-- > 0;)
        if(is_map_order(s.out[i].datagram))
        {
            s.out.erase(s.out.begin(), s.out.begin() + i + 1);
            break;
        }
}

/* A console back from loading gets its kept place, and what it missed from
 * the first sequence on; false without one */
bool resume_session(session_t& s, std::string const& server)
{
    bool const again = clock_type::now() < s.back_until && s.next_in == 0;
    if((!s.held_until && !again) || s.server != server ||
       s.conn == k_HSteamNetConnection_Invalid)
        return false;
    if(s.held_until)
    {
        cDebug(
            "{} is back, with {} messages waiting",
            name_of(s.addr),
            s.out.size());
        s.back_until = clock_type::now() + back_time;
    } else if(s.next_out && (s.out.empty() || s.out.front().seq != 0))
        return false; // it had some already
    s.held_until.reset();
    s.next_out = s.next_in = 0;
    for(auto& p : s.out)
    {
        gw::reliable_t const rel{s.next_out};
        std::memcpy(
            p.datagram.data() + sizeof(gw::header_t), &rel, sizeof(rel));
        p.seq  = s.next_out++;
        p.sent = {};
    }
    send_status(s);
    return true;
}

/* Behind NAT a restarted console may come back from another port: its held
 * session moves there */
void adopt_held_session(sockaddr_in const& from)
{
    u64 const key = key_of(from);
    if(g_sessions.contains(key))
        return;
    for(auto it = g_sessions.begin(); it != g_sessions.end(); ++it)
        if(it->second.held_until &&
           it->second.addr.sin_addr.s_addr == from.sin_addr.s_addr)
        {
            auto node                     = g_sessions.extract(it);
            node.key()                    = key;
            g_by_conn[node.mapped().conn] = key;
            g_sessions.insert(std::move(node));
            return;
        }
}

void handle_datagram(sockaddr_in const& from, u8 const* data, u32 size)
{
    gw::header_t hdr;
    if(size < sizeof(hdr))
        return;
    std::memcpy(&hdr, data, sizeof(hdr));
    if(hdr.magic != gw::magic)
        return;
    u8 const* payload      = data + sizeof(hdr);
    u32 const payload_size = size - sizeof(hdr);

    if(hdr.kind == gw::hello)
        adopt_held_session(from);
    session_t& s = g_sessions[key_of(from)];
    s.addr       = from;
    s.last_seen  = clock_type::now();
    s.rx++;

    switch(hdr.kind)
    {
    case gw::hello: {
        gw::hello_t hello{};
        std::memcpy(
            &hello, payload, std::min<u32>(payload_size, sizeof(hello)));
        hello.server[sizeof(hello.server) - 1] = 0;
        std::string const server =
            hello.server[0] ? hello.server : g_default_server;
        if(!resume_session(s, server))
            connect_session(s, server);
        break;
    }
    case gw::loading:
        hold_session(s);
        break;
    case gw::goodbye:
        if(s.conn != k_HSteamNetConnection_Invalid)
            cDebug("{} left", name_of(s.addr));
        close_session(s);
        break;
    case gw::keepalive:
        send_status(s);
        break;
    case gw::message:
        // A console we've no session for: have it say hello again
        if(s.state == gw::status_t::closed)
            send_status(s);
        if(s.state != gw::status_t::connected)
            break;
        g_gns->SendMessageToConnection(
            s.conn,
            payload,
            payload_size,
            (hdr.flags & gw::reliable)
                ? k_nSteamNetworkingSend_Reliable
                : k_nSteamNetworkingSend_UnreliableNoNagle,
            nullptr);
        break;
    case gw::reliable_message: {
        gw::reliable_t rel;
        if(payload_size < sizeof(rel))
            break;
        std::memcpy(&rel, payload, sizeof(rel));
        // Only the next one goes through; repeats and early ones get the
        // same answer, which has the console resend from there
        if(rel.seq == s.next_in && s.state == gw::status_t::connected)
        {
            s.next_in++;
            g_gns->SendMessageToConnection(
                s.conn,
                payload + sizeof(rel),
                payload_size - sizeof(rel),
                k_nSteamNetworkingSend_Reliable,
                nullptr);
        }
        gw::ack_t const ack{s.next_in};
        send_datagram(s, gw::ack, gw::none, &ack, sizeof(ack));
        break;
    }
    case gw::ack: {
        gw::ack_t ack;
        if(payload_size < sizeof(ack))
            break;
        std::memcpy(&ack, payload, sizeof(ack));
        while(!s.out.empty() && s.out.front().seq < ack.next)
            s.out.pop_front();
        break;
    }
    default:
        break;
    }
}

} // namespace

i32 coffee_main(i32, cstring_w*)
{
    cxxopts::Options options(
        "BlamGCGateway",
        "Joins BlamGraphics servers over GameNetworkingSockets for GameCubes, "
        "which talk plain UDP to it");
    BaseArgParser::GetBase(options);
    options.positional_help("").custom_help("[OPTION...]");
    options.add_options("Gateway")
        //
        ("p,port",
         "UDP port the consoles send to",
         cxxopts::value<u16>()->default_value(std::to_string(gw::default_port)))
        //
        ("s,server",
         "Server for a console that names none: ip:port, or "
         "ip:port#auth=ed25519:<key> as the server prints it",
         cxxopts::value<std::string>())
        //
        ("password",
         "The server's password, answered here for consoles; needs a "
         "--server that names its key",
         cxxopts::value<std::string>())
        //
        ;

    auto&       args = GetInitArgs();
    u16         port = gw::default_port;
    std::string password;
    try
    {
        auto const opts = options.parse(args.size(), args.data());
        if(BaseArgParser::PerformDefaults(options, args) >= 0)
            return 0;
        port = opts["port"].as<u16>();
        if(opts.count("server"))
            g_default_server = opts["server"].as<std::string>();
        if(opts.count("password"))
            password = opts["password"].as<std::string>();
    } catch(cxxopts::exceptions::exception const& e)
    {
        cWarning("{}, see --help", e.what());
        return 1;
    }
    /* The join string as the server prints it: ip:port#auth=ed25519:<key> */
    if(constexpr std::string_view auth = "#auth=ed25519:"; g_default_server.find(auth) != std::string::npos)
    {
        auto const at    = g_default_server.find(auth);
        g_server_key     = g_default_server.substr(at + auth.size());
        g_server_key_raw = b64::decode(g_server_key);
        g_default_server.resize(at);
    }
    if(!password.empty() && g_server_key_raw.empty())
        cWarning("--password is only answered for a --server that names its key (ip:port#auth=ed25519:<key>)");
    else if(!password.empty())
        g_password_key = password_auth::derive_key(password, g_server_key_raw);

    SteamNetworkingErrMsg err;
    if(!GameNetworkingSockets_Init(nullptr, err))
    {
        cWarning("Failed to init GameNetworkingSockets: {}", err);
        return 1;
    }
    g_gns = SteamNetworkingSockets();

#if defined(COFFEE_WINDOWS)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    g_socket = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in local{};
    local.sin_family      = AF_INET;
    local.sin_port        = htons(port);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if(g_socket == invalid_socket ||
       bind(g_socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0)
    {
        cWarning("Failed to listen on UDP port {}", port);
        return 1;
    }
#if defined(COFFEE_WINDOWS)
    u_long non_blocking = 1;
    ioctlsocket(g_socket, FIONBIO, &non_blocking);
#endif
    cDebug(
        "Gateway listening on UDP {}, default server {}",
        port,
        g_default_server.empty() ? "<none>" : g_default_server);

    std::vector<u8> buf(65536);
    for(;;)
    {
        for(;;)
        {
            sockaddr_in from{};
            socklen_t   from_len = sizeof(from);
            auto const  got      = recvfrom(
                g_socket,
                reinterpret_cast<char*>(buf.data()),
                buf.size(),
                recv_flags,
                reinterpret_cast<sockaddr*>(&from),
                &from_len);
            if(got <= 0)
                break;
            handle_datagram(from, buf.data(), static_cast<u32>(got));
        }

        g_gns->RunCallbacks();

        auto const now = clock_type::now();
        for(auto it = g_sessions.begin(); it != g_sessions.end();)
        {
            session_t& s = it->second;
            if(s.held_until && s.out.size() > hold_queue)
                s.held_until = now;
            if(s.held_until ? now >= *s.held_until
                            : now - s.last_seen > std::chrono::seconds(15))
            {
                cDebug(
                    "{} timed out (rx={} tx={})", name_of(s.addr), s.rx, s.tx);
                close_session(s);
                send_status(s);
                it = g_sessions.erase(it);
                continue;
            }
            if(s.conn != k_HSteamNetConnection_Invalid)
            {
                SteamNetworkingMessage_t* msgs[32];
                int const                 n =
                    g_gns->ReceiveMessagesOnConnection(s.conn, msgs, 32);
                for(int i = 0; i < n; i++)
                {
                    auto const* data = static_cast<u8 const*>(msgs[i]->m_pData);
                    auto const  size = static_cast<u32>(msgs[i]->m_cbSize);
                    if(!answer_challenge(s, data, size))
                        forward_to_console(s, data, size, msgs[i]->m_nFlags & k_nSteamNetworkingSend_Reliable);
                    msgs[i]->Release();
                }
            }
            pump_reliable(s);
            ++it;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

COFFEE_APPLICATION_MAIN_CUSTOM(coffee_main, 0x1 | 0x2)
