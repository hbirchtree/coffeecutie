#include "game/save_state.h"

#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "game/game_mode.h"
#include "game_events.h"
#include "network/networking.h"
#include "selected_version.h"

#include <coffee/core/files/cfiles.h>

#include <filesystem>
#include <fstream>

/* Every local player spawned and alive */
static bool players_in_play(compo::EntityContainer& e)
{
    bool const hosting = e.subsystem_cast<NetworkState>().server_state != NetworkState::ServerState::None;
    bool       any     = false;
    for(auto ent : e.select<PlayerInfo, PlayerCamera, BipedStatus>())
    {
        auto const& info = ent.template get<PlayerInfo>();
        /* A host's unused seats never spawn: they are kept for who joins */
        if(info.is_remote() || (hosting && seat_unused(info, ent.template get<PlayerCamera>())))
            continue;
        if(!info.spawned || ent.template get<BipedStatus>().dead)
            return false;
        any = true;
    }
    return any;
}

SaveState::u64 SaveState::remap_t::operator()(u64 id) const
{
    if(id == 0)
        return 0;
    if(auto it = saved_keys->find(id); it != saved_keys->end())
    {
        auto found = live->find(it->second);
        return found != live->end() ? found->second : 0;
    }
    /* Not one kept: the same entity, if still here */
    return container->exists(id) ? id : 0;
}

std::map<SaveState::key_t, SaveState::u64> SaveState::live_entities(compo::EntityContainer& e) const
{
    std::map<key_t, u64> out;
    for(auto const& entity : e.select<NetworkInfo>())
        if(auto const net_id = entity.template get<NetworkInfo>().instance_id;
           net_id != 0 && !e.get<PlayerInfo>(entity.id()))
            out[net_id] = entity.id();
    for(auto const& entity : e.select<PlayerInfo>())
        out[player_key(entity.template get<PlayerInfo>().player_idx)] = entity.id();
    return out;
}

void SaveState::take(compo::EntityContainer& e, u32 generation)
{
    m_saved_keys.clear();
    for(auto const& [key, id] : live_entities(e))
        m_saved_keys[id] = key;
    for(auto& binding : m_entities)
        binding->take(e, m_saved_keys);
    for(auto& binding : m_objects)
        binding->take();
    m_pending.clear();
    m_saved      = true;
    m_generation = generation;
    cDebug("save state: kept {} entities", m_saved_keys.size());
}

void SaveState::put(compo::EntityContainer& e, u32 generation)
{
    if(!m_saved || generation != m_generation)
        return;
    for(auto const& reset : m_resets)
        reset(e);
    for(auto& binding : m_objects)
        binding->put();
    m_pending.clear();
    for(size_t i = 0; i < m_entities.size(); i++)
    {
        std::vector<key_t> keys;
        m_entities[i]->keys(keys);
        for(key_t key : keys)
            m_pending[{i, key}] = pending_frames;
    }
    cDebug("save state: putting back {} values", m_pending.size());
    settle(e);
}

void SaveState::settle(compo::EntityContainer& e)
{
    if(m_pending.empty())
        return;
    auto const    live = live_entities(e);
    remap_t const remap{.container = &e, .saved_keys = &m_saved_keys, .live = &live};
    for(auto it = m_pending.begin(); it != m_pending.end();)
    {
        auto const [binding, key] = it->first;
        auto const found          = live.find(key);
        bool const done = found != live.end() && m_entities[binding]->put(e, found->second, key, remap);
        if(!done && it->second == 1)
            cDebug("save state: binding {} gave up on {:#x}", binding, key);
        if(done || --it->second == 0)
            it = m_pending.erase(it);
        else
            ++it;
    }
}

std::string SaveState::checkpoint_path()
{
    using namespace Coffee::resource_literals;
    return "checkpoint.json"_config.resource();
}

/* Tags and objects go by id, which only holds for the map file it came from */
static nlohmann::json map_stamp(compo::EntityContainer& e)
{
    auto const* map = e.subsystem_cast<BlamFiles<halo_version>>().container.map;
    if(!map)
        return nullptr;
    return {
        {"name", map->name.str()},
        {"version", static_cast<libc_types::i32>(map->version)},
        {"build", map->buildDate.str()},
        {"length", map->decomp_len},
    };
}

nlohmann::json SaveState::write(compo::EntityContainer& e) const
{
    nlohmann::json out;
    out["version"] = 1;
    out["map"]     = map_stamp(e);
    /* A campaign started again on this map and difficulty comes back here */
    out["difficulty"] = e.subsystem_cast<GameState>().difficulty;
    auto& bindings = out["bindings"];
    bindings       = nlohmann::json::array();
    for(auto const& binding : m_entities)
        bindings.push_back(binding->write());
    for(auto const& part : m_parts)
        out[part.name] = part.write(e);
    return out;
}

void SaveState::read(compo::EntityContainer& e, nlohmann::json const& j, u32 generation)
{
    auto const& bindings = j.value("bindings", nlohmann::json::array());
    for(size_t i = 0; i < m_entities.size(); i++)
        m_entities[i]->read(i < bindings.size() ? bindings.at(i) : nlohmann::json());
    /* Entity ids held in values have no meaning in this run */
    m_saved_keys.clear();
    for(auto& binding : m_objects)
        binding->take();
    m_pending.clear();
    m_saved      = true;
    m_generation = generation;
    for(auto const& part : m_parts)
        if(j.contains(part.name))
            part.read(e, j.at(part.name));
    cDebug("save state: read a checkpoint of {} parts", m_parts.size());
}

SaveState& alloc_save_state(compo::EntityContainer& e)
{
    auto& state = e.register_subsystem_inplace<SaveState>();
    auto& game  = e.subsystem_cast<GameEventBus>();

    struct requests_t
    {
        bool save{false};
        bool restore{false};

        std::shared_ptr<GameEventBus::queue_type<WorldSaveEvent>>    save_queue;
        std::shared_ptr<GameEventBus::queue_type<WorldRestoreEvent>> restore_queue;
    };
    auto requests        = std::make_shared<requests_t>();
    requests->save_queue = game.addQueuedEventFunction<WorldSaveEvent>(
        0, [requests = requests.get()](GameEvent&, WorldSaveEvent*) { requests->save = true; });
    requests->restore_queue = game.addQueuedEventFunction<WorldRestoreEvent>(
        0, [requests = requests.get()](GameEvent&, WorldRestoreEvent*) { requests->restore = true; });

    e.add_frame_end_callback([&e, &state, requests] {
        requests->save_queue->poll();
        requests->restore_queue->poll();
        bool const save    = std::exchange(requests->save, false);
        bool const restore = std::exchange(requests->restore, false);
        if(e.subsystem_cast<LoadingStatus>().loaded_map != LoadingStatus::loaded ||
           e.subsystem_cast<NetworkState>().replica)
            return;
        u32 const generation = e.subsystem_cast<BlamFiles<halo_version>>().load_generation;
        if(save)
            state.take(e, generation);
        if(restore)
            state.put(e, generation);
        state.settle(e);
        auto& game = e.subsystem_cast<GameEventBus>();
        /* Each owner takes its copy at its own point in the frame */
        if(state.m_write_path && state.m_write_wait == 0)
        {
            GameEvent      ev{.type = GameEvent::WorldSave};
            WorldSaveEvent world{};
            game.inject(ev, &world);
            state.m_write_wait = 3;
        } else if(state.m_write_path && --state.m_write_wait == 0)
        {
            /* A first run's config directory may not exist yet */
            std::error_code ignored;
            std::filesystem::create_directories(std::filesystem::path(*state.m_write_path).parent_path(), ignored);
            std::ofstream out(*state.m_write_path);
            out << state.write(e).dump(1);
            cDebug("save state: wrote {}", *state.m_write_path);
            state.m_write_path.reset();
        }
        /* A plug's events after a "checkpoint" sync point start once the
         * world is back, its respawns and scripts settled */
        if(state.m_release_wait && --state.m_release_wait == 0)
        {
            GameEvent      ev{.type = GameEvent::SyncPoint};
            SyncPointEvent sync{.name = "checkpoint", .released = true};
            game.inject(ev, &sync);
        }
        auto const* map = e.subsystem_cast<BlamFiles<halo_version>>().container.map;
        if(state.m_read_path && state.m_read_map && (!map || map->name.str() != *state.m_read_map))
            ;
        else if(state.m_read_path && state.m_read_after > 0)
            state.m_read_after--;
        /* Our players spawn first, or the world they're put back into
         * spawns them again over it */
        else if(state.m_read_path && !players_in_play(e) && state.m_play_wait++ < SaveState::play_wait_frames)
            ;
        else if(state.m_read_path)
        {
            std::ifstream in(*state.m_read_path);
            auto const    j = nlohmann::json::parse(in, nullptr, false);
            if(j.is_discarded() || !j.is_object())
                cWarning("save state: can't read {}", *state.m_read_path);
            else if(j.value("map", nlohmann::json()) != map_stamp(e))
                cWarning(
                    "save state: {} is for map {}, not {}",
                    *state.m_read_path,
                    j.value("map", nlohmann::json()).dump(),
                    map_stamp(e).dump());
            else
            {
                state.read(e, j, generation);
                GameEvent         ev{.type = GameEvent::WorldRestore};
                WorldRestoreEvent world{};
                game.inject(ev, &world);
                state.m_release_wait = SaveState::release_frames;
            }
            state.m_read_path.reset();
        }
    });
    return state;
}
