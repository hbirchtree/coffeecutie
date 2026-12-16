#pragma once

/* A BlamGraphics client over the broadband adapter: plain UDP to a
 * BlamGCGateway, which holds the GameNetworkingSockets connection to the
 * server. Speaks just enough of the protocol to join, follow the server's
 * objects and players, and send our camera back. Messages are BlamGraphics'
 * little-endian structs, (de)coded field by field. */

#include <gc_gateway/protocol.h>
#include <network/network_events.h>

#include <coffee/core/CDebug>

#include <blam/common/endian.h>
#include <blam/common/tag_index.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <network.h>

#include <array>
#include <map>
#include <cstring>
#include <deque>

#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace gx_net {

using blam::from_le;
using blam::to_le;
using Coffee::cDebug;

/* BlamGraphics' own message layouts; they're little-endian, so fields are
 * read and written one by one at their offsets */
namespace nm = net_messages;
using msg    = nm::MessageBase;

constexpr u32 message_base_size = sizeof(nm::MessageBase);

using typing::vector_types::Quatf;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf4;

/* Same as BlamGraphics' MapFingerprint, which the server checks */
struct fingerprint_t
{
    u32 tag_hash[2]{};
    u32 tag_count{0};
    u32 base_tag{0};

    bool operator==(fingerprint_t const&) const = default;
};

struct object_sync_t
{
    u32       net_id;
    glm::vec3 position;
    glm::quat rotation;
};

struct camera_sync_t
{
    u32       player_idx;
    glm::vec3 position; /* the eye: Halo world space, or the deck's frame */
    glm::vec3 forward;
    u32       deck; /* net id of the vehicle stood on, 0 on the ground */
};

/* A player's body and shield, and whether it died or came back */
struct player_vitality_t
{
    u32       player_idx;
    f32       body, shield; // 0..1, shield past 1 when overcharged
    f32       overcharge_decay; // over shield lost per second
    bool      dead;
    bool      respawned;
    glm::vec4 respawn; // where, facing w (radians), when respawned
};

/* A unit in a vehicle's seat, or out of it (vehicle 0) */
struct seat_t
{
    u32             vehicle;
    libc_types::i16 seat;
};

struct entity_spawn_t
{
    u32               net_id;
    blam::tag_index<> tag_id;
    glm::vec3 position;
    glm::quat rotation;
};

/* Combat, as the server reports it: tag handles stay as sent (little-endian
 * like the map's own), so they compare with the map's directly */
struct equipment_t
{
    u32                 player_idx;
    blam::tag_index<>   held, slung;
    std::array<u16, 2>  reserve{}, loaded{}; // held, then slung
    std::array<u8, 4>   grenades{};          // of each kind the globals list
    u8                  grenade_type{0};     // the kind thrown next
    bool                reloading{false}, throwing{false};
};

struct shot_t
{
    u32               player_idx;
    glm::vec3         position, direction;
    blam::tag_index<> weapon; // the grenade's proj when thrown
    bool              thrown;
    bool              melee{false};  // a strike: nothing fired
    bool              windup{false}; // the strike's swing, its blow follows
};

struct hit_t
{
    u32               shooter_player;
    blam::tag_index<> projectile;
    glm::vec3         point;
};

struct handlers_t
{
    std::function<void(u32 player_idx)>          joined;
    /* A server is there: its spawns are about to follow */
    std::function<void()>                        game_join;
    /* The server plays this map, not the one we loaded; "ui" is its lobby */
    std::function<void(std::string const& map)> change_map;
    /* Put out, and why */
    std::function<void(std::string const& why)>  dismissed;
    std::function<void(object_sync_t const&)>    object;
    std::function<void(camera_sync_t const&)>    camera;
    std::function<void(entity_spawn_t const&)>   spawn;
    std::function<void(glm::vec3 const&, float)> player_spawn;
    /* The server moving our own camera, e.g. onto a spawn point */
    std::function<void(camera_sync_t const&)> teleport;
    std::function<void(equipment_t const&)>   equipment;
    std::function<void(shot_t const&)>        shot;
    std::function<void(hit_t const&)>         hit;
    std::function<void(u32 net_id)>           despawn;
    /* A unit that isn't a player died, or was brought back; its shield */
    std::function<void(u32 net_id, bool dead, f32 shield)> vitality;
    std::function<void(u32 player_idx, seat_t const&)> player_seat;
    std::function<void(player_vitality_t const&)>      player_vitality;
    /* A device moved along its position, 0..1 */
    std::function<void(u32 net_id, f32 position)>      device;
    std::function<void(u32 net_id, seat_t const&)>     rider_seat;
};

/* BlamGraphics cameras rotate a Y-up basis; this maps it onto Halo's world */
inline glm::mat3 const camera_basis{{0, 1, 0}, {0, 0, 1}, {1, 0, 0}};

inline glm::quat camera_rotation(glm::vec3 const& forward)
{
    glm::vec3 const d  = glm::transpose(camera_basis) * forward;
    glm::vec3 const up = glm::transpose(camera_basis) * glm::vec3{0, 0, 1};
    return glm::quat_cast(glm::mat3(glm::lookAt(glm::vec3{0}, d, up)));
}

inline glm::vec3 camera_forward(glm::quat const& q)
{
    return camera_basis *
           (glm::transpose(glm::mat3_cast(q)) * glm::vec3{0, 0, -1});
}

class client_t
{
  public:
    enum class state_t
    {
        offline,
        waiting_gateway,
        connecting,
        joined,
    };

    /* gateway "ip:port", server "ip:port" or empty for the gateway default */
    bool start(std::string const& gateway, std::string const& server)
    {
        char ip[16] = {}, mask[16] = {}, gw[16] = {};
        // Up already when netlog brought it up early
        if(u32 const up = net_gethostip())
        {
            in_addr addr{};
            addr.s_addr = up;
            std::strncpy(ip, inet_ntoa(addr), sizeof(ip) - 1);
        } else if(if_config(ip, mask, gw, true, 20) < 0)
        {
            cDebug("net: no broadband adapter or DHCP");
            return false;
        }
        cDebug("net: up as {}, gateway {}", ip, gateway);
        m_server = server;
        m_state  = state_t::waiting_gateway;
        if(m_socket >= 0)
            return true;

        auto const colon = gateway.find(':');
        std::memset(&m_gateway, 0, sizeof(m_gateway));
        m_gateway.sin_family = AF_INET;
        m_gateway.sin_len    = sizeof(m_gateway);
        m_gateway.sin_port   = htons(
            colon == std::string::npos
                ? gc_gateway::default_port
                : static_cast<u16>(std::stoi(gateway.substr(colon + 1))));
        m_gateway.sin_addr.s_addr = inet_addr(gateway.substr(0, colon).c_str());

        m_socket = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if(m_socket < 0)
            return false;
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_len    = sizeof(local);
        local.sin_port   = htons(gc_gateway::default_port);
        if(net_bind(
               m_socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) <
           0)
            cDebug("net: bind failed, replies may not arrive");
        return true;
    }

    state_t state() const
    {
        return m_state;
    }

    /* The map we have loaded, "ui" in a lobby; none yet, and we only learn
     * which one the server runs. ordered: the server asked for it, so it may
     * still be loading it itself */
    void loaded_map(std::string const& map, bool ordered)
    {
        m_map     = map;
        m_ordered = ordered;
    }

    /* Off the server right away, not once the gateway misses us */
    void leave()
    {
        part(gc_gateway::goodbye);
    }

    /* Gone to load a map: the gateway keeps our place until we're back. Not
     * one we were invited to another map with: that comes only once */
    void hold_seat()
    {
        part(m_invited_elsewhere ? gc_gateway::goodbye : gc_gateway::loading);
    }

    /* What the players in the lobby are waiting to play, as last told */
    struct lobby_t
    {
        std::string map;
        s32         game{no_game}; // a built-in variant, or -1 - the game type
        static constexpr s32 no_game = 0x7FFFFFFF;
    };

    lobby_t const& lobby() const
    {
        return m_lobby;
    }

    std::map<u32, std::string> const& players() const
    {
        return m_names;
    }

    /* The server's score table, as last sent */
    struct score_t
    {
        u32 player_idx;
        libc_types::i16 team, score, kills, deaths;
    };

    std::vector<score_t> const& scores() const
    {
        return m_scores;
    }

    std::string player_name(u32 player_idx) const
    {
        auto it = m_names.find(player_idx);
        return it != m_names.end() ? it->second : "Player " + std::to_string(player_idx);
    }

    /* The server's map, as its GameJoin names it; empty until then */
    std::string const& server_map() const
    {
        return m_server_map;
    }

    u32 player_idx() const
    {
        return m_player_idx;
    }

    /* Drain received datagrams; every ~second, (re)greet the gateway. The
     * gateway answers every keepalive, so a quiet gateway means our session
     * is gone: start over rather than wait */
    void poll(fingerprint_t const& fingerprint, handlers_t const& on, u32 frame)
    {
        if(m_state == state_t::offline)
            return;
        m_frame = frame;
        m_fp    = fingerprint;
        u8 buf[gc_gateway::max_datagram + 64];
        for(;;)
        {
            sockaddr_in from{};
            socklen_t   from_len = sizeof(from);
            s32 const   got      = net_recvfrom(
                m_socket,
                buf,
                sizeof(buf),
                MSG_DONTWAIT,
                reinterpret_cast<sockaddr*>(&from),
                &from_len);
            if(got <= 0)
                break;
            m_rx++;
            m_last_rx = frame;
            handle(buf, static_cast<u32>(got), on);
        }
        // It had its time to load what it asked of us
        if(m_elsewhere && (!m_ordered || frame - *m_elsewhere > load_frames))
        {
            m_elsewhere.reset();
            m_invited_elsewhere = true;
            if(on.change_map)
                on.change_map(m_server_map);
        }
        if(m_ack_due)
        {
            gc_gateway::ack_t const ack{le(m_rx_seq)};
            send_frame(gc_gateway::ack, 0, &ack, sizeof(ack));
            m_ack_due = false;
        }
        if(frame % resend_frames == 0)
            for(auto const& p : m_pending)
                send_frame(
                    gc_gateway::reliable_message,
                    0,
                    p.payload.data(),
                    static_cast<u32>(p.payload.size()));
        // Our place was kept, but not what the server had to say
        if(m_state == state_t::connecting && !m_map.empty() && !m_elsewhere &&
           frame - m_hello_at > invite_frames)
        {
            cDebug("net: no invitation, joining anew");
            send_hello();
        }
        if(m_state != state_t::waiting_gateway &&
           frame - m_last_rx > silence_frames)
        {
            cDebug("net: gateway silent, joining again");
            m_state = state_t::waiting_gateway;
        }
        if(frame % stats_frames == 0)
            cDebug(
                "net: rx={} tx={} tx_failed={} (last error {}) held={}",
                m_rx,
                m_tx,
                m_tx_failed,
                m_tx_error,
                m_rx_skipped);
        if(frame % 50 == 0)
        {
            if(m_state == state_t::waiting_gateway)
                send_hello();
            else
                send_frame(gc_gateway::keepalive, 0, nullptr, 0);
        }
    }

    /* Our eye position and view direction, Halo world space */
    /* walk: the server simulates our body from send_input() */
    /* walk: in our body. A body the server walks from our inputs takes no
     * place from us, so a respawn sends one place unsimulated */
    void send_camera(
        glm::vec3 const& eye,
        glm::vec3 const& forward,
        bool             walk      = false,
        bool             simulated = true)
    {
        // The server only moves the players a connection owns, by index
        if(m_state != state_t::joined || m_player_idx == no_player)
            return;
        glm::quat const q = camera_rotation(forward);
        send_message(
            nm::CameraSync{
                .position      = le(Vecf4(eye, 0.f)),
                .rotation      = le(Quatf(q.w, q.x, q.y, q.z)),
                .target_player = le(m_player_idx),
                .fade          = le(1.f),
                .flags = walk ? le(nm::CameraSync::flags_t(
                                    nm::CameraSync::physics |
                                    (simulated ? nm::CameraSync::simulated
                                               : nm::CameraSync::none)))
                              : nm::CameraSync::none,
            },
            walk);
    }

    /* Held controls while walking; move is forward and right, -1..1 */
    void send_input(
        glm::vec2 const& move, glm::vec3 const& forward, InputIntent intents)
    {
        if(m_state != state_t::joined || m_player_idx == no_player)
            return;
        glm::quat const q = camera_rotation(forward);
        send_message(
            nm::TickInput{
                .tick       = le(++m_input_tick),
                .view       = le(Quatf(q.w, q.x, q.y, q.z)),
                .move       = le(Vecf2(move.x, move.y)),
                .intents    = le(intents),
                .player_idx = le(m_player_idx),
            },
            false);
    }

    /* We moved somewhere at once: others don't blend across it */
    void send_warp()
    {
        if(m_state != state_t::joined || m_player_idx == no_player)
            return;
        send_message(nm::PlayerWarp{.player_idx = le(m_player_idx)}, true);
    }

    /* Into a vehicle's seat, or out of it with vehicle 0; the server
     * decides */
    void send_seat(u32 vehicle, libc_types::i16 seat)
    {
        if(m_state != state_t::joined || m_player_idx == no_player)
            return;
        send_message(
            nm::SeatSync{
                .player_idx = le(m_player_idx),
                .vehicle    = le(vehicle),
                .seat       = le(seat),
            },
            true);
    }

    /* The vehicle we drive: throttle forward, steer right, -1..1 */
    void send_drive(u32 vehicle, f32 throttle, f32 steer, glm::vec3 const& aim)
    {
        if(m_state != state_t::joined || m_player_idx == no_player)
            return;
        send_message(
            nm::DriveInput{
                .aim      = le(Vecf4(aim, 0.f)),
                .vehicle  = le(vehicle),
                .throttle = le(throttle),
                .steer    = le(steer),
            },
            false);
    }

  private:
    /* Messages are little-endian on the wire: swap the fields used here,
     * in place, after copying a message out or before copying one in */
    template<typename T>
    static T le(T v)
    {
        if constexpr(std::is_enum_v<T>)
            return static_cast<T>(from_le(std::to_underlying(v)));
        else
            return from_le(v);
    }

    static Vecf4 le(Vecf4 v)
    {
        for(u32 i = 0; i < 4; i++)
            v[i] = from_le(v[i]);
        return v;
    }

    static Vecf2 le(Vecf2 v)
    {
        return Vecf2(from_le(v.x), from_le(v.y));
    }

    static Quatf le(Quatf q)
    {
        return Quatf(from_le(q.w), from_le(q.x), from_le(q.y), from_le(q.z));
    }

    template<typename T>
    static T read(u8 const* p)
    {
        T v;
        std::memcpy(&v, p, sizeof(T));
        return v;
    }

    static std::string_view text(char const* c, size_t max)
    {
        return {c, strnlen(c, max)};
    }

    template<typename T>
    void send_message(T&& value, bool reliable)
    {
        nm::Message<T> m(std::move(value));
        m.type       = le(m.type);
        m.num_values = le(m.num_values);
        if(!reliable)
            return send_frame(gc_gateway::message, 0, &m, sizeof(m));
        pending_t p{m_tx_seq++, {}};
        p.payload.resize(sizeof(gc_gateway::reliable_t) + sizeof(m));
        gc_gateway::reliable_t const rel{le(p.seq)};
        std::memcpy(p.payload.data(), &rel, sizeof(rel));
        std::memcpy(p.payload.data() + sizeof(rel), &m, sizeof(m));
        send_frame(
            gc_gateway::reliable_message,
            0,
            p.payload.data(),
            static_cast<u32>(p.payload.size()));
        m_pending.push_back(std::move(p));
    }

    void send_frame(u16 kind, u16 flags, void const* data, u32 size)
    {
        u8                   buf[gc_gateway::max_datagram];
        gc_gateway::header_t hdr{
            to_le(gc_gateway::magic), to_le(kind), to_le(flags)};
        std::memcpy(buf, &hdr, sizeof(hdr));
        if(size)
            std::memcpy(buf + sizeof(hdr), data, size);
        s32 const sent = net_sendto(
            m_socket,
            buf,
            sizeof(hdr) + size,
            0,
            reinterpret_cast<sockaddr*>(&m_gateway),
            sizeof(m_gateway));
        m_tx++;
        if(sent < 0)
        {
            m_tx_failed++;
            m_tx_error = sent;
        }
    }

    void send_hello()
    {
        m_last_rx = m_hello_at = m_frame; // give the gateway time to answer
        // A hello starts the gateway's sequences over, and ours with it
        m_rx_seq = m_tx_seq = 0;
        m_pending.clear();
        m_held.clear();
        m_player_idx = no_player;
        m_elsewhere.reset();
        gc_gateway::hello_t hello{};
        std::strncpy(hello.server, m_server.c_str(), sizeof(hello.server) - 1);
        send_frame(gc_gateway::hello, 0, &hello, sizeof(hello));
    }

    void part(gc_gateway::kind_t how)
    {
        if(m_socket < 0)
            return;
        // Nothing acknowledges it, so it goes out a few times
        for(u32 i = 0; i < 3; i++)
            send_frame(how, 0, nullptr, 0);
        m_state = state_t::offline;
    }

    /* The server names its map: join it there, or say that it's another */
    void invited(handlers_t const& on)
    {
        if(m_map.empty())
            return;
        // The lobby's world isn't shared, so any ui.map will do
        bool const same = m_server_map == m_map ||
                          (m_server_map != "ui" && m_server_fp == m_fp);
        if(same)
            join(on);
        else
            m_elsewhere = m_frame;
    }

    /* The same handshake BlamGraphics clients do once their map is loaded */
    void join(handlers_t const& on)
    {
        cDebug("net: joining the server on {}", m_map);
        m_state = state_t::joined;
        m_elsewhere.reset();
        if(on.game_join)
            on.game_join();
        nm::PlayerJoin join{};
        std::strncpy(
            join.player_name.data.data(),
            "GameCube",
            sizeof(join.player_name) - 1);
        send_message(std::move(join), true);

        // A fingerprint that differs gets us put out, and lobbies differ
        if(m_map != "ui")
            send_message(
                nm::MapVerify{
                    .fingerprint =
                        {.tag_hash =
                             {le(m_fp.tag_hash[0]), le(m_fp.tag_hash[1])},
                         .tag_count = le(m_fp.tag_count),
                         .base_tag  = le(m_fp.base_tag)},
                },
                true);

        send_message(nm::GameLoadState{.progress = le(100u)}, true);
    }

    static fingerprint_t fingerprint_of(nm::MapFingerprint const& fp)
    {
        return {
            {le(fp.tag_hash[0]), le(fp.tag_hash[1])},
            le(fp.tag_count),
            le(fp.base_tag)};
    }

    void handle(u8 const* data, u32 size, handlers_t const& on)
    {
        if(size < sizeof(gc_gateway::header_t) ||
           le(read<u32>(data)) != gc_gateway::magic)
            return;
        u16 kind;
        std::memcpy(&kind, data + 4, 2);
        kind              = from_le(kind);
        u8 const* payload = data + sizeof(gc_gateway::header_t);
        u32 const psize   = size - sizeof(gc_gateway::header_t);

        if(kind == gc_gateway::status && psize >= 4)
        {
            auto const st = le(read<u32>(payload));
            // Connected, its GameJoin comes next: that says what to join
            if(st == gc_gateway::status_t::connecting ||
               (st == gc_gateway::status_t::connected &&
                m_state != state_t::joined))
                m_state = state_t::connecting;
            else if(st == gc_gateway::status_t::closed)
            {
                if(m_state == state_t::joined)
                    cDebug("net: lost the server");
                m_state = state_t::waiting_gateway;
            }
            return;
        }
        if(kind == gc_gateway::ack && psize >= sizeof(gc_gateway::ack_t))
        {
            u32 const next = le(read<gc_gateway::ack_t>(payload).next);
            while(!m_pending.empty() && m_pending.front().seq < next)
                m_pending.pop_front();
            return;
        }
        if(kind == gc_gateway::reliable_message &&
           psize >= sizeof(gc_gateway::reliable_t))
        {
            // In order: ones ahead of a gap wait for it rather than being
            // dropped, so one lost datagram costs one resend, not the window
            m_ack_due     = true;
            u32 const seq = le(read<gc_gateway::reliable_t>(payload).seq);
            u8 const* msg  = payload + sizeof(gc_gateway::reliable_t);
            u32 const size = psize - sizeof(gc_gateway::reliable_t);
            if(seq != m_rx_seq)
            {
                u32 const ahead = seq - m_rx_seq;
                if(ahead < held_window && !m_held.contains(seq))
                {
                    m_rx_skipped++;
                    m_held.emplace(seq, std::vector<u8>(msg, msg + size));
                }
                return;
            }
            m_rx_seq++;
            handle_message(msg, size, on);
            for(auto next = m_held.find(m_rx_seq); next != m_held.end();
                next      = m_held.find(m_rx_seq))
            {
                auto const held = std::move(next->second);
                m_held.erase(next);
                m_rx_seq++;
                handle_message(held.data(), static_cast<u32>(held.size()), on);
            }
            return;
        }
        if(kind == gc_gateway::message)
            handle_message(payload, psize, on);
    }

    /* A map's name without the folders a server may give it */
    static std::string map_name(blam::bl_string const& name)
    {
        std::string out(text(name.data.data(), sizeof(name)));
        out.erase(0, out.find_last_of("\\/") + 1);
        return out;
    }

    /* The server's own events, as it forwards them */
    void handle_event(u8 const* v, u32 size, handlers_t const& on)
    {
        if(size < sizeof(GameEvent))
            return;
        auto const type = le(read<GameEvent>(v).type);
        v += sizeof(GameEvent);
        size -= sizeof(GameEvent);
        if(type == GameEvent::MapLoadByName &&
           size >= sizeof(MapLoadByNameEvent))
        {
            m_server_map = map_name(read<MapLoadByNameEvent>(v).map_name);
            cDebug("net: server loads {}", m_server_map);
            // Back from loading what it asked: it is only now getting to it
            if(m_map.empty() ||
               (m_map == m_server_map && m_state != state_t::joined))
                return;
            m_elsewhere.reset();
            m_invited_elsewhere = false;
            if(on.change_map)
                on.change_map(m_server_map);
        } else if(
            type == GameEvent::ServerStateUpdate &&
            size >= sizeof(ServerStateUpdate))
        {
            using update_t   = ServerStateUpdate;
            auto const field = le(read<update_t::StateField>(v));
            v += offsetof(update_t, num_field);
            if(field == update_t::LobbyMap)
                m_lobby.map = map_name(read<blam::bl_string>(v));
            else if(field == update_t::LobbyGame)
                m_lobby.game = le(read<s32>(v));
        }
    }

    void handle_message(u8 const* payload, u32 psize, handlers_t const& on)
    {
        if(psize < message_base_size)
            return;
        auto const header = read<nm::MessageBase>(payload);
        u32 const  count  = le(header.num_values);
        u8 const*  v      = payload + message_base_size;
        u32 const  vsize  = psize - message_base_size;
        auto       values = [&]<typename T>(auto&& fn) {
            for(u32 i = 0; i < count && (i + 1) * sizeof(T) <= vsize; i++)
                fn(read<T>(v + i * sizeof(T)));
        };
        switch(le(header.type))
        {
        case msg::GameJoin: {
            auto const m = read<nm::GameJoin>(v);
            m_server_map = map_name(m.map_name);
            m_server_fp  = fingerprint_of(m.fingerprint);
            cDebug("net: server runs {}", m_server_map);
            invited(on);
            break;
        }
        case msg::MapVerify:
            // What it loads after inviting us comes without another GameJoin
            if(m_state == state_t::joined || m_map.empty())
                break;
            if(fingerprint_of(read<nm::MapVerify>(v).fingerprint) == m_fp ||
               (m_map == "ui" && m_ordered))
                join(on);
            else
                send_hello(); // and have it tell us anew
            break;
        case msg::GameEvent:
            handle_event(v, vsize, on);
            break;
        case msg::GameLeave: {
            auto const m = read<nm::GameLeave>(v);
            cDebug(
                "net: server says {}",
                text(m.reason.data.data(), sizeof(m.reason)));
            // Kicked: joining again would only be kicked again
            m_state = state_t::offline;
            if(on.dismissed)
                on.dismissed(
                    std::string(text(m.reason.data.data(), sizeof(m.reason))));
            break;
        }
        case msg::GameScoreSync:
            m_scores.clear();
            values.template operator()<nm::GameScoreSync>(
                [&](nm::GameScoreSync const& s) {
                    m_scores.push_back(
                        {le(s.player_idx),
                         le(s.team),
                         le(s.score),
                         le(s.kills),
                         le(s.deaths)});
                });
            break;
        case msg::PlayerSync:
            m_names.clear(); // it lists everyone
            values.template operator()<nm::PlayerSyncEntry>(
                [&](nm::PlayerSyncEntry const& p) {
                    m_names[le(p.player_idx)] =
                        text(p.name.data.data(), sizeof(p.name));
                });
            break;
        case msg::PlayerJoinConfirm:
            m_player_idx = le(read<nm::PlayerJoinConfirm>(v).player_idx);
            cDebug("net: we are player {}", m_player_idx);
            if(on.joined)
                on.joined(m_player_idx);
            break;
        case msg::ObjectSync:
            values.template operator()<nm::ObjectSync>(
                [&](nm::ObjectSync const& m) {
                    if(on.object)
                        on.object(
                            {le(m.net_id),
                             glm::vec3(le(m.position)),
                             le(m.rotation)});
                });
            break;
        case msg::CameraSync:
            values.template operator()<nm::CameraSync>(
                [&](nm::CameraSync const& m) {
                    camera_sync_t const sync{
                        le(m.target_player),
                        glm::vec3(le(m.position)),
                        camera_forward(le(m.rotation)),
                        le(m.deck)};
                    auto const& handler = sync.player_idx == m_player_idx
                                              ? on.teleport
                                              : on.camera;
                    if(handler)
                        handler(sync);
                });
            break;
        case msg::EntitySpawn:
            values.template operator()<nm::EntitySpawn>(
                [&](nm::EntitySpawn const& m) {
                    /* the tag handle stays as sent, little-endian like the
                     * map's own */
                    if(on.spawn)
                        on.spawn(
                            {le(m.tag.instance_id),
                             m.tag.tag_id,
                             glm::vec3(le(m.position)),
                             le(m.rotation)});
                });
            break;
        case msg::EquipmentSync:
            values.template operator()<nm::EquipmentSync>(
                [&](nm::EquipmentSync const& m) {
                    if(on.equipment)
                        on.equipment({
                            le(m.player_idx),
                            m.weapon,
                            m.slung,
                            {le(m.reserve[0]), le(m.reserve[1])},
                            {le(m.loaded[0]), le(m.loaded[1])},
                            m.grenades,
                            m.grenade_type,
                            (le(std::to_underlying(m.flags)) &
                             nm::EquipmentSync::reloading) != 0,
                            (le(std::to_underlying(m.flags)) &
                             nm::EquipmentSync::throwing) != 0,
                        });
                });
            break;
        case msg::WeaponFire:
            values.template operator()<nm::WeaponFire>(
                [&](nm::WeaponFire const& m) {
                    if(on.shot)
                        on.shot(
                            {le(m.player_idx),
                             glm::vec3(le(m.position)),
                             glm::vec3(le(m.direction)),
                             m.weapon,
                             (le(std::to_underlying(m.flags)) &
                              nm::WeaponFire::thrown) != 0,
                             (le(std::to_underlying(m.flags)) &
                              nm::WeaponFire::melee) != 0,
                             (le(std::to_underlying(m.flags)) &
                              nm::WeaponFire::windup) != 0});
                });
            break;
        case msg::ObjectHit:
            values.template operator()<nm::ObjectHit>(
                [&](nm::ObjectHit const& m) {
                    if(on.hit)
                        on.hit(
                            {le(m.shooter_player),
                             m.projectile,
                             glm::vec3(le(m.point))});
                });
            break;
        case msg::ObjectDespawn:
            values.template operator()<nm::ObjectDespawn>(
                [&](nm::ObjectDespawn const& m) {
                    if(on.despawn)
                        on.despawn(le(m.net_id));
                });
            break;
        case msg::UnitVitality:
            values.template operator()<nm::UnitVitality>(
                [&](nm::UnitVitality const& m) {
                    if(le(m.target) != 0)
                    {
                        if(on.vitality)
                            on.vitality(le(m.target), le(m.dead) != 0, le(m.shield));
                    } else if(on.player_vitality)
                        on.player_vitality({
                            le(m.target_player),
                            le(m.body),
                            le(m.shield),
                            le(m.overcharge_decay),
                            le(m.dead) != 0,
                            le(m.respawned) != 0,
                            glm::vec4(le(m.respawn)),
                        });
                });
            break;
        case msg::DeviceSync:
            values.template operator()<nm::DeviceSync>(
                [&](nm::DeviceSync const& m) {
                    if(on.device && le(m.net_id) != 0)
                        on.device(le(m.net_id), le(m.value));
                });
            break;
        case msg::SeatSync:
            values.template operator()<nm::SeatSync>([&](nm::SeatSync const& m) {
                if(on.player_seat)
                    on.player_seat(
                        le(m.player_idx), {le(m.vehicle), le(m.seat)});
            });
            break;
        case msg::RiderSync:
            values.template operator()<nm::RiderSync>(
                [&](nm::RiderSync const& m) {
                    if(on.rider_seat)
                        on.rider_seat(le(m.unit), {le(m.vehicle), le(m.seat)});
                });
            break;
        case msg::PlayerSpawn: {
            auto const m      = read<nm::PlayerSpawn>(v);
            u32 const  target = le(m.target_player);
            if(vsize >= sizeof(m) && on.player_spawn &&
               (target == m_player_idx || target == nm::CameraSync::self_id))
                on.player_spawn(glm::vec3(le(m.position)), le(m.facing));
            break;
        }
        default:
            break;
        }
    }

    s32         m_socket{-1};
    sockaddr_in m_gateway{};
    std::string m_server;
    state_t     m_state{state_t::offline};
    std::string        m_server_map, m_map; // what it runs, what we have
    fingerprint_t      m_fp{}, m_server_fp{};
    bool               m_ordered{false};
    std::optional<u32> m_elsewhere; // since this frame, it names another map
    bool               m_invited_elsewhere{false};
    lobby_t            m_lobby;
    std::vector<score_t>       m_scores;
    std::map<u32, std::string> m_names;
    static constexpr u32 no_player = nm::CameraSync::self_id;
    u32                  m_player_idx{no_player};
    u64                  m_input_tick{0};

    /* At 50 FPS: 5s without hearing from the gateway, stats every minute */
    static constexpr u32 silence_frames = 250;
    static constexpr u32 load_frames    = 1000;
    static constexpr u32 invite_frames  = 1000;
    static constexpr u32 stats_frames   = 3000;
    static constexpr u32 resend_frames  = gc_gateway::resend_ms / 20;

    struct pending_t
    {
        u32             seq;
        std::vector<u8> payload; // reliable_t + message
    };

    std::deque<pending_t> m_pending; // reliable, not yet acknowledged
    u32                   m_tx_seq{0}, m_rx_seq{0};
    bool                  m_ack_due{false};

    u32 m_frame{0}, m_last_rx{0}, m_hello_at{0};
    u32 m_rx{0}, m_tx{0}, m_tx_failed{0};
    u32 m_rx_skipped{0}; // reliable ones out of order, held for the gap
    static constexpr u32 held_window = 64;
    std::map<u32, std::vector<u8>> m_held; // by sequence
    s32 m_tx_error{0};
};

} // namespace gx_net
