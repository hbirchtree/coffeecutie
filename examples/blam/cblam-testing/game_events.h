#pragma once

/* Events on the game bus (GameEventBus). Their types are appended, not
 * reordered: GameEvent::EventType values are sent over the wire. */

#include <array>
#include <chrono>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include <blam/common/damage.h>
#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_mod2.h>
#include <blam/volta/blam_stl.h>
#include <blam/volta/blam_tag_classes.h>
#include <blam/volta/blam_tag_ref.h>
#include <coffee/comp_app/file_mapper.h>
#include <coffee/comp_app/services.h>
#include <peripherals/enum/helpers.h>
#include <peripherals/semantic/chunk.h>
#include <peripherals/typing/vectors/glm_vector_types.h>
#include <url/url.h>

using libc_types::f32;
using libc_types::i32;
using libc_types::u32;
using libc_types::u64;
using typing::vector_types::Quatf;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

struct BSPItem;

struct GameEvent
{
    enum EventType
    {
        None,
        MapLoadByName,
        MapLoadStart,
        MapRequestListing,
        MapListing,
        MapDataLoad,
        MapLoadFinished,
        MapDataReady,
        MapAllLoaded,
        MapChanged,

        ClusterChanged,
        SkyboxChanged,
        WeatherChanged,

        // Resource loading
        MountModel, // SpawnModel, but to an existing entity
        SpawnBiped,
        SpawnBSP,
        SpawnEquipment,
        SpawnModel,

        PlayModelAnimation,

        PlayerTeleport,
        PlayerCameraLerp,

        ServerConnect,
        ServerConnected,
        ServerCameraControl,
        ServerDisconnect,
        ServerJoinInfo,
        ServerStateUpdate,
        ServerPlayerStateUpdate,

        /* Appended rather than grouped with the Spawn* events: event types
         * are sent over the wire in GameEventWrapper */
        SpawnObject,
        DespawnObject,
        UnitEnterVehicle,
        UnitExitVehicle,
        ServerDisconnected,
        SpawnEffect,
        WeaponFire,
        ObjectHit,
        Tick,
        SimulationPause,
        PlayerTickInput,
        EquipWeapon,
        CinematicCamera,
        AreaDamage,
        UnitVitality,
        ShieldDepleted,
        SetPermutation,
        UnitKilled,
        UnitRejoined,
        RespawnUnit,
        GameWon,
        Checkpoint,
        WorldSave,
        WorldRestore,
        DeviceSync,
        SyncPoint,
        MapGame,
        EnlistActor,
        PlayerEffect,
        Announce,
        FlagCommand,
        FlagTouch,
        KillFeed,
        ScriptCall,
        ChatSay,
        ChatLine,
        PostgameChoice,
        PlayerSuspend,
        WorldReady,
        PlayerHop,
        LobbyDelay,
        FramePressure,
        FrameCause,
        ServerPassword,
        KickPlayer,
        ImpactEffect,
        PowerUp,
        ProjectileFlight,
    };

    EventType type{None};
};

/*! The game a map being loaded comes from: sent once its loader takes it,
 * before anything of it is loaded */
struct MapGameEvent
{
    static constexpr auto event_type = GameEvent::MapGame;

    enum game_t : libc_types::u8
    {
        halo1,
        halo2,
        halo3,
    } game{halo1};
};

/*! A tag in whichever game's map is loaded: the game, and the tag's handle
 * there. The classes say which tags it may name */
template<blam::tag_class_t... Classes>
struct GameTag
{
    MapGameEvent::game_t game{MapGameEvent::halo1};
    libc_types::u32      tag{0xFFFFFFFF};

    template<std::endian E, blam::tag_class_t... Other>
    static constexpr GameTag of(
        MapGameEvent::game_t game, blam::basic_tag_index<E, Other...> const& id)
    {
        return {game, id.value()};
    }

    constexpr bool valid() const
    {
        return tag != 0xFFFFFFFF;
    }

    /*! Game in the top bits (0x4831 Halo 1, 0x4832 Halo 2, 0x4833 Halo 3),
     * tag below */
    constexpr libc_types::u64 key() const
    {
        return (static_cast<libc_types::u64>(0x4831 + game) << 48) | tag;
    }

    constexpr bool operator==(GameTag const&) const = default;
};

/*! Identifies the tag data a peer has loaded, and the game it is from. Tag
 *  ids and object classes are only meaningful across peers when these agree. */
struct MapFingerprint
{
    libc_types::u32 tag_hash[2]{}; /*!< FNV-1a 64 over (classes, id, name) of every tag */
    libc_types::u32 tag_count{0};
    libc_types::u32 base_tag{0};
    /*! On the wire, so a whole word */
    libc_types::u32 game{MapGameEvent::halo1};

    bool operator==(MapFingerprint const&) const = default;
};

static_assert(sizeof(MapFingerprint) == 20);

/*! Builds a fingerprint's tag hash, tag by tag */
struct tag_hasher_t
{
    libc_types::u64 hash{0xcbf29ce484222325};
    libc_types::u32 count{0};

    void update(void const* data, size_t size)
    {
        auto const* bytes = static_cast<libc_types::u8 const*>(data);
        for(size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001b3;
    }

    MapFingerprint finish(MapGameEvent::game_t game, libc_types::u32 base_tag) const
    {
        return {
            .tag_hash  = {static_cast<libc_types::u32>(hash), static_cast<libc_types::u32>(hash >> 32)},
            .tag_count = count,
            .base_tag  = base_tag,
            .game      = game,
        };
    }
};

/*! A map's world is loaded and can be spawned into, whichever game it is
 * from: sent once, after the loader has placed the local players */
struct WorldReadyEvent
{
    static constexpr auto event_type = GameEvent::WorldReady;

    /*! Where a player may start: at its feet, facing `yaw` (radians) */
    struct start_t
    {
        static constexpr libc_types::u16 any_team = 0xFFFF;

        Vecf3           position{};
        libc_types::f32 yaw{0.f};
        libc_types::u16 team{any_team};
        /*! The game types it is for */
        std::array<blam::scn::gamemode_t, 4> types{blam::scn::gamemode_t::all_games};
    };

    /*! An oriented box: from `position` along forward, left and up by `extents` */
    struct volume_t
    {
        Vecf3 forward{1.f, 0.f, 0.f};
        Vecf3 up{0.f, 0.f, 1.f};
        Vecf3 position{};
        Vecf3 extents{};

        bool contains(Vecf3 const& point) const
        {
            Vecf3 const to = point - position;
            Vecf3 const in(glm::dot(to, forward), glm::dot(to, glm::cross(up, forward)), glm::dot(to, up));
            return glm::all(glm::greaterThanEqual(in, glm::min(extents, Vecf3(0.f)))) &&
                   glm::all(glm::lessThanEqual(in, glm::max(extents, Vecf3(0.f))));
        }
    };

    MapGameEvent::game_t game{MapGameEvent::halo1};
    /*! Halo 2 and 3's; Halo 1's peers go by MapLoadFinished */
    std::string          map_name{}; /*!< Its file's, without extension */
    MapFingerprint       fingerprint{};
    blam::maptype_t      type{blam::maptype_t::ui};
    std::vector<start_t> starts{};
    std::vector<volume_t> kills{}; /*!< Who enters one dies */
};

struct MapLoadEvent
{
    static constexpr auto event_type = GameEvent::MapLoadStart;

    enum Origin
    {
        Local,
        Remote,
    } origin{Local};

    std::optional<platform::url::Url> directory{};
    std::optional<platform::url::Url> file{};
    /*! Which game the file is from, once its header has been read */
    std::optional<MapGameEvent::game_t> game{};
};

struct MapLoadByNameEvent
{
    static constexpr auto event_type = GameEvent::MapLoadByName;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    blam::bl_string      map_name;
    MapGameEvent::game_t game{MapGameEvent::halo1}; /*!< Whose directory it is in */
    libc_types::u8       padding[3]{};
};

struct MapRequestListingEvent
{
    static constexpr auto event_type = GameEvent::MapRequestListing;

    /* Switches the game's map directory before listing */
    std::optional<platform::url::Url> directory{};
    MapGameEvent::game_t              game{MapGameEvent::halo1};
};

struct MapListingEvent
{
    static constexpr auto event_type = GameEvent::MapListing;

    platform::url::Url              directory;
    std::vector<platform::url::Url> maps;
    MapGameEvent::game_t            game{MapGameEvent::halo1}; /*!< Whose directory it is */
    platform::url::Url              bitmap_file;
    platform::url::Url              sound_file;
    platform::url::Url              loc_file;
    bool                            remember{false};
};

struct MapDataLoadEvent
{
    static constexpr auto event_type = GameEvent::MapDataLoad;

    semantic::BytesConst map;
};

template<typename V>
struct MapLoadFinishedEvent
{
    static constexpr auto event_type = GameEvent::MapLoadFinished;

    blam::map_container<V>*      container;
    std::string                  map_name{};
    std::string                  map_title{};
    std::optional<blam::map_ptr> bitmaps{};
};

struct MapDataReadyEvent
{
    static constexpr auto event_type = GameEvent::MapDataReady;
};

template<typename V>
struct MapChangedEvent
{
    static constexpr auto event_type = GameEvent::MapChanged;

    blam::map_container<V>&       container;
    blam::scn::scenario<V> const* scenario{nullptr};
};

struct ClusterChangedEvent
{
    static constexpr auto event_type = GameEvent::ClusterChanged;

    BSPItem const* bsp{nullptr};
    u32            cluster{std::numeric_limits<u32>::max()};
};

struct SkyboxChangedEvent
{
    static constexpr auto event_type = GameEvent::SkyboxChanged;
};

struct WeatherChangedEvent
{
    static constexpr auto event_type = GameEvent::WeatherChanged;
};

struct MountModelEvent
{
    static constexpr auto event_type = GameEvent::MountModel;
    blam::tagref_typed_t<blam::tag_class_t::mod2> model;
    u64                                           entity_id{0};
    bool                                          first_person{false};
};

/*! A player's biped takes a weapon in hand, by its tag id */
struct EquipWeaponEvent
{
    static constexpr auto event_type = GameEvent::EquipWeapon;

    enum how_t : libc_types::u8
    {
        draw,      /*!< Into the hand; the one there is slung if there is room */
        replicate, /*!< What its peer says it carries, `slung` included */
        pick_up,   /*!< Off the ground: ammo if carried, else as draw, dropping
                        what does not fit */
        remove,    /*!< Taken away: out of its hands, the slung one drawn */
        drop,      /*!< Let go of: onto the ground before it */
    };

    u64               entity_id{0};
    blam::tag_index<> weapon{};
    blam::tag_index<> slung{};
    how_t             mode{draw};
    libc_types::f32   age{0.f}; /*!< pick_up: the battery it was left with */
    /*! pick_up: the rounds it hands over, loaded then reserve */
    std::array<libc_types::u16, 2> rounds{};
};

struct SpawnBipedEvent
{
    static constexpr auto event_type = GameEvent::SpawnBiped;
    blam::tagref_typed_t<blam::tag_class_t::bipd> biped;
    u32                                           player_idx{0};
    u32                                           tags{};
};

struct SpawnBSPEvent
{
    static constexpr auto event_type = GameEvent::SpawnBSP;
    u32                   section_id{};
};

struct SpawnEquipmentEvent
{
    static constexpr auto event_type = GameEvent::SpawnEquipment;
};

struct SpawnModelEvent
{
    static constexpr auto event_type = GameEvent::SpawnModel;
    blam::tagref_typed_t<blam::tag_class_t::mod2> model;

    // TODO: Add param for which variant, eg. marine variant
    blam::mod2::mod2_lod max_lod_level{};
};

/*! Where a scenario-placed object sits in the scenario */
enum class ScenarioGroup : libc_types::u8
{
    None,
    /* Static, loaded by every peer */
    Scenery,
    LightFixture,
    Machine,
    Control,
    /* Dynamic, spawned by the server */
    Vehicle,
    Biped,
    Equipment,
    Weapon,
    NetgameEquipment,
};

/*!
 * \brief Spawn any object tag (obje subclass: bipd, vehi, weap, eqip, scen,
 * mach, ctrl, lifi, garb, ...) into the world.
 *
 * Same event for local and replicated spawns. On a server, Networking stamps
 * net_id on Local spawns and replicates them; Remote spawns came from the
 * server and are never sent back. net_id == 0 means local-only.
 */
struct SpawnObjectEvent
{
    static constexpr auto event_type = GameEvent::SpawnObject;

    /* Server-assigned ids live above this. Below it, the id addresses a
     * scenario instance, which every (verified) peer resolves from its own
     * map: group << 24 | index << 8 | sub */
    static constexpr libc_types::u32 dynamic_net_id_base = 0x80000000;

    static constexpr libc_types::u32 scenario_net_id(
        ScenarioGroup group, libc_types::u32 index, libc_types::u32 sub = 0)
    {
        return (static_cast<libc_types::u32>(group) << 24) |
               ((index & 0xFFFF) << 8) | (sub & 0xFF);
    }

    /* A client's stand-in for an object it asked the server to spawn,
     * removed once the server answers: impostor base | request id */
    static constexpr libc_types::u32 impostor_net_id_base = 0xF0000000;

    static constexpr bool is_impostor(libc_types::u32 net_id)
    {
        return net_id >= impostor_net_id_base;
    }

    /* What a client may ask the server for; anything else is rejected */
    static constexpr std::array<blam::tag_class_t, 4> client_requestable = {{
        blam::tag_class_t::proj,
        blam::tag_class_t::weap,
        blam::tag_class_t::eqip,
        blam::tag_class_t::garb,
    }};

    static bool is_client_requestable(blam::tag_t const& tag)
    {
        for(auto cls : client_requestable)
            if(tag.matches(cls))
                return true;
        return false;
    }

    static constexpr ScenarioGroup scenario_group(libc_types::u32 net_id)
    {
        if(net_id >= dynamic_net_id_base)
            return ScenarioGroup::None;
        return static_cast<ScenarioGroup>(net_id >> 24);
    }

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    blam::tagref_t       object{};
    Vecf3                position{};
    Quatf                rotation{1.f, 0.f, 0.f, 0.f};
    libc_types::u32      net_id{0};

    /* Only the server creates these. A replica defers scenario objects, and
     * for anything else spawns an impostor and asks the server for it */
    bool server_owned{false};
    /* Set on a replica for server_owned requests, which are then dropped */
    bool deferred{false};

    /* Created by an effect, which every peer plays itself: never replicated */
    bool            local_only{false};
    libc_types::u64 owner{0};   /*!< Projectiles: the body they leave through */
    libc_types::u64 shooter{0}; /*!< Projectiles: the player who fired them */
    libc_types::f32 power{1.f}; /*!< And how much of their damage they do */
    libc_types::u64 target{0};  /*!< Projectiles: the unit guided ones seek */
    bool            gate{false}; /*!< Projectiles: out of a gate, GravityStorm draws it */
    Vecf3           velocity{};         /*!< wu/s, bodies with mass */
    Vecf3           angular_velocity{}; /*!< rad/s */
    libc_types::f32 lifetime{0.f};      /*!< seconds, 0 = until despawned */
    blam::tagref_t  held{};             /*!< A unit's weapon in hand */
    libc_types::f32 age{0.f};           /*!< A weapon's battery spent, 0 to 1 */
    /*! A weapon's rounds, loaded then reserve; none for what its magazine starts with */
    std::optional<std::array<libc_types::u16, 2>> rounds;
    /*! Dropped by a unit: tidied away once it has lain a while */
    bool litter{false};
    /*! Plays its creation effect, or the players' respawn effect if it has none */
    bool announce{false};
    /*! Forge: a spawn point, its item back on the item timer once taken */
    bool respawns{false};
    /*! Forge: placed there, kept in its layout */
    bool            forged{false};
    libc_types::f32 scale{1.f}; /*!< Model::scale */
    /*! Forge: the animation it is posed in, and the frame it holds; -1 plays it */
    libc_types::i32 pose{-1}, pose_frame{-1};

    /*! A unit's own change colours, see Model::change_colors */
    std::array<libc_types::u32, 4> change_colors{};
    bool camouflaged{false}; /*!< A unit born under active camouflage */
    /*! The model permutation number it asks for, as placements do; 0 = random */
    libc_types::u16 permutation{0};
};

struct DespawnObjectEvent
{
    static constexpr auto event_type = GameEvent::DespawnObject;

    libc_types::u32 net_id{0};
};

/*! Plays an effe (or a lone snd!) at a point, or on an entity's markers.
 *  Local only: every peer plays the effects of what it simulates. */
struct SpawnEffectEvent
{
    static constexpr auto event_type = GameEvent::SpawnEffect;

    blam::tagref_t  effect{};
    Vecf3           position{};
    Vecf3           direction{1.f, 0.f, 0.f}; /*!< Forward, e.g. a surface normal */
    Vecf3           velocity{};               /*!< Inherited by what it creates */
    libc_types::u64 parent{0};                /*!< Followed while it plays */
    /*! Where a location's marker is missing on the parent, e.g. the gun in
     *  hand behind a first-person view */
    libc_types::u64 marker_parent{0};
    /*! Another view of an effect played elsewhere: only what is seen */
    bool visuals_only{false};
    libc_types::u64 shooter{0}; /*!< Whose shot it is: blamed for the damage it does */
    libc_types::f32 power{1.f}; /*!< How much of its damage it does */
    /*! How what struck was travelling, for an impact's incident and
     *  reflection locations; zero for none */
    Vecf3 incident{};
};

/*! A simulation tick passed (TickClock). Raised in order, a few per frame
 *  at most; subscribers take them queued and step once for each */
struct TickEvent
{
    static constexpr auto event_type = GameEvent::Tick;

    libc_types::u64 tick{0};
    libc_types::f32 seconds{0.f};
    /*! Time jumped to this tick: step once, don't make up the gap */
    bool resync{false};
};

/*! What a player's controls ask for, by intent rather than by button */
enum class InputIntent : libc_types::u32
{
    none = 0x0,
    fire = 0x1,
    grab = 0x2,
    use  = 0x4,
    jump = 0x8,
    /* Presses, acted on once each */
    swap    = 0x10,
    reload  = 0x20,
    grenade = 0x40,
    melee   = 0x80,
    /* Held */
    crouch = 0x100,
    /* Press: the next grenade type */
    grenade_switch = 0x200,
    /* Press: the flashlight on or off */
    flashlight = 0x400,
};

C_FLAGS(InputIntent, libc_types::u32)

/*! One tick of a player's input, as a server would replay it. Raised
 *  Local for every tick by the seat's controller, Remote on the server */
struct PlayerTickInputEvent
{
    static constexpr auto event_type = GameEvent::PlayerTickInput;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    libc_types::u64      player{0};
    libc_types::u32      player_idx{0};
    libc_types::u64      tick{0};
    Vecf2                move{};    /*!< Forward and right, -1..1 */
    Vecf2                look{};    /*!< Device look, summed over the tick */
    Quatf                view{1.f, 0.f, 0.f, 0.f}; /*!< Camera after it */
    InputIntent          intents{InputIntent::none}; /*!< Held */
    bool resync{false}; /*!< The clock skipped ahead to this tick */
};

/*! A script's shake of the players' views: its limits, and its intensity
 *  ramped up or down over some seconds */
struct PlayerEffectEvent
{
    static constexpr auto event_type = GameEvent::PlayerEffect;

    enum kind_t : libc_types::u8
    {
        max_translation, /*!< wu */
        max_rotation,    /*!< degrees, yaw pitch roll */
        start,           /*!< value.x the intensity, reached over seconds */
        stop,            /*!< back to none over seconds */
    } kind{start};

    Vecf3           value{};
    libc_types::f32 seconds{0.f};
};

/*! Stops or restarts the simulation clock; drawing carries on */
struct SimulationPauseEvent
{
    static constexpr auto event_type = GameEvent::SimulationPause;

    bool paused{true};
};

/*! A trigger pulled. Raised Local by the shooter's peer, which Networking
 *  relays; every peer plays the projectiles and the firing effect itself */
struct WeaponFireEvent
{
    static constexpr auto event_type = GameEvent::WeaponFire;
    /*! How far ahead of the eye a shot leaves, without a muzzle to leave from */
    static constexpr libc_types::f32 muzzle_distance = .4f;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    blam::tagref_t       weapon{};  /*!< weap, Halo 1's */
    GameTag<blam::tag_class_t::weap> id{}; /*!< Any game's weapon */
    libc_types::u64      shooter{0}; /*!< Player entity */
    libc_types::u64      vehicle{0}; /*!< Whose weapon it is, 0 = held */
    libc_types::u32      player_idx{0};
    libc_types::u32      seed{0}; /*!< Spread, the same on every peer */
    libc_types::u16      trigger{0};
    bool                 thrown{false}; /*!< By hand: `weapon` is the grenade's proj */
    bool                 melee{false};  /*!< A strike with `weapon`, nothing fired */
    bool                 windup{false}; /*!< A strike begun: its swing plays, nothing lands yet */
    bool                 gate{false};   /*!< Out of a gravity rifle's gate: no gun's, so nothing kicks */
    bool                 zoomed{false}; /*!< Through a scope: a trigger with error only unzoomed has none */
    libc_types::f32      error{0.f};    /*!< How far held fire has spread it, 0 to 1 of the error angles */
    libc_types::f32      power{1.f};    /*!< How much of its damage it does: AI weapons do less */
    Vecf3                position{};           /*!< Where projectiles leave */
    Vecf3                direction{1.f, 0.f, 0.f}; /*!< Aim, before spread */
    libc_types::u64      target{0}; /*!< The unit the reticle rested on, which guided shots seek */
    /*! The tick the shooter saw others at; the authority traces bipeds
     *  back there */
    std::optional<libc_types::u64> view_tick{};
    /*! And `target`, played back on its own delay, at this one */
    std::optional<libc_types::u64> target_tick{};
};

/*! A shot struck an object or a biped, as the authority (the server, or a
 *  peer on its own) decides. Every peer gets each hit once, replicas as
 *  Remote: what shields, health and damage go by */
/*! A unit has taken a powerup from a Halo 2/3 map; Halo 1's come with
 * EquipWeaponEvent */
struct PowerUpEvent
{
    static constexpr auto event_type = GameEvent::PowerUp;

    u64             unit{0};
    blam::powerup_t powerup{};
};

/*! A Halo 2/3 effect played where a shot lands, local only; Halo 1's go
 * through SpawnEffectEvent */
struct ImpactEffectEvent
{
    static constexpr auto event_type = GameEvent::ImpactEffect;

    GameTag<blam::tag_class_t::effe> effect{};
    Vecf3                            position{};
    Vecf3                            normal{0.f, 0.f, 1.f};
    Vecf3                            incoming{0.f}; /*!< The shot's travel, 0 when unknown */
};

/*! A Halo 2/3 projectile's effect flying from the barrel to where the shot
 * lands, for drawing; local only */
struct ProjectileFlightEvent
{
    static constexpr auto event_type = GameEvent::ProjectileFlight;

    GameTag<blam::tag_class_t::effe, blam::tag_class_t::cont, blam::tag_class_t::MGS2> effect{}; /*!< Effect, contrail or light volume */
    Vecf3 from{};
    Vecf3                            to{};
    libc_types::f32                  speed{0.f}; /*!< World units per second */
    bool from_view{false}; /*!< A local seat's own: drawn from its view model's barrel */
};

struct ObjectHitEvent
{
    /*! Another game's shot: its damage, -1 for Halo 1's (which goes by `damage`) */
    libc_types::f32 amount{-1.f};
    blam::damage_kind_t kind{};   /*!< Another game's: what it deals */
    static constexpr auto event_type = GameEvent::ObjectHit;
    static constexpr libc_types::u32 no_player = 0xFFFFFFFF;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    blam::tagref_t       projectile{}; /*!< proj */
    blam::tagref_t       damage{};     /*!< jpt!, its impact damage */
    libc_types::u64      target{0};    /*!< Entity struck */
    libc_types::u64      shooter{0};   /*!< Player entity, 0 if unknown */
    libc_types::f32      power{1.f};   /*!< How much of the damage lands */
    libc_types::u32      target_player{no_player};
    libc_types::u32      shooter_player{no_player};
    Vecf3                point{};
    Vecf3                normal{};
    Vecf3                direction{}; /*!< Of travel */
    libc_types::i16      part{-1};    /*!< Collision node, -1 if unknown */
    bool                 head{false};
    bool                 hitscan{false}; /*!< Resolved as the trigger was pulled */
    bool                 behind{false};  /*!< A melee strike on its back */
};

/*! An effect's jpt! part going off: whatever is near takes some of it */
struct AreaDamageEvent
{
    static constexpr auto event_type = GameEvent::AreaDamage;

    blam::tagref_t  damage{}; /*!< jpt! */
    Vecf3           position{};
    libc_types::u64 shooter{0}; /*!< Player entity, 0 if unknown */
    libc_types::f32 power{1.f}; /*!< How much of the damage it does */
    /*! Another game's blast: its damage at the core, -1 for Halo 1's (which goes by `damage`) */
    libc_types::f32 amount{-1.f};
    Vecf2           radius{0.f}; /*!< Another game's: full damage within x, none past y */
    libc_types::f32 push{0.f};   /*!< Another game's: speed it throws things at */
    blam::damage_kind_t kind{};  /*!< Another game's: what it deals */
};

/*! A unit's body and shield as the authority has them, fractions of its coll
 *  tag's maxima. Replicas take them as given */
/*! A unit's shield gone, or back: what its tags turn off and on for that */
/*! object_set_permutation: a region of an object (all of them when empty)
 *  shows the permutation of that name */
struct SetPermutationEvent
{
    static constexpr auto event_type = GameEvent::SetPermutation;

    libc_types::u64 object{0};
    std::string     region;
    std::string     permutation;
    std::string     from; /*!< Only regions now showing this permutation */
    /*! In place of a name: every region's permutation, as Model keeps them */
    std::optional<libc_types::u32> all;
};

struct ShieldDepletedEvent
{
    static constexpr auto event_type = GameEvent::ShieldDepleted;

    libc_types::u64 unit{0};
    bool            depleted{true};
};

struct UnitVitalityEvent
{
    static constexpr auto event_type = GameEvent::UnitVitality;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    libc_types::u64      unit{0};
    libc_types::u32      player{ObjectHitEvent::no_player};
    libc_types::f32      body{1.f};
    libc_types::f32      shield{1.f};
    /*! Raised Local by another than the damage system (a script, a carrier
     *  at its target), a death the authority carries out */
    bool                 dead{false};
    bool                 violent{false}; /*!< Killed hard: a loud last cry */
    /*! Brought back: its owner moves it here, facing this way */
    std::optional<Vecf3> respawn_at{};
    libc_types::f32      respawn_facing{0.f};
    bool                 arrived{false}; /*!< With the respawn effect */
    bool                 fresh{false};   /*!< A respawn, not a checkpoint: starts over equipped */
    libc_types::f32      overcharge_decay{0.f}; /*!< BipedStatus' */
    bool destroyed{false}; /*!< Dead and gone: its coll's destroyed effect plays */
    /*! The killing blow, or one it flinched from, as BipedStatus has it */
    Vecf3          blow{};
    libc_types::u8 blow_flags{0};
    bool           ping{false}; /*!< Alive: `blow` is one to flinch from */
    libc_types::f32 stun{0.f}; /*!< BipedStatus' */
    libc_types::f32 stun_time{0.f};
};

/*! A player's seat came back into the game after leaving it; it waits to
 *  respawn like the dead do, without counting a death */
struct UnitRejoinedEvent
{
    static constexpr auto event_type = GameEvent::UnitRejoined;

    libc_types::u64 unit{0};
};

/*! A unit died, as the authority decided; who did it, when a player */
struct UnitKilledEvent
{
    static constexpr auto event_type = GameEvent::UnitKilled;

    /*! What did it: a player, a vehicle (driven by `killer`, or no one),
     *  or anything else, which Halo calls the guardians */
    enum cause_t : libc_types::u8
    {
        other,
        player_cause,
        vehicle,
    };

    libc_types::u64 unit{0};
    libc_types::u32 player{ObjectHitEvent::no_player}; /*!< When a player died */
    libc_types::u32 killer{ObjectHitEvent::no_player}; /*!< A player, if one did it */
    cause_t         cause{other};
};

/*! Testing: a script function called by name, its arguments as written in
 *  the map's scripts (names, numbers) */
struct ScriptCallEvent
{
    static constexpr auto event_type = GameEvent::ScriptCall;

    std::string              function;
    std::vector<std::string> args;
};

/*! A player's death, as the kill messages tell it: from the authority, and
 *  on to everyone */
struct KillFeedEvent
{
    static constexpr auto event_type = GameEvent::KillFeed;

    libc_types::u32           victim{0};
    libc_types::u32           killer{ObjectHitEvent::no_player};
    UnitKilledEvent::cause_t  cause{UnitKilledEvent::other};
    bool                      remote{false}; /*!< Came from the server */
};

/*! A local player says something; Networking takes it to the server, or
 *  straight to the HUD in a game without one */
struct ChatSayEvent
{
    static constexpr auto event_type = GameEvent::ChatSay;

    libc_types::u32 player_idx{0};
    std::string     text; /*!< UTF-8 */
};

/*! A chat line to show, as the server relayed it */
struct ChatLineEvent
{
    static constexpr auto event_type = GameEvent::ChatLine;

    libc_types::u32 player_idx{0};
    std::string     text; /*!< UTF-8, checked */
};

/*! The multiplayer announcer here: one of matg's multiplayer sounds */
struct AnnounceEvent
{
    static constexpr auto event_type = GameEvent::Announce;

    libc_types::u16 sound{0}; /*!< Into matg's multiplayer sounds */
    /*! The local player it is for, heard from their side of a split screen */
    std::optional<libc_types::u32> player{};
};

/*! The game type's rules move a capture-the-flag flag (authority only) */
struct FlagCommandEvent
{
    static constexpr auto event_type = GameEvent::FlagCommand;

    enum kind_t : libc_types::u8
    {
        reset,  /*!< Back to its base, out of anyone's hands */
        give,   /*!< Into a player's hands */
        remove, /*!< Out of play until reset */
    } kind{reset};

    libc_types::u16 team{0};
    libc_types::u32 player{0};
};

/*! A player came within reach of a flag lying on the ground (authority) */
struct FlagTouchEvent
{
    static constexpr auto event_type = GameEvent::FlagTouch;

    libc_types::u16 team{0};
    libc_types::u32 player{0};
};

/*! A unit spawned outside the scripts (a carrier's infection forms) joins
 *  a squad as an actor, answering to the names `like` does. Local only */
struct EnlistActorEvent
{
    static constexpr auto event_type = GameEvent::EnlistActor;

    libc_types::u32 net_id{0};
    blam::tagref_t  variant{}; /*!< actv */
    libc_types::u32 like{0};   /*!< Net id of the actor whose squad it joins */
    libc_types::i16 encounter{-1};
    libc_types::i16 squad{-1};
    libc_types::u16 team{0};
    Vecf3           post{};
};

/*! Brings a dead unit back at full health, there; or, restoring a
 *  checkpoint, puts any unit there with the health it had */
struct RespawnUnitEvent
{
    static constexpr auto event_type = GameEvent::RespawnUnit;

    libc_types::u64 unit{0};
    Vecf3           position{};
    libc_types::f32 facing{0.f};
    bool            restore{false};
    libc_types::f32 body{1.f};
    libc_types::f32 shield{1.f};
    bool            arrive{false}; /*!< Plays the respawn effect there */
    bool            place{false};  /*!< Moves a living unit too, as a fresh spawn */
};

/*! A level's script says it is finished */
struct GameWonEvent
{
    static constexpr auto event_type = GameEvent::GameWon;

    f32 linger{0.f}; /*!< Seconds its closing music still plays */
};

/*! A level's script asks for a checkpoint */
struct CheckpointEvent
{
    static constexpr auto event_type = GameEvent::Checkpoint;

    /*! Seconds to wait for a quiet moment; 0 saves now, infinity waits */
    libc_types::f32 timeout{8.f};
    bool            cancel{false}; /*!< game_save_cancel: drop the one waiting */
};

/*! The game mode takes a checkpoint: every system keeps what it owns */
struct WorldSaveEvent
{
    static constexpr auto event_type = GameEvent::WorldSave;
};

/*! ... and goes back to it: every system puts it back */
struct WorldRestoreEvent
{
    static constexpr auto event_type = GameEvent::WorldRestore;
};

/*! A scripted scenario reached a named point (`released` false), or every
 *  peer has and it may go on (`released` true) */
struct SyncPointEvent
{
    static constexpr auto event_type = GameEvent::SyncPoint;

    std::string     name;
    libc_types::u32 peers{0}; /*!< Clients the server waits for at least */
    bool            released{false};
};

/*! Where the server tells a device or a device group to be; replicas take
 *  it as given */
struct DeviceSyncEvent
{
    static constexpr auto event_type = GameEvent::DeviceSync;

    MapLoadEvent::Origin origin{MapLoadEvent::Local};
    libc_types::i16      group{-1}; /*!< A group's value, else a device's */
    libc_types::f32      value{0.f};
    libc_types::u64      device{0};
    libc_types::f32      position_target{0.f};
    libc_types::f32      power_target{1.f};
    libc_types::u32      snap{0};
};

/*! A unit takes a seat in a vehicle, as the unit_enter_vehicle script
 *  function and a player's use button do. Seats are looked up by label as
 *  scripts name them; an empty label takes the first driver's seat. */
struct UnitEnterVehicleEvent
{
    static constexpr auto event_type = GameEvent::UnitEnterVehicle;

    libc_types::u64 unit{0};    /*!< Player entity */
    libc_types::u64 vehicle{0}; /*!< Vehicle entity */
    blam::bl_string seat{};
    /*! The seat picked, when known; labels repeat on some vehicles */
    libc_types::i16 seat_index{-1};
};

/*! The unit_exit_vehicle script function, a rider pressing use, or a player
 *  asking an NPC out of its seat */
struct UnitExitVehicleEvent
{
    static constexpr auto event_type = GameEvent::UnitExitVehicle;

    libc_types::u64 unit{0}; /*!< Player entity, or an NPC that yields its seat */
};

/*! Plays an animation from an entity's own graph, as custom_animation does
 *  for scripts. Composes by the animation's own type: a base one crossfades
 *  in and holds off the unit's own movement until it ends, a replacement
 *  plays in the action slot, an overlay on top. An empty name with no index
 *  fades the entity's custom animations out. */
struct PlayModelAnimationEvent
{
    static constexpr auto event_type = GameEvent::PlayModelAnimation;

    libc_types::u64 entity{0};
    std::string     name{};       /*!< e.g. "stand rifle melee" */
    libc_types::i32 animation{-1}; /*!< Index into the graph, wins over name */
    blam::antr::header const* graph{nullptr}; /*!< A cutscene's, else its own */

    bool            loop{false};
    libc_types::f32 fade{.2f}; /*!< Seconds to blend in, 0 = cut */
    libc_types::f32 time{0.f}; /*!< Seconds into the clip it starts at */
    libc_types::f32 rate{1.f};
    libc_types::f32 weight{1.f};
};

struct PlayerTeleportEvent
{
    static constexpr auto event_type = GameEvent::PlayerTeleport;

    libc_types::u64      entity_id{0};
    libc_types::u32      seat_idx{0};
    Vecf3                position{};
    std::optional<Quatf> rotation{};
};

/*! A client's player went through a teleporter on its own (predicted):
 *  the server checks it took the exit the server would have */
struct PlayerHopEvent
{
    static constexpr auto event_type = GameEvent::PlayerHop;

    libc_types::u64 entity_id{0};
    Vecf3           from{}; /*!< Eye before */
    Vecf3           to{};   /*!< Eye after */
};

/*! unit_suspended on a player: gravity stops acting on its body */
struct PlayerSuspendEvent
{
    static constexpr auto event_type = GameEvent::PlayerSuspend;

    libc_types::u64 entity_id{0};
    bool            suspended{false};
};

struct PlayerCameraLerpEvent
{
    static constexpr auto event_type = GameEvent::PlayerCameraLerp;

    libc_types::u32           seat_idx{0};
    Vecf3                     position{};
    std::optional<Quatf>      rotation{};
    std::chrono::milliseconds duration{};
    /*! Moves the cutscene camera rather than the player's own */
    bool                           cinematic{false};
    std::optional<libc_types::f32> fov{}; /*!< degrees */
    /*! Held in this entity's space, following it */
    libc_types::u64 relative_to{0};
};

/*! camera_control: a seat's view handed to the cutscene camera, or back */
struct CinematicCameraEvent
{
    static constexpr auto event_type = GameEvent::CinematicCamera;

    libc_types::u32 seat_idx{0};
    bool            control{false};
};

struct ServerConnectEvent
{
    static constexpr auto event_type = GameEvent::ServerConnect;

    enum ConnectType : libc_types::u32
    {
        Peer,
        Server,
        Listen,
    } type{Server};

    std::string remote;

    /* Only used with type == Listen: clients may use the free camera */
    bool allow_freecam{true};

    /* Only used with type == Server: join as a spectator */
    bool spectator{false};

    /* Only used with type == Listen: the name server lists show; empty =
     * the host player's */
    std::string server_name;

    /* Only used with type == Listen: if set, additionally register this
     * server with a webrtc-gateway fleet registry so browser clients can
     * reach it (see gateway_fleet_registration.h). Empty = don't
     * register. */
    std::string gateway_register_url;
    std::string gateway_server_id;

    /* Only used with type == Listen: the server's Ed25519 private key PEM
     * path, which signs its certificate and gateway metadata. Empty = a key
     * generated in memory for this run. */
    std::string gateway_auth_key;

    /* Only used with type == Server, and only for a remote that is a plain
     * address rather than a gateway join URL (which carries the key in its
     * fragment): the server's Ed25519 public key, base64. When set, the
     * connection requires a certificate signed by it. */
    std::string server_public_key;

    /* Never use a direct route, in either role, both as server and client */
    bool relay_only{false};

    /* Listen: what a client must send to join. Server: what to send, only
     * to a server whose key the address pins. Empty = none */
    std::string password;

    /* Only used with type == Listen: how many connections it takes */
    static constexpr libc_types::u32 default_max_clients = 256;
    libc_types::u32 max_clients{default_max_clients};
};

struct ServerConnectedEvent
{
    static constexpr auto event_type = GameEvent::ServerConnected;

    std::string     remote;
    libc_types::u32 seed{0}; /* RNG seed, to keep systems in sync */
};

struct ServerCameraControl
{
    static constexpr auto event_type = GameEvent::ServerCameraControl;

    enum RequestType : libc_types::u32
    {
        None,
        RequestCameraFocus,
        OverrideCamera,
    } request{None};

    libc_types::u32             target_player{0xFFFF};
    typing::vector_types::Vecf4 position{};
    Quatf                       rotation{};
};

struct ServerDisconnectEvent
{
    static constexpr auto event_type = GameEvent::ServerDisconnect;
};

/*! Hosting: what joiners must give from now on, empty for none; who has joined stays */
struct ServerPasswordEvent
{
    static constexpr auto event_type = GameEvent::ServerPassword;

    std::string password;
};

/*! Hosting: removes a player, and with them who shares their connection */
struct KickPlayerEvent
{
    static constexpr auto event_type = GameEvent::KickPlayer;

    libc_types::u32 player_idx{0};
};

/*! A joined player's X in a lobby counting down: the host calls it off */
struct LobbyDelayEvent
{
    static constexpr auto event_type = GameEvent::LobbyDelay;

    libc_types::u8 unused{0};
};

/*! A button pressed on the postgame carnage report */
struct PostgameChoiceEvent
{
    static constexpr auto event_type = GameEvent::PostgameChoice;

    bool pick_game{false}; /*!< A: on to another game; else B: quit */
};

/* The server went away, or ours couldn't start; only host_left is a clean
 * close */
struct ServerDisconnectedEvent
{
    static constexpr auto event_type = GameEvent::ServerDisconnected;

    enum reason_t : libc_types::u8
    {
        host_left,
        join_failed,     /*!< Never got in */
        connection_lost, /*!< Timed out while connected */
        closed,          /*!< Closed by the peer for another reason */
        hosting_failed,  /*!< Ours couldn't take players */
    } reason{closed};
    std::string message; /*!< What went wrong, for the player */
    std::string detail;  /*!< GNS's end reason text */

    std::optional<ServerConnectEvent> wants_password; /*!< The join to repeat with one */
};

struct ServerJoinInfo
{
    static constexpr auto event_type = GameEvent::ServerJoinInfo;

    blam::bl_string_var<128> server_id; /*!< ID part of URL passed to gateway */
    blam::bl_string_var<64>  secret;    /*!< Secret for connect, if needed */
};

struct ServerStateUpdate
{
    static constexpr auto event_type = GameEvent::ServerStateUpdate;

    enum StateField : libc_types::u32
    {
        None,
        ServerName,
        PlayerCount,
        PlayerMaxCount,
        ServerJoinable,
        LobbyMap,  /*!< What the players gathering in a lobby will play */
        LobbyGame, /*!< A built-in variant, or -1 - the game type */
        LobbyCountdown, /*!< Seconds to the start, -1 when called off */
    } type{None};

    union
    {
        blam::bl_string string_field;
        libc_types::i32 num_field;
    };
};

struct ServerPlayerStateUpdate
{
    static constexpr auto event_type = GameEvent::ServerPlayerStateUpdate;

    enum StateField : libc_types::u32
    {
        None,
        Name,
    } type{None};

    libc_types::u32 index{0};

    union
    {
        blam::bl_string string_field;
        libc_types::i32 num_field;
    };
};

using GameEventBus = comp_app::BasicEventBus<GameEvent>;
