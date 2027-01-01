#include "game/game_mode.h"

#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "game_events.h"
#include "network/networking.h"
#include "selected_version.h"
#include "ticks.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>
#include <set>

using ObjectRespawnManifest = compo::SubsystemManifest<
    type_list_t<const Model, const NetworkInfo, const PlayerInfo>,
    type_list_t<
        const GameState,
        GameEventBus,
        const NetworkState,
        const LoadingStatus,
        const BlamFiles<halo_version>>,
    empty_list_t>;

/* In multiplayer, what the map places comes back: an item some time after it
 * is taken, by the map's timers, and a vehicle left unused away from its
 * spot, after as long as the game type says */
struct ObjectRespawn : compo::RestrictedSubsystem<ObjectRespawn, ObjectRespawnManifest>
{
    using type  = ObjectRespawn;
    using Proxy = compo::proxy_of<ObjectRespawnManifest>;

    ObjectRespawn()
    {
        this->priority = 908;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        f32 dt = 0.f;
        for(auto const& tick : m_ticks->take())
            dt += tick.seconds;
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(m_load_generation != files.load_generation)
        {
            m_load_generation = files.load_generation;
            m_slots.clear();
            m_taken.clear();
        }
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded ||
           p.template subsystem<NetworkState>().replica)
            return;
        auto const& state = p.template subsystem<GameState>();
        if(state.kind != GameState::kind_t::multiplayer || dt <= 0.f)
            return;

        std::map<u32, Model const*> live;
        std::map<u32, u64>          entities;
        for(auto object : p.template select<Model, NetworkInfo>())
            if(u32 const id = object.template get<NetworkInfo>().instance_id)
            {
                live[id]     = &object.template get<Model>();
                entities[id] = object.id();
            }
        /* What a script takes away is the script's to bring back; if it
         * does, the new one is tracked as the old one was */
        auto const entity_of = [&entities](u32 id) {
            auto it = entities.find(id);
            return it == entities.end() ? u64(0) : it->second;
        };
        m_removed->poll();
        for(u32 id : std::exchange(m_scripted, {}))
        {
            std::erase_if(m_slots, [id](auto const& slot) { return slot.second.net_id == id; });
            m_taken[id] = entity_of(id);
        }
        std::erase_if(m_taken, [&](auto const& t) { return entity_of(t.first) != t.second || t.second == 0; });
        std::set<u32> ridden;
        for(auto player : p.template select<PlayerInfo>())
            if(u64 const vehicle = player.template get<PlayerInfo>().riding.vehicle)
                if(auto const* net = p.template get<NetworkInfo>(vehicle))
                    ridden.insert(net->instance_id);

        track(live, files);
        m_placed->poll();
        for(auto const& spawn : std::exchange(m_points, {}))
            m_slots[spawn.net_id] = {
                .tag     = spawn.tag,
                .home    = spawn.position,
                .facing  = spawn.rotation,
                .respawn = default_item_time,
                .net_id  = spawn.net_id,
            };
        for(auto& [_, slot] : m_slots)
        {
            if(slot.pending)
                adopt(slot, live, dt);
            else if(slot.vehicle)
                tend_vehicle(p, slot, live, ridden.contains(slot.net_id), state.vehicle_respawn, dt);
            else
                tend_item(p, slot, live.contains(slot.net_id), dt);
        }
    }

    struct slot_t
    {
        blam::tag_t const* tag{nullptr};
        Vecf3              home{};
        Quatf              facing{1.f, 0.f, 0.f, 0.f};
        f32                respawn{0.f}; /*!< An item's, s */
        bool               vehicle{false};
        u32                net_id{0};
        bool               pending{false}; /*!< Its replacement is on the way */
        f32                waited{0.f};
    };

    /* What the map placed, as it first appears */
    void track(std::map<u32, Model const*> const& live, BlamFiles<halo_version> const& files)
    {
        for(auto const& [id, model] : live)
        {
            auto const group = SpawnObjectEvent::scenario_group(id);
            if((group != ScenarioGroup::NetgameEquipment && group != ScenarioGroup::Vehicle) ||
               m_slots.contains(id) || m_taken.contains(id) || !model->origin_object)
                continue;
            bool const vehicle = group == ScenarioGroup::Vehicle;
            m_slots[id]        = {
                       .tag     = model->origin_object,
                       .home    = model->position,
                       .facing  = model->rotation,
                       .respawn = vehicle ? 0.f : item_time(files, (id >> 8) & 0xFFFF),
                       .vehicle = vehicle,
                       .net_id  = id,
            };
        }
    }

    /* The entry's own time, else its item collection's */
    f32 item_time(BlamFiles<halo_version> const& files, u32 entry)
    {
        auto const& magic    = files.container.magic;
        auto const* scenario = files.container.scenario().value_or(nullptr);
        if(!scenario)
            return default_item_time;
        auto equipment = scenario->netgame.equipment.data(magic);
        if(!equipment.has_value() || entry >= equipment.value().size())
            return default_item_time;
        auto const& netgame = equipment.value()[entry];
        if(netgame.spawn_time > 0)
            return static_cast<f32>(netgame.spawn_time);
        blam::tag_index_view<halo_version> index(files.container);
        auto collection = index.template data<blam::scn::item_collection>(netgame.item);
        if(collection.has_value() && collection.value()->spawn_time > 0)
            return static_cast<f32>(collection.value()->spawn_time);
        return default_item_time;
    }

    void tend_item(Proxy& p, slot_t& slot, bool present, f32 dt)
    {
        if(present && slot.net_id != 0)
        {
            slot.waited = 0.f;
            return;
        }
        if((slot.waited += dt) >= slot.respawn)
            replace(p, slot);
    }

    /* Ridden or home, it is in use; gone, it comes back at once */
    void tend_vehicle(
        Proxy&                              p,
        slot_t&                             slot,
        std::map<u32, Model const*> const&  live,
        bool                                ridden,
        f32                                 respawn,
        f32                                 dt)
    {
        auto const it = live.find(slot.net_id);
        if(it == live.end())
            return replace(p, slot);
        /* A wreck is as good as gone */
        bool const home = it->second->body > 0.f && glm::distance(it->second->position, slot.home) < home_reach &&
                          std::abs(glm::dot(it->second->rotation, slot.facing)) > home_turn;
        if(ridden || home || respawn < 0.f)
        {
            slot.waited = 0.f;
            return;
        }
        if((slot.waited += dt) < respawn)
            return;
        DespawnObjectEvent gone{.net_id = slot.net_id};
        GameEvent          ev{.type = GameEvent::DespawnObject};
        p.template subsystem<GameEventBus>().inject(ev, &gone);
        slot.waited = 0.f;
        /* The map's own is made once the old one has gone, as they share an id */
        if(SpawnObjectEvent::scenario_group(slot.net_id) == ScenarioGroup::None)
            replace(p, slot);
    }

    /* A vehicle of the map's comes back under its own id: scripts go by its
     * name, and make another where that finds nothing */
    void replace(Proxy& p, slot_t& slot)
    {
        u32 const id = slot.vehicle ? slot.net_id : 0;
        SpawnObjectEvent spawn{
            .object       = slot.tag->as_ref(),
            .position     = slot.home,
            .rotation     = slot.facing,
            .net_id       = id,
            .server_owned = true,
        };
        GameEvent ev{.type = GameEvent::SpawnObject};
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
        /* Known at once: one that rolls off its spot is still this slot's,
         * not left for another to be made beside it */
        slot.net_id  = spawn.net_id;
        slot.pending = spawn.net_id == 0;
        slot.waited  = 0.f;
    }

    /* The replacement, once it stands at the slot's spot; not seen there for
     * a while, it was taken as it came */
    void adopt(slot_t& slot, std::map<u32, Model const*> const& live, f32 dt)
    {
        if((slot.waited += dt) > adopt_grace)
        {
            slot.pending = false;
            slot.waited  = 0.f;
            return;
        }
        for(auto const& [id, model] : live)
            if(model->origin_object == slot.tag &&
               SpawnObjectEvent::scenario_group(id) == ScenarioGroup::None &&
               glm::distance(model->position, slot.home) < (slot.vehicle ? vehicle_reach : home_reach) &&
               std::none_of(m_slots.begin(), m_slots.end(), [id](auto const& s) {
                   return s.second.net_id == id;
               }))
            {
                slot.net_id  = id;
                slot.pending = false;
                slot.waited  = 0.f;
                return;
            }
    }

    static constexpr f32 default_item_time = 30.f; /* s */
    static constexpr f32 home_reach        = .5f;  /* wu */
    static constexpr f32 home_turn         = .995f; /* |cos| of half the turn */
    static constexpr f32 adopt_grace       = 2.f;   /* s */
    static constexpr f32 vehicle_reach     = 2.f;   /* wu, a fresh vehicle settles */

    /* Forge's spawn points, as their first item is made */
    struct point_t
    {
        blam::tag_t const* tag{nullptr};
        Vecf3              position{};
        Quatf              rotation{1.f, 0.f, 0.f, 0.f};
        u32                net_id{0};
    };

    std::unique_ptr<TickQueue> m_ticks;
    std::shared_ptr<GameEventBus::queue_type<SpawnObjectEvent>> m_placed;
    std::vector<point_t>       m_points;
    std::shared_ptr<GameEventBus::queue_type<DespawnObjectEvent>> m_removed;
    std::vector<u32>           m_scripted; /*!< Net ids scripts have taken away, as told */
    std::map<u32, u64>         m_taken;    /*!< The entities those had, until they are gone */
    u32                        m_load_generation{0};
    std::map<u32, slot_t>      m_slots; /*!< By the map's own net id, or a spawn point's first item's */
};

void alloc_object_respawn(compo::EntityContainer& e)
{
    auto& respawn   = e.register_subsystem_inplace<ObjectRespawn>();
    respawn.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    /* After networking has given the spawn its net id (prio 0) */
    respawn.m_placed = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<SpawnObjectEvent>(
        200, [&respawn, &e](GameEvent&, SpawnObjectEvent* spawn) {
            if(!spawn->respawns || spawn->net_id == 0 || spawn->deferred ||
               SpawnObjectEvent::is_impostor(spawn->net_id))
                return;
            auto const& files = e.subsystem_cast<BlamFiles<halo_version>>();
            blam::tag_index_view<halo_version> index(files.container);
            auto tag = index.find(spawn->object.tag_id);
            if(tag == index.end())
                return;
            respawn.m_points.push_back({
                .tag      = &(*tag),
                .position = spawn->position,
                .rotation = spawn->rotation,
                .net_id   = spawn->net_id,
            });
        });
    respawn.m_removed = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<DespawnObjectEvent>(
        200, [&respawn](GameEvent&, DespawnObjectEvent* gone) {
            if(gone->scripted)
                respawn.m_scripted.push_back(gone->net_id);
        });
}
