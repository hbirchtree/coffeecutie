#include "gx/wire_order.h"

#include "network/network_events.h"

#include <cstring>

namespace gx {

using namespace net_messages;

namespace {

/* A message's fields in order: a count and their width, b, h, w or d for 1,
 * 2, 4 or 8 bytes; padding counts as fields */
struct layout_t
{
    char const* fields;
    u32         size;
};

constexpr u32 width_of(char c)
{
    return c == 'd' ? 8 : c == 'w' ? 4 : c == 'h' ? 2 : 1;
}

template<typename Fn>
constexpr void each_run(char const* fields, Fn&& fn)
{
    while(*fields)
    {
        u32 count = 0;
        while(*fields >= '0' && *fields <= '9')
            count = count * 10 + (*fields++ - '0');
        fn(count ? count : 1, width_of(*fields++));
    }
}

template<typename T>
consteval layout_t layout(char const* fields)
{
    u32 size = 0;
    each_run(fields, [&](u32 count, u32 width) {
        if(size % width)
            throw "field out of alignment";
        size += count * width;
    });
    if(size != sizeof(T))
        throw "fields don't add up to the message";
    return {fields, sizeof(T)};
}

layout_t layout_of(MessageBase::Type type)
{
    switch(type)
    {
    case MessageBase::GameJoin:
        return layout<GameJoin>("32b5w");
    case MessageBase::GameLoadState:
        return layout<GameLoadState>("w");
    case MessageBase::PlayerJoin:
        return layout<PlayerJoin>("32b3w");
    case MessageBase::PlayerJoinConfirm:
        return layout<PlayerJoinConfirm>("2w");
    case MessageBase::GameLeave:
        return layout<GameLeave>("128b");
    case MessageBase::UpdatePermission:
        return layout<UpdatePermission>("w2h");
    case MessageBase::CameraSync:
        return layout<CameraSync>("12wd");
    case MessageBase::EntitySpawn:
        return layout<EntitySpawn>("24w");
    case MessageBase::PlayerSpawn:
        return layout<PlayerSpawn>("6w");
    case MessageBase::ObjectSync:
        return layout<ObjectSync>("d18w4h");
    case MessageBase::SpawnRequest:
        return layout<SpawnRequest>("14w2hw");
    case MessageBase::PlayerSync:
        return layout<PlayerSyncEntry>("32b6w");
    case MessageBase::MapVerify:
        return layout<MapVerify>("4w");
    case MessageBase::ClockSync:
        return layout<ClockSync>("4d");
    case MessageBase::SeatSync:
        return layout<SeatSync>("2w2hw");
    case MessageBase::RiderSync:
        return layout<RiderSync>("2w2hw");
    case MessageBase::DriveInput:
        return layout<DriveInput>("8w");
    case MessageBase::WeaponFire:
        return layout<WeaponFire>("d12w2h5wd");
    case MessageBase::ObjectHit:
        return layout<ObjectHit>("16wh2bw");
    case MessageBase::GrabInput:
        return layout<GrabInput>("14w");
    case MessageBase::GrabState:
        return layout<GrabState>("2w");
    case MessageBase::TickSync:
        return layout<TickSync>("4d2w");
    case MessageBase::TickInput:
        return layout<TickInput>("d12w");
    case MessageBase::ObjectImpact:
        return layout<ObjectImpact>("8w");
    case MessageBase::EquipmentSync:
        return layout<EquipmentSync>("4w4b4h4b");
    case MessageBase::WeaponPickup:
        return layout<WeaponPickup>("3w2h2w");
    case MessageBase::ObjectDespawn:
        return layout<ObjectDespawn>("w");
    case MessageBase::UnitVitality:
        return layout<UnitVitality>("14w");
    case MessageBase::GameStateSync:
        return layout<GameStateSync>("4b2w4h2w3h4b2bw3h2b2h");
    case MessageBase::GameScoreSync:
        return layout<GameScoreSync>("w4hw");
    case MessageBase::DeviceSync:
        return layout<DeviceSync>("w2h4w");
    case MessageBase::SyncPoint:
        return layout<SyncPoint>("60bw");
    case MessageBase::ObjectCensus:
        return layout<ObjectCensus>("2w");
    case MessageBase::ObjectRequest:
        return layout<ObjectRequest>("w");
    case MessageBase::NavPointSync:
        return layout<NavPointSync>("5w2hw2h24b");
    case MessageBase::KillFeed:
        return layout<KillFeed>("4w");
    case MessageBase::PlayerChat:
        return layout<PlayerChatMessage>("4w");
    case MessageBase::PlayerWarp:
        return layout<PlayerWarp>("2wd");
    case MessageBase::PlayerPlace:
        return layout<PlayerPlace>("10w");
    case MessageBase::ClientAuth:
        return layout<ClientAuth>("32b2w");
    case MessageBase::AuthChallenge:
        return layout<AuthChallenge>("32b");
    case MessageBase::GameRulesSync:
        return layout<GameRulesSync>("w4b2h4b");
    default:
        return {nullptr, 0};
    }
}

/* What a game event carries; text says whether its last field is a name */
layout_t layout_of(GameEvent::EventType type, bool text)
{
    switch(type)
    {
    case GameEvent::MapLoadByName:
        return layout<GameEventWrapper<MapLoadByNameEvent>>("2w32b");
    case GameEvent::ServerCameraControl:
        return layout<GameEventWrapper<ServerCameraControl>>("11w");
    case GameEvent::LobbyDelay:
        return layout<GameEventWrapper<LobbyDelayEvent>>("w4b");
    case GameEvent::ServerJoinInfo:
        return layout<GameEventWrapper<ServerJoinInfo>>("w192b");
    case GameEvent::ServerStateUpdate:
        return text ? layout<GameEventWrapper<ServerStateUpdate>>("2w32b")
                    : layout<GameEventWrapper<ServerStateUpdate>>("10w");
    case GameEvent::ServerPlayerStateUpdate:
        return text ? layout<GameEventWrapper<ServerPlayerStateUpdate>>("3w32b")
                    : layout<GameEventWrapper<ServerPlayerStateUpdate>>("11w");
    default:
        return {nullptr, 0};
    }
}

u32 swapped(u32 v)
{
    return __builtin_bswap32(v);
}

u8* swap_fields(u8* at, char const* fields)
{
    each_run(fields, [&](u32 count, u32 width) {
        for(u32 i = 0; i < count && width > 1; i++)
        {
            u8* const p = at + i * width;
            for(u32 b = 0; b < width / 2; b++)
                std::swap(p[b], p[width - 1 - b]);
        }
        at += count * width;
    });
    return at;
}

bool swap_message(void* message, u32 size, bool incoming)
{
    if(size < sizeof(MessageBase))
        return false;
    auto const word = [&](u32 offset) {
        u32 v = 0;
        if(offset + sizeof(v) <= size)
            std::memcpy(&v, static_cast<u8*>(message) + offset, sizeof(v));
        return incoming ? swapped(v) : v;
    };
    auto const type  = static_cast<MessageBase::Type>(word(offsetof(MessageBase, type)));
    u32 const  count = word(offsetof(MessageBase, num_values));

    layout_t of = layout_of(type);
    if(type == MessageBase::GameEvent)
    {
        auto const event = static_cast<GameEvent::EventType>(word(sizeof(MessageBase)));
        u32 const  field = word(sizeof(MessageBase) + sizeof(GameEvent));
        bool const text  = event == GameEvent::ServerPlayerStateUpdate
                               ? field == ServerPlayerStateUpdate::Name
                               : field == ServerStateUpdate::ServerName || field == ServerStateUpdate::LobbyMap;
        of = layout_of(event, text);
    }
    if(!of.fields || count > (size - sizeof(MessageBase)) / of.size)
        return false;

    u8* at = swap_fields(static_cast<u8*>(message), "4w");
    for(u32 i = 0; i < count; i++)
        at = swap_fields(at, of.fields);
    return true;
}

} // namespace

bool from_wire(void* message, u32 size)
{
    return swap_message(message, size, true);
}

bool to_wire(void* message, u32 size)
{
    return swap_message(message, size, false);
}

} // namespace gx
