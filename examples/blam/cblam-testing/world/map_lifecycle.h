#pragma once

#include "../components.h"
#include "../game_events.h"

#include <coffee/comp_app/file_mapper.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace world {

/*! Removes the placed world and resets physics, as a BSP switch does */
void clear_objects(compo::EntityContainer& container);

/*! Tears down the previous world, any game's, before a map loads */
void clear_world(compo::EntityContainer& container);

/*! Whether side caches are read by range: always on the web, on desktop
 * when the environment variable `env` is 1 */
bool side_pread(char const* env);

/*! A file in the same directory as the map being loaded */
platform::url::Url sibling_url(MapLoadEvent const& load, std::string_view name);

/*! Reads a ranged file as (offset, destination) */
inline auto pread_reader(std::shared_ptr<comp_app::FileMapper::RangedFile> file)
{
    return [file = std::move(file)](u64 offset, semantic::Span<u8> dst) {
        return file->read(offset, gsl::span<char>(reinterpret_cast<char*>(dst.data()), dst.size()));
    };
}

/*! Tells the game's map is starting to load, before any of it is */
inline void announce_game(compo::EntityContainer& container, MapGameEvent::game_t game)
{
    GameEvent    ev{GameEvent::MapGame};
    MapGameEvent map{.game = game};
    container.subsystem_cast<GameEventBus>().process(ev, &map);
}

/*! Tells the game's world is loaded and its local players are placed */
inline void announce_world_ready(compo::EntityContainer& container, WorldReadyEvent ready)
{
    cDebug("World '{}' ready: {} start points, {} kill volumes", ready.map_name, ready.starts.size(), ready.kills.size());
    GameEvent ev{GameEvent::WorldReady};
    container.subsystem_cast<GameEventBus>().process(ev, &ready);
}

/*! The fingerprint of a Halo 2 or 3 map's tags, by either's container;
 * `identify` gives a tag's class and id */
template<typename Map, typename Identify>
MapFingerprint fingerprint_of(MapGameEvent::game_t game, Map const& map, Identify&& identify)
{
    tag_hasher_t hasher;
    for(auto const& tag : map.tags())
    {
        if(!tag.valid())
            continue;
        std::pair<u32, u32> const tag_key = identify(tag);
        auto const                name    = map.name_of(tag);
        hasher.update(&tag_key.first, sizeof(u32));
        hasher.update(&tag_key.second, sizeof(u32));
        hasher.update(name.data(), name.size());
        hasher.count++;
    }
    return hasher.finish(game, 0);
}

/*! The game a map's header (its first 0x3000 bytes) says it is from;
 * anything not Halo 2 or 3 is left to the Halo 1 loader */
MapGameEvent::game_t detect_game(semantic::BytesConst const& head);

/*! The multiplayer maps in a Halo 2 or 3 map directory, by file name without
 * extension; none where the game has no directory of its own */
std::vector<std::string> multiplayer_maps_of(compo::EntityContainer& container, MapGameEvent::game_t game);

/*! Reads the header of every map load and sends it again tagged with its
 * game, before any loader sees it; registered ahead of the loaders */
void dispatch_map_loads(compo::EntityContainer& container);

/*! Hands map loads to `loader`, consuming those it takes so the Halo 1
 * loader never sees them */
template<typename Loader>
void consume_map_loads(compo::EntityContainer& container, Loader& loader)
{
    container.subsystem_cast<GameEventBus>().addEventFunction<MapLoadEvent>(
        0, [&loader](GameEvent& ev, MapLoadEvent* load) {
            if(loader.on_map_load(*load))
                ev.type = GameEvent::None;
        });
}

} // namespace world
