#include "ai/takeover.h"
#include "components.h"
#include "game/game_mode.h"
#include "game_events.h"
#include "loading/blam_files.h"
#include "network/networking.h"
#include "selected_version.h"
#include "ticks.h"

#include <blam/volta/blam_actor.h>
#include <blam/volta/blam_collision.h>
#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>
#include <set>

using libc_types::f32;
using libc_types::i32;
using libc_types::u32;
using libc_types::u64;

using TakeoverManifest = compo::SubsystemManifest<
    type_list_t<
        Actor,
        const Model,
        const BipedStatus,
        const ObjectPhysics,
        const PlayerInfo,
        const HeldObject,
        const NetworkInfo>,
    type_list_t<
        GameEventBus,
        const GameState,
        const NetworkState,
        const LoadingStatus,
        const BlamFiles<halo_version>>,
    empty_list_t>;

/* Halo 3's: an infection form runs to a body, bursts over it, and the body
 * gets up as the Flood of its kind. The authority decides */
struct TakeoverSystem : compo::RestrictedSubsystem<TakeoverSystem, TakeoverManifest>
{
    using type   = TakeoverSystem;
    using Proxy  = compo::proxy_of<TakeoverManifest>;
    using actv_t = blam::scn::actor_variant;
    using kind_t = blam::scn::actor_type_t;

    enum class form_t
    {
        none,
        human,
        elite,
        carrier,
    };

    struct variant_t
    {
        blam::tagref_t variant{}; /*!< actv */
        blam::tagref_t unit{};
        blam::tagref_t weapon{};
    };

    /* A body on its way up, hidden by bursts until it is swapped */
    struct rising_t
    {
        u64             body{0};
        u32             net_id{0};
        Actor           from{}; /*!< The infection form's squad */
        u32             like{0};
        blam::tagref_t  burst{};
        i32             ticks{0}; /*!< Since it was taken */
    };

    TakeoverSystem()
    {
        this->priority = 2090; /* between the scripts' boarding and the actors' walking */
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        auto const ticks = m_ticks->take();
        m_restore_queue->poll();
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded ||
           p.template subsystem<NetworkState>().replica)
            return;
        if(m_generation != files.load_generation)
        {
            m_generation = files.load_generation;
            m_rising.clear();
            m_sent.clear();
            m_spent.clear();
            learn(files);
        }
        for(size_t i = 0; i < ticks.size(); i++)
        {
            rise(p);
            if(p.template subsystem<GameState>().flood_takeover)
                seek(p);
        }
        std::erase_if(m_spent, [&p](u64 form) { return !p.template get<Actor>(form); });
        /* Turned off, those on their way think for themselves again */
        if(!p.template subsystem<GameState>().flood_takeover)
            for(u64 form : std::exchange(m_sent, {}))
                if(auto* actor = p.template get<Actor>(form))
                    actor->board = 0;
    }

    /* Which units are whose bodies, and the Flood this map has to offer */
    void learn(BlamFiles<halo_version> const& files)
    {
        m_bodies.clear();
        m_forms.clear();
        auto const& magic = files.container.magic;
        blam::tag_index_view<halo_version> index(files.container);
        for(auto const& tag : index)
        {
            if(!tag.matches(blam::tag_class_t::actv))
                continue;
            auto actv = tag.template data<actv_t>(magic);
            if(!actv.has_value() || !actv.value()[0].unit.valid())
                continue;
            actv_t const& v    = actv.value()[0];
            auto const    actr = index.find(v.actor_definition.tag_id);
            if(actr == index.end())
                continue;
            auto definition = (*actr).template data<blam::scn::actor>(magic);
            if(!definition.has_value())
                continue;
            kind_t const kind                = definition.value()[0].type;
            m_bodies[v.unit.tag_id.value()] = kind;
            /* Both combat forms are one type of actor */
            form_t form = form_t::none;
            if(kind == kind_t::carrier_form)
                form = form_t::carrier;
            else if(kind == kind_t::combat_form)
                form = std::string_view(tag.to_name().to_string(magic)).find("human") != std::string_view::npos
                           ? form_t::human
                           : form_t::elite;
            if(form != form_t::none && (v.flags & actv_t::flags_t::active_camouflage) == actv_t::flags_t::none)
                m_forms[form].push_back({.variant = tag.as_ref(), .unit = v.unit, .weapon = v.weapon});
        }
    }

    static form_t form_for(kind_t kind)
    {
        switch(kind)
        {
        case kind_t::marine:
        case kind_t::crew:
            return form_t::human;
        case kind_t::elite:
            return form_t::elite;
        case kind_t::grunt:
        case kind_t::jackal:
            return form_t::carrier;
        default:
            return form_t::none;
        }
    }

    kind_t kind_of(Model const& model) const
    {
        auto it = model.origin_object ? m_bodies.find(model.origin_object->tag_id.value()) : m_bodies.end();
        return it != m_bodies.end() ? it->second : kind_t::none;
    }

    /* The Flood a body would be, if it can be one here */
    std::vector<variant_t> const* forms_of(Proxy& p, u64 id) const
    {
        auto const* model   = p.template get<Model>(id);
        auto const* status  = p.template get<BipedStatus>(id);
        auto const* physics = p.template get<ObjectPhysics>(id);
        if(!model || !status || !status->dead || p.template get<PlayerInfo>(id) ||
           (physics && (physics->scripted || physics->seated)))
            return nullptr;
        auto it = m_forms.find(form_for(kind_of(*model)));
        return it != m_forms.end() && !it->second.empty() ? &it->second : nullptr;
    }

    /* Infection forms go for the nearest free body, unless prey is nearer */
    void seek(Proxy& p)
    {
        std::vector<std::pair<u64, Vecf3>> bodies;
        for(auto ent : p.template select<BipedStatus, Model>())
            if(forms_of(p, ent.id()) && !taken(ent.id()))
                bodies.emplace_back(ent.id(), ent.template get<Model>().position);
        for(auto ent : p.template select<Actor, Model, BipedStatus, NetworkInfo>())
        {
            auto [actor, model, status, net] = ent.components();
            if(status.dead || m_spent.contains(ent.id()) || kind_of(model) != kind_t::infection_form || !actor.active() ||
               actor.scripted || actor.braindead)
                continue;
            auto const* prey = actor.target ? p.template get<Model>(actor.target) : nullptr;
            f32  best = prey ? std::min(glm::distance(prey->position, model.position), seek_range) : seek_range;
            auto goal = bodies.end();
            for(auto it = bodies.begin(); it != bodies.end(); ++it)
                if(f32 const d = glm::distance(it->second, model.position); d < best)
                    best = d, goal = it;
            /* Sent there as if to board it, but never near enough to */
            actor.board = goal != bodies.end() ? goal->first : 0;
            if(!actor.board)
                continue;
            actor.board_radius = board_radius;
            m_sent.insert(ent.id());
            if(best > reach)
                continue;
            take(p, actor, status, net, goal->first);
            m_spent.insert(ent.id());
            bodies.erase(goal);
        }
    }

    bool taken(u64 body) const
    {
        return std::any_of(m_rising.begin(), m_rising.end(), [body](rising_t const& r) { return r.body == body; });
    }

    void take(Proxy& p, Actor const& actor, BipedStatus const& status, NetworkInfo const& net, u64 body)
    {
        auto const* corpse = p.template get<NetworkInfo>(body);
        if(!corpse)
            return;
        m_rising.push_back({
            .body   = body,
            .net_id = corpse->instance_id,
            .from   = actor,
            .like   = net.instance_id,
            .burst  = status.coll ? status.coll->body_depleted_effect : blam::tagref_t{},
        });
        despawn(p, net.instance_id);
    }

    /* Bursts along the body, and under them the swap */
    void rise(Proxy& p)
    {
        for(auto it = m_rising.begin(); it != m_rising.end();)
        {
            auto const* model = p.template get<Model>(it->body);
            auto const* forms = forms_of(p, it->body);
            if(!model || !forms)
            {
                it = m_rising.erase(it);
                continue;
            }
            if(it->ticks < rise_ticks && it->ticks % burst_ticks == 0)
                burst(p, *it, *model, it->ticks / burst_ticks);
            /* Kept until the old body is gone, so no other form takes it */
            if(++it->ticks == rise_ticks)
                stand_up(p, *it, *model, *forms);
            ++it;
        }
    }

    void burst(Proxy& p, rising_t const& r, Model const& model, i32 n)
    {
        if(!r.burst.valid())
            return;
        /* Out from the middle, to either end and side of it */
        f32 const   turn = static_cast<f32>(n) * 2.4f;
        f32 const   out  = burst_spread * std::sqrt(static_cast<f32>(n * burst_ticks) / rise_ticks);
        GameEvent        ev{.type = GameEvent::SpawnEffect};
        SpawnEffectEvent spawn{
            .effect    = r.burst,
            .position  = model.position + Vecf3{std::cos(turn) * out, std::sin(turn) * out, burst_lift},
            .direction = Vecf3{0.f, 0.f, 1.f},
        };
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
    }

    void stand_up(Proxy& p, rising_t const& r, Model const& model, std::vector<variant_t> const& forms)
    {
        /* Armed with what the body dropped, if its kind of Flood can be */
        variant_t const* pick   = nullptr;
        u32              weapon = 0;
        f32              best   = weapon_range;
        for(auto ent : p.template select<Model, NetworkInfo>())
        {
            auto const& lying = ent.template get<Model>();
            if(!lying.origin_object || !lying.origin_object->matches(blam::tag_class_t::weap) ||
               p.template get<HeldObject>(ent.id()))
                continue;
            f32 const d = glm::distance(lying.position, model.position);
            if(d >= best)
                continue;
            for(auto const& form : forms)
                if(form.weapon.valid() && form.weapon.tag_id.value() == lying.origin_object->tag_id.value())
                {
                    pick   = &form;
                    weapon = ent.template get<NetworkInfo>().instance_id;
                    best   = d;
                }
        }
        if(!pick)
            for(auto const& form : forms)
                if(!pick || (pick->weapon.valid() && !form.weapon.valid()))
                    pick = &form;
        if(weapon)
            despawn(p, weapon);
        despawn(p, r.net_id);

        Vecf3 const      ahead = model.rotation * Vecf3{1.f, 0.f, 0.f};
        SpawnObjectEvent spawn{
            .object       = pick->unit,
            .position     = model.position + Vecf3{0.f, 0.f, stand_lift},
            .rotation     = glm::angleAxis(std::atan2(ahead.y, ahead.x), Vecf3{0.f, 0.f, 1.f}),
            .server_owned = true,
            .held         = pick->weapon,
        };
        GameEvent ev{.type = GameEvent::SpawnObject};
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
        if(spawn.net_id == 0)
            return;
        GameEvent        enlist_ev{.type = GameEvent::EnlistActor};
        EnlistActorEvent enlist{
            .net_id    = spawn.net_id,
            .variant   = pick->variant,
            .like      = r.like,
            .encounter = r.from.encounter,
            .squad     = r.from.squad,
            .team      = r.from.team,
            .post      = spawn.position,
        };
        p.template subsystem<GameEventBus>().inject(enlist_ev, &enlist);
    }

    static void despawn(Proxy& p, u32 net_id)
    {
        GameEvent          ev{.type = GameEvent::DespawnObject};
        DespawnObjectEvent gone{.net_id = net_id};
        p.template subsystem<GameEventBus>().inject(ev, &gone);
    }

    static constexpr f32 seek_range   = 8.f;  /* wu */
    static constexpr f32 reach        = .7f;  /* wu from a body's origin */
    static constexpr f32 board_radius = .1f;
    static constexpr f32 weapon_range = 2.5f; /* wu a dropped weapon may lie from its body */
    static constexpr i32 rise_ticks   = 18;
    static constexpr i32 burst_ticks  = 2;    /* between bursts: the last go off with the swap */
    static constexpr f32 burst_spread = .45f; /* wu */
    static constexpr f32 burst_lift   = .2f;
    static constexpr f32 stand_lift   = .05f;

    std::unique_ptr<TickQueue>                                   m_ticks;
    std::shared_ptr<GameEventBus::queue_type<WorldRestoreEvent>> m_restore_queue;
    u32                                                          m_generation{0};
    std::map<u32, kind_t>                                        m_bodies; /*!< Unit tag: what actor it is */
    std::map<form_t, std::vector<variant_t>>                     m_forms;
    std::vector<rising_t>                                        m_rising;
    std::set<u64>                                                m_spent; /*!< Forms used up, until they are gone */
    std::set<u64>                                                m_sent; /*!< Forms told to go to a body */
};

void alloc_takeover(compo::EntityContainer& e)
{
    auto& takeover = e.register_subsystem_inplace<TakeoverSystem>();
    auto& gbus     = e.subsystem_cast<GameEventBus>();
    takeover.m_ticks = std::make_unique<TickQueue>(gbus);
    takeover.m_restore_queue = gbus.addQueuedEventFunction<WorldRestoreEvent>(
        0, [&takeover](GameEvent&, WorldRestoreEvent*) { takeover.m_rising.clear(); });
}
