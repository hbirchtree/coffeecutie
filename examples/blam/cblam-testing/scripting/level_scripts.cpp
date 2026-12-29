#include "level_scripts.h"

#include "../components.h"
#include "../data.h"
#include "../game/game_mode.h"
#include "../network/networking.h"
#include "../physics.h"
#include "../ticks.h"
#include "../world/player_spawn.h"
#include "../world/squads.h"
#include "cinematic.h"
#include "script_vm.h"

#include <coffee/core/debug/formatting.h>

#include <algorithm>
#include <memory>
#include <set>
#include <unordered_map>

using namespace Coffee;

namespace {

using op_t = blam::hsc::bc::named;

struct LevelScripts : compo::SubsystemBase
{
    using type     = LevelScripts;
    using vm_t     = script_vm::vm<op_t>;
    using value_t  = script_vm::value_t;
    using node_t   = vm_t::node_t;
    using thread_t = vm_t::thread_t;
    using args_t   = std::vector<value_t>;
    using type_t   = blam::hsc::type_t;
    using native_t = value_t (LevelScripts::*)(args_t const&, thread_t&);
    using ref_t    = world::squad_ref_t;

    LevelScripts(compo::EntityContainer& e)
        : m_container(e)
        , m_ticks(e.subsystem_cast<GameEventBus>())
    {
        this->priority = 2048;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void load(ScriptLevel level)
    {
        m_level = std::make_unique<ScriptLevel>(std::move(level));
        m_missing.clear();
        m_natives.clear();
        auto const& program = m_level->program;
        for(auto const& name : program.natives)
        {
            auto const it = natives().find(name);
            m_natives.push_back(it != natives().end() ? it->second : nullptr);
        }
        /* Globals' initial values are worked out before there is a game to ask */
        m_playing = false;
        m_vm.load(
            {program.nodes.data(), program.nodes.size()},
            program.string_ref(),
            {program.scripts.data(), program.scripts.size()},
            {program.globals.data(), program.globals.size()},
            [this](op_t opcode, node_t const& call, args_t& args, thread_t& self) { return native(opcode, call, args, self); });
        m_playing = true;
        cDebug("Scripts: {} scripts, {} globals, {} functions called, {} of them unknown", program.scripts.size(),
               program.globals.size(), program.natives.size(), std::ranges::count(m_natives, nullptr));
    }

    void unload()
    {
        m_level.reset();
        m_vm.load({}, {}, {}, {}, {});
    }

    void start_frame(compo::ContainerProxy&, compo::time_point const&) override
    {
        auto const ticks = m_ticks.take();
        /* The host's world runs the scripts */
        if(!m_level || m_container.subsystem_cast<NetworkState>().replica)
            return;
        /* Until there is a player, their count tells scripts nobody plays */
        bool present = false;
        for(auto player : m_container.select<PlayerInfo>())
            present = present || (player.get<PlayerInfo>().spawned && player.get<PlayerInfo>().mode.physics);
        if(!present && !m_started)
            return;
        m_started = true;
        for(size_t i = 0; i < ticks.size(); i++)
            m_vm.tick();
    }

    ScriptLevel* level()
    {
        return m_level.get();
    }

  private:
    value_t native(op_t opcode, node_t const& call, args_t& args, thread_t& self)
    {
        auto const i = static_cast<size_t>(opcode) - static_cast<size_t>(op_t::first_native);
        if(!m_playing || i >= m_natives.size())
            return value_t::of(call.ret_type);
        if(!m_natives[i])
        {
            if(m_missing.insert(i).second)
                cDebug("Scripts: {}: {} is not known", m_vm.script_name(self), m_level->program.natives[i]);
            return value_t::of(call.ret_type);
        }
        auto out = (this->*m_natives[i])(args, self);
        if(out.type == type_t::void_)
            out.type = call.ret_type;
        return out;
    }

    /* ---- What arguments stand for ---- */

    static value_t const& arg(args_t const& args, size_t i)
    {
        static value_t const none{};
        return i < args.size() ? args[i] : none;
    }

    static value_t integer(i64 v)
    {
        return value_t::number(type_t::long_, static_cast<f32>(v));
    }

    static value_t real(f32 v)
    {
        return value_t::number(type_t::real_, v);
    }

    static value_t list(std::vector<u64> objects)
    {
        return {.type = type_t::obj_list, .integer = static_cast<i32>(objects.size()), .objects = std::move(objects)};
    }

    static value_t object(u64 id)
    {
        return id ? value_t{.type = type_t::object, .integer = 1, .objects = {id}} : value_t{.type = type_t::object};
    }

    ref_t squads_of(value_t const& v) const
    {
        return v.type == type_t::ai ? ref_t::of(m_level->game, static_cast<u32>(v.integer)) : ref_t{};
    }

    world::Squads& squads()
    {
        return m_container.subsystem_cast<world::Squads>();
    }

    std::vector<u64> objects_of(value_t const& v)
    {
        return v.type == type_t::ai ? squads().living(squads_of(v)) : v.objects;
    }

    std::vector<u64> players() const
    {
        std::vector<u64> out;
        for(auto player : m_container.select<PlayerInfo, Model>())
            if(player.get<PlayerInfo>().spawned && !dead(player.id()))
                out.push_back(player.id());
        return out;
    }

    bool dead(u64 id) const
    {
        auto const* status = m_container.get<BipedStatus>(id);
        return status && status->dead;
    }

    std::optional<Vecf3> position_of(u64 id) const
    {
        auto const* model = m_container.get<Model>(id);
        return model ? std::optional(model->position) : std::nullopt;
    }

    ScriptLevel::flag_t const* flag(value_t const& v) const
    {
        auto const i = static_cast<size_t>(v.integer);
        return v.integer >= 0 && i < m_level->flags.size() ? &m_level->flags[i] : nullptr;
    }

    /* How many of the objects are in a trigger volume, of how many */
    std::pair<size_t, size_t> inside(value_t const& volume, std::vector<u64> const& objects) const
    {
        auto const i = static_cast<size_t>(volume.integer);
        if(volume.integer < 0 || i >= m_level->volumes.size())
            return {0, objects.size()};
        auto const n = std::ranges::count_if(objects, [&](u64 id) {
            auto const at = position_of(id);
            /* Off the ground they stand on, which volumes often start at */
            return at && m_level->volumes[i].contains(*at + Vecf3(0.f, 0.f, .1f));
        });
        return {static_cast<size_t>(n), objects.size()};
    }

    f32 nearest(std::vector<u64> const& objects, Vecf3 const& to) const
    {
        f32 out = -1.f;
        for(u64 const id : objects)
            if(auto const at = position_of(id))
                if(f32 const d = glm::distance(*at, to); out < 0.f || d < out)
                    out = d;
        return out;
    }

    /* Whether any of them looks within `degrees` of a spot; walls don't count */
    bool looking_at(std::vector<u64> const& objects, Vecf3 const& at, f32 degrees) const
    {
        return std::ranges::any_of(objects, [&](u64 id) {
            Vecf3 eye{}, ahead{};
            if(auto const* cam = m_container.get<PlayerCamera>(id))
            {
                eye   = cam->camera.position;
                ahead = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
            } else if(auto const* model = m_container.get<Model>(id))
            {
                eye   = model->position + Vecf3{0.f, 0.f, world::squad_brain_t::eye_height};
                ahead = model->rotation * Vecf3{1.f, 0.f, 0.f};
            } else
                return false;
            Vecf3 const to = at - eye;
            return glm::length(to) < 1e-3f || glm::dot(glm::normalize(to), glm::normalize(ahead)) >= std::cos(glm::radians(degrees));
        });
    }

    void remove(std::vector<u64> const& gone)
    {
        if(!gone.empty())
            m_container.remove_entity_if([&](compo::Entity const& en) { return std::ranges::contains(gone, en.id); });
    }

    /* ---- Functions ---- */

    value_t nothing(args_t const&, thread_t&)
    {
        return {};
    }

    value_t print(args_t const& args, thread_t& self)
    {
        cDebug("Scripts: {}: {}", m_vm.script_name(self), m_vm.text(arg(args, 0).name));
        return {};
    }

    value_t sleep_forever(args_t const& args, thread_t& self)
    {
        if(!args.empty())
        {
            auto const name = m_vm.text(args[0].name);
            for(size_t i = 0; i < m_vm.threads().size(); i++)
                if(m_vm.script_name(m_vm.threads()[i]) == name)
                    m_vm.stop(i);
            return {};
        }
        self.until   = blam::hsc::terminator;
        self.wake_at = std::numeric_limits<i64>::max();
        self.status  = script_vm::status_t::sleeping;
        return {};
    }

    value_t script_started(args_t const& args, thread_t&)
    {
        auto const* thread = thread_named(m_vm.text(arg(args, 0).name));
        return value_t::boolean(thread && (thread->ended || thread->status != script_vm::status_t::dormant));
    }

    value_t script_finished(args_t const& args, thread_t&)
    {
        auto const* thread = thread_named(m_vm.text(arg(args, 0).name));
        return value_t::boolean(thread && thread->ended);
    }

    thread_t const* thread_named(std::string_view name) const
    {
        for(auto const& thread : m_vm.threads())
            if(m_vm.script_name(thread) == name)
                return &thread;
        return nullptr;
    }

    value_t pin(args_t const& args, thread_t&)
    {
        return real(std::min(std::max(arg(args, 0).as_real(), arg(args, 1).as_real()), arg(args, 2).as_real()));
    }

    /* Its argument by another type: (unit x), (ai_get_object x), ... */
    value_t cast_object(args_t const& args, thread_t&)
    {
        auto const objects = objects_of(arg(args, 0));
        return object(objects.empty() ? 0 : objects.front());
    }

    value_t all_players(args_t const&, thread_t&)
    {
        return list(players());
    }

    value_t object_list(args_t const& args, thread_t&)
    {
        return list(objects_of(arg(args, 0)));
    }

    value_t list_get(args_t const& args, thread_t&)
    {
        auto const objects = objects_of(arg(args, 0));
        auto const i       = static_cast<size_t>(arg(args, 1).as_real());
        return object(i < objects.size() ? objects[i] : 0);
    }

    value_t list_count(args_t const& args, thread_t&)
    {
        return integer(static_cast<i64>(objects_of(arg(args, 0)).size()));
    }

    value_t list_count_not_dead(args_t const& args, thread_t&)
    {
        return integer(std::ranges::count_if(objects_of(arg(args, 0)), [this](u64 id) { return !dead(id); }));
    }

    value_t volume_test_any(args_t const& args, thread_t&)
    {
        return value_t::boolean(inside(arg(args, 0), objects_of(arg(args, 1))).first > 0);
    }

    value_t volume_test_all(args_t const& args, thread_t&)
    {
        auto const [in, of] = inside(arg(args, 0), objects_of(arg(args, 1)));
        return value_t::boolean(of > 0 && in == of);
    }

    value_t volume_test_players(args_t const& args, thread_t&)
    {
        return value_t::boolean(inside(arg(args, 0), players()).first > 0);
    }

    value_t volume_test_players_all(args_t const& args, thread_t&)
    {
        auto const [in, of] = inside(arg(args, 0), players());
        return value_t::boolean(of > 0 && in == of);
    }

    value_t distance_to_object(args_t const& args, thread_t&)
    {
        auto const others = objects_of(arg(args, 1));
        auto const at     = others.empty() ? std::nullopt : position_of(others.front());
        return real(at ? nearest(objects_of(arg(args, 0)), *at) : -1.f);
    }

    value_t distance_to_flag(args_t const& args, thread_t&)
    {
        auto const* to = flag(arg(args, 1));
        return real(to ? nearest(objects_of(arg(args, 0)), to->position) : -1.f);
    }

    value_t can_see_object(args_t const& args, thread_t&)
    {
        auto const viewers = objects_of(arg(args, 0));
        return value_t::boolean(std::ranges::any_of(objects_of(arg(args, 1)), [&](u64 id) {
            auto const at = position_of(id);
            return at && looking_at(viewers, *at + Vecf3(0.f, 0.f, .3f), arg(args, 2).as_real());
        }));
    }

    value_t can_see_flag(args_t const& args, thread_t&)
    {
        auto const* at = flag(arg(args, 1));
        return value_t::boolean(at && looking_at(objects_of(arg(args, 0)), at->position, arg(args, 2).as_real()));
    }

    value_t object_teleport(args_t const& args, thread_t&)
    {
        auto const* to = flag(arg(args, 1));
        if(!to)
            return {};
        for(u64 const id : objects_of(arg(args, 0)))
        {
            if(m_container.get<PlayerInfo>(id))
            {
                GameEvent           ev{.type = GameEvent::PlayerTeleport};
                PlayerTeleportEvent move{.entity_id = id, .position = to->position, .rotation = camera_look(to->yaw, 0.f, 0.f)};
                m_container.subsystem_cast<GameEventBus>().inject(ev, &move);
                continue;
            }
            auto* model = m_container.get<Model>(id);
            if(!model)
                continue;
            model->position = to->position;
            model->rotation = glm::angleAxis(to->yaw, Vecf3{0.f, 0.f, 1.f});
            model->update_matrix();
            if(auto* physics = m_container.get<ObjectPhysics>(id))
                physics->teleported = true;
        }
        return {};
    }

    value_t object_destroy(args_t const& args, thread_t&)
    {
        auto gone = objects_of(arg(args, 0));
        std::erase_if(gone, [this](u64 id) { return m_container.get<PlayerInfo>(id) != nullptr; });
        remove(gone);
        return {};
    }

    value_t object_health(args_t const& args, thread_t&)
    {
        auto const  objects = objects_of(arg(args, 0));
        auto const* status  = objects.empty() ? nullptr : m_container.get<BipedStatus>(objects.front());
        return real(!status ? -1.f : status->dead ? 0.f : status->body);
    }

    value_t object_shield(args_t const& args, thread_t&)
    {
        auto const  objects = objects_of(arg(args, 0));
        auto const* status  = objects.empty() ? nullptr : m_container.get<BipedStatus>(objects.front());
        return real(!status ? -1.f : status->shield);
    }

    template<bool Value>
    value_t object_invulnerable(args_t const& args, thread_t&)
    {
        for(u64 const id : objects_of(arg(args, 0)))
            if(auto* status = m_container.get<BipedStatus>(id))
                status->invulnerable = Value;
        return {};
    }

    value_t in_vehicle(args_t const& args, thread_t&)
    {
        auto const units = objects_of(arg(args, 0));
        return value_t::boolean(std::ranges::any_of(units, [this](u64 id) {
            auto const* info = m_container.get<PlayerInfo>(id);
            return info && info->riding.vehicle != 0;
        }));
    }

    value_t ai_place(args_t const& args, thread_t& self)
    {
        auto const ref = squads_of(arg(args, 0));
        auto const n   = squads().place(ref, args.size() > 1 ? std::optional(static_cast<i32>(args[1].as_real())) : std::nullopt);
        cDebug("Scripts: {}: {} actors of {} {} placed", m_vm.script_name(self), n, static_cast<u32>(ref.kind), ref.index);
        return {};
    }

    value_t ai_living_count(args_t const& args, thread_t&)
    {
        return integer(squads().count(squads_of(arg(args, 0))));
    }

    /* How much of what was placed is left */
    value_t ai_strength(args_t const& args, thread_t&)
    {
        auto const ref     = squads_of(arg(args, 0));
        u32 const  spawned = squads().spawned(ref);
        return real(spawned ? static_cast<f32>(squads().count(ref)) / static_cast<f32>(spawned) : 0.f);
    }

    value_t ai_spawn_count(args_t const& args, thread_t&)
    {
        return integer(squads().spawned(squads_of(arg(args, 0))));
    }

    value_t ai_combat_status(args_t const& args, thread_t&)
    {
        /* TODO: the steps between idle and a foe in plain sight */
        static constexpr i64 none = 0, idle = 3, visible = 8;
        auto const           ref = squads_of(arg(args, 0));
        return integer(squads().fighting(ref) ? visible : squads().count(ref) ? idle : none);
    }

    value_t ai_migrate(args_t const& args, thread_t&)
    {
        squads().migrate(squads_of(arg(args, 0)), squads_of(arg(args, 1)));
        return {};
    }

    value_t ai_set_objective(args_t const& args, thread_t&)
    {
        auto const& names = m_level->objectives;
        auto const  it    = std::ranges::find(names, m_vm.text(arg(args, 1).name));
        if(it != names.end())
            squads().assign(squads_of(arg(args, 0)), {ref_t::kind_t::objective, static_cast<i16>(it - names.begin())});
        return {};
    }

    value_t ai_erase(args_t const& args, thread_t&)
    {
        remove(squads().erase(squads_of(arg(args, 0))));
        return {};
    }

    value_t ai_erase_all(args_t const&, thread_t&)
    {
        for(size_t i = 0; i < squads().squads.size(); i++)
            remove(squads().erase({ref_t::kind_t::squad, static_cast<i16>(i)}));
        return {};
    }

    value_t ai_kill(args_t const& args, thread_t&)
    {
        for(u64 const id : objects_of(arg(args, 0)))
            if(auto* status = m_container.get<BipedStatus>(id))
            {
                status->body = 0.f;
                status->dead = true;
                GameEvent         ev{.type = GameEvent::UnitVitality};
                UnitVitalityEvent vitality{
                    .unit = id, .player = ObjectHitEvent::no_player, .body = 0.f, .shield = status->shield, .dead = true};
                m_container.subsystem_cast<GameEventBus>().inject(ev, &vitality);
            }
        return {};
    }

    template<bool Allied>
    value_t ai_allegiance(args_t const& args, thread_t&)
    {
        using team_t      = AllegianceState::team_t;
        auto&      state  = m_container.subsystem_cast<AllegianceState>();
        auto const a = static_cast<team_t>(arg(args, 0).integer), b = static_cast<team_t>(arg(args, 1).integer);
        if constexpr(Allied)
            state.ally(a, b);
        else
            state.separate(a, b);
        return {};
    }

    value_t current_zone(args_t const&, thread_t&)
    {
        return integer(m_level->zone);
    }

    value_t switch_zone(args_t const& args, thread_t&)
    {
        if(arg(args, 0).integer != m_level->zone)
            m_level->zone_wanted = arg(args, 0).integer;
        return {};
    }

    value_t player_count(args_t const&, thread_t&)
    {
        return integer(static_cast<i64>(players().size()));
    }

    value_t is_cooperative(args_t const&, thread_t&)
    {
        size_t n = 0;
        for([[maybe_unused]] auto player : m_container.select<PlayerInfo>())
            n++;
        return value_t::boolean(n > 1);
    }

    value_t difficulty(args_t const&, thread_t&)
    {
        return {.type = type_t::game_difficulty, .integer = m_container.subsystem_cast<GameState>().difficulty};
    }

    value_t yes(args_t const&, thread_t&)
    {
        return value_t::boolean(true);
    }

    static std::unordered_map<std::string_view, native_t> const& natives()
    {
        using ls = LevelScripts;
        static std::unordered_map<std::string_view, native_t> const table = {
            {"print", &ls::print},
            {"sleep_forever", &ls::sleep_forever},
            {"script_started", &ls::script_started},
            {"script_finished", &ls::script_finished},
            {"pin", &ls::pin},
            {"unit", &ls::cast_object},
            {"ai_get_object", &ls::cast_object},
            {"ai_get_unit", &ls::cast_object},
            {"players", &ls::all_players},
            {"ai_actors", &ls::object_list},
            {"list_get", &ls::list_get},
            {"list_count", &ls::list_count},
            {"list_count_not_dead", &ls::list_count_not_dead},
            {"volume_test_object", &ls::volume_test_any},
            {"volume_test_objects", &ls::volume_test_any},
            {"volume_test_objects_all", &ls::volume_test_all},
            {"volume_test_players", &ls::volume_test_players},
            {"volume_test_players_all", &ls::volume_test_players_all},
            {"objects_distance_to_object", &ls::distance_to_object},
            {"objects_distance_to_flag", &ls::distance_to_flag},
            {"objects_can_see_object", &ls::can_see_object},
            {"objects_can_see_flag", &ls::can_see_flag},
            {"object_teleport", &ls::object_teleport},
            {"object_destroy", &ls::object_destroy},
            {"object_get_health", &ls::object_health},
            {"unit_get_health", &ls::object_health},
            {"object_get_shield", &ls::object_shield},
            {"unit_get_shield", &ls::object_shield},
            {"object_cannot_take_damage", &ls::object_invulnerable<true>},
            {"object_can_take_damage", &ls::object_invulnerable<false>},
            {"unit_in_vehicle", &ls::in_vehicle},
            {"ai_place", &ls::ai_place},
            {"ai_living_count", &ls::ai_living_count},
            {"ai_nonswarm_count", &ls::ai_living_count},
            {"ai_task_count", &ls::ai_living_count},
            {"ai_living_fraction", &ls::ai_strength},
            {"ai_strength", &ls::ai_strength},
            {"ai_spawn_count", &ls::ai_spawn_count},
            {"ai_combat_status", &ls::ai_combat_status},
            {"ai_migrate", &ls::ai_migrate},
            {"ai_set_objective", &ls::ai_set_objective},
            {"ai_erase", &ls::ai_erase},
            {"ai_erase_all", &ls::ai_erase_all},
            {"ai_kill", &ls::ai_kill},
            {"ai_allegiance", &ls::ai_allegiance<true>},
            {"ai_allegiance_remove", &ls::ai_allegiance<false>},
            {"structure_bsp_index", &ls::current_zone},
            {"current_zone_set", &ls::current_zone},
            {"current_zone_set_fully_active", &ls::current_zone},
            {"switch_zone_set", &ls::switch_zone},
            {"game_coop_player_count", &ls::player_count},
            {"game_is_cooperative", &ls::is_cooperative},
            {"game_difficulty_get", &ls::difficulty},
            {"game_difficulty_get_real", &ls::difficulty},
            {"game_safe_to_save", &ls::yes},
            /* Going back to the save before a cutscene is how one is skipped;
             * none are shown yet */
            {"game_reverted", &ls::yes},
            {"garbage_collect_now", &ls::nothing},
            {"predict_structure_section", &ls::nothing},
            {"predict_model_section", &ls::nothing},
        };
        return table;
    }

    compo::EntityContainer&      m_container;
    TickQueue                    m_ticks;
    std::unique_ptr<ScriptLevel> m_level;
    vm_t                         m_vm;
    std::vector<native_t>        m_natives; /*!< By opcode, from first_native */
    std::set<size_t>             m_missing; /*!< Told of already */
    bool                         m_playing{false};
    bool                         m_started{false};
};

} // namespace

void alloc_level_scripts(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<world::Squads>().attach(e);
    e.register_subsystem_inplace<LevelScripts>(std::ref(e));
}

void start_level_scripts(compo::EntityContainer& e, ScriptLevel level)
{
    e.subsystem_cast<LevelScripts>().load(std::move(level));
}

void stop_level_scripts(compo::EntityContainer& e)
{
    e.subsystem_cast<LevelScripts>().unload();
}

ScriptLevel* script_level(compo::EntityContainer& e)
{
    return e.subsystem_cast<LevelScripts>().level();
}
