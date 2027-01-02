/* Load-test bots for a BlamGraphics server: one process holding many
 * GameNetworkingSockets connections, each joining like a client. The server
 * simulates their bodies from the input they send (as for the GameCube
 * client), so they need no map collision of their own: they wander, turn
 * away when they stop making progress, face other players, shoot in
 * bursts, throw grenades and jump. */

#include <coffee/core/CApplication>
#include <coffee/core/CDebug>
#include <coffee/core/coffee.h>
#include <coffee/core/files/cfiles.h>

#include <blam/common/tag_index.h>
#include <blam/volta/blam_versions.h>

/* The message layouts take u8 from where BlamGraphics includes them */
using libc_types::u8;
#include <network/network_events.h>
#include <network/password_auth.h>
#include <peripherals/stl/base64.h>

#include <GameNetworkingSockets/steam/isteamnetworkingsockets.h>
#include <GameNetworkingSockets/steam/isteamnetworkingutils.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <url/url.h>
#include <vector>

using namespace Coffee;
namespace nm     = net_messages;
using clock_type = std::chrono::steady_clock;

namespace {

constexpr f32 tick_seconds = 1.f / 30.f;
constexpr f32 eye_height   = .62f; /* wu above the feet, a cyborg's */
constexpr f32 pi           = 3.14159265f;

/* BlamGraphics cameras rotate a Y-up basis; this maps it onto Halo's world */
glm::mat3 const camera_basis{{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};

glm::quat camera_rotation(glm::vec3 const& forward)
{
    glm::vec3 const d  = glm::transpose(camera_basis) * forward;
    glm::vec3 const up = glm::transpose(camera_basis) * glm::vec3{0, 0, 1};
    return glm::quat_cast(glm::mat3(glm::lookAt(glm::vec3{0}, d, up)));
}

glm::vec3 camera_forward(Quatf const& q)
{
    glm::quat const g(q.w, q.x, q.y, q.z);
    return camera_basis * (glm::transpose(glm::mat3_cast(g)) * glm::vec3{0, 0, -1});
}

struct options_t
{
    std::string server{"127.0.0.1:27015"};
    std::string map;
    std::string version{"pc"};
    std::string password;
    std::string server_key; /* base64, from --server ip:port#auth=ed25519:<key> */
    u32         bots{8};
    f32         seconds{0.f}; /* 0 = until killed */
    u32         seed{1};
    f32         join_spacing{.1f}; /* s between connections */
    f32         load_seconds{0.f}; /* pretended map load, holding the others' spawn */
};

struct bot_t
{
    u32                 index{0};
    HSteamNetConnection conn{k_HSteamNetConnection_Invalid};
    enum state_t
    {
        idle,
        connecting,
        joined,
        closed,
    } state{idle};
    u32  player_idx{nm::CameraSync::self_id};
    bool spawned{false};

    std::optional<clock_type::time_point> loaded_at{};

    glm::vec3 position{0.f}; /* the eye, as the server last put it */
    f32       yaw{0.f};
    f32       pitch{0.f};
    f32       turn_rate{0.f};
    glm::vec2 move{1.f, 0.f};
    u64       tick{0};

    /* Progress, to turn away from what holds it */
    glm::vec3 checked_at{0.f};
    f32       check_in{1.f};
    f32       wander_in{0.f};
    f32       burst_left{0.f};
    f32       burst_in{1.f};
    f32       grenade_in{10.f};
    f32       jump_in{5.f};
    f32       face_in{3.f};
    f32       walk_in{0.f};

    u64 rx_msgs{0};
    u64 rx_bytes{0};
    u64 tx_msgs{0};
    u32 stuck_turns{0};
    u32 shots{0};
    u32 grenades{0};
    u32 deaths{0};
};

options_t                          g_opt;
ISteamNetworkingSockets*           g_gns = nullptr;
std::vector<bot_t>                 g_bots;
std::map<HSteamNetConnection, u32> g_by_conn;
nm::MapFingerprint                 g_fingerprint{};
std::mt19937                       g_rng;
std::map<u32, glm::vec3>           g_players; /* everyone's eye, by index */

f32 uniform(f32 lo, f32 hi)
{
    return std::uniform_real_distribution<f32>(lo, hi)(g_rng);
}

template<typename T>
void send(bot_t& bot, T&& value, bool reliable)
{
    nm::Message<T> m(std::move(value));
    g_gns->SendMessageToConnection(
        bot.conn,
        &m,
        sizeof(m),
        reliable ? k_nSteamNetworkingSend_Reliable : k_nSteamNetworkingSend_UnreliableNoNagle,
        nullptr);
    bot.tx_msgs++;
}

glm::vec3 forward_of(bot_t const& bot)
{
    return {std::cos(bot.pitch) * std::cos(bot.yaw),
            std::cos(bot.pitch) * std::sin(bot.yaw),
            std::sin(bot.pitch)};
}

Quatf view_of(bot_t const& bot)
{
    glm::quat const q = camera_rotation(forward_of(bot));
    return Quatf(q.w, q.x, q.y, q.z);
}

/* The server's password challenge, answered as a client does: bound to the
 * key pinned for it. The server follows a match with its invite */
void authorize(bot_t& bot, nm::AuthChallenge const& challenge)
{
    static auto const server_key = b64::decode(g_opt.server_key);
    static auto const key        = g_opt.password.empty() || server_key.empty()
                                       ? std::nullopt
                                       : password_auth::derive_key(g_opt.password, server_key);
    nm::ClientAuth auth{};
    if(auto const proof = key ? password_auth::prove(*key, challenge.nonce, server_key) : std::nullopt)
    {
        auth.proof = *proof;
        auth.given = 1;
    } else if(!g_opt.password.empty())
        cWarning("bot{}: no answer for the password without the server's key in --server", bot.index);
    send(bot, std::move(auth), true);
}

/* On the invite: the same handshake a BlamGraphics client does */
void join(bot_t& bot)
{
    /* A later invite is a map change: already in, only loading again */
    if(bot.player_idx == nm::CameraSync::self_id)
    {
        nm::PlayerJoin join{};
        auto const     name = fmt::format("bot{}", bot.index);
        std::strncpy(join.player_name.data.data(), name.c_str(), sizeof(join.player_name) - 1);
        send(bot, std::move(join), true);
    }
    bot.loaded_at = clock_type::now() + std::chrono::duration_cast<clock_type::duration>(
                                            std::chrono::duration<f32>(g_opt.load_seconds));
}

void finish_load(bot_t& bot)
{
    bot.loaded_at.reset();
    send(bot, nm::MapVerify{.fingerprint = g_fingerprint}, true);
    send(bot, nm::GameLoadState{.progress = 100u}, true);
}

/* Its body is the server's to move, from our input */
void walk(bot_t& bot)
{
    send(bot,
         nm::CameraSync{
             .position      = Vecf4(bot.position, 0.f),
             .rotation      = view_of(bot),
             .target_player = bot.player_idx,
             .fade          = 1.f,
             .flags         = nm::CameraSync::flags_t(nm::CameraSync::physics | nm::CameraSync::simulated),
         },
         false);
}

void on_status(SteamNetConnectionStatusChangedCallback_t* info)
{
    auto it = g_by_conn.find(info->m_hConn);
    if(it == g_by_conn.end())
        return;
    bot_t& bot = g_bots[it->second];
    switch(info->m_info.m_eState)
    {
    case k_ESteamNetworkingConnectionState_Connected:
        bot.state = bot_t::joined;
        break;
    case k_ESteamNetworkingConnectionState_ClosedByPeer:
    case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
        cWarning("bot{}: closed ({})", bot.index, info->m_info.m_szEndDebug);
        g_gns->CloseConnection(bot.conn, 0, nullptr, false);
        g_by_conn.erase(it);
        bot.conn  = k_HSteamNetConnection_Invalid;
        bot.state = bot_t::closed;
        break;
    default:
        break;
    }
}

void connect(bot_t& bot)
{
    SteamNetworkingIPAddr addr;
    if(!addr.ParseString(g_opt.server.c_str()))
    {
        cWarning("Bad server address {}", g_opt.server);
        std::exit(1);
    }
    std::array<SteamNetworkingConfigValue_t, 2> config;
    config[0].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, reinterpret_cast<void*>(&on_status));
    if(!g_opt.server_key.empty())
        config[1].SetString(k_ESteamNetworkingConfig_PinnedRootCertPublicKey, g_opt.server_key.c_str());
    bot.conn = g_gns->ConnectByIPAddress(addr, g_opt.server_key.empty() ? 1 : 2, config.data());
    if(bot.conn == k_HSteamNetConnection_Invalid)
        return;
    g_by_conn[bot.conn] = bot.index;
    bot.state           = bot_t::connecting;
}

template<typename T, typename F>
void each(u8 const* values, u32 size, u32 count, F&& fn)
{
    for(u32 i = 0; i < count && (i + 1) * sizeof(T) <= size; i++)
    {
        T v;
        std::memcpy(&v, values + i * sizeof(T), sizeof(T));
        fn(v);
    }
}

void handle(bot_t& bot, u8 const* data, u32 size)
{
    if(size < sizeof(nm::MessageBase))
        return;
    nm::MessageBase header;
    std::memcpy(&header, data, sizeof(header));
    u8 const* v     = data + sizeof(header);
    u32 const vsize = size - sizeof(header);
    switch(header.type)
    {
    case nm::MessageBase::AuthChallenge:
        each<nm::AuthChallenge>(v, vsize, 1, [&](auto const& m) { authorize(bot, m); });
        break;
    case nm::MessageBase::GameJoin:
        join(bot);
        break;
    case nm::MessageBase::PlayerJoinConfirm:
        each<nm::PlayerJoinConfirm>(v, vsize, 1, [&](auto const& m) { bot.player_idx = m.player_idx; });
        break;
    case nm::MessageBase::GameLeave:
        each<nm::GameLeave>(v, vsize, 1, [&](auto const& m) {
            cWarning("bot{}: left, {}", bot.index, std::string_view(m.reason.data.data()));
        });
        break;
    case nm::MessageBase::PlayerSpawn:
        each<nm::PlayerSpawn>(v, vsize, 1, [&](auto const& m) {
            if(m.target_player != bot.player_idx && m.target_player != nm::CameraSync::self_id)
                return;
            if(bot.spawned)
                bot.deaths++;
            bot.spawned    = true;
            bot.position   = glm::vec3(m.position) + glm::vec3{0.f, 0.f, eye_height};
            bot.checked_at = bot.position;
            bot.yaw        = m.facing;
            bot.pitch      = 0.f;
            walk(bot);
        });
        break;
    case nm::MessageBase::CameraSync:
        each<nm::CameraSync>(v, vsize, header.num_values, [&](auto const& m) {
            glm::vec3 const eye(m.position);
            g_players[m.target_player] = eye;
            if(m.target_player != bot.player_idx)
                return;
            bot.position = eye;
            /* The server places a joiner with its own camera */
            if(!bot.spawned)
            {
                glm::vec3 const f = camera_forward(m.rotation);
                bot.spawned       = true;
                bot.checked_at    = eye;
                bot.yaw           = std::atan2(f.y, f.x);
                walk(bot);
            }
        });
        break;
    default:
        break;
    }
}

/* One tick of a bot's mind */
void think(bot_t& bot)
{
    f32 const dt = tick_seconds;
    /* Asked again now and then: one sent before the server has its body
     * is dropped */
    if((bot.walk_in -= dt) <= 0.f)
    {
        bot.walk_in = 1.f;
        walk(bot);
    }
    /* Progress: barely moved while pressing on, so turn away */
    if((bot.check_in -= dt) <= 0.f)
    {
        bot.check_in = 1.f;
        glm::vec2 const moved(bot.position - bot.checked_at);
        if(glm::length(bot.move) > .5f && glm::length(moved) < .5f)
        {
            bot.yaw += (uniform(0.f, 1.f) < .5f ? 1.f : -1.f) * uniform(.5f * pi, pi);
            bot.stuck_turns++;
        }
        bot.checked_at = bot.position;
    }
    /* Wander: a drifting heading, sometimes a strafe or a pause */
    if((bot.wander_in -= dt) <= 0.f)
    {
        bot.wander_in = uniform(1.f, 4.f);
        bot.turn_rate = uniform(-1.2f, 1.2f);
        f32 const r   = uniform(0.f, 1.f);
        bot.move      = r < .7f ? glm::vec2{1.f, uniform(-.3f, .3f)}
                        : r < .9f ? glm::vec2{uniform(-.5f, 1.f), uniform(-1.f, 1.f)}
                                  : glm::vec2{0.f};
        bot.pitch = uniform(-.25f, .15f);
    }
    bot.yaw += bot.turn_rate * dt;
    /* Now and then, face the nearest other player in reach */
    if((bot.face_in -= dt) <= 0.f)
    {
        bot.face_in = uniform(1.f, 4.f);
        f32                      best = 40.f;
        std::optional<glm::vec3> target;
        for(auto const& [idx, eye] : g_players)
            if(idx != bot.player_idx)
                if(f32 const d = glm::distance(eye, bot.position); d < best)
                    best = d, target = eye;
        if(target)
        {
            glm::vec3 const to = *target - bot.position;
            bot.yaw            = std::atan2(to.y, to.x);
            bot.pitch          = std::atan2(to.z, glm::length(glm::vec2(to)));
            bot.burst_in       = 0.f;
        }
    }
    InputIntent intents = InputIntent::none;
    if(bot.burst_left > 0.f)
    {
        bot.burst_left -= dt;
        intents |= InputIntent::fire;
    } else if((bot.burst_in -= dt) <= 0.f)
    {
        bot.burst_in   = uniform(1.f, 5.f);
        bot.burst_left = uniform(.2f, 1.5f);
        bot.shots++;
    }
    if((bot.grenade_in -= dt) <= 0.f)
    {
        bot.grenade_in = uniform(8.f, 25.f);
        intents |= InputIntent::grenade;
        bot.grenades++;
    }
    if((bot.jump_in -= dt) <= 0.f)
    {
        bot.jump_in = uniform(3.f, 12.f);
        intents |= InputIntent::jump;
    }
    send(bot,
         nm::TickInput{
             .tick       = ++bot.tick,
             .view       = view_of(bot),
             .move       = Vecf2(bot.move.x, bot.move.y),
             .intents    = intents,
             .player_idx = bot.player_idx,
         },
         false);
}

template<typename Ver>
bool fingerprint(std::string const& path)
{
    Resource map_file(platform::url::constructors::MkUrl(path));
    if(!FileMap(map_file))
        return false;
    auto map = blam::map_container<Ver>::from_bytes(map_file, Ver());
    if(map.has_error())
        return false;
    /* As BlamGraphics' fingerprint_of(): FNV-1a 64 over every tag's
     * classes, id and name */
    u64  hash   = 0xcbf29ce484222325;
    auto update = [&hash](void const* data, size_t size) {
        auto const* bytes = static_cast<u8 const*>(data);
        for(size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001b3;
    };
    blam::tag_index_view<Ver> index(map.value());
    for(blam::tag_t const& tag : index)
    {
        auto name = index.name_of(tag);
        update(tag.tagclass_e.data(), sizeof(tag.tagclass_e));
        update(&tag.tag_id, sizeof(tag.tag_id));
        update(name.data(), name.size());
        ++g_fingerprint.tag_count;
    }
    g_fingerprint.tag_hash[0] = static_cast<u32>(hash);
    g_fingerprint.tag_hash[1] = static_cast<u32>(hash >> 32);
    g_fingerprint.base_tag    = map.value().tags->base_tag;
    return true;
}

void report(f32 elapsed, f32 window)
{
    u32 joined = 0, spawned = 0, closed = 0;
    u64 rx = 0, rx_bytes = 0, tx = 0, stuck = 0, deaths = 0;
    for(auto& bot : g_bots)
    {
        joined += bot.state == bot_t::joined && bot.player_idx != nm::CameraSync::self_id;
        spawned += bot.spawned;
        closed += bot.state == bot_t::closed;
        rx += std::exchange(bot.rx_msgs, 0);
        rx_bytes += std::exchange(bot.rx_bytes, 0);
        tx += std::exchange(bot.tx_msgs, 0);
        stuck += bot.stuck_turns;
        deaths += bot.deaths;
    }
    cBasicPrint(
        "t={:.0f}s bots={} joined={} spawned={} closed={} rx={:.0f} msg/s {:.1f} KiB/s tx={:.0f} msg/s stuck_turns={} deaths={}",
        elapsed,
        g_bots.size(),
        joined,
        spawned,
        closed,
        rx / window,
        rx_bytes / window / 1024.f,
        tx / window,
        stuck,
        deaths);
}

} // namespace

i32 coffee_main(i32, cstring_w*)
{
    auto args = GetInitArgs();
    for(size_t i = 1; i + 1 < args.size(); i++)
    {
        std::string_view const arg = args.at(i);
        if(arg == "--server")
            g_opt.server = args.at(++i);
        else if(arg == "--map")
            g_opt.map = args.at(++i);
        else if(arg == "--halo-version")
            g_opt.version = args.at(++i);
        else if(arg == "--password")
            g_opt.password = args.at(++i);
        else if(arg == "--bots")
            g_opt.bots = static_cast<u32>(std::stoul(args.at(++i)));
        else if(arg == "--seconds")
            g_opt.seconds = std::stof(args.at(++i));
        else if(arg == "--seed")
            g_opt.seed = static_cast<u32>(std::stoul(args.at(++i)));
        else if(arg == "--join-spacing")
            g_opt.join_spacing = std::stof(args.at(++i));
        else if(arg == "--load-seconds")
            g_opt.load_seconds = std::stof(args.at(++i));
    }
    if(g_opt.map.empty())
    {
        cWarning("Usage: BlamBots --map <the server's map> [--halo-version pc|xbox|custom|mcc] "
                 "[--server ip:port[#auth=ed25519:<key>]] [--bots n] [--seconds s] [--seed n] [--password p] [--join-spacing s] [--load-seconds s]");
        return 1;
    }
    /* The join string as the server prints it */
    if(constexpr std::string_view auth = "#auth=ed25519:"; g_opt.server.find(auth) != std::string::npos)
    {
        auto const at    = g_opt.server.find(auth);
        g_opt.server_key = g_opt.server.substr(at + auth.size());
        g_opt.server.resize(at);
    }
    bool const read = g_opt.version == "xbox"     ? fingerprint<blam::xbox_version_t>(g_opt.map)
                      : g_opt.version == "custom" ? fingerprint<blam::custom_version_t>(g_opt.map)
                      : g_opt.version == "mcc"    ? fingerprint<blam::mcc_version_t>(g_opt.map)
                                                  : fingerprint<blam::pc_version_t>(g_opt.map);
    if(!read)
    {
        cWarning("Could not read {}", g_opt.map);
        return 1;
    }
    g_rng.seed(g_opt.seed);

    SteamNetworkingErrMsg err;
    if(!GameNetworkingSockets_Init(nullptr, err))
    {
        cWarning("Failed to init GameNetworkingSockets: {}", err);
        return 1;
    }
    g_gns = SteamNetworkingSockets();

    g_bots.resize(g_opt.bots);
    for(u32 i = 0; i < g_opt.bots; i++)
        g_bots[i].index = i;

    auto const start      = clock_type::now();
    auto       next_tick  = start;
    auto       next_join  = start;
    auto       last_print = start;
    u32        to_join    = 0;
    for(;;)
    {
        auto const now = clock_type::now();
        f32 const  elapsed = std::chrono::duration<f32>(now - start).count();
        if(g_opt.seconds > 0.f && elapsed > g_opt.seconds)
            break;
        /* Join a few at a time, as players would */
        if(to_join < g_bots.size() && now >= next_join)
        {
            connect(g_bots[to_join++]);
            next_join = now + std::chrono::duration_cast<clock_type::duration>(
                                  std::chrono::duration<f32>(g_opt.join_spacing));
        }
        g_gns->RunCallbacks();
        for(auto& bot : g_bots)
        {
            if(bot.conn == k_HSteamNetConnection_Invalid)
                continue;
            SteamNetworkingMessage_t* msgs[64];
            int n;
            while((n = g_gns->ReceiveMessagesOnConnection(bot.conn, msgs, 64)) > 0)
                for(int i = 0; i < n; i++)
                {
                    bot.rx_msgs++;
                    bot.rx_bytes += static_cast<u64>(msgs[i]->m_cbSize);
                    handle(bot, static_cast<u8 const*>(msgs[i]->m_pData), static_cast<u32>(msgs[i]->m_cbSize));
                    msgs[i]->Release();
                }
            if(bot.loaded_at && clock_type::now() >= *bot.loaded_at)
                finish_load(bot);
        }
        if(now >= next_tick)
        {
            next_tick += std::chrono::duration_cast<clock_type::duration>(std::chrono::duration<f32>(tick_seconds));
            if(next_tick < now)
                next_tick = now;
            for(auto& bot : g_bots)
                if(bot.state == bot_t::joined && bot.spawned)
                    think(bot);
        }
        if(f32 const window = std::chrono::duration<f32>(now - last_print).count(); window >= 5.f)
        {
            report(elapsed, window);
            last_print = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for(auto& bot : g_bots)
        if(bot.conn != k_HSteamNetConnection_Invalid)
            g_gns->CloseConnection(bot.conn, 0, "bots done", true);
    GameNetworkingSockets_Kill();
    return 0;
}

COFFEE_APPLICATION_MAIN_CUSTOM(coffee_main, 0x1 | 0x2)
