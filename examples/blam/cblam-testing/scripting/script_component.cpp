#include "game/game_mode.h"
#include "game/random.h"
#include "game/save_state.h"
#include "world/devices.h"
#include "scripting/script_component.h"

#include "loading/blam_files.h"
#include "caching/caching.h"
#include "ai/allegiance.h"
#include "game/difficulty.h"
#include "scripting/cinematic.h"
#include "components.h"
#include "data.h"
#include "animation/model_markers.h"
#include "network/networking.h"
#include "physics.h"
#include "player/player_controller.h"
#include "scripting/script_vm.h"
#include "selected_version.h"
#include "audio/sound_cache.h"
#include "audio/sounds.h"
#include "ticks.h"

#include <blam/volta/blam_actor.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_antr_sample.h>
#include <blam/volta/blam_recorded_animation.h>
#include <blam/volta/blam_scenario.h>
#include <blam/volta/blam_stl.h>
#include <blam/volta/hsc/blam_bytecode.h>

#include <coffee/core/debug/formatting.h>
#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <magic_enum/magic_enum.hpp>
#include <peripherals/stl/string/split.h>

#include <map>
#include <nlohmann/json.hpp>
#include <random>
#include <set>

#if defined(FEATURE_ENABLE_ImGui)
#include "debug_ui/debug_windows.h"
#include <coffee/imgui/imgui_binding.h>
#endif

using libc_types::f32;
using libc_types::u32;
using libc_types::u8;
using type_safety::empty_list_t;
using type_safety::type_list_t;

using Coffee::cDebug;
using Coffee::cWarning;

using BlamScriptManifest = compo::SubsystemManifest<
    type_list_t<
        PlayerCamera,
        const Attachment,
        const PlayerInfo,
        const PlayerInput,
        const NetworkInfo,
        const CameraLerp,
        AnimationPlayback,
        Model,
        ObjectPhysics,
        BipedStatus,
        DeviceState,
        Actor,
        const BipedEquipment>,
    type_list_t<const GameRandom, 
        GameEventBus,
        CinematicState,
        GameState,
        const TickClock,
        DeviceGroups,
        AllegianceState,
        const NetworkState,
        const BlamFiles<halo_version>,
        const SoundCache<halo_version>,
        BSPCache<halo_version>,
        PhysicsBus>,
    type_list_t<comp_app::EventBus<SoundEvent>>>;

/* Script names are lowercased by the compiler; tag names keep their case */
std::string lowered(std::string_view name)
{
    std::string out(name);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

/* Runs the scenario's scripts against the world, a step each tick, where the
 * world is decided: offline, or on the server */
template<typename Ver>
struct BlamScript
    : compo::RestrictedSubsystem<BlamScript<Ver>, BlamScriptManifest>
{
    using type       = BlamScript<Ver>;
    using Proxy      = compo::proxy_of<BlamScriptManifest>;
    using time_point = compo::time_point;
    using BC         = typename Ver::bytecode_type;
    using vm_t       = script_vm::vm<BC>;
    using value_t    = script_vm::value_t;
    using node_t     = typename vm_t::node_t;
    using thread_t   = typename vm_t::thread_t;
    using type_t     = blam::hsc::type_t;

    static constexpr u32 max_log_lines = 1024;
    /* Net ids for what scripts place, apart from the server's own */
    static constexpr u32 script_net_id_base = 0xE0000000;
    /* Sound entity ids: loops by tag, impulses counted */
    static constexpr u64 script_sound_base   = 0x5343525000000000ULL;
    static constexpr u64 script_impulse_base = 0x5343524900000000ULL;

    BlamScript()
    {
        this->priority = 2048;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void load_from(
        blam::map_container<Ver> const& map, blam::scn::scenario<Ver> const* scenario)
    {
        m_map      = &map;
        m_magic    = map.magic;
        m_tags     = blam::tag_index_view(map);
        m_scenario = scenario;
        m_named.clear();
        m_actors.clear();
        m_recordings.clear();
        m_custom.clear();
        m_held.clear();
        m_commands.clear();
        m_scaling.clear();
        m_suspended.clear();
        m_enterable.clear();
        m_vehicle_squads.clear();
        m_walk_speeds.clear();
        m_conversations.clear();
        m_tests = {};
        m_skip  = {};
        m_loops.clear();
        m_one_shots.clear();
        m_impulses.clear();
        m_speakers.clear();
        m_riders.clear();
        m_gave_up.clear();
        m_player_claims.clear();
        m_seat_markers.clear();
        m_attached.clear();
        m_hovering.clear();
        m_spawning.clear();
        m_actor_slots.clear();
        m_crewed.clear();
        m_placed_initial = false;
        m_respawn_in.clear();
        m_despawning.clear();
        m_recreate.clear();
        m_deferred.clear();
        m_queued_recordings.clear();
        m_queued_custom.clear();
        m_log.clear();

        auto strings = scenario->string_segment(map.magic);
        auto globals = scenario->script.globals.data(map.magic);
        if(strings.has_error() || globals.has_error())
        {
            cWarning("Scripts unreadable: no string segment or globals");
            m_scenario = nullptr;
            return;
        }
        m_strings = strings.value();
        index_object_names();
        m_vm.load(
            scenario->bytecode(map.magic),
            m_strings,
            scenario->function_table(map.magic),
            globals.value(),
            [this](BC opcode, node_t const& call, std::vector<value_t>& args, thread_t& self) {
                /* A global's initial value is worked out at load, before
                 * there is a game to ask: (players) is no one yet */
                if(!m_proxy)
                    return value_t{.type = call.ret_type};
                return native(*m_proxy, opcode, call, args, self);
            });
        m_running = true;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        p.template subsystem<GameRandom>().sync(m_spawn_random, m_random_seen, "script_spawns");
        p.template subsystem<GameRandom>().sync(m_vm.random(), m_vm_random_seen, "scripts");
        auto const ticks = m_ticks->take();
        if(!m_scenario)
            return;
        if constexpr(compile_info::platform::is_32bit)
            return;

#if defined(FEATURE_ENABLE_ImGui)
        if(!debug_windows_hidden)
        {
            if(ImGui::Begin("Scripts"))
                render_tabs();
            ImGui::End();
        }
#endif

        if(p.template subsystem<NetworkState>().replica)
            return;
        if(std::exchange(m_stop_all, false))
            stop_all(p);
        if(!m_running)
            return;
        /* A networked host holds its players back until everyone has loaded,
         * and scripts seat them in their opening cutscenes */
        for(auto player : p.template select<PlayerInfo>())
            if(auto const& info = player.template get<PlayerInfo>();
               !info.spawned && !info.is_remote())
                return;
        m_proxy = &p;
        m_save_queue->poll();
        m_restore_queue->poll();
        m_enlist_queue->poll();
        m_exit_queue->poll();
        m_call_queue->poll();
        for(auto const& call : std::exchange(m_calls, {}))
            plug_call(p, call);
        for(auto const& recruit : std::exchange(m_recruits, {}))
            recruit_spawned(recruit);
        for(auto const& exit : std::exchange(m_exits, {}))
            give_up_seat(p, exit.unit);
        /* Both wait while a host's players load: a save now would put the
         * scripts' start over the checkpoint to go back to */
        if(std::exchange(m_save_now, false) && !(m_restore_now && m_saved))
            save(p);
        if(std::exchange(m_restore_now, false))
            m_restore_wait = restore_frames;
        /* The checkpoint's objects come back before the scripts go on with them */
        if(m_restore_wait && (respawned(p) || --m_restore_wait == 0))
        {
            m_restore_wait = 0;
            restore(p);
        }
        /* Nor do they look at where players were after it */
        if(m_restore_wait || p.template subsystem<BSPCache<halo_version>>().returning)
        {
            m_proxy = nullptr;
            return;
        }
        watch_player(p);
        skip_cinematic(p);
        for(size_t i = 0; i < ticks.size(); i++)
        {
            m_tick_no = static_cast<u32>(i);
            settle_despawns(p);
            run_deferred(p);
            maneuvers(p);
            std::erase_if(m_spawning, [this, &p](u32 net_id) {
                u64 const id = live_entity(p, net_id);
                if(id)
                {
                    enlist(p, id, net_id);
                    m_queued_custom.erase(net_id);
                }
                return id != 0;
            });
            place_initial(p);
            respawn_encounters(p);
            m_vm.tick();
            if(auto& timer = p.template subsystem<CinematicState>().timer; !timer.paused && timer.ticks > 0)
                timer.ticks--;
            play_recordings(p);
            play_custom(p);
            run_commands(p);
            crew_vehicles(p);
            offer_vehicles(p);
            enter_enterable(p);
            board_vehicles(p);
            drop_dead_riders(p);
            judge_riders(p);
            run_conversations(p);
            scale_objects(p);
            send_walks(p);
            move_mouths(p);
            /* Where they are, off what carries them as it stands this tick */
            place_riders(p, false);
            place_attached(p, false);
        }
        /* Every frame, so riders and props are drawn on what carries them as drawn */
        draw_recordings(p);
        place_riders(p, true);
        place_attached(p, true);
        look_first_person(p);
        m_proxy = nullptr;
    }

    void save(Proxy& p)
    {
        m_saved = saved_t{
            .vm         = m_vm,
            .actors     = m_actors,
            .next_actor = m_next_actor,
            .recordings = m_recordings,
            .riders     = m_riders,
            .attached   = m_attached,
            .hovering   = m_hovering,
            .custom     = m_custom,
            .speakers   = m_speakers,
            .tests      = m_tests,
            .impulses   = m_impulses,
            .loops      = m_loops,
            .deferred   = m_deferred,
            .spawning   = m_spawning,
            .queued     = m_queued_recordings,
            .queued_custom = m_queued_custom,
            .slots      = m_actor_slots,
            .objective  = p.template subsystem<CinematicState>().objective,
            .allegiances = p.template subsystem<AllegianceState>().pairs,
            .grudges     = p.template subsystem<AllegianceState>().grudges,
            .timer       = p.template subsystem<CinematicState>().timer,
            .nav_points  = p.template subsystem<GameState>().nav_points,
            .scene       = scene_of(p),
            .skip_open   = m_skip.open,
            .conversations = m_conversations,
        };
        auto const name = [&](u64 id) {
            if(auto const* net = p.template get<NetworkInfo>(id); net && net->instance_id)
                m_saved->nets[id] = net->instance_id;
        };
        for(auto const& r : m_recordings)
            name(r.entity);
        for(auto const& r : m_riders)
        {
            name(r.unit);
            name(r.vehicle);
        }
        for(auto const& a : m_attached)
        {
            name(a.parent);
            name(a.child);
        }
        for(u64 id : m_hovering)
            name(id);
        for(auto const& [id, _] : m_custom)
            name(id);
        for(auto const& [id, _] : m_speakers)
            name(id);
        for(auto const& nav : m_saved->nav_points)
            if(nav.object)
                name(nav.object);
        for(auto const& [_, c] : m_conversations)
            for(u64 id : c.participants)
                name(id);
        each_value(m_saved->vm, [&](value_t const& v) {
            for(u64 id : v.objects)
                name(id);
        });
    }

    /* Every value a vm's threads and globals hold */
    static void each_value(vm_t& vm, auto&& fn)
    {
        for(auto& thread : vm.threads())
        {
            for(auto& frame : thread.stack)
                for(auto& arg : frame.args)
                    fn(arg);
            for(auto& [depth, params] : thread.params)
                for(auto& arg : params)
                    fn(arg);
        }
        vm.each_global([&](std::string_view, value_t& v) { fn(v); });
    }

    /* ---- A checkpoint on disk: objects by net id, players by index ---- */

    nlohmann::json write(compo::EntityContainer& e)
    {
        if(!m_saved)
            return nullptr;
        using json            = nlohmann::json;
        auto const object_of  = [&](u64 id) -> json {
            if(auto const* net = e.get<NetworkInfo>(id); net && net->instance_id)
                return {{"net", net->instance_id}};
            if(auto const* info = e.get<PlayerInfo>(id))
                return {{"player", info->player_idx}};
            return nullptr;
        };
        auto const value_of = [&](value_t const& v) {
            json out = {{"type", static_cast<i32>(v.type)}, {"real", v.real}, {"integer", v.integer}, {"name", v.name}};
            if(!v.objects.empty())
            {
                auto& objects = out["objects"];
                objects       = json::array();
                for(u64 id : v.objects)
                    objects.push_back(object_of(id));
            }
            if(!v.pending.empty())
                out["pending"] = v.pending;
            return out;
        };
        auto& vm      = m_saved->vm;
        json  threads = json::array();
        for(auto const& t : vm.threads())
        {
            json stack = json::array();
            for(auto const& f : t.stack)
            {
                json args = json::array();
                for(auto const& a : f.args)
                    args.push_back(value_of(a));
                stack.push_back({{"node", f.node}, {"cursor", f.cursor}, {"started", f.started},
                                 {"body", f.body}, {"args", args}, {"order", f.order}});
            }
            json params = json::array();
            for(auto const& [depth, values] : t.params)
            {
                json list = json::array();
                for(auto const& a : values)
                    list.push_back(value_of(a));
                params.push_back({{"depth", depth}, {"values", list}});
            }
            threads.push_back({{"script", vm.script_name(t)}, {"status", static_cast<i32>(t.status)},
                               {"wake_at", t.wake_at}, {"until", t.until}, {"every", t.every},
                               {"timeout", t.timeout}, {"stack", stack}, {"params", params}});
        }
        json globals = json::object();
        vm.each_global([&](std::string_view name, value_t const& v) { globals[std::string(name)] = value_of(v); });
        json slots = json::object();
        for(auto const& [net, slot] : m_saved->slots)
        {
            json j = {{"encounter", slot.encounter}, {"squad", slot.squad}, {"variant", slot.variant},
                      {"team", slot.team}, {"idle_state", slot.idle_state}, {"actv", slot.actv},
                      {"vehicle", object_of(slot.vehicle)}, {"seat", slot.seat}};
            save_write(j["post"], slot.post);
            slots[std::to_string(net)] = std::move(j);
        }
        json impulses = json::object();
        for(auto const& [id, at] : m_saved->impulses)
            impulses[std::to_string(id)] = at;
        json recordings = json::array();
        for(auto const& r : m_saved->recordings)
            recordings.push_back({{"entity", object_of(r.entity)}, {"name", r.name}, {"tick", r.play.tick()},
                                  {"end", static_cast<i32>(r.end)}});
        json hovering = json::array();
        for(u64 id : m_saved->hovering)
            hovering.push_back(object_of(id));
        json allegiances = json::array();
        for(auto const& [a, b] : m_saved->allegiances)
            allegiances.push_back({static_cast<int>(a), static_cast<int>(b)});
        json grudges = json::array();
        for(auto const& g : m_saved->grudges)
            grudges.push_back({{"team", static_cast<int>(g.team)}, {"strain", g.strain}, {"left", g.left}});
        json riders = json::array();
        for(auto const& r : m_saved->riders)
            riders.push_back({{"unit", object_of(r.unit)}, {"vehicle", object_of(r.vehicle)}, {"seat", r.seat},
                              {"willing", r.willing}});
        json conversations = json::array();
        for(auto const& [conv, c] : m_saved->conversations)
        {
            json participants = json::array(), held = json::array();
            for(u64 id : c.participants)
                participants.push_back(object_of(id));
            for(u64 id : c.held)
                held.push_back(object_of(id));
            conversations.push_back({{"name", conv->name.str()}, {"participants", participants}, {"held", held},
                                     {"line", c.line}, {"waiting", c.waiting}, {"advanced", c.advanced},
                                     {"done", c.done}});
        }
        auto const& timer = m_saved->timer;
        auto const& scene = m_saved->scene;
        return {
            {"now", vm.now()},
            {"recordings", recordings},
            {"riders", riders},
            {"hovering", hovering},
            {"threads", threads},
            {"globals", globals},
            {"actors", m_saved->actors},
            {"next_actor", m_saved->next_actor},
            {"skip_open", m_saved->skip_open},
            {"conversations", conversations},
            {"slots", slots},
            {"impulses", impulses},
            {"loops", m_saved->loops},
            {"objective", m_saved->objective},
            {"allegiances", allegiances},
            {"grudges", grudges},
            {"timer", {{"ticks", timer.ticks}, {"warning", timer.warning}, {"corner", timer.corner},
                       {"x", timer.x}, {"y", timer.y}, {"shown", timer.shown}, {"paused", timer.paused}}},
            {"scene", {{"letterbox", scene.letterbox}, {"playing", scene.playing}, {"input", scene.input},
                       {"show_hud", scene.show_hud}, {"camera", scene.camera},
                       {"camera_point", scene.camera_point}, {"camera_relative", object_of(scene.camera_relative)},
                       {"first_person", object_of(scene.first_person)},
                       {"fade", {{"color", {scene.fade.color.x, scene.fade.color.y, scene.fade.color.z}},
                                 {"from", scene.fade.from}, {"to", scene.fade.to},
                                 {"seconds", scene.fade.seconds}, {"elapsed", scene.fade.elapsed}}}}},
        };
    }

    /* Into what the next restore puts back. Objects stand in by net id
     * until the checkpoint's objects are there again */
    void read(compo::EntityContainer& e, nlohmann::json const& j)
    {
        if(!j.is_object())
            return;
        using json = nlohmann::json;
        saved_t out{.vm = m_vm, .next_actor = j.value("next_actor", m_next_actor)};
        out.skip_open = j.value("skip_open", false);
        auto const object_at = [&](json const& o) -> u64 {
            if(!o.is_object())
                return 0;
            if(o.contains("player"))
            {
                for(auto entity : e.select<PlayerInfo>())
                    if(entity.template get<PlayerInfo>().player_idx == o.at("player").get<u32>())
                        return entity.id();
                return 0;
            }
            u32 const net = o.value("net", 0u);
            u64 const id  = (u64(1) << 62) | net;
            out.nets[id]  = net;
            return id;
        };
        auto const value_at = [&](json const& v) {
            value_t out_{
                .type    = static_cast<script_vm::type_t>(v.value("type", 0)),
                .real    = v.value("real", 0.f),
                .integer = v.value("integer", 0),
                .name    = v.value("name", 0u),
            };
            for(auto const& o : v.value("objects", json::array()))
                if(u64 const id = object_at(o))
                    out_.objects.push_back(id);
            out_.pending = v.value("pending", std::vector<u32>{});
            return out_;
        };
        auto&       threads = out.vm.threads();
        auto const& saved   = j.value("threads", json::array());
        for(size_t i = 0; i < threads.size() && i < saved.size(); i++)
        {
            auto const& t = saved.at(i);
            auto&       live = threads[i];
            if(t.value("script", std::string()) != out.vm.script_name(live))
            {
                log(fmt::format("checkpoint: thread {} is not {}", i, t.value("script", std::string())));
                continue;
            }
            live.status  = static_cast<script_vm::status_t>(t.value("status", 0));
            live.wake_at = t.value("wake_at", live.wake_at);
            live.until   = t.value("until", live.until);
            live.every   = t.value("every", live.every);
            live.timeout = t.value("timeout", live.timeout);
            live.stack.clear();
            for(auto const& f : t.value("stack", json::array()))
            {
                auto& frame   = live.stack.emplace_back();
                frame.node    = f.value("node", u16(0));
                frame.cursor  = f.value("cursor", frame.cursor);
                frame.started = f.value("started", false);
                frame.body    = f.value("body", false);
                frame.order   = f.value("order", std::vector<u16>{});
                for(auto const& a : f.value("args", json::array()))
                    frame.args.push_back(value_at(a));
            }
            live.params.clear();
            for(auto const& pr : t.value("params", json::array()))
            {
                std::vector<value_t> values;
                for(auto const& a : pr.value("values", json::array()))
                    values.push_back(value_at(a));
                live.params.emplace_back(pr.value("depth", size_t(0)), std::move(values));
            }
        }
        auto const& globals = j.value("globals", json::object());
        out.vm.each_global([&](std::string_view name, value_t& v) {
            if(auto it = globals.find(std::string(name)); it != globals.end())
                v = value_at(*it);
        });
        out.vm.set_now(j.value("now", out.vm.now()));
        out.actors = j.value("actors", decltype(out.actors){});
        for(auto const& [net, slot] : j.value("slots", json::object()).items())
        {
            actor_slot_t s{
                .encounter  = slot.value("encounter", i16(-1)),
                .squad      = slot.value("squad", i16(-1)),
                .variant    = slot.value("variant", i16(-1)),
                .team       = slot.value("team", u16(0)),
                .idle_state = slot.value("idle_state", i16(0)),
                .actv       = slot.value("actv", 0u),
                .vehicle    = object_at(slot.value("vehicle", json())),
                .seat       = slot.value("seat", i16(-1)),
            };
            save_read(slot.at("post"), s.post);
            out.slots[static_cast<u32>(std::stoul(net))] = s;
        }
        for(auto const& [id, at] : j.value("impulses", json::object()).items())
            out.impulses[static_cast<u32>(std::stoul(id))] = at.get<libc_types::i64>();
        out.loops     = j.value("loops", std::set<u32>{});
        out.objective = j.value("objective", std::string());
        /* Older saves kept none: the players and humans stand together */
        using team_t = blam::scn::unit::team_t;
        out.allegiances = {{team_t::player, team_t::human}};
        if(auto const& pairs = j.find("allegiances"); pairs != j.end() && pairs->is_array())
        {
            out.allegiances.clear();
            for(auto const& pair : *pairs)
                out.allegiances.emplace_back(
                    static_cast<team_t>(pair.at(0).get<int>()), static_cast<team_t>(pair.at(1).get<int>()));
        }
        for(auto const& g : j.value("grudges", json::array()))
            out.grudges.push_back({.team   = static_cast<team_t>(g.value("team", 0)),
                                   .strain = g.value("strain", 0.f),
                                   .left   = g.value("left", 0.f)});
        if(auto const& t = j.value("timer", json::object()); t.is_object())
            out.timer = {
                .ticks   = t.value("ticks", libc_types::i64(0)),
                .warning = t.value("warning", libc_types::i64(0)),
                .corner  = t.value("corner", u16(0)),
                .x       = t.value("x", i16(0)),
                .y       = t.value("y", i16(0)),
                .shown   = t.value("shown", false),
                .paused  = t.value("paused", false),
            };
        if(auto const& sc = j.value("scene", json::object()); sc.is_object())
        {
            out.scene.letterbox = sc.value("letterbox", false);
            out.scene.playing   = sc.value("playing", false);
            out.scene.input     = sc.value("input", true);
            out.scene.show_hud  = sc.value("show_hud", true);
            out.scene.camera          = sc.value("camera", false);
            out.scene.camera_point    = sc.value("camera_point", std::string());
            out.scene.camera_relative = object_at(sc.value("camera_relative", json()));
            out.scene.first_person    = object_at(sc.value("first_person", json()));
            if(auto const& f = sc.value("fade", json::object()); f.is_object())
            {
                if(f.contains("color"))
                    save_read(f.at("color"), out.scene.fade.color);
                out.scene.fade.from    = f.value("from", 0.f);
                out.scene.fade.to      = f.value("to", 0.f);
                out.scene.fade.seconds = f.value("seconds", 0.f);
                out.scene.fade.elapsed = f.value("elapsed", 0.f);
            }
        }
        for(auto const& c : j.value("conversations", json::array()))
        {
            auto const* conv = m_scenario ? named(m_scenario->ai.conversations, c.value("name", std::string())) : nullptr;
            if(!conv)
                continue;
            conversation_t conversation{
                .conv     = conv,
                .line     = c.value("line", -1),
                .waiting  = c.value("waiting", false),
                .advanced = c.value("advanced", false),
                .done     = c.value("done", false),
            };
            for(auto const& o : c.value("participants", json::array()))
                conversation.participants.push_back(object_at(o));
            for(auto const& o : c.value("held", json::array()))
                conversation.held.push_back(object_at(o));
            out.conversations[conv] = std::move(conversation);
        }
        /* Recordings start over and run on to where they were */
        for(auto const& r : j.value("recordings", json::array()))
        {
            auto const  name      = r.value("name", std::string());
            auto const* recording = m_scenario ? named(m_scenario->recorded_animations, name) : nullptr;
            auto        stream    = recording ? recording->stream(m_magic) : decltype(recording->stream(m_magic)){};
            u64 const   entity    = object_at(r.value("entity", json()));
            if(!recording || stream.has_error() || !entity)
                continue;
            recording_t rec{
                .entity = entity,
                .play   = blam::scn::recorded::playback(stream.value()),
                .name   = name,
                .length = recording->length_of_animation,
                .end    = static_cast<end_t>(r.value("end", 0)),
            };
            for(u32 tick = r.value("tick", 0u); rec.play.tick() < tick && rec.play.advance();)
                ;
            out.recordings.push_back(std::move(rec));
        }
        for(auto const& h : j.value("hovering", json::array()))
            if(u64 const id = object_at(h))
                out.hovering.insert(id);
        for(auto const& r : j.value("riders", json::array()))
            if(u64 const unit = object_at(r.value("unit", json())), vehicle = object_at(r.value("vehicle", json()));
               unit && vehicle)
                out.riders.push_back({.unit = unit, .vehicle = vehicle, .seat = r.value("seat", std::string()),
                                      .willing = r.value("willing", false)});
        m_saved = std::move(out);
    }

    /* Whether what the checkpoint names is there again */
    bool respawned(Proxy& p) const
    {
        return !m_saved || std::all_of(m_saved->nets.begin(), m_saved->nets.end(), [&](auto const& n) {
            return entity_by_net_id(p, n.second) != 0;
        });
    }

    /* Back to the checkpoint's threads and globals. What they had going on
     * objects the checkpoint respawned carries over by net id, on objects
     * gone for good it is dropped; sounds looping since stop, and the
     * checkpoint's start again */
    void restore(Proxy& p)
    {
        if(!m_saved)
            return;
        auto const there = [&p](u64 id) { return p.template get<Model>(id) != nullptr; };
        for(u32 loop : m_loops)
            if(!m_saved->loops.contains(loop))
                if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
                {
                    SoundEvent stop{.type = SoundEvent::stop_sound, .entity_id = loop_id({.integer = static_cast<i32>(loop)})};
                    sounds->inject(stop, nullptr);
                }
        /* And the lines and music played once, a cutscene's say */
        if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
        {
            auto const stop = [&](u64 id) {
                SoundEvent ev{.type = SoundEvent::stop_sound, .entity_id = id};
                sounds->inject(ev, nullptr);
            };
            for(auto const& [tag, id] : std::exchange(m_impulse_ids, {}))
                stop(id);
            for(auto const& [tag, since] : std::exchange(m_one_shots, {}))
                stop(loop_id({.integer = static_cast<i32>(tag)}));
        }
        for(u32 loop : m_saved->loops)
            if(!m_loops.contains(loop))
                play(p, {.integer = static_cast<i32>(loop)}, {}, true);

        auto saved = *m_saved;
        /* Objects respawned since are new entities under the same net id */
        auto const now = [&](u64 id) {
            auto it = saved.nets.find(id);
            return there(id) || it == saved.nets.end() ? id : entity_by_net_id(p, it->second);
        };
        for(auto& r : saved.recordings)
            r.entity = now(r.entity);
        for(auto& r : saved.riders)
        {
            r.unit    = now(r.unit);
            r.vehicle = now(r.vehicle);
        }
        for(auto& a : saved.attached)
        {
            a.parent = now(a.parent);
            a.child  = now(a.child);
        }
        std::set<u64> hovering;
        for(u64 id : saved.hovering)
            hovering.insert(now(id));
        std::map<u64, custom_t> custom;
        for(auto const& [id, c] : saved.custom)
            custom[now(id)] = c;
        std::map<u64, speaker_t> speakers;
        for(auto& [id, s] : saved.speakers)
            speakers[now(id)] = std::move(s);
        for(auto& nav : saved.nav_points)
            if(nav.object)
                nav.object = now(nav.object);
        saved.scene.camera_relative = saved.scene.camera_relative ? now(saved.scene.camera_relative) : 0;
        saved.scene.first_person    = saved.scene.first_person ? now(saved.scene.first_person) : 0;
        /* And the objects the threads and globals hold */
        each_value(saved.vm, [&](value_t& v) {
            for(auto& id : v.objects)
                id = now(id);
        });

        /* What the scripts hold, now and at the checkpoint, physics takes
         * back unless it is held still */
        std::set<u64> held;
        auto const    hold = [&] {
            for(auto const& r : m_recordings)
                held.insert(r.entity);
            for(auto const& a : m_attached)
                held.insert(a.child);
            held.insert(m_hovering.begin(), m_hovering.end());
            for(auto const& [id, _] : m_custom)
                held.insert(id);
            for(auto const& [id, _] : m_commands)
                held.insert(id);
        };
        hold();
        for(auto const& r : std::vector(m_riders))
            unseat(p, r.unit);
        m_gave_up.clear();
        m_player_claims.clear();

        m_vm         = std::move(saved.vm);
        p.template subsystem<CinematicState>().objective = saved.objective;
        /* A save made inside the skip window is the one a skip returns to */
        m_skip = {};
        if(saved.skip_open)
            m_skip = {.open = true, .saves = std::numeric_limits<u32>::max()};
        p.template subsystem<CinematicState>().timer     = saved.timer;
        stage(p, saved.scene);
        p.template subsystem<GameState>().nav_points    = saved.nav_points;
        {
            auto& allegiance   = p.template subsystem<AllegianceState>();
            allegiance.pairs   = saved.allegiances;
            allegiance.grudges = saved.grudges;
        }
        m_actors     = std::move(saved.actors);
        m_next_actor = saved.next_actor;
        m_recordings = std::move(saved.recordings);
        m_attached   = std::move(saved.attached);
        m_hovering   = std::move(hovering);
        m_custom     = std::move(custom);
        m_commands.clear();
        for(auto& [conv, c] : m_conversations)
            finish_conversation(p, c);
        m_conversations = std::move(saved.conversations);
        for(auto& [conv, c] : m_conversations)
            resume_conversation(p, c, now);
        m_scaling.clear();
        for(u64 id : std::exchange(m_suspended, {}))
            carry(p, id, false);
        m_speakers   = std::move(speakers);
        m_tests      = saved.tests;
        m_impulses   = std::move(saved.impulses);
        m_loops      = std::move(saved.loops);
        std::erase_if(m_recordings, [&](recording_t const& r) { return !there(r.entity); });
        for(auto const& r : saved.riders)
            if(there(r.unit) && there(r.vehicle))
                seat_unit(p, r.unit, r.vehicle, r.seat, true, r.willing);
        std::erase_if(m_attached, [&](attached_t const& a) { return !there(a.parent) || !there(a.child); });
        std::erase_if(m_hovering, [&](u64 id) { return !there(id); });
        std::erase_if(m_custom, [&](auto const& c) { return !there(c.first); });
        std::erase_if(m_speakers, [&](auto const& s) { return !there(s.first); });
        m_walking.clear();
        /* What waited on objects still spawning at the save waits again */
        m_deferred          = std::move(saved.deferred);
        m_spawning          = std::move(saved.spawning);
        m_queued_recordings = std::move(saved.queued);
        m_queued_custom     = std::move(saved.queued_custom);
        m_actor_slots       = std::move(saved.slots);
        m_despawning.clear();
        m_recreate.clear();
        hold();
        for(u64 id : held)
            carry(p, id, carried(p, id));
        log("back to the checkpoint");
    }

    /* Every thread ends and the players get their view and controls back */
    void stop_all(Proxy& p)
    {
        for(size_t i = 0; i < m_vm.threads().size(); i++)
            m_vm.stop(i);
        for(auto const& r : std::vector(m_recordings))
            stop_recording(p, r.entity, end_t::stop);
        for(auto const& [id, custom] : std::map(m_custom))
            stop_custom(p, id);
        for_local_seats(p, [&](u32 seat) {
            GameEvent            ev{.type = GameEvent::CinematicCamera};
            CinematicCameraEvent control{.seat_idx = seat, .control = false};
            p.template subsystem<GameEventBus>().inject(ev, &control);
        });
        auto& state     = p.template subsystem<CinematicState>();
        state.fade      = {};
        state.title.reset();
        state.help     = {};
        m_first_person = 0;
        state.letterbox = false;
        state.playing   = false;
        state.show_hud  = true;
        state.input     = true;
        state.camera_control = true;
        state.invert_pitch   = false;
        log("stopped every script");
    }

    /* ---- Names ---- */

    struct placement_t
    {
        ScenarioGroup         group{ScenarioGroup::None};
        u32                   index{0};
        blam::tagref_t const* object{nullptr};
        Vecf3                 position{};
        Vecf3                 rotation{};
    };

    /* Scenario objects by the name scripts use for them */
    void index_object_names()
    {
        auto names = m_scenario->objects.object_names.data(m_magic);
        if(!names.has_value())
            return;
        auto add = [&](auto const& group, ScenarioGroup group_id) {
            for(auto const& placed : blam::scn::placements(group, m_magic))
            {
                auto const& spawn = placed.placement;
                i16 const   name  = spawn.name;
                if(name < 0 || static_cast<size_t>(name) >= names.value().size() || !placed.object)
                    continue;
                m_named[lowered(names.value()[name].name.str())] = {
                    .group    = group_id,
                    .index    = static_cast<u32>(placed.index),
                    .object   = placed.object,
                    .position = spawn.pos,
                    .rotation = spawn.rot,
                };
            }
        };
        auto const& o = m_scenario->objects;
        add(o.scenery, ScenarioGroup::Scenery);
        add(o.light_fixtures, ScenarioGroup::LightFixture);
        add(o.machines, ScenarioGroup::Machine);
        add(o.controls, ScenarioGroup::Control);
        add(o.vehicles, ScenarioGroup::Vehicle);
        add(o.bipeds, ScenarioGroup::Biped);
        add(o.equips, ScenarioGroup::Equipment);
        add(o.weapon_spawns, ScenarioGroup::Weapon);
    }

    static AllegianceState::team_t team_of(value_t const& v)
    {
        return static_cast<AllegianceState::team_t>(static_cast<u16>(v.integer));
    }

    std::string_view text_of(value_t const& v) const
    {
        return m_vm.text(v.name);
    }

    u64 entity_by_net_id(Proxy& p, u32 net_id) const
    {
        if(net_id == 0)
            return 0;
        for(auto ent : p.template select<NetworkInfo>())
            if(ent.template get<NetworkInfo>().instance_id == net_id)
                return ent.id();
        return 0;
    }

    u64 named_entity(Proxy& p, std::string const& name) const
    {
        auto it = m_named.find(lowered(name));
        if(it == m_named.end())
            return 0;
        return live_entity(
            p, SpawnObjectEvent::scenario_net_id(it->second.group, it->second.index));
    }

    /* Calls `fn` on each object a value names; a named object still being
     * spawned gets it once it is there */
    template<typename Fn>
    void with_objects(Proxy& p, value_t const& v, Fn&& fn)
    {
        auto const objects = objects_of(p, v);
        for(u64 id : objects)
            fn(p, id);
        if(!objects.empty() && v.pending.empty())
            return;
        std::vector<u32> waiting = v.pending;
        if(auto it = m_named.find(lowered(text_of(v))); it != m_named.end())
            waiting.push_back(
                SpawnObjectEvent::scenario_net_id(it->second.group, it->second.index));
        std::function<void(Proxy&, u64)> later(std::forward<Fn>(fn));
        for(u32 net_id : waiting)
            if(m_spawning.contains(net_id))
                m_deferred.push_back({net_id, later});
            /* Spawned since the value was made, e.g. while a deferred call
             * waited on something else */
            else if(u64 const id = live_entity(p, net_id);
                    id && std::find(objects.begin(), objects.end(), id) == objects.end())
                later(p, id);
    }

    /* What waited on objects now spawned */
    void run_deferred(Proxy& p)
    {
        auto waiting = std::exchange(m_deferred, {});
        for(auto& [net_id, fn] : waiting)
        {
            if(u64 const id = live_entity(p, net_id))
            {
                m_spawning.erase(net_id);
                enlist(p, id, net_id);
                fn(p, id);
            } else
                m_deferred.emplace_back(net_id, std::move(fn));
        }
    }

    /* A named device whose section is not loaded: what a script tells it
     * waits for it there */
    DeviceGroups::remembered_t* absent_device(Proxy& p, value_t const& v)
    {
        if(!v.objects.empty() || v.name == 0)
            return nullptr;
        auto it = m_named.find(lowered(text_of(v)));
        if(it == m_named.end() ||
           (it->second.group != ScenarioGroup::Machine && it->second.group != ScenarioGroup::Control))
            return nullptr;
        u32 const net_id = SpawnObjectEvent::scenario_net_id(it->second.group, it->second.index);
        if(live_entity(p, net_id))
            return nullptr;
        return &p.template subsystem<DeviceGroups>().remembered[net_id];
    }

    /* Net ids of the objects a value names that are still being spawned */
    std::vector<u32> spawning_of(value_t const& v) const
    {
        std::vector<u32> out;
        for(u32 net_id : v.pending)
            if(m_spawning.contains(net_id))
                out.push_back(net_id);
        if(auto it = m_named.find(lowered(text_of(v))); it != m_named.end())
            if(u32 const net_id = SpawnObjectEvent::scenario_net_id(it->second.group, it->second.index);
               m_spawning.contains(net_id))
                out.push_back(net_id);
        return out;
    }

    /* An object value: a named scenario object, or what a list holds */
    std::vector<u64> objects_of(Proxy& p, value_t const& v) const
    {
        if(!v.objects.empty() || v.name == 0)
            return v.objects;
        u64 const id = named_entity(p, std::string(text_of(v)));
        return id ? std::vector<u64>{id} : std::vector<u64>{};
    }

    template<typename T>
    T const* named(blam::reference<T> const& block, std::string_view name) const
    {
        auto items = block.data(m_magic);
        if(!items.has_value())
            return nullptr;
        for(auto const& item : items.value())
            if(lowered(item.name.str()) == lowered(name))
                return &item;
        return nullptr;
    }

    /* ---- Natives ---- */

    /* What one table names and another doesn't (MCC's lacks per-player nav
     * points, CE's distance to object) stands in as an opcode no script calls */
#define BLAM_OPTIONAL_OP(name, stand_in)                                         \
    static constexpr BC name##_op = [] {                                         \
        if constexpr(requires { BC::name; })                                     \
            return BC::name;                                                     \
        else                                                                     \
            return static_cast<BC>(stand_in);                                    \
    }()
    BLAM_OPTIONAL_OP(activate_nav_point_flag, -2);
    BLAM_OPTIONAL_OP(activate_nav_point_object, -3);
    BLAM_OPTIONAL_OP(deactivate_nav_point_flag, -4);
    BLAM_OPTIONAL_OP(deactivate_nav_point_object, -5);
    BLAM_OPTIONAL_OP(objects_distance_to_object, -9);
    BLAM_OPTIONAL_OP(bitwise_and, -11);
    BLAM_OPTIONAL_OP(bitwise_right_shift, -12);
    BLAM_OPTIONAL_OP(mcc_mission_segment, -13);
    BLAM_OPTIONAL_OP(player_action_test_jump, -14);
#undef BLAM_OPTIONAL_OP

    value_t native(
        Proxy& p, BC opcode, node_t const& call, std::vector<value_t>& args, thread_t&)
    {
        using op = BC;
        auto arg = [&args](size_t i) -> value_t const& {
            static value_t const none{};
            return i < args.size() ? args[i] : none;
        };
        auto list = [](std::vector<u64> objects) {
            return value_t{.type = type_t::obj_list, .objects = std::move(objects)};
        };

        switch(opcode)
        {
        case op::print_:
            log(fmt::format("print: {}", text_of(arg(0))));
            return {};

        /* Objects and lists */
        case op::players: {
            std::vector<u64> out;
            for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo>())
            {
                auto [info, cam, net] = player.components();
                if(biped_shown(info, cam, net))
                    out.push_back(player.id());
            }
            return list(std::move(out));
        }
        case op::list_get: {
            auto const objects = objects_of(p, arg(0));
            auto const at      = static_cast<size_t>(arg(1).as_real());
            value_t    out{.type = call.ret_type};
            if(at < objects.size())
                out.objects.push_back(objects[at]);
            return out;
        }
        case op::list_count:
            return value_t::number(
                type_t::short_, static_cast<f32>(objects_of(p, arg(0)).size()));
        case op::unit:
            return {.type = type_t::unit, .objects = objects_of(p, arg(0))};

        /* Devices: positions and powers, alone or by group */
        case op::device_set_position:
        case op::device_set_position_immediate:
        case op::device_set_power: {
            bool moved = false;
            for(u64 id : objects_of(p, arg(0)))
                if(auto* device = p.template get<DeviceState>(id))
                {
                    f32 const to = std::clamp(arg(1).as_real(), 0.f, 1.f);
                    if(opcode == op::device_set_power)
                        device->power_target = to;
                    else
                        device->position_target = to;
                    /* An automatic door opened by script stays open its
                     * open time, as if a unit had just walked through */
                    if(opcode != op::device_set_power && to > 0.f && device->machine)
                        device->open_left = std::max(device->open_left, device->machine->door_open_time);
                    if(opcode == op::device_set_position_immediate)
                    {
                        device->position = to;
                        device->snaps++;
                    }
                    moved = true;
                }
            if(auto* r = absent_device(p, arg(0)))
            {
                f32 const to = std::clamp(arg(1).as_real(), 0.f, 1.f);
                if(opcode == op::device_set_power)
                    r->power = r->power_target = to;
                else
                    r->position_target = to;
                if(opcode == op::device_set_position_immediate)
                    r->position = to;
                moved = true;
            }
            return value_t::boolean(moved);
        }
        case op::device_get_position:
        case op::device_get_power: {
            auto const  ids    = objects_of(p, arg(0));
            auto const* device = ids.empty() ? nullptr : p.template get<DeviceState>(ids.front());
            if(!device)
            {
                auto const* r = absent_device(p, arg(0));
                auto const  v = !r                               ? std::optional<f32>{}
                                : opcode == op::device_get_power ? r->power
                                                                 : r->position;
                return value_t::number(type_t::real_, v.value_or(0.f));
            }
            return value_t::number(
                type_t::real_, opcode == op::device_get_power ? device->power : device->position);
        }
        case op::device_group_get:
            return value_t::number(
                type_t::real_,
                p.template subsystem<DeviceGroups>().get(static_cast<i16>(arg(0).integer)));
        case op::device_group_set:
        case op::device_group_set_immediate:
            p.template subsystem<DeviceGroups>().set(
                static_cast<i16>(arg(0).integer), std::clamp(arg(1).as_real(), 0.f, 1.f));
            return {};
        case op::device_one_sided_set:
            if(auto* r = absent_device(p, arg(0)))
                r->one_sided = arg(1).truthy();
            for(u64 id : objects_of(p, arg(0)))
                if(auto* device = p.template get<DeviceState>(id))
                    device->kind_flags = arg(1).truthy()
                                             ? device->kind_flags | DeviceState::one_sided
                                             : device->kind_flags & ~DeviceState::one_sided;
            return {};
        case op::device_operates_automatically_set:
            if(auto* r = absent_device(p, arg(0)))
                r->automatic = arg(1).truthy();
            for(u64 id : objects_of(p, arg(0)))
                if(auto* device = p.template get<DeviceState>(id))
                    device->automatic = arg(1).truthy();
            return {};
        case op::device_set_never_appears_locked:
            return {};

        case op::object_create:
        case op::object_create_anew:
            object_create(p, std::string(text_of(arg(0))), opcode == op::object_create_anew);
            return {};
        case op::object_destroy:
            for(u64 id : objects_of(p, arg(0)))
                despawn(p, id);
            return {};
        /* Every object but the players and what they hold: x30 clears the
         * level, its Covenant too, so nothing can kill the held player */
        case op::object_destroy_all: {
            std::vector<u64> gone;
            for(auto ent : p.template select<NetworkInfo, Model>())
            {
                auto const* held = p.template get<Attachment>(ent.id());
                if(p.template get<PlayerInfo>(ent.id()) || (held && p.template get<PlayerInfo>(held->parent)))
                    continue;
                gone.push_back(ent.id());
            }
            for(u64 id : gone)
                despawn(p, id);
            return {};
        }
        case op::object_create_containing:
        case op::object_create_anew_containing:
        case op::object_destroy_containing:
            for(auto const& [name, placement] : m_named)
            {
                if(name.find(text_of(arg(0))) == std::string::npos)
                    continue;
                if(opcode != op::object_destroy_containing)
                    object_create(p, name, opcode == op::object_create_anew_containing);
                else if(u64 const id = named_entity(p, name))
                    despawn(p, id);
            }
            return {};
        case op::object_teleport:
            with_objects(p, arg(0), [this, flag = std::string(text_of(arg(1)))](Proxy& p, u64 id) {
                teleport(p, id, flag);
            });
            return {};

        case op::object_set_facing:
            with_objects(p, arg(0), [this, flag = std::string(text_of(arg(1)))](Proxy& p, u64 id) {
                face(p, id, flag);
            });
            return {};
        case op::objects_attach:
            with_objects(
                p,
                arg(0),
                [this,
                 children = arg(2),
                 marker   = std::string(text_of(arg(1))),
                 at       = std::string(text_of(arg(3)))](Proxy& p, u64 parent) {
                    with_objects(p, children, [this, parent, marker, at](Proxy& p, u64 child) {
                        attach(p, parent, marker, child, at);
                    });
                });
            return {};
        case op::objects_detach:
            for(u64 parent : objects_of(p, arg(0)))
                for(u64 child : objects_of(p, arg(1)))
                    detach(p, parent, child);
            return {};

        /* Trigger volumes */
        /* Players left outside the volume join the others at the flag */
        case op::volume_teleport_players_not_inside: {
            auto const* volume = named(m_scenario->trigger_volumes, text_of(arg(0)));
            if(!volume)
                return {};
            std::vector<u64> outside;
            for(auto player : p.template select<PlayerInfo, Model>())
                if(!volume->contains(player.template get<Model>().position + Vecf3{0.f, 0.f, body_middle}))
                    outside.push_back(player.id());
            for(u64 id : outside)
                teleport(p, id, text_of(arg(1)));
            return {};
        }
        case op::volume_test_object:
        case op::volume_test_objects:
        case op::volume_test_objects_all: {
            auto const* volume  = named(m_scenario->trigger_volumes, text_of(arg(0)));
            auto const  objects = objects_of(p, arg(1));
            if(!volume || objects.empty())
                return value_t::boolean(false);
            bool const all = opcode == op::volume_test_objects_all;
            for(u64 id : objects)
            {
                auto const* model = p.template get<Model>(id);
                bool const  inside =
                    model && volume->contains(model->position + Vecf3{0.f, 0.f, body_middle});
                if(inside != all)
                    return value_t::boolean(inside);
            }
            return value_t::boolean(all);
        }

        /* Cutscenes */
        case op::camera_control:
            m_first_person = 0;
            m_camera_gen++;
            for_local_seats(p, [&](u32 seat) {
                GameEvent            ev{.type = GameEvent::CinematicCamera};
                CinematicCameraEvent control{.seat_idx = seat, .control = arg(0).truthy()};
                p.template subsystem<GameEventBus>().inject(ev, &control);
            });
            return {};
        case op::camera_set:
            m_first_person    = 0;
            m_camera_point    = std::string(text_of(arg(0)));
            m_camera_relative = 0;
            m_camera_gen++;
            m_camera_end = m_vm.now() + static_cast<libc_types::i64>(arg(1).as_real());
            camera_set(p, text_of(arg(0)), arg(1).as_real(), 0);
            return {};
        case op::camera_set_first_person: {
            /* Often of a unit created the line before */
            m_first_person = 0;
            m_camera_point.clear();
            with_objects(p, arg(0), [this, gen = ++m_camera_gen](Proxy&, u64 id) {
                if(gen == m_camera_gen && !m_first_person)
                    m_first_person = id;
            });
            return {};
        }
        case op::camera_set_relative: {
            m_first_person     = 0;
            m_camera_gen++;
            auto const objects = objects_of(p, arg(2));
            m_camera_point     = std::string(text_of(arg(0)));
            m_camera_relative  = objects.empty() ? 0 : objects.front();
            m_camera_end       = m_vm.now() + static_cast<libc_types::i64>(arg(1).as_real());
            camera_set(p, text_of(arg(0)), arg(1).as_real(), objects.empty() ? 0 : objects.front());
            return {};
        }
        case op::camera_time:
            return value_t::number(type_t::short_, camera_time(p));
        case op::fade_in:
        case op::fade_out: {
            auto& fade = p.template subsystem<CinematicState>().fade;
            bool const out = opcode == op::fade_out;
            fade = {
                .color   = Vecf3(arg(0).as_real(), arg(1).as_real(), arg(2).as_real()),
                .from    = out ? fade.opacity() : 1.f,
                .to      = out ? 1.f : 0.f,
                .seconds = arg(3).as_real() / tick_rate,
            };
            return {};
        }
        case op::cinematic_start:
        case op::cinematic_stop: {
            auto& state     = p.template subsystem<CinematicState>();
            bool const on   = opcode == op::cinematic_start;
            state.letterbox = on;
            state.playing   = on;
            state.input     = !on;
            return {};
        }
        case op::cinematic_show_letterbox:
            p.template subsystem<CinematicState>().letterbox = arg(0).truthy();
            return {};
        case op::cinematic_set_title:
            set_title(p, text_of(arg(0)));
            return {};
        case op::show_hud:
            p.template subsystem<CinematicState>().show_hud = arg(0).truthy();
            return {};
        case op::show_hud_help_text:
            p.template subsystem<CinematicState>().help.shown = arg(0).truthy();
            return {};
        case op::hud_set_help_text: {
            auto& help   = p.template subsystem<CinematicState>().help;
            help.message = std::string(text_of(arg(0)));
            help.elapsed = 0.f;
            log(fmt::format("help text: {}", help.message));
            return {};
        }
        /* Allegiances between teams, a team literal in the low short */
        case op::ai_allegiance:
            p.template subsystem<AllegianceState>().ally(team_of(arg(0)), team_of(arg(1)));
            return {};
        case op::ai_allegiance_remove:
            p.template subsystem<AllegianceState>().separate(team_of(arg(0)), team_of(arg(1)));
            return {};
        case op::ai_allegiance_broken: {
            using team_t      = AllegianceState::team_t;
            auto const& state = p.template subsystem<AllegianceState>();
            team_t const a = team_of(arg(0)), b = team_of(arg(1));
            return value_t::boolean(
                (a == team_t::player && state.betrayed(b)) || (b == team_t::player && state.betrayed(a)));
        }
        case op::hud_show_health:
            p.template subsystem<CinematicState>().hud_parts.health = arg(0).truthy();
            return {};
        case op::hud_show_shield:
            p.template subsystem<CinematicState>().hud_parts.shield = arg(0).truthy();
            return {};
        case op::hud_show_motion_sensor:
            p.template subsystem<CinematicState>().hud_parts.motion_sensor = arg(0).truthy();
            return {};
        case op::hud_show_crosshair:
            p.template subsystem<CinematicState>().hud_parts.crosshair = arg(0).truthy();
            return {};
        case op::hud_blink_health:
            p.template subsystem<CinematicState>().hud_blink.health = arg(0).truthy();
            return {};
        case op::hud_blink_shield:
            p.template subsystem<CinematicState>().hud_blink.shield = arg(0).truthy();
            return {};
        case op::hud_blink_motion_sensor:
            p.template subsystem<CinematicState>().hud_blink.motion_sensor = arg(0).truthy();
            return {};
        /* The HUD countdown, in minutes and seconds */
        case op::hud_set_timer_time:
            p.template subsystem<CinematicState>().timer.ticks =
                static_cast<libc_types::i64>((arg(0).as_real() * 60.f + arg(1).as_real()) * tick_rate);
            return {};
        case op::hud_set_timer_warning_time:
            p.template subsystem<CinematicState>().timer.warning =
                static_cast<libc_types::i64>((arg(0).as_real() * 60.f + arg(1).as_real()) * tick_rate);
            return {};
        case op::hud_set_timer_position: {
            auto& timer  = p.template subsystem<CinematicState>().timer;
            timer.x      = static_cast<i16>(arg(0).as_real());
            timer.y      = static_cast<i16>(arg(1).as_real());
            timer.corner = static_cast<u16>(arg(2).integer);
            return {};
        }
        case op::show_hud_timer:
            p.template subsystem<CinematicState>().timer.shown = arg(0).truthy();
            return {};
        case op::pause_hud_timer:
            p.template subsystem<CinematicState>().timer.paused = arg(0).truthy();
            return {};
        case op::hud_get_timer_ticks:
            return value_t::number(type_t::long_, static_cast<f32>(p.template subsystem<CinematicState>().timer.ticks));
        case op::hud_set_objective_text:
            p.template subsystem<CinematicState>().objective = std::string(text_of(arg(0)));
            return {};
        case op::enable_hud_help_flash:
            p.template subsystem<CinematicState>().help.flash = arg(0).truthy();
            return {};
        case op::player_enable_input:
            p.template subsystem<CinematicState>().input = arg(0).truthy();
            return {};
        case op::player_camera_control:
            p.template subsystem<CinematicState>().camera_control = arg(0).truthy();
            return {};

        /* Sounds: an object's, or at the listener without one */
        case op::sound_impulse_start: {
            auto const on = objects_of(p, arg(1));
            play(p, arg(0), on, false);
            m_impulses[static_cast<u32>(arg(0).integer)] = m_vm.now();
            /* A unit says it: its mouth follows the line */
            if(!on.empty() && p.template get<AnimationPlayback>(on.front()))
                m_speakers[on.front()] = {.mouth = mouth_of(p, arg(0)), .from = m_vm.now()};
            return {};
        }
        case op::unit_set_seat:
            with_objects(p, arg(0), [stance = std::string(text_of(arg(1)))](Proxy& p, u64 id) {
                if(auto* anim = p.template get<AnimationPlayback>(id))
                    anim->stance = stance;
            });
            return {};
        /* Health, as fractions of what a unit can have */
        case op::unit_get_health:
        case op::unit_get_shield: {
            auto const  units  = objects_of(p, arg(0));
            if(units.empty())
                return value_t::number(type_t::real_, -1.f);
            /* A vehicle: its body as the damage system left it, 0 for a
             * wreck; -1 would tell c40's banshee spawner it is gone */
            auto const* status = p.template get<BipedStatus>(units[0]);
            if(!status)
            {
                auto const* model = p.template get<Model>(units[0]);
                return value_t::number(
                    type_t::real_,
                    opcode == op::unit_get_health ? (model ? model->body : 1.f) : (model ? model->shield : 0.f));
            }
            return value_t::number(
                type_t::real_, opcode == op::unit_get_health ? status->body : status->shield);
        }
        case op::unit_set_desired_flashlight_state:
        case op::units_set_desired_flashlight_state:
            with_objects(p, arg(0), [on = arg(1).truthy()](Proxy& p, u64 id) {
                if(auto* status = p.template get<BipedStatus>(id))
                    status->light = on;
            });
            return {};
        case op::unit_get_current_flashlight_state: {
            auto const  units  = objects_of(p, arg(0));
            auto const* status = units.empty() ? nullptr : p.template get<BipedStatus>(units[0]);
            return value_t::boolean(status && status->light);
        }
        case op::unit_kill:
        case op::unit_kill_silent:
            with_objects(p, arg(0), [this](Proxy& p, u64 id) {
                if(auto* status = p.template get<BipedStatus>(id))
                    set_vitality(p, id, *status, 0.f, 0.f);
            });
            return {};
        case op::unit_set_current_vitality:
        case op::units_set_current_vitality:
            with_objects(
                p, arg(0), [this, body = arg(1).as_real(), shield = arg(2).as_real()](Proxy& p, u64 id) {
                    if(auto* status = p.template get<BipedStatus>(id))
                        set_vitality(
                            p,
                            id,
                            *status,
                            fraction(body, status->maximum_body()),
                            fraction(shield, status->maximum_shield()));
                    else if(auto* model = p.template get<Model>(id); model && model->max_shield > 0.f)
                    {
                        model->body   = body > 0.f ? 1.f : 0.f;
                        model->shield = fraction(shield, model->max_shield);
                    }
                });
            return {};
        case op::unit_set_maximum_vitality:
            with_objects(
                p, arg(0), [body = arg(1).as_real(), shield = arg(2).as_real()](Proxy& p, u64 id) {
                    if(auto* status = p.template get<BipedStatus>(id))
                    {
                        status->max_body   = body;
                        status->max_shield = shield;
                    }
                });
            return {};
        case op::unit_impervious:
            with_objects(p, arg(0), [harmless = arg(1).truthy()](Proxy& p, u64 id) {
                if(auto* status = p.template get<BipedStatus>(id))
                    status->invulnerable = harmless;
            });
            return {};
        case op::object_cannot_take_damage:
        case op::object_can_take_damage:
            with_objects(p, arg(0), [harmless = opcode == op::object_cannot_take_damage](Proxy& p, u64 id) {
                if(auto* status = p.template get<BipedStatus>(id))
                    status->invulnerable = harmless;
            });
            return {};
        case op::unit_set_emotion:
            with_objects(p, arg(0), [emotion = static_cast<i16>(arg(1).as_real())](Proxy& p, u64 id) {
                if(auto* anim = p.template get<AnimationPlayback>(id))
                    anim->emotion = emotion;
            });
            return {};
        /* A class of sounds (or classes, by prefix: "ambient", "vehicle")
         * eases to a gain over so many ticks */
        case op::sound_class_set_gain: {
            using type_t          = blam::sound::sound::type_t;
            std::string const which = lowered(text_of(arg(0)));
            ClassGainEvent change{.gain = arg(1).as_real(), .seconds = arg(2).as_real() / tick_rate};
            for(auto const& [value, name] : magic_enum::enum_entries<type_t>())
                if(static_cast<u32>(value) < 64 && name.starts_with(which))
                    change.classes |= u64(1) << static_cast<u32>(value);
            if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>(); sounds && change.classes)
            {
                SoundEvent ev{.type = SoundEvent::class_gain};
                sounds->inject(ev, &change);
            }
            return {};
        }
        /* Cut short: its last playing stops */
        case op::sound_impulse_stop: {
            auto it = m_impulse_ids.find(static_cast<u32>(arg(0).integer));
            if(it == m_impulse_ids.end())
                return {};
            if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
            {
                SoundEvent stop{.type = SoundEvent::stop_sound, .entity_id = it->second};
                sounds->inject(stop, nullptr);
            }
            m_impulse_ids.erase(it);
            m_impulses.erase(static_cast<u32>(arg(0).integer));
            return {};
        }
        case op::sound_impulse_time: {
            /* What is left of it, 0 once played out or never started */
            auto it = m_impulses.find(static_cast<u32>(arg(0).integer));
            if(it == m_impulses.end())
                return value_t::number(type_t::short_, 0.f);
            f32 const left = length_of(p, arg(0)) * tick_rate - static_cast<f32>(m_vm.now() - it->second);
            return value_t::number(type_t::short_, std::max(left, 0.f));
        }
        case op::sound_looping_start:
            /* Already playing, the sound system lets it carry on; one another
             * loop's stops_music ended starts again */
            if(loops(arg(0)))
                m_loops.insert(static_cast<u32>(arg(0).integer));
            else
                m_one_shots[static_cast<u32>(arg(0).integer)] = m_vm.now();
            play(p, arg(0), objects_of(p, arg(1)), true);
            return {};
        case op::sound_looping_set_alternate:
            if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
            {
                SoundEvent          ev{.type = SoundEvent::alternate, .entity_id = loop_id(arg(0))};
                AlternateSoundEvent alternate{.alternate = arg(1).truthy()};
                sounds->inject(ev, &alternate);
            }
            return {};
        case op::sound_looping_stop:
            m_loops.erase(static_cast<u32>(arg(0).integer));
            m_one_shots.erase(static_cast<u32>(arg(0).integer));
            if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
            {
                SoundEvent stop{.type = SoundEvent::stop_sound, .entity_id = loop_id(arg(0))};
                sounds->inject(stop, nullptr);
            }
            return {};

        /* Seats */
        case op::unit_enter_vehicle:
            with_objects(
                p,
                arg(1),
                [this, units = arg(0), seat = std::string(text_of(arg(2)))](Proxy& p, u64 vehicle) {
                    with_objects(p, units, [this, vehicle, seat](Proxy& p, u64 unit) {
                        seat_unit(p, unit, vehicle, seat, true);
                    });
                });
            return {};
        case op::vehicle_load_magic:
            with_objects(
                p,
                arg(0),
                [this, units = arg(2), seat = std::string(text_of(arg(1)))](Proxy& p, u64 vehicle) {
                    with_objects(p, units, [this, vehicle, seat](Proxy& p, u64 unit) {
                        seat_unit(p, unit, vehicle, seat, false);
                    });
                });
            return {};
        case op::unit_set_enterable_by_player:
            with_objects(p, arg(0), [on = arg(1).truthy()](Proxy& p, u64 id) {
                if(auto* physics = p.template get<ObjectPhysics>(id))
                    physics->player_enterable = on;
            });
            return {};
        /* A damage effect on objects, from nobody */
        case op::damage_object: {
            auto const tag = m_tags.find(static_cast<u32>(arg(0).integer));
            if(tag == m_tags.end() || !(*tag).matches(blam::tag_class_t::jpt))
                return {};
            for(u64 id : objects_of(p, arg(1)))
            {
                auto const* model = p.template get<Model>(id);
                auto const* info  = p.template get<PlayerInfo>(id);
                ObjectHitEvent hit{
                    .damage        = (*tag).as_ref(),
                    .target        = id,
                    .target_player = info ? info->player_idx : ObjectHitEvent::no_player,
                    .point         = model ? model->position : Vecf3{},
                };
                GameEvent ev{.type = GameEvent::ObjectHit};
                p.template subsystem<GameEventBus>().inject(ev, &hit);
            }
            return {};
        }
        /* Its riders, in seat order of boarding */
        case op::vehicle_riders: {
            std::vector<u64> out;
            for(u64 vehicle : objects_of(p, arg(0)))
            {
                for(auto const& rider : m_riders)
                    if(rider.vehicle == vehicle)
                        out.push_back(rider.unit);
                for(auto player : p.template select<PlayerInfo>())
                    if(player.template get<PlayerInfo>().riding.vehicle == vehicle)
                        out.push_back(player.id());
            }
            return list(std::move(out));
        }
        /* Who sits where the seat's flags say: the driver's, a gunner's,
         * or one by its label */
        case op::vehicle_driver:
        case op::vehicle_gunner: {
            using seat_flags_t = blam::scn::unit::seat_t::seat_flags_t;
            auto const want = opcode == op::vehicle_driver ? seat_flags_t::driver : seat_flags_t::gunner;
            auto const vehicles = objects_of(p, arg(0));
            value_t out{.type = call.ret_type};
            if(!vehicles.empty())
                for(auto const& [unit, seat] : occupants(p, vehicles.front()))
                    if(seat && (static_cast<u32>(seat->flags) & static_cast<u32>(want)))
                    {
                        out.objects.push_back(unit);
                        break;
                    }
            return out;
        }
        case op::vehicle_test_seat: {
            auto const vehicles = objects_of(p, arg(0));
            auto const units    = objects_of(p, arg(2));
            std::string const label = lowered(text_of(arg(1)));
            bool found = false;
            if(!vehicles.empty() && !units.empty())
                for(auto const& [unit, seat] : occupants(p, vehicles.front()))
                    found |= unit == units.front() && seat &&
                             lowered(seat->label.str()).find(label) != std::string::npos;
            return value_t::boolean(found);
        }
        /* The nearest of the objects to the one, -1 with none */
        case objects_distance_to_object_op: {
            auto const  to    = objects_of(p, arg(1));
            auto const* there = to.empty() ? nullptr : p.template get<Model>(to.front());
            f32         best  = -1.f;
            for(u64 id : objects_of(p, arg(0)))
                if(auto const* here = p.template get<Model>(id); here && there)
                {
                    f32 const d = glm::distance(here->position, there->position);
                    best = best < 0.f ? d : std::min(best, d);
                }
            return value_t::number(type_t::real_, best);
        }
        /* A starting profile's weapons and grenades for the players: its
         * weapons in place of theirs when reset, else picked up */
        case op::player_add_equipment: {
            auto profiles = m_scenario->player_start.profiles.data(m_magic);
            auto const at = static_cast<size_t>(static_cast<u16>(arg(1).integer));
            if(!profiles.has_value() || at >= profiles.value().size())
                return {};
            auto const& profile = profiles.value()[at];
            bool const  reset   = arg(2).truthy();
            auto&       bus     = p.template subsystem<GameEventBus>();
            auto const  give    = [&bus](EquipWeaponEvent equip) {
                GameEvent ev{.type = GameEvent::EquipWeapon};
                bus.inject(ev, &equip);
            };
            /* Grenades by the globals' kinds, in the profile's order */
            std::vector<blam::tag_index<>> grenade_kinds;
            if(auto globals_tag = m_tags.tag_of("globals\\globals"); globals_tag.has_value())
                if(auto globals = (*globals_tag)->template data<blam::globals::globals>(m_magic); globals.has_value())
                    if(auto kinds = globals.value()->grenades.data(m_magic); kinds.has_value())
                        for(auto const& kind : kinds.value())
                            grenade_kinds.push_back(kind.equipment.tag_id);
            std::array<u16, 4> const grenades{
                profile.frag_grenades, profile.plasma_nades, profile.c_nades, profile.d_nades};
            for(u64 unit : objects_of(p, arg(0)))
            {
                if(!p.template get<PlayerInfo>(unit))
                    continue;
                if(reset && profile.primary_weapon.valid())
                    give({.entity_id = unit,
                          .weapon    = profile.primary_weapon.tag_id,
                          .slung     = profile.secondary_weapon.valid() ? profile.secondary_weapon.tag_id
                                                                        : blam::tag_index<>{},
                          .mode      = EquipWeaponEvent::replicate});
                else
                    for(auto const& [weapon, loaded, total] :
                        {std::tuple{profile.primary_weapon, profile.rounds1_loaded, profile.rounds1_total},
                         std::tuple{profile.secondary_weapon, profile.rounds2_loaded, profile.rounds2_total}})
                        if(weapon.valid())
                            give({.entity_id = unit,
                                  .weapon    = weapon.tag_id,
                                  .mode      = EquipWeaponEvent::pick_up,
                                  .rounds    = {loaded, total}});
                for(size_t i = 0; i < grenade_kinds.size() && i < grenades.size(); i++)
                    for(u16 n = 0; n < grenades[i]; n++)
                        give({.entity_id = unit, .weapon = grenade_kinds[i], .mode = EquipWeaponEvent::pick_up});
            }
            return {};
        }
        /* Whether the unit carries the weapon, in hand or slung */
        case op::unit_has_weapon: {
            auto const  units = objects_of(p, arg(0));
            auto const* equip = units.empty() ? nullptr : p.template get<BipedEquipment>(units.front());
            auto const  kind  = m_tags.find(static_cast<u32>(arg(1).integer));
            bool        has   = false;
            if(equip && kind != m_tags.end())
                for(auto const& w : equip->weapons)
                    has |= w.tag && w.tag->as_ref().tag_id == (*kind).as_ref().tag_id;
            return value_t::boolean(has);
        }
        /* Whether the unit holds the weapon, out and ready */
        case op::unit_has_weapon_readied: {
            auto const units = objects_of(p, arg(0));
            auto const& files = p.template subsystem<BlamFiles<halo_version>>();
            auto const* equip = units.empty() ? nullptr : p.template get<BipedEquipment>(units.front());
            auto const* held  = equip ? equip->held(files.load_generation) : nullptr;
            auto const  kind  = m_tags.find(static_cast<u32>(arg(1).integer));
            return value_t::boolean(held && held->tag && kind != m_tags.end() && held->tag->as_ref().tag_id == (*kind).as_ref().tag_id);
        }
        case op::unit_get_total_grenade_count: {
            auto const units = objects_of(p, arg(0));
            auto const* equip = units.empty() ? nullptr : p.template get<BipedEquipment>(units.front());
            i32 count = 0;
            if(equip)
                for(auto const& kind : equip->equipment)
                    count += kind.left;
            return value_t::number(type_t::short_, static_cast<f32>(count));
        }
        /* No night vision in campaign: the flashlight is all there is */
        case op::unit_solo_player_integrated_night_vision_is_active:
            return value_t::boolean(false);
        /* Hints and housekeeping the original's streaming and debugging
         * needed: nothing to do here */
        case op::objects_predict:
        case op::object_type_predict:
        case op::object_beautify:
        case op::object_pvs_activate:
        case op::object_pvs_set_camera:
        case op::object_pvs_set_object:
        case op::object_pvs_clear:
        case op::garbage_collect_now:
        case op::inspect:
        case op::cls:
        case op::rasterizer_model_ambient_reflection_tint:
        case op::rasterizer_lights_reset_for_new_map:
        case op::render_lights:
        case op::time_code_show:
        case op::time_code_start:
        case op::cinematic_set_near_clip_distance:
        case op::cinematic_suppress_bsp_object_creation:
        case op::ai_force_active:
        case op::ai_allow_dormant:
        case op::ai_renew:
        case op::ai_free:
        case op::ai_link_activation:
        case op::ai_reconnect:
        case op::breakable_surfaces_enable:
        case op::breakable_surfaces_reset:
            return {};
        /* Whether any of the units sits in the vehicle's seat */
        case op::vehicle_test_seat_list: {
            auto const vehicles = objects_of(p, arg(0));
            if(vehicles.empty())
                return value_t::boolean(false);
            std::string const seat = lowered(text_of(arg(1)));
            for(u64 unit : objects_of(p, arg(2)))
                if(in_seat(p, unit, vehicles.front(), seat))
                    return value_t::boolean(true);
            return value_t::boolean(false);
        }
        case op::unit_exit_vehicle:
            with_objects(p, arg(0), [this](Proxy& p, u64 unit) { unseat(p, unit); });
            return {};
        case op::vehicle_unload:
            with_objects(p, arg(0), [this, seat = std::string(text_of(arg(1)))](Proxy& p, u64 vehicle) {
                for(auto const& rider : std::vector(m_riders))
                    if(rider.vehicle == vehicle && rider.seat.find(seat) != std::string::npos)
                        unseat(p, rider.unit);
                for(auto player : p.template select<PlayerInfo>())
                    if(player.template get<PlayerInfo>().riding.vehicle == vehicle)
                        unseat(p, player.id());
            });
            return {};

        /* Recorded control, flown */
        case op::recording_play:
        case op::recording_play_and_hover:
        case op::recording_play_and_delete:
            /* Waiting on its object, a recording still has all of its time */
            if(auto const* recording = named(m_scenario->recorded_animations, text_of(arg(1))))
                for(u32 net_id : spawning_of(arg(0)))
                    m_queued_recordings[net_id] = recording->length_of_animation;
            with_objects(
                p,
                arg(0),
                [this,
                 name = std::string(text_of(arg(1))),
                 end  = opcode == op::recording_play_and_hover    ? end_t::hover
                        : opcode == op::recording_play_and_delete ? end_t::destroy
                                                                  : end_t::stop](Proxy& p, u64 id) {
                    start_recording(p, id, name, end);
                });
            return value_t::boolean(true);
        case op::recording_kill:
            for(u64 id : objects_of(p, arg(0)))
                stop_recording(p, id, end_t::stop);
            return {};
        case op::recording_time: {
            f32 left = 0.f;
            for(u64 id : objects_of(p, arg(0)))
                for(auto const& r : m_recordings)
                    if(r.entity == id)
                        left = std::max(left, static_cast<f32>(r.length - static_cast<i32>(r.play.tick())));
            for(u32 net_id : spawning_of(arg(0)))
                if(auto it = m_queued_recordings.find(net_id); it != m_queued_recordings.end())
                    left = std::max(left, static_cast<f32>(it->second));
            return value_t::number(type_t::short_, left);
        }
        case op::vehicle_hover:
            with_objects(p, arg(0), [this, on = arg(1).truthy()](Proxy& p, u64 id) {
                hover(p, id, on);
            });
            return {};

        /* The tutorial's questions about the first player */
        case op::player_action_test_reset:
            m_tests = {};
            return {};
        case op::player_action_test_look_relative_left:
            return value_t::boolean(m_tests.left > look_test);
        case op::player_action_test_look_relative_right:
            return value_t::boolean(m_tests.right > look_test);
        case op::player_action_test_look_relative_up:
            return value_t::boolean(m_tests.up > look_test);
        case op::player_action_test_look_relative_down:
            return value_t::boolean(m_tests.down > look_test);
        case op::player_action_test_look_relative_all_directions:
            return value_t::boolean(
                std::min({m_tests.left, m_tests.right, m_tests.up, m_tests.down}) > look_test);
        case op::player_action_test_action:
            return value_t::boolean(m_tests.action);
        case op::player_action_test_accept:
            return value_t::boolean(m_tests.accept);
        case op::player_action_test_back:
            return value_t::boolean(m_tests.back);
        case op::player_action_test_primary_trigger:
            return value_t::boolean(m_tests.primary);
        case op::player_action_test_grenade_trigger:
            return value_t::boolean(m_tests.grenade);
        case op::player_action_test_zoom:
            return value_t::boolean(m_tests.zoom);
        case player_action_test_jump_op:
            return value_t::boolean(m_tests.jump);
        case op::players_unzoom_all:
            p.template subsystem<CinematicState>().unzooms++;
            return {};
        case op::player0_joystick_set_is_normal:
            return value_t::boolean(true);
        case op::player0_look_pitch_is_inverted:
            return value_t::boolean(p.template subsystem<CinematicState>().invert_pitch);
        case op::player0_look_invert_pitch:
            p.template subsystem<CinematicState>().invert_pitch = arg(0).truthy();
            return {};
        case op::objects_can_see_object: {
            auto const  targets = objects_of(p, arg(1));
            auto const* target  = targets.empty() ? nullptr : p.template get<Model>(targets.front());
            return value_t::boolean(
                target && can_see(p, objects_of(p, arg(0)), center_of(*target), arg(2).as_real()));
        }
        case op::objects_can_see_flag: {
            auto const* flag = named(m_scenario->cutscene.flags, text_of(arg(1)));
            return value_t::boolean(flag && can_see(p, objects_of(p, arg(0)), flag->position, arg(2).as_real()));
        }

        /* Animations of the unit's own, or the cutscene's */
        case op::custom_animation:
        case op::custom_animation_list:
            queue_custom(arg(0), graph_of(arg(1)), text_of(arg(2)), 0);
            with_objects(
                p,
                arg(0),
                [this,
                 graph = graph_of(arg(1)),
                 name  = std::string(text_of(arg(2))),
                 blend = arg(3).truthy()](Proxy& p, u64 id) {
                    custom_animation(p, id, graph, name, blend);
                });
            return value_t::boolean(true);
        /* Scenery plays a clip of a graph by name */
        case op::scenery_animation_start:
        case op::scenery_animation_start_at_frame:
            with_objects(
                p,
                arg(0),
                [this,
                 graph = graph_of(arg(1)),
                 name  = std::string(text_of(arg(2))),
                 frame = opcode == op::scenery_animation_start_at_frame
                             ? static_cast<i32>(arg(3).as_real())
                             : 0](Proxy& p, u64 id) { custom_animation(p, id, graph, name, false, frame); });
            return {};
        case op::unit_custom_animation_at_frame:
            queue_custom(arg(0), graph_of(arg(1)), text_of(arg(2)), static_cast<i32>(arg(4).as_real()));
            with_objects(
                p,
                arg(0),
                [this,
                 graph = graph_of(arg(1)),
                 name  = std::string(text_of(arg(2))),
                 blend = arg(3).truthy(),
                 frame = static_cast<i32>(arg(4).as_real())](Proxy& p, u64 id) {
                    custom_animation(p, id, graph, name, blend, frame);
                });
            return value_t::boolean(true);
        /* Suspended, a unit hangs where it is: no physics moves it */
        case op::object_set_permutation:
            for(u64 id : objects_of(p, arg(0)))
            {
                GameEvent           ev{.type = GameEvent::SetPermutation};
                SetPermutationEvent change{
                    .object      = id,
                    .region      = std::string(text_of(arg(1))),
                    .permutation = std::string(text_of(arg(2))),
                };
                p.template subsystem<GameEventBus>().inject(ev, &change);
            }
            return {};
        /* MCC's bit operations on longs */
        case bitwise_and_op:
        case bitwise_right_shift_op: {
            /* Exact as longs: as reals they'd lose bits past 2^24 */
            auto const whole = [](value_t const& v) {
                return static_cast<u32>(v.type == type_t::real_ ? static_cast<i32>(v.real) : v.integer);
            };
            u32 const a = whole(arg(0)), b = whole(arg(1));
            u32 const r = opcode == bitwise_and_op ? (a & b) : (b < 32 ? a >> b : 0u);
            value_t   out = value_t::number(call.ret_type, static_cast<f32>(static_cast<i32>(r)));
            out.integer   = static_cast<i32>(r);
            return out;
        }
        /* MCC's mission progress for its menus: nothing here keeps it */
        case mcc_mission_segment_op:
            return {};
        /* Its weapon and grenades die with it */
        case op::unit_doesnt_drop_items:
            for(u64 id : objects_of(p, arg(0)))
                if(auto* actor = p.template get<Actor>(id))
                    actor->keeps_items = true;
            return {};
        case op::unit_suspended:
            for(u64 id : objects_of(p, arg(0)))
            {
                if(arg(1).truthy())
                    m_suspended.insert(id);
                else
                    m_suspended.erase(id);
                carry(p, id, arg(1).truthy() || playing_recording(id) || m_hovering.contains(id));
            }
            return {};
        case op::object_set_scale:
            with_objects(
                p,
                arg(0),
                [this, to = static_cast<f32>(arg(1).as_real()), ticks = static_cast<i32>(arg(2).as_real())](
                    Proxy& p, u64 id) {
                    auto const* model = p.template get<Model>(id);
                    m_scaling[id]     = {.from = model ? model->scale : 1.f, .to = to, .ticks = std::max(ticks, 0)};
                });
            return {};
        case op::effect_new:
            if(auto const* flag = named(m_scenario->cutscene.flags, text_of(arg(1))))
            {
                /* A flag faces by yaw and pitch: x10's projector points up */
                f32 const cp = std::cos(flag->facing.y);
                spawn_effect(
                    p,
                    arg(0),
                    flag->position,
                    Vecf3{cp * std::cos(flag->facing.x), cp * std::sin(flag->facing.x), std::sin(flag->facing.y)});
            }
            return {};
        /* A damage effect at a flag, from nobody: a10's shield test zap */
        case op::damage_new:
            damage_at(p, static_cast<u32>(arg(0).integer), text_of(arg(1)));
            return {};
        case op::effect_new_on_object_marker:
            for(u64 id : objects_of(p, arg(1)))
                if(auto const* model = p.template get<Model>(id))
                {
                    Matf4 at = model->transform;
                    if(auto const marker = model->tag ? bind_marker_node(*model->tag, text_of(arg(2)), m_magic) : std::nullopt)
                    {
                        auto const* anim = p.template get<AnimationPlayback>(id);
                        auto const  node = static_cast<size_t>(marker->node);
                        if(anim && marker->node >= 0 && node < anim->pose.size())
                            at = at * anim->pose[node];
                        at = at * marker->transform;
                    }
                    spawn_effect(p, arg(0), Vecf3(at[3]), glm::normalize(Vecf3(at[0])));
                }
            return {};
        case op::unit_open:
        case op::unit_close:
            for(u64 id : objects_of(p, arg(0)))
                unit_door(p, id, opcode == op::unit_open);
            return {};
        case op::unit_stop_custom_animation:
            for(u64 id : objects_of(p, arg(0)))
                stop_custom(p, id);
            return {};
        case op::unit_get_custom_animation_time:
        case op::scenery_get_animation_time:
        case op::unit_is_playing_custom_animation: {
            f32 left = 0.f;
            for(u64 id : objects_of(p, arg(0)))
                if(auto it = m_custom.find(id); it != m_custom.end())
                    left = std::max(left, static_cast<f32>(static_cast<i32>(frame_count(*it->second.clip)) - it->second.frame));
            for(u32 net_id : spawning_of(arg(0)))
                if(auto it = m_queued_custom.find(net_id); it != m_queued_custom.end())
                    left = std::max(left, static_cast<f32>(it->second));
            if(opcode == op::unit_is_playing_custom_animation)
                return value_t::boolean(left > 0.f);
            return value_t::number(type_t::short_, left);
        }

        /* The game being played: the shell's difficulty, checkpoints, the
         * level's end; the game mode keeps them */
        case op::game_difficulty_get:
        case op::game_difficulty_get_real:
            return {.type    = type_t::game_difficulty,
                    .integer = p.template subsystem<GameState>().difficulty};
        case op::game_is_cooperative: {
            u32 players = 0;
            for(auto const& player : p.template subsystem<GameState>().players)
                players += player.player_idx != ObjectHitEvent::no_player;
            return value_t::boolean(players > 1);
        }
        case op::game_save:
        case op::game_save_no_timeout:
        case op::game_save_totally_unsafe: {
            GameEvent       ev{.type = GameEvent::Checkpoint};
            CheckpointEvent save{};
            if(opcode == op::game_save_no_timeout)
                save.timeout = std::numeric_limits<f32>::infinity();
            else if(opcode == op::game_save_totally_unsafe)
                save.timeout = 0.f;
            p.template subsystem<GameEventBus>().inject(ev, &save);
            /* From here on: the next tick may come before the save is taken */
            if(auto& state = p.template subsystem<GameState>(); state.kind == GameState::kind_t::campaign)
                state.saving = true;
            return {};
        }
        case op::game_save_cancel: {
            GameEvent       ev{.type = GameEvent::Checkpoint};
            CheckpointEvent cancel{.cancel = true};
            p.template subsystem<GameEventBus>().inject(ev, &cancel);
            return {};
        }
        case op::object_set_collideable:
            with_objects(p, arg(0), [solid = arg(1).truthy()](Proxy& p, u64 id) {
                if(auto* physics = p.template get<ObjectPhysics>(id))
                    physics->collideable = solid;
            });
            return {};
        case op::game_saving:
            return value_t::boolean(p.template subsystem<GameState>().saving);
        case op::game_safe_to_save:
        case op::game_all_quiet:
            return value_t::boolean(p.template subsystem<GameState>().quiet);
        /* A press from here back to the save that follows skips the rest */
        case op::cinematic_skip_start_internal:
            m_skip = {.open = true, .saves = p.template subsystem<GameState>().saves};
            return {};
        case op::cinematic_skip_stop_internal:
            m_skip = {};
            return {};
        case op::game_reverted:
            return value_t::boolean(p.template subsystem<GameState>().reverted_since_save);
        /* No dialogue system to wait on: lines may always start */
        case op::game_safe_to_speak:
            return value_t::boolean(true);
        /* Back to the last checkpoint */
        case op::game_revert:
        case op::game_lost: {
            GameEvent         ev{.type = GameEvent::WorldRestore};
            WorldRestoreEvent restore{};
            p.template subsystem<GameEventBus>().inject(ev, &restore);
            p.template subsystem<GameState>().reverts++;
            p.template subsystem<GameState>().reverted_since_save = true;
            return {};
        }
        case op::game_won: {
            GameEvent    ev{.type = GameEvent::GameWon};
            GameWonEvent won{};
            /* The level ends once the music it last struck up is over */
            for(auto const& [sound, since] : m_one_shots)
            {
                f32 const left = length_of(p, {.integer = static_cast<i32>(sound)}) -
                                 static_cast<f32>(m_vm.now() - since) / tick_rate;
                won.linger = std::clamp(left, won.linger, max_linger);
            }
            p.template subsystem<GameEventBus>().inject(ev, &won);
            return {};
        }
        case op::game_time:
            return value_t::number(type_t::long_, static_cast<f32>(m_vm.now()));

        /* Structure BSPs */
        case op::switch_bsp: {
            auto&     bsps  = p.template subsystem<BSPCache<halo_version>>();
            i32 const index = static_cast<i32>(arg(0).as_real());
            if(index >= 0 && static_cast<size_t>(index) < bsps.sections.size())
                bsps.active_section = static_cast<i16>(index);
            return {};
        }
        case op::structure_bsp_index:
            return value_t::number(
                type_t::short_, p.template subsystem<BSPCache<halo_version>>().active_section);

        /* Encounters, without minds of their own */
        case op::ai_place:
            ai_place(p, std::string(text_of(arg(0))));
            return {};
        case op::ai_spawn_actor:
            ai_spawn_actor(p, std::string(text_of(arg(0))));
            return {};
        /* Those alive that are not infection forms, which swarm */
        case op::ai_swarm_count: {
            i32 count = 0;
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto const* status = p.template get<BipedStatus>(id);
                   (!status || !status->dead) && actor_type_of(p, id) == blam::scn::actor_type_t::infection_form)
                    count++;
            return value_t::number(type_t::short_, static_cast<f32>(count));
        }
        case op::ai_nonswarm_count: {
            auto const units = ai_actors(p, text_of(arg(0)));
            i32        count = 0;
            for(u64 id : units)
                if(auto const* status = p.template get<BipedStatus>(id);
                   (!status || !status->dead) && actor_type_of(p, id) != blam::scn::actor_type_t::infection_form)
                    count++;
            return value_t::number(type_t::short_, static_cast<f32>(count));
        }
        /* Told whom to fight: the nearest player, or the nearest of a group */
        case op::ai_try_to_fight_player:
        case op::ai_try_to_fight: {
            std::vector<u64> const foes =
                opcode == op::ai_try_to_fight ? ai_actors(p, text_of(arg(1))) : std::vector<u64>{};
            for(u64 id : ai_actors(p, text_of(arg(0))))
            {
                auto* actor = p.template get<Actor>(id);
                auto const* at = p.template get<Model>(id);
                if(!actor || !at)
                    continue;
                u64 best = 0;
                f32 near = std::numeric_limits<f32>::max();
                auto consider = [&](u64 foe) {
                    auto const* model  = p.template get<Model>(foe);
                    auto const* status = p.template get<BipedStatus>(foe);
                    if(!model || (status && status->dead))
                        return;
                    if(f32 const d = glm::distance(model->position, at->position); d < near)
                    {
                        near = d;
                        best = foe;
                    }
                };
                if(opcode == op::ai_try_to_fight_player)
                    for(auto player : p.template select<PlayerInfo>())
                        consider(player.id());
                else
                    for(u64 foe : foes)
                        consider(foe);
                if(!best)
                    continue;
                actor->target    = best;
                actor->last_seen = p.template get<Model>(best)->position;
                actor->seen_ago  = 0.f;
                actor->state     = Actor::state_t::combat;
                actor->position  = -1;
            }
            return {};
        }
        /* The dead are no longer actors: a body left in a volume doesn't
         * count for volume_test_objects */
        case op::ai_actors: {
            auto units = ai_actors(p, text_of(arg(0)));
            std::erase_if(units, [&p](u64 id) {
                auto const* status = p.template get<BipedStatus>(id);
                return status && status->dead;
            });
            auto out    = list(units);
            out.pending = ai_spawning(text_of(arg(0)));
            return out;
        }
        case op::ai_living_count:
            return value_t::number(type_t::short_, static_cast<f32>(ai_living(p, text_of(arg(0)))));
        /* The scripts' switch for every actor's thinking */
        case op::ai:
            p.template subsystem<GameState>().ai_enabled = arg(0).truthy();
            return {};
        case op::ai_grenades:
            p.template subsystem<GameState>().ai_grenades = arg(0).truthy();
            return {};
        case op::ai_dialogue_triggers:
            p.template subsystem<GameState>().ai_dialogue = arg(0).truthy();
            return {};
        case op::ai_prefer_target:
            for(u64 id : objects_of(p, arg(0)))
                if(arg(1).truthy())
                    p.template subsystem<GameState>().preferred_targets.insert(id);
                else
                    p.template subsystem<GameState>().preferred_targets.erase(id);
            return {};
        /* The most alarmed of the squad: 0 nobody, 1 inactive, 2 at
         * ease, 3 guarding, 4 searching, 5 knows its target, 6 fighting
         * one in view */
        case op::ai_status: {
            using state_t = Actor::state_t;
            i32 status    = 0;
            for(u64 id : ai_actors(p, text_of(arg(0))))
            {
                auto const* actor  = p.template get<Actor>(id);
                auto const* vitals = p.template get<BipedStatus>(id);
                if(!actor || (vitals && vitals->dead))
                    continue;
                bool const guarding = actor->idle_state == static_cast<i16>(blam::scn::ai::state_t::guarding) ||
                                      actor->idle_state == static_cast<i16>(blam::scn::ai::state_t::guarding_at_guard_position);
                i32 const here = actor->braindead                   ? 1
                                 : actor->state == state_t::combat  ? (actor->seen_ago <= seen_recently ? 6 : 5)
                                 : actor->state == state_t::retreat ? 5
                                 : actor->state == state_t::pursuit ? 4
                                 : guarding                         ? 3
                                                                    : 2;
                status = std::max(status, here);
            }
            return value_t::number(type_t::short_, static_cast<f32>(status));
        }
        case op::ai_living_fraction:
        case op::ai_strength: {
            auto const it    = m_actors.find(lowered(text_of(arg(0))));
            f32 const  total = it == m_actors.end() ? 0.f : static_cast<f32>(it->second.size());
            f32 const  alive = static_cast<f32>(ai_living(p, text_of(arg(0))));
            return value_t::number(type_t::real_, total > 0.f ? alive / total : 0.f);
        }
        /* Orders to the actors: what the actor system follows */
        case op::ai_attack:
        case op::ai_defend:
        case op::ai_retreat:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                {
                    actor->order = opcode == op::ai_attack   ? Actor::order_t::attack
                                   : opcode == op::ai_defend ? Actor::order_t::defend
                                                             : Actor::order_t::retreat;
                    /* Where it stands was picked for the old order */
                    actor->position = -1;
                }
            return {};
        /* Nav points: a team's, or one player's, over a flag or an object */
        case op::activate_team_nav_point_flag:
        case op::activate_team_nav_point_object:
        case activate_nav_point_flag_op:
        case activate_nav_point_object_op: {
            bool const team = opcode == op::activate_team_nav_point_flag ||
                              opcode == op::activate_team_nav_point_object;
            bool const flag = opcode == op::activate_team_nav_point_flag || opcode == activate_nav_point_flag_op;
            GameState::nav_point_t nav{.arrow = std::string(text_of(arg(0))), .offset = arg(3).as_real()};
            if(team)
                nav.team = static_cast<i16>(team_of(arg(1)));
            else if(auto const units = objects_of(p, arg(1)); !units.empty())
                if(auto const* info = p.template get<PlayerInfo>(units.front()))
                    nav.player = static_cast<i32>(info->player_idx);
            if(!team && nav.player < 0)
                return {};
            if(flag)
            {
                auto const* marked = named(m_scenario->cutscene.flags, text_of(arg(2)));
                if(!marked)
                    return log(fmt::format("nav point: no flag {}", text_of(arg(2)))), value_t{};
                nav.flag     = std::string(text_of(arg(2)));
                nav.position = marked->position;
            } else if(auto const objects = objects_of(p, arg(2)); !objects.empty())
            {
                /* A player's body goes by its player: it has no net id */
                if(auto const* body = p.template get<PlayerInfo>(objects.front()))
                    nav.unit = static_cast<i32>(body->player_idx);
                else
                    nav.object = objects.front();
            } else
                return {};
            auto& navs = p.template subsystem<GameState>().nav_points;
            std::erase_if(navs, [&nav](auto const& other) {
                return other.team == nav.team && other.player == nav.player && other.flag == nav.flag &&
                       other.object == nav.object && other.unit == nav.unit;
            });
            navs.push_back(std::move(nav));
            return {};
        }
        case op::deactivate_team_nav_point_flag:
        case op::deactivate_team_nav_point_object:
        case deactivate_nav_point_flag_op:
        case deactivate_nav_point_object_op: {
            bool const team = opcode == op::deactivate_team_nav_point_flag ||
                              opcode == op::deactivate_team_nav_point_object;
            bool const flag = opcode == op::deactivate_team_nav_point_flag || opcode == deactivate_nav_point_flag_op;
            i16 const  whose_team = team ? static_cast<i16>(team_of(arg(0))) : i16{-1};
            i32        whose_player = -1;
            if(!team)
                if(auto const units = objects_of(p, arg(0)); !units.empty())
                    if(auto const* info = p.template get<PlayerInfo>(units.front()))
                        whose_player = static_cast<i32>(info->player_idx);
            auto const name    = flag ? std::string(text_of(arg(1))) : std::string{};
            auto const objects = flag ? std::vector<u64>{} : objects_of(p, arg(1));
            std::erase_if(p.template subsystem<GameState>().nav_points, [&](auto const& nav) {
                if(nav.team != whose_team || nav.player != whose_player)
                    return false;
                if(flag)
                    return nav.flag == name;
                return std::any_of(objects.begin(), objects.end(), [&](u64 id) {
                    auto const* body = p.template get<PlayerInfo>(id);
                    return body ? nav.unit == static_cast<i32>(body->player_idx) : nav.object == id;
                });
            });
            return {};
        }
        case op::player_effect_set_max_translation:
        case op::player_effect_set_max_rotation:
        case op::player_effect_start:
        case op::player_effect_stop: {
            using kind_t = PlayerEffectEvent::kind_t;
            PlayerEffectEvent effect{};
            if(opcode == op::player_effect_set_max_translation || opcode == op::player_effect_set_max_rotation)
            {
                effect.kind  = opcode == op::player_effect_set_max_translation ? kind_t::max_translation
                                                                              : kind_t::max_rotation;
                effect.value = Vecf3{arg(0).as_real(), arg(1).as_real(), arg(2).as_real()};
            } else if(opcode == op::player_effect_start)
            {
                effect.value.x = arg(0).as_real();
                effect.seconds = arg(1).as_real();
            } else
            {
                effect.kind    = kind_t::stop;
                effect.seconds = arg(0).as_real();
            }
            GameEvent ev{.type = GameEvent::PlayerEffect};
            p.template subsystem<GameEventBus>().inject(ev, &effect);
            return {};
        }
        /* No rumble motors to drive */
        case op::player_effect_set_max_rumble:
            return {};
        case op::ai_timer_expire:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id); actor && actor->delay > 0.f)
                {
                    actor->timed    = true;
                    actor->delay    = 0.f;
                    actor->delay_up = true;
                }
            return {};
        case op::ai_braindead:
        case op::ai_set_blind:
        case op::ai_set_deaf:
        case op::ai_follow_target_players:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                {
                    bool const on = opcode == op::ai_follow_target_players || arg(1).truthy();
                    if(opcode == op::ai_braindead)
                        actor->braindead = on;
                    else if(opcode == op::ai_set_blind)
                        actor->blind = on;
                    else if(opcode == op::ai_set_deaf)
                        actor->deaf = on;
                    else
                        actor->follow_players = true;
                }
            return {};
        case op::ai_follow_target_ai: {
            auto const leaders = ai_actors(p, text_of(arg(1)));
            u64 leader         = 0;
            for(u64 id : leaders)
                if(auto const* status = p.template get<BipedStatus>(id); status && !status->dead)
                {
                    leader = id;
                    break;
                }
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id); actor && id != leader)
                    actor->follow_leader = leader;
            return {};
        }
        case op::ai_follow_distance:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                    actor->follow_distance = arg(1).real;
            return {};
        /* On a vehicle, its riders: a dropship's gunners */
        case op::object_set_melee_attack_inhibited:
        case op::object_set_ranged_attack_inhibited:
            for(u64 id : objects_of(p, arg(0)))
            {
                std::vector<u64> units{id};
                for(auto const& rider : m_riders)
                    if(rider.vehicle == id)
                        units.push_back(rider.unit);
                for(u64 unit : units)
                    if(auto* actor = p.template get<Actor>(unit))
                        (opcode == op::object_set_melee_attack_inhibited ? actor->no_melee : actor->no_ranged) =
                            arg(1).truthy();
            }
            return {};
        case op::ai_disregard:
            /* The named objects are left alone; today only the target drops */
            for(u64 id : objects_of(p, arg(0)))
                for(auto ent : p.template select<Actor>())
                    if(auto& actor = ent.template get<Actor>(); actor.target == id)
                        actor.target = 0;
            return {};
        case op::ai_magically_see_players:
        case op::ai_magically_see_encounter: {
            std::vector<u64> seen;
            if(opcode == op::ai_magically_see_players)
            {
                for(auto player : p.template select<PlayerInfo, PlayerCamera, NetworkInfo>())
                {
                    auto [info, cam, net] = player.components();
                    if(biped_shown(info, cam, net))
                        seen.push_back(player.id());
                }
            } else
                seen = ai_actors(p, text_of(arg(1)));
            for(u64 id : ai_actors(p, text_of(arg(0))))
            {
                auto* actor = p.template get<Actor>(id);
                auto const* model = p.template get<Model>(id);
                if(!actor || !model || seen.empty())
                    continue;
                u64   nearest = 0;
                f32   best    = std::numeric_limits<f32>::max();
                for(u64 other : seen)
                    if(auto const* target = p.template get<Model>(other))
                        if(f32 const d = glm::distance(target->position, model->position); d < best)
                        {
                            best    = d;
                            nearest = other;
                        }
                if(nearest && nearest != id)
                {
                    actor->target    = nearest;
                    actor->last_seen = p.template get<Model>(nearest)->position;
                    actor->seen_ago  = 0.f;
                    if(actor->state == Actor::state_t::idle)
                        actor->state = Actor::state_t::combat;
                }
            }
            return {};
        }
        case op::ai_migrate:
        case op::ai_migrate_and_speak:
            migrate(p, ai_actors(p, lowered(text_of(arg(0)))), std::string(text_of(arg(1))));
            return {};
        /* Units named directly, actors already, join the squad */
        case op::ai_migrate_by_unit:
        case op::ai_attach:
            if(auto const spawning = spawning_of(arg(0)); !spawning.empty())
                migrate(p, {}, std::string(text_of(arg(1))), spawning);
            with_objects(p, arg(0), [this, path = std::string(text_of(arg(1)))](Proxy& p, u64 id) {
                migrate(p, {id}, path);
            });
            return {};
        /* Back to their squad's starting locations, or only those standing
         * on nothing (left behind in an unloaded section) */
        case op::ai_teleport_to_starting_location:
        case op::ai_teleport_to_starting_location_if_unsupported: {
            bool const only_unsupported = opcode == op::ai_teleport_to_starting_location_if_unsupported;
            std::map<std::pair<i16, i16>, size_t> taken;
            for(u64 id : ai_actors(p, lowered(text_of(arg(0)))))
            {
                auto* actor = p.template get<Actor>(id);
                auto* model = p.template get<Model>(id);
                auto const* squad = actor ? squad_of(*actor) : nullptr;
                auto starts = squad ? squad->start_locations.data(m_magic) : decltype(squad->start_locations.data(m_magic)){};
                if(!model || !starts.has_value() || starts.value().empty())
                    continue;
                if(only_unsupported && supported(p, id, model->position))
                    continue;
                auto const& at  = starts.value()[taken[{actor->encounter, actor->squad}]++ % starts.value().size()];
                model->position = at.position;
                model->rotation = glm::angleAxis(at.facing, Vecf3{0.f, 0.f, 1.f});
                model->update_matrix();
                actor->post     = at.position;
                actor->position = -1;
                if(auto* physics = p.template get<ObjectPhysics>(id))
                    physics->teleported = true;
            }
            return {};
        }
        /* Its squad's maneuver, now */
        case op::ai_maneuver:
            for(u64 id : ai_actors(p, lowered(text_of(arg(0)))))
                if(auto* actor = p.template get<Actor>(id))
                    if(auto const* squad = squad_of(*actor); squad && squad->maneuver_to_squad >= 0)
                        actor->maneuver = squad->maneuver_to_squad;
            maneuvers(p);
            return {};
        case op::ai_maneuver_enable:
            for(u64 id : ai_actors(p, lowered(text_of(arg(0)))))
                if(auto* actor = p.template get<Actor>(id))
                    actor->no_maneuver = !arg(1).truthy();
            return {};
        case op::ai_free_units:
        case op::ai_playfight:
            return {};
        /* Command lists: units walking, flying and looking as a list says */
        /* Its own actor, of the variant given, outside any encounter */
        case op::ai_attach_free: {
            auto tag = m_tags.find(static_cast<u32>(arg(1).integer));
            if(tag == m_tags.end() || !(*tag).matches(blam::tag_class_t::actv))
                return {};
            with_objects(p, arg(0), [actv = (*tag).tag_id.value()](Proxy& p, u64 id) {
                if(auto* actor = p.template get<Actor>(id); actor && actor->encounter < 0)
                    actor->actv = actv;
            });
            return {};
        }
        case op::ai_detach:
            for(u64 id : objects_of(p, arg(0)))
                stop_commands(p, id);
            return {};
        case op::ai_command_list:
        case op::ai_command_list_by_unit: {
            auto const* list = command_list(arg(1));
            if(!list)
                return log(fmt::format("ai_command_list: no list {}", text_of(arg(1)))), value_t{};
            auto const units = opcode == op::ai_command_list ? ai_actors(p, text_of(arg(0))) : objects_of(p, arg(0));
            for(u64 id : units)
                start_commands(p, id, *list);
            /* Placed this tick: it gets the list once it is there */
            if(opcode == op::ai_command_list)
                for(u32 net_id : ai_spawning(text_of(arg(0))))
                    m_deferred.emplace_back(net_id, [this, list](Proxy& p, u64 id) { start_commands(p, id, *list); });
            return {};
        }
        case op::ai_command_list_advance:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto it = m_commands.find(id); it != m_commands.end() && it->second.waiting)
                {
                    it->second.waiting = false;
                    it->second.at++;
                } else if(it != m_commands.end() && !it->second.done)
                    it->second.advanced = true;
            return {};
        case op::ai_command_list_status: {
            /* 0 none, 1 finished, 2 at its loop or waiting, 3 running */
            i32 status = 0;
            for(u64 id : objects_of(p, arg(0)))
                if(auto it = m_commands.find(id); it != m_commands.end())
                    status = std::max(status, it->second.done ? 1 : it->second.looped || it->second.waiting ? 2 : 3);
            return value_t::number(type_t::short_, static_cast<f32>(status));
        }

        case op::ai_braindead_by_unit:
            with_objects(p, arg(0), [on = arg(1).truthy()](Proxy& p, u64 id) {
                if(auto* actor = p.template get<Actor>(id))
                    actor->braindead = on;
            });
            return {};
        case op::ai_berserk:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                    actor->berserk = arg(1).truthy();
            return {};
        case op::ai_try_to_fight_nothing:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                    actor->target = 0;
            return {};
        case op::ai_follow_target_disable:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                if(auto* actor = p.template get<Actor>(id))
                    actor->follow_players = false;
            return {};
        case op::ai_exit_vehicle:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                unseat(p, id);
            return {};
        case op::ai_kill:
        case op::ai_kill_silent:
        case op::ai_erase:
            for(u64 id : ai_actors(p, text_of(arg(0))))
                despawn(p, id);
            return {};
        case op::ai_erase_all: {
            std::vector<u64> all;
            for(auto ent : p.template select<Actor>())
                if(ent.template get<Actor>().active())
                    all.push_back(ent.id());
            for(u64 id : all)
                despawn(p, id);
            return {};
        }
        /* Vehicles: they run to it and take the seat */
        case op::ai_vehicle_enterable_distance:
            for(u64 vehicle : objects_of(p, arg(0)))
                m_enterable[vehicle].distance = arg(1).as_real();
            return {};
        case op::ai_vehicle_enterable_actor_type:
            for(u64 vehicle : objects_of(p, arg(0)))
                m_enterable[vehicle].actor_type = static_cast<i32>(arg(1).integer);
            return {};
        case op::ai_vehicle_enterable_disable:
            for(u64 vehicle : objects_of(p, arg(0)))
                m_enterable.erase(vehicle);
            return {};
        /* Who rides the vehicle belongs to the squad, already aboard or later */
        case op::ai_vehicle_encounter:
            with_objects(p, arg(0), [this, path = std::string(text_of(arg(1)))](Proxy& p, u64 vehicle) {
                m_vehicle_squads[vehicle] = path;
                for(auto const& [unit, seat] : occupants(p, vehicle))
                    if(auto const* actor = p.template get<Actor>(unit); actor && actor->active())
                        migrate(p, {unit}, path);
            });
            return {};
        /* Also past whatever would keep them out; ours keeps none out */
        case op::ai_go_to_vehicle_override:
        case op::ai_go_to_vehicle: {
            auto const vehicles = objects_of(p, arg(1));
            if(!vehicles.empty())
                board(p, ai_actors(p, text_of(arg(0))), vehicles.front(), std::string(text_of(arg(2))));
            return {};
        }
        case op::ai_going_to_vehicle: {
            /* How many are still on their way to it */
            auto const vehicles = objects_of(p, arg(0));
            i32        going    = 0;
            for(auto ent : p.template select<Actor>())
                if(auto const& actor = ent.template get<Actor>();
                   actor.board && !vehicles.empty() && actor.board == vehicles.front())
                    going++;
            return value_t::number(type_t::short_, static_cast<f32>(going));
        }
        /* Conversations: lines played in turn by actors of their encounters */
        case op::ai_conversation:
            start_conversation(p, arg(0));
            return {};
        case op::ai_conversation_stop:
            if(auto* c = running_conversation(arg(0)))
                finish_conversation(p, *c);
            return {};
        case op::ai_conversation_advance:
            if(auto* c = running_conversation(arg(0)))
            {
                c->advanced = true;
                c->waiting  = false;
            }
            return {};
        case op::ai_conversation_status: {
            /* 0 none, 2 waiting to be advanced, 3 playing, 5 over */
            auto const* c = running_conversation(arg(0));
            i32 const   status = !c ? 0 : c->done ? 5 : c->waiting ? 2 : 3;
            return value_t::number(type_t::short_, static_cast<f32>(status));
        }
        case op::ai_conversation_line: {
            auto const* c = running_conversation(arg(0));
            return value_t::number(type_t::short_, static_cast<f32>(c ? c->line : -1));
        }

        default:
            if(m_unhandled.insert(static_cast<u32>(opcode)).second)
                log(fmt::format("unhandled: {}", blam::hsc::bc::to_string(opcode)));
            return value_t::of(call.ret_type);
        }
    }

    /* The actors join another encounter's squad, named like ai_place */
    void migrate(Proxy& p, std::vector<u64> const& units, std::string const& path, std::vector<u32> const& spawning = {})
    {
        auto const slash = path.find('/');
        auto const ename = lowered(path.substr(0, slash));
        auto const sname = slash == std::string::npos ? std::string{} : lowered(path.substr(slash + 1));
        i16         enc = -1, sq = -1;
        u16         team = 0;
        std::string toon;
        if(auto list = m_scenario->ai.encounters.data(m_magic); list.has_value())
            for(size_t i = 0; i < list.value().size() && enc < 0; i++)
                if(lowered(list.value()[i].name.str()) == ename)
                {
                    enc  = static_cast<i16>(i);
                    team = static_cast<u16>(list.value()[i].team_index);
                    if(auto squads = list.value()[i].squads.data(m_magic); squads.has_value())
                    {
                        for(size_t j = 0; j < squads.value().size() && sq < 0; j++)
                            if(sname.empty() || lowered(squads.value()[j].name.str()) == sname)
                                sq = static_cast<i16>(j);
                        /* A platoon: its first squad */
                        for(size_t j = 0; j < squads.value().size() && sq < 0; j++)
                            if(platoon_name(list.value()[i], squads.value()[j]) == sname)
                                sq = static_cast<i16>(j);
                        if(sq >= 0)
                            toon = platoon_name(list.value()[i], squads.value()[sq]);
                    }
                }
        if(enc < 0 || sq < 0)
            return log(fmt::format("ai_migrate: no squad {}", path));
        std::set<u32> moved;
        for(u64 id : units)
            if(auto* actor = p.template get<Actor>(id))
            {
                if(auto const* net = p.template get<NetworkInfo>(id); net && net->instance_id)
                    moved.insert(net->instance_id);
                /* A unit new to the AI (ai_attach) fights for the encounter */
                if(actor->encounter < 0 && actor->actv == 0 && team != 0)
                    actor->team = team;
                actor->encounter = enc;
                actor->squad     = sq;
                actor->migrated  = true;
                actor->position  = -1;
                actor->order     = Actor::order_t::none;
            }
        /* Still being made: named now, so the next line's ai_actors finds them */
        moved.insert(spawning.begin(), spawning.end());
        /* The names follow them: out of their old encounter and squad,
         * into the new */
        if(!moved.empty())
        {
            for(auto& [name, ids] : m_actors)
                std::erase_if(ids, [&moved](u32 id) { return moved.contains(id); });
            m_actors[ename].insert(m_actors[ename].end(), moved.begin(), moved.end());
            if(!sname.empty())
                m_actors[ename + "/" + sname].insert(
                    m_actors[ename + "/" + sname].end(), moved.begin(), moved.end());
            if(!toon.empty() && toon != sname)
                m_actors[ename + "/" + toon].insert(
                    m_actors[ename + "/" + toon].end(), moved.begin(), moved.end());
        }
    }

    blam::scn::ai::squad const* squad_of(Actor const& actor) const
    {
        auto list = m_scenario->ai.encounters.data(m_magic);
        if(!list.has_value() || actor.encounter < 0 || static_cast<size_t>(actor.encounter) >= list.value().size())
            return nullptr;
        auto squads = list.value()[actor.encounter].squads.data(m_magic);
        if(!squads.has_value() || actor.squad < 0 || static_cast<size_t>(actor.squad) >= squads.value().size())
            return nullptr;
        return &squads.value()[actor.squad];
    }

    /* Ground close enough below to stand on */
    bool supported(Proxy& p, u64 id, Vecf3 const& at)
    {
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{.from = at + Vecf3{0.f, 0.f, .5f}, .to = at - Vecf3{0.f, 0.f, support_reach}, .ignore = id};
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        return ray.hit;
    }
    static constexpr f32 support_reach = 2.f;
    static constexpr f32 max_linger    = 300.f; /* s a level waits on its closing music */

    /* Maneuvering actors join the squad their platoon sends them to */
    void maneuvers(Proxy& p)
    {
        if(!m_scenario)
            return;
        auto list = m_scenario->ai.encounters.data(m_magic);
        if(!list.has_value())
            return;
        for(auto ent : p.template select<Actor>())
        {
            auto& actor = ent.template get<Actor>();
            if(actor.maneuver < 0)
                continue;
            i16 const to = std::exchange(actor.maneuver, -1);
            if(actor.encounter < 0 || static_cast<size_t>(actor.encounter) >= list.value().size())
                continue;
            auto const& enc    = list.value()[actor.encounter];
            auto        squads = enc.squads.data(m_magic);
            if(squads.has_value() && static_cast<size_t>(to) < squads.value().size())
                migrate(p, {ent.id()}, fmt::format("{}/{}", enc.name.str(), squads.value()[to].name.str()));
        }
    }

    /* A test's call of a script function: the opcode from the map's own
     * call of it, names as the map's strings, numbers as reals */
    void plug_call(Proxy& p, ScriptCallEvent const& call)
    {
        if(!m_scenario)
            return;
        node_t const* fn = nullptr;
        for(auto const& n : m_scenario->bytecode(m_magic))
            if(n.exp_type == blam::hsc::expression_t::expression && n.data_ptr < m_strings.data.size() &&
               n.valid() && text_at(n.data_ptr) == call.function)
            {
                fn = &n;
                break;
            }
        if(!fn)
            return log(fmt::format("script_call: {} not called by this map", call.function));
        std::vector<value_t> args;
        for(auto const& arg : call.args)
        {
            char*     end  = nullptr;
            f32 const real = std::strtof(arg.c_str(), &end);
            if(end && *end == '\0' && !arg.empty())
            {
                args.push_back(value_t::number(type_t::real_, real));
                continue;
            }
            /* A tag path is the tag itself, as a sound literal is */
            if(auto tag = m_tags.tag_of(arg); tag.has_value())
            {
                args.push_back({.type = type_t::long_, .integer = static_cast<i32>(tag.value()->tag_id.value())});
                continue;
            }
            std::string const needle = std::string(1, '\0') + arg + std::string(1, '\0');
            auto const        at     = m_strings.data.find(needle);
            if(at == std::string_view::npos)
                return log(fmt::format("script_call: no string {}", arg));
            args.push_back({.type = type_t::string_, .name = static_cast<u32>(at + 1)});
        }
        thread_t self{};
        native(p, fn->opcode, *fn, args, self);
        log(fmt::format("script_call: {}", call.function));
    }

    std::string_view text_at(u32 offset) const
    {
        auto const end = m_strings.data.find('\0', offset);
        return m_strings.data.substr(offset, end == std::string_view::npos ? std::string_view::npos : end - offset);
    }

    /* Each unit in the vehicle and the seat it holds, AI and players */
    std::vector<std::pair<u64, blam::scn::unit::seat_t const*>> occupants(Proxy& p, u64 vehicle)
    {
        std::vector<std::pair<u64, blam::scn::unit::seat_t const*>> out;
        auto const* model = p.template get<Model>(vehicle);
        auto u = model && model->origin_object ? model->origin_object->template data<blam::scn::unit>(m_magic)
                                               : decltype(model->origin_object->template data<blam::scn::unit>(m_magic)){};
        auto seats = u.has_value() ? u.value()[0].seats.data(m_magic) : decltype(u.value()[0].seats.data(m_magic)){};
        auto const seat_at = [&](i32 i) -> blam::scn::unit::seat_t const* {
            return seats.has_value() && i >= 0 && static_cast<size_t>(i) < seats.value().size() ? &seats.value()[i]
                                                                                                : nullptr;
        };
        for(auto const& r : m_riders)
            if(r.vehicle == vehicle)
                out.emplace_back(r.unit, seat_at(r.seat_idx));
        for(auto player : p.template select<PlayerInfo>())
            if(auto const& info = player.template get<PlayerInfo>(); info.riding.vehicle == vehicle)
                out.emplace_back(player.id(), seat_at(info.riding.seat));
        return out;
    }

    /* ---- World ---- */

    void object_create(Proxy& p, std::string const& name, bool anew)
    {
        auto it = m_named.find(lowered(name));
        if(it == m_named.end())
            return log(fmt::format("object_create: no object named {}", name));
        auto const& placement = it->second;
        u32 const   net_id =
            SpawnObjectEvent::scenario_net_id(placement.group, placement.index);
        if(u64 const existing = live_entity(p, net_id))
        {
            if(!anew)
                return;
            despawn(p, existing);
        }
        /* Anew while still spawning: the coming object is the new one, so
         * what was queued for the old one is dropped */
        else if(anew && m_spawning.contains(net_id) && !m_despawning.contains(net_id))
        {
            std::erase_if(m_deferred, [net_id](auto const& d) { return d.first == net_id; });
            m_queued_custom.erase(net_id);
            m_queued_recordings.erase(net_id);
            return log(fmt::format("object_create: {} (anew, still spawning)", name));
        }
        log(fmt::format("object_create: {}", name));
        m_spawning.insert(net_id);
        /* Same net id: only once the old one is gone */
        if(m_despawning.contains(net_id))
            m_recreate.insert(net_id);
        else
            spawn(p, placement, net_id);
    }

    void spawn(Proxy& p, placement_t const& placement, u32 net_id)
    {
        GameEvent        ev{.type = GameEvent::SpawnObject};
        SpawnObjectEvent spawn{
            .object       = *placement.object,
            .position     = placement.position,
            .net_id       = net_id,
            .server_owned = true,
        };
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
    }

    void despawn(Proxy& p, u64 id)
    {
        auto const* net = p.template get<NetworkInfo>(id);
        if(!net || net->instance_id == 0)
            return;
        /* Those still aboard go with it; players are let out */
        for(auto const& rider : std::vector(m_riders))
            if(rider.vehicle == id)
            {
                unseat(p, rider.unit);
                despawn(p, rider.unit);
            }
        for(auto player : p.template select<PlayerInfo>())
            if(player.template get<PlayerInfo>().riding.vehicle == id)
                unseat(p, player.id());
        GameEvent          ev{.type = GameEvent::DespawnObject};
        DespawnObjectEvent gone{.net_id = net->instance_id, .scripted = true};
        p.template subsystem<GameEventBus>().inject(ev, &gone);
        m_despawning.insert(net->instance_id);
    }

    /* Recreations wait for the objects they replace to be gone */
    void settle_despawns(Proxy& p)
    {
        std::erase_if(m_despawning, [this, &p](u32 net_id) {
            return entity_by_net_id(p, net_id) == 0;
        });
        for(auto it = m_recreate.begin(); it != m_recreate.end();)
        {
            if(m_despawning.contains(*it))
            {
                ++it;
                continue;
            }
            for(auto const& [name, placement] : m_named)
                if(SpawnObjectEvent::scenario_net_id(placement.group, placement.index) == *it)
                    spawn(p, placement, *it);
            it = m_recreate.erase(it);
        }
    }

    /* Its entity, unless a script has destroyed it */
    u64 live_entity(Proxy& p, u32 net_id) const
    {
        return m_despawning.contains(net_id) ? 0 : entity_by_net_id(p, net_id);
    }

    /* Facing a cutscene flag's way, where it stands */
    void face(Proxy& p, u64 id, std::string_view flag_name)
    {
        auto const* flag  = named(m_scenario->cutscene.flags, flag_name);
        auto*       model = p.template get<Model>(id);
        if(!flag || !model)
            return;
        model->rotation = glm::angleAxis(flag->facing.x, Vecf3{0.f, 0.f, 1.f});
        model->update_matrix();
    }

    /* Onto a cutscene flag, facing its way */
    void damage_at(Proxy& p, u32 tag_id, std::string_view flag_name)
    {
        auto const* flag = named(m_scenario->cutscene.flags, flag_name);
        auto const  tag  = m_tags.find(tag_id);
        if(!flag || tag == m_tags.end() || !(*tag).matches(blam::tag_class_t::jpt))
            return;
        GameEvent       ev{.type = GameEvent::AreaDamage};
        AreaDamageEvent area{.damage = (*tag).as_ref(), .position = flag->position};
        p.template subsystem<GameEventBus>().inject(ev, &area);
    }

    void teleport(Proxy& p, u64 id, std::string_view flag_name)
    {
        auto const* flag = named(m_scenario->cutscene.flags, flag_name);
        if(!flag)
            return log(fmt::format("object_teleport: no flag {}", flag_name));
        Quatf const facing = glm::angleAxis(flag->facing.x, Vecf3{0.f, 0.f, 1.f});
        if(p.template get<PlayerInfo>(id))
        {
            GameEvent           ev{.type = GameEvent::PlayerTeleport};
            /* A player's turn is its camera's */
            PlayerTeleportEvent move{
                .entity_id = id,
                .position  = flag->position,
                .rotation  = camera_look(flag->facing.x, 0.f, 0.f)};
            p.template subsystem<GameEventBus>().inject(ev, &move);
            return;
        }
        auto* model = p.template get<Model>(id);
        if(!model)
            return;
        model->position = flag->position;
        model->rotation = facing;
        model->update_matrix();
        if(auto* physics = p.template get<ObjectPhysics>(id))
            physics->teleported = true;
    }

    blam::tag_t const* sound_tag(value_t const& v) const
    {
        auto tag = m_tags.find(static_cast<u32>(v.integer));
        if(tag == m_tags.end() ||
           !((*tag).matches(blam::tag_class_t::snd) || (*tag).matches(blam::tag_class_t::lsnd)))
            return nullptr;
        return &(*tag);
    }

    bool unspatialized(value_t const& v) const
    {
        using sound_t   = blam::sound::sound;
        auto const* tag = sound_tag(v);
        if(!tag || !tag->matches(blam::tag_class_t::snd))
            return false;
        auto sound = tag->template data<sound_t>(m_magic);
        return sound.has_value() &&
               sound.value()->type == sound_t::scripted_dialog_force_unspatialized;
    }

    /* A looping sound that repeats until stopped, not one played through */
    bool loops(value_t const& v) const
    {
        auto const* tag = sound_tag(v);
        if(!tag || !tag->matches(blam::tag_class_t::lsnd))
            return false;
        auto lsnd = tag->template data<blam::sound::looping_sound>(m_magic);
        return lsnd.has_value() &&
               !(lsnd.value()[0].flags & blam::sound::looping_sound::not_a_loop);
    }

    /* A looping sound is known by its tag, impulses each by their own */
    static u64 loop_id(value_t const& v)
    {
        return script_sound_base | static_cast<u32>(v.integer);
    }

    void play(Proxy& p, value_t const& sound, std::vector<u64> const& on, bool looping)
    {
        auto*       sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        auto const* tag    = sound_tag(sound);
        if(!sounds || !tag)
            return;
        auto const* model = on.empty() || unspatialized(sound) ? nullptr
                                                               : p.template get<Model>(on.front());
        SoundEvent  ev{
             .type      = SoundEvent::play_sound,
             .entity_id = looping ? loop_id(sound) : script_impulse_base | m_next_impulse++,
        };
        if(!looping)
            m_impulse_ids[static_cast<u32>(sound.integer)] = ev.entity_id;
        PlaySoundEvent play{
            .sound_tag = tag,
            .position  = model ? model->position : Vecf3{},
            .relative  = !model,
            .looping   = looping,
        };
        sounds->inject(ev, &play);
    }

    /* Seconds a sound plays: its first piece, chunk by chunk */
    f32 length_of(Proxy& p, value_t const& v) const
    {
        using sound_t     = blam::sound::sound;
        auto const* tag   = sound_tag(v);
        auto const& index = p.template subsystem<SoundCache<halo_version>>().index;
        /* A loop played once: its first track's pieces in turn */
        if(tag && tag->matches(blam::tag_class_t::lsnd))
        {
            auto lsnd = tag->template data<blam::sound::looping_sound>(m_magic);
            if(!lsnd.has_value())
                return 0.f;
            auto tracks = index.deref(lsnd.value()[0].tracks);
            if(!tracks.has_value() || tracks.value().empty())
                return 0.f;
            auto const& track = tracks.value()[0];
            f32         total = 0.f;
            for(auto const* piece : {&track.start, &track.loop, &track.end})
                if(piece->valid())
                    total += length_of(p, {.integer = static_cast<i32>(piece->tag_id.value())});
            return total;
        }
        if(!tag || !tag->matches(blam::tag_class_t::snd))
            return 0.f;
        auto sound = tag->template data<sound_t>(m_magic);
        if(!sound.has_value())
            return 0.f;
        auto ranges = index.deref(*tag, sound.value()->pitch_ranges_);
        if(!ranges.has_value() || ranges.value().empty())
            return 0.f;
        auto perms = index.deref(*tag, ranges.value()[0].permutations_);
        if(!perms.has_value() || perms.value().empty())
            return 0.f;
        f32 const channels = sound.value()->channels == sound_t::stereo ? 2.f : 1.f;
        f32 const rate     = sound.value()->sample_rate == sound_t::_22kHz ? 22050.f : 44100.f;
        f32       seconds  = 0.f;
        for(i32 i = 0, guard = 0; i >= 0 && static_cast<size_t>(i) < perms.value().size() &&
                                  guard < 256;
            guard++)
        {
            auto const& chunk = perms.value()[i];
            /* Ogg knows its decoded size, ADPCM packs 64 samples in 36 bytes */
            f32 const samples = sound.value()->codec == sound_t::ogg
                                    ? chunk.decoded_size / (2.f * channels)
                                    : chunk.sample_size / (36.f * channels) * 64.f;
            seconds += samples / rate;
            i = chunk.next_permutation_idx;
        }
        return seconds;
    }

    /* Mouth openness of a line, a byte per tick across its chunks */
    std::vector<u8> mouth_of(Proxy& p, value_t const& v) const
    {
        using sound_t     = blam::sound::sound;
        auto const* tag   = sound_tag(v);
        auto const& index = p.template subsystem<SoundCache<halo_version>>().index;
        std::vector<u8> out;
        if(!tag || !tag->matches(blam::tag_class_t::snd))
            return out;
        auto sound = tag->template data<sound_t>(m_magic);
        if(!sound.has_value())
            return out;
        auto ranges = index.deref(*tag, sound.value()->pitch_ranges_);
        if(!ranges.has_value() || ranges.value().empty())
            return out;
        auto perms = index.deref(*tag, ranges.value()[0].permutations_);
        if(!perms.has_value())
            return out;
        for(i32 i = 0, guard = 0; i >= 0 && static_cast<size_t>(i) < perms.value().size() &&
                                  guard < 256;
            guard++)
        {
            auto const& chunk = perms.value()[i];
            if(auto bytes = chunk.mouth_data().data(m_magic); bytes.has_value())
                out.insert(out.end(), bytes.value().begin(), bytes.value().end());
            i = chunk.next_permutation_idx;
        }
        return out;
    }

    /* A tick of each speaker's mouth */
    void move_mouths(Proxy& p)
    {
        for(auto it = m_speakers.begin(); it != m_speakers.end();)
        {
            auto*      anim = p.template get<AnimationPlayback>(it->first);
            auto const at   = static_cast<size_t>(m_vm.now() - it->second.from);
            if(!anim || at >= it->second.mouth.size())
            {
                if(anim)
                    anim->mouth = 0.f;
                it = m_speakers.erase(it);
                continue;
            }
            anim->mouth = it->second.mouth[at] / 255.f;
            ++it;
        }
    }

    /* ---- Seats ---- */

    /* An AI body carried on a seat's marker; players ride for real */
    struct rider_t
    {
        u64         unit;
        u64         vehicle;
        std::string seat;
        i16         seat_idx{-1};
        Matf4       marker{1};
        i32         node{-1}; /*!< The vehicle node the marker hangs off */
        std::string stance;   /*!< Its own, before it sat */
        Vecf3       base{};   /*!< The vehicle's origin, as last placed */
        bool        willing{false}; /*!< Walked to a seat players use, not put in it */
        std::optional<Matf4> entry{}; /*!< Where the seat is got out to, on the vehicle */
    };

    /* ---- Health ---- */

    static f32 fraction(f32 points, f32 maximum)
    {
        return maximum > 0.f ? std::clamp(points / maximum, 0.f, 1.f) : 0.f;
    }

    /* Told to everyone, as a hit would be */
    void set_vitality(Proxy& p, u64 id, BipedStatus& status, f32 body, f32 shield)
    {
        status.body   = body;
        status.shield = shield;
        status.dead   = body <= 0.f;
        auto const*       info = p.template get<PlayerInfo>(id);
        GameEvent         ev{.type = GameEvent::UnitVitality};
        UnitVitalityEvent vitality{
            .unit   = id,
            .player = info ? info->player_idx : ObjectHitEvent::no_player,
            .body   = status.body,
            .shield = status.shield,
            .dead   = status.dead,
        };
        p.template subsystem<GameEventBus>().inject(ev, &vitality);
    }

    /* Into the seat labelled `seat`, or the first free one whose label holds
     * it when not `exact` */
    void seat_unit(Proxy& p, u64 unit, u64 vehicle, std::string const& seat, bool exact, bool willing = false)
    {
        if(p.template get<PlayerInfo>(unit))
        {
            GameEvent             ev{.type = GameEvent::UnitEnterVehicle};
            UnitEnterVehicleEvent enter{.unit = unit, .vehicle = vehicle};
            if(auto label = blam::bl_string::from(seat))
                enter.seat = *label;
            p.template subsystem<GameEventBus>().inject(ev, &enter);
            /* Held for it until the game has seated it */
            m_player_claims[{vehicle, lowered(seat)}] = m_vm.now();
            return;
        }
        auto const* model = p.template get<Model>(vehicle);
        if(!model || !model->origin_object || !model->tag)
            return;
        auto vehi = model->origin_object->template data<blam::scn::unit>(m_magic);
        if(!vehi.has_value())
            return;
        auto seats = vehi.value()[0].seats.data(m_magic);
        if(!seats.has_value())
            return;
        for(size_t seat_idx = 0; seat_idx < seats.value().size(); seat_idx++)
        {
            auto const& candidate = seats.value()[seat_idx];
            std::string label(candidate.label.str());
            std::transform(label.begin(), label.end(), label.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            bool const fits = exact ? label == seat : label.find(seat) != std::string::npos;
            bool taken = std::any_of(m_riders.begin(), m_riders.end(), [&](rider_t const& r) {
                return r.vehicle == vehicle && r.seat_idx == static_cast<i16>(seat_idx);
            });
            /* A player's seat too, or one a player was just sent to */
            if(auto claim = m_player_claims.find({vehicle, label});
               claim != m_player_claims.end() && m_vm.now() - claim->second < player_claim_ticks)
                taken = true;
            for(auto player : p.template select<PlayerInfo>())
                if(auto const& riding = player.template get<PlayerInfo>().riding;
                   riding.vehicle == vehicle && riding.seat == static_cast<i16>(seat_idx))
                    taken = true;
            if(!fits || taken)
                continue;
            sit(p, unit, vehicle, *model, candidate, static_cast<i16>(seat_idx), willing);
            return;
        }
        log(fmt::format("seat: no free {} seat for {} in {}", seat, unit, vehicle));
    }

    /* Into one seat by its index: seats may share a label */
    void sit(Proxy& p, u64 unit, u64 vehicle, Model const& model, blam::scn::unit::seat_t const& candidate, i16 seat_idx,
             bool willing = false)
    {
        {
            std::string label(candidate.label.str());
            std::transform(label.begin(), label.end(), label.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            auto marker = bind_marker_node(*model.tag, candidate.marker_name.str(), m_magic);
            unseat(p, unit);
            /* It animates as the seat's stance, its idle when a custom
             * animation ends */
            auto*       anim = p.template get<AnimationPlayback>(unit);
            std::string own  = anim ? anim->stance : std::string("stand");
            if(anim)
                anim->stance = std::string(candidate.label.str());
            m_riders.push_back({
                .unit     = unit,
                .vehicle  = vehicle,
                .seat     = label,
                .seat_idx = seat_idx,
                .marker   = marker ? marker->transform : Matf4(1),
                .node     = marker ? marker->node : -1,
                .stance   = std::move(own),
                .willing  = willing && candidate.hud_text_message_index != 0,
                .entry    = bind_marker(*model.tag, std::string(candidate.marker_name.str()) + " enter", m_magic),
            });
            carry(p, unit, true);
            seated(p, unit, vehicle, seat_idx);
            if(auto it = m_vehicle_squads.find(vehicle); it != m_vehicle_squads.end())
                if(auto const* actor = p.template get<Actor>(unit); actor && actor->active())
                    migrate(p, {unit}, it->second);
        }
    }

    /* A vehicle comes with its seats' built-in gunners, each an actor of
     * the seat's variant, outside any encounter (the cursed D20 spawners,
     * the dropship's turret) */
    void crew_vehicles(Proxy& p)
    {
        auto palette = m_scenario->ai.actor_palette.data(m_magic);
        for(auto ent : p.template select<ObjectPhysics, Model>())
        {
            auto const& [physics, model] = ent.components();
            if(!physics.drive || !model.origin_object || !m_crewed.insert(ent.id()).second)
                continue;
            auto u = model.origin_object->template data<blam::scn::unit>(m_magic);
            auto seats = u.has_value() ? u.value()[0].seats.data(m_magic) : decltype(u.value()[0].seats.data(m_magic)){};
            if(!seats.has_value())
                continue;
            for(size_t si = 0; si < seats.value().size(); si++)
            {
                auto const& variant = seats.value()[si].built_in_gunner;
                auto const* unit    = variant.valid() ? unit_of(variant) : nullptr;
                if(!unit)
                    continue;
                u32 const        net_id = script_net_id_base | m_next_actor++;
                GameEvent        ev{.type = GameEvent::SpawnObject};
                SpawnObjectEvent spawn{
                    .object        = *unit,
                    .position      = model.position,
                    .rotation      = model.rotation,
                    .net_id        = net_id,
                    .server_owned  = true,
                    .held          = weapon_of(variant),
                    .change_colors = colors_of(variant),
                    .camouflaged   = camouflaged(variant),
                };
                p.template subsystem<GameEventBus>().inject(ev, &spawn);
                m_spawning.insert(net_id);
                m_actor_slots[net_id] = {
                    .post    = model.position,
                    .actv    = variant.tag_id.value(),
                    .vehicle = ent.id(),
                    .seat    = static_cast<i16>(si),
                };
            }
        }
    }

    void unseat(Proxy& p, u64 unit)
    {
        if(p.template get<PlayerInfo>(unit))
        {
            GameEvent            ev{.type = GameEvent::UnitExitVehicle};
            UnitExitVehicleEvent exit{.unit = unit};
            p.template subsystem<GameEventBus>().inject(ev, &exit);
            return;
        }
        auto const before = m_riders.size();
        for(auto const& r : m_riders)
            if(r.unit == unit)
                if(auto* anim = p.template get<AnimationPlayback>(unit))
                    anim->stance = r.stance;
        std::erase_if(m_riders, [unit](rider_t const& r) { return r.unit == unit; });
        if(m_riders.size() != before)
        {
            carry(p, unit, false);
            seated(p, unit, 0, -1);
        }
    }

    /* Who gets out for a player who asks: friends who walked to their seat,
     * in a vehicle no script moves or forbids. Never out of a dropship */
    void judge_riders(Proxy& p)
    {
        using team_t           = AllegianceState::team_t;
        auto const& allegiance = p.template subsystem<AllegianceState>();
        for(auto const& r : m_riders)
        {
            auto*       body  = p.template get<ObjectPhysics>(r.unit);
            auto const* hull  = p.template get<ObjectPhysics>(r.vehicle);
            auto const* actor = p.template get<Actor>(r.unit);
            if(body)
                body->yields = r.willing && hull && hull->drive && hull->drive->type != VehicleDrive::human_plane &&
                               hull->player_enterable && !hull->scripted && !hull->recorded && actor &&
                               actor->active() && !actor->scripted &&
                               !allegiance.hostile(static_cast<team_t>(actor->team), team_t::player);
        }
    }

    /* A spot along the vehicle from `at`, where the player who asked likely
     * stands: on open floor, and off every player */
    Vecf3 beside_players(Proxy& p, Model const& vehicle, Vecf3 const& at)
    {
        Vecf3 along = vehicle.rotation * Vecf3{1.f, 0.f, 0.f};
        along.z     = 0.f;
        if(glm::dot(along, along) < 1e-6f)
            return at;
        along = glm::normalize(along) * exit_aside;
        Vecf3 out = at - vehicle.position;
        out       = Vecf3(along.y, -along.x, 0.f) * (out.x * along.y - out.y * along.x < 0.f ? -1.f : 1.f);

        auto&          bsps  = p.template subsystem<BSPCache<halo_version>>();
        BSPItem const* world = nullptr;
        for(auto const& [id, section] : bsps.m_cache)
            if(section.valid() && section.section_idx == bsps.active_section)
                world = &section;
        Vecf3 const chest{0.f, 0.f, .4f};
        for(Vecf3 const& step : {along, -along, out, Vecf3(0.f)})
        {
            Vecf3 const spot = at + step;
            bool        free = true;
            for(auto player : p.template select<PlayerInfo, PlayerCamera>())
                if(player.template get<PlayerInfo>().riding.vehicle == 0 &&
                   glm::distance(Vecf2(player.template get<PlayerCamera>().camera.position), Vecf2(spot)) < exit_clear)
                    free = false;
            if(free && world)
                free = !world->raycast(at + chest, spot + chest + step * .4f) &&
                       world->raycast(spot + chest, spot - chest);
            if(free)
                return spot;
        }
        return at;
    }

    /* Out beside its seat, which it leaves to the player who asked for it */
    void give_up_seat(Proxy& p, u64 unit)
    {
        auto const it = std::find_if(m_riders.begin(), m_riders.end(), [unit](rider_t const& r) { return r.unit == unit; });
        auto const* body = p.template get<ObjectPhysics>(unit);
        if(it == m_riders.end() || !body || !body->yields)
            return;
        rider_t const rider = *it;
        m_gave_up[unit]     = {rider.vehicle, rider.seat, m_vm.now() + gave_up_ticks};
        /* Kept from the others while the player gets in */
        m_player_claims[{rider.vehicle, rider.seat}] = m_vm.now() + gave_up_hold;
        unseat(p, unit);
        auto const* vehicle = p.template get<Model>(rider.vehicle);
        auto*       model   = p.template get<Model>(unit);
        if(!vehicle || !model)
            return;
        if(rider.entry)
            model->position = beside_players(p, *vehicle, Vecf3((vehicle->placed() * *rider.entry)[3])) +
                              Vecf3{0.f, 0.f, exit_lift};
        Vecf3 const forward = model->rotation * Vecf3{1, 0, 0};
        model->rotation     = glm::angleAxis(std::atan2(forward.y, forward.x), Vecf3{0, 0, 1});
        model->update_matrix();
    }

    /* In a vehicle's seat, or out of it with no vehicle */
    static void seated(Proxy& p, u64 unit, u64 vehicle, i16 seat)
    {
        if(auto* physics = p.template get<ObjectPhysics>(unit))
        {
            physics->seated    = vehicle != 0;
            physics->seated_in = vehicle;
            physics->seat      = seat;
            physics->yields    = false;
        }
    }

    /* What carries a thing: as it stands on the tick, or as it is drawn */
    static Matf4 carrier(Model const& model, bool drawn)
    {
        return drawn ? model.transform : model.placed();
    }

    /* A carried thing to `at`: its place on the tick, or only its drawing.
     * The drawn place between ticks must not reach what the ticks read */
    static void put(Model& model, Matf4 const& at, bool drawn)
    {
        Vecf3 const position = Vecf3(at[3]);
        Quatf const rotation = glm::normalize(Quatf(Matf3(at)));
        if(drawn)
        {
            model.transform = glm::translate(Matf4(1), position) * glm::mat4_cast(rotation) *
                              glm::scale(Matf4(1), Vecf3(model.scale));
            return;
        }
        model.position = position;
        model.rotation = rotation;
        model.update_matrix();
    }

    /* Riders sit where their seats are as the vehicle moves */
    void place_riders(Proxy& p, bool drawn)
    {
        for(auto& rider : m_riders)
        {
            auto const* vehicle = p.template get<Model>(rider.vehicle);
            auto*       unit    = p.template get<Model>(rider.unit);
            if(!vehicle || !unit)
                continue;
            rider.base = vehicle->position;
            /* Off the marker's node as the vehicle is posed */
            Matf4       at   = carrier(*vehicle, drawn);
            auto const* anim = p.template get<AnimationPlayback>(rider.vehicle);
            if(anim && rider.node >= 0 && static_cast<size_t>(rider.node) < anim->pose.size())
                at = at * anim->pose[rider.node];
            put(*unit, at * rider.marker, drawn);
        }
        /* Players the game seated ride a recording as it was drawn too, not
         * as it stood a frame ago */
        for(auto ent : p.template select<PlayerInfo, Model>())
        {
            auto const& info = ent.template get<PlayerInfo>();
            auto const* flight  = flown(info.riding.vehicle);
            auto const* vehicle = flight ? p.template get<Model>(info.riding.vehicle) : nullptr;
            /* Its view too, which the game set off the same stale pose */
            if(auto* cam = drawn && vehicle ? p.template get<PlayerCamera>(ent.id()) : nullptr;
               cam && !cam->cinematic)
            {
                Vecf3 const eye = Vecf3(flight->moved * Vecf4(cam->drawn_eye, 1.f));
                cam->camera.position += eye - cam->drawn_eye;
                cam->drawn_eye = eye;
                build_camera_matrix(*cam, eye + cam->view_offset);
                /* And the arms and weapon hanging off it */
                for(auto held : p.template select<Attachment, Model>())
                {
                    auto [attachment, model] = held.components();
                    if(attachment.parent == ent.id())
                        place_first_person(*cam, eye, attachment, model);
                }
            }
            if(auto const* marker = vehicle ? seat_marker(*vehicle, info.riding.seat) : nullptr)
            {
                put(ent.template get<Model>(), carrier(*vehicle, drawn) * *marker, drawn);
            }
        }
    }

    /* A unit in a seat of the vehicle whose label holds `seat` */
    bool in_seat(Proxy& p, u64 unit, u64 vehicle, std::string_view seat)
    {
        for(auto const& rider : m_riders)
            if(rider.unit == unit && rider.vehicle == vehicle)
                return lowered(rider.seat).find(seat) != std::string::npos;
        auto const* info  = p.template get<PlayerInfo>(unit);
        auto const* model = p.template get<Model>(vehicle);
        if(!info || info->riding.vehicle != vehicle || !model || !model->origin_object)
            return false;
        auto vehi = model->origin_object->template data<blam::scn::unit>(m_magic);
        if(!vehi.has_value())
            return false;
        auto seats = vehi.value()[0].seats.data(m_magic);
        i16 const at = info->riding.seat;
        return seats.has_value() && at >= 0 && static_cast<size_t>(at) < seats.value().size() &&
               lowered(seats.value()[at].label.str()).find(seat) != std::string::npos;
    }

    /* A seat's marker on its vehicle, in the bind pose */
    Matf4 const* seat_marker(Model const& vehicle, i16 seat)
    {
        if(!vehicle.tag || !vehicle.origin_object || seat < 0)
            return nullptr;
        auto [it, fresh] = m_seat_markers.try_emplace({vehicle.tag, seat});
        if(fresh)
            if(auto unit = vehicle.origin_object->template data<blam::scn::unit>(m_magic); unit.has_value())
                if(auto seats = unit.value()[0].seats.data(m_magic);
                   seats.has_value() && static_cast<size_t>(seat) < seats.value().size())
                    it->second = bind_marker(*vehicle.tag, seats.value()[seat].marker_name.str(), m_magic);
        return it->second ? &*it->second : nullptr;
    }

    /* ---- The player, as the tutorial watches them ---- */

    struct action_tests_t
    {
        std::optional<Vecf2> last; /* yaw, pitch a frame ago */
        Vecf2                turned{0.f}, least{0.f}, most{0.f}; /* since the reset, and its bounds */
        /* Furthest turned each way from any point, not from the reset: a
         * view held at its limit then could turn no further */
        f32 left{0.f}, right{0.f}, up{0.f}, down{0.f};
        bool action{false}, accept{false}, back{false}, primary{false}, grenade{false}, zoom{false}, jump{false};
    };
    /* Kept across resets, so a button already down does not answer a test */
    debounced_button_t m_accept_button{}, m_back_button{};

    /* Where a unit looks from, and which way */
    std::optional<std::pair<Vecf3, Vecf3>> eye_of(Proxy& p, u64 id) const
    {
        if(auto const* cam = p.template get<PlayerCamera>(id))
            return std::pair{
                cam->camera.position, glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f}};
        if(auto const* model = p.template get<Model>(id))
            return std::pair{
                model->position + Vecf3{0.f, 0.f, eye_height}, model->rotation * Vecf3{1.f, 0.f, 0.f}};
        return std::nullopt;
    }

    /* The middle of an object's bounding sphere, where it is looked at */
    Vecf3 center_of(Model const& model) const
    {
        if(model.origin_object)
            if(auto obj = model.origin_object->template data<blam::scn::object>(m_magic); obj.has_value())
                return model.position + model.rotation * obj.value()[0].bound_offset;
        return model.position + Vecf3{0.f, 0.f, body_middle};
    }

    bool can_see(Proxy& p, std::vector<u64> const& viewers, Vecf3 const& target, f32 degrees) const
    {
        for(u64 id : viewers)
            if(auto eye = eye_of(p, id))
            {
                Vecf3 const to = target - eye->first;
                if(glm::length(to) < 1e-4f ||
                   glm::dot(glm::normalize(to), glm::normalize(eye->second)) >=
                       std::cos(glm::radians(degrees)))
                    return true;
            }
        return false;
    }

    /* A skip pressed during a skippable cinematic goes back to the save its
     * script made at the start, where game_reverted passes over the rest */
    void skip_cinematic(Proxy& p)
    {
        auto& state = p.template subsystem<GameState>();
        p.template subsystem<CinematicState>().skippable =
            m_skip.open && !m_skip.pressed && !state.saving && state.saves != m_skip.saves;
        if(!m_skip.open || !m_skip.pressed || state.saving || state.saves == m_skip.saves)
            return;
        m_skip = {};
        GameEvent         ev{.type = GameEvent::WorldRestore};
        WorldRestoreEvent restore{};
        p.template subsystem<GameEventBus>().inject(ev, &restore);
        state.reverts++;
        state.reverted_since_save = true;
    }

    /* What a cinematic has the screen doing: a checkpoint taken before
     * one began (as a skippable one's is) goes back to play */
    struct scene_t
    {
        bool letterbox{false};
        bool playing{false};
        bool input{true};
        bool show_hud{true};
        bool camera{false}; /*!< The local seats' camera is the script's */
        CinematicState::fade_t fade{};
        /* Its shot: a cutscene camera point, maybe relative to an object, or
         * through a unit's eyes */
        std::string camera_point{};
        u64         camera_relative{0};
        u64         first_person{0};
    };

    scene_t scene_of(Proxy& p) const
    {
        auto const& state = p.template subsystem<CinematicState>();
        scene_t     out{
                .letterbox = state.letterbox,
                .playing   = state.playing,
                .input     = state.input,
                .show_hud  = state.show_hud,
                .fade      = state.fade,
                .camera_point    = m_camera_point,
                .camera_relative = m_camera_relative,
                .first_person    = m_first_person,
        };
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
            if(auto const& cam = player.template get<PlayerCamera>();
               !player.template get<PlayerInfo>().is_remote() && cam.cinematic && !cam.cinematic->theater)
                out.camera = true;
        return out;
    }

    void stage(Proxy& p, scene_t const& scene)
    {
        auto& state     = p.template subsystem<CinematicState>();
        state.letterbox = scene.letterbox;
        state.playing   = scene.playing;
        state.input     = scene.input;
        state.show_hud  = scene.show_hud;
        state.fade      = scene.fade;
        m_first_person  = 0;
        m_camera_gen++;
        for_local_seats(p, [&](u32 seat) {
            GameEvent            ev{.type = GameEvent::CinematicCamera};
            CinematicCameraEvent control{.seat_idx = seat, .control = scene.camera};
            p.template subsystem<GameEventBus>().inject(ev, &control);
        });
        /* Straight to its shot; a move under way ends where it was going */
        m_camera_point    = scene.camera_point;
        m_camera_relative = scene.camera_relative;
        if(!scene.camera)
            return;
        if(scene.first_person)
            m_first_person = scene.first_person;
        else if(!scene.camera_point.empty())
            camera_set(p, scene.camera_point, 0.f, scene.camera_relative);
    }

    /* Every frame, so no press slips between ticks */
    void watch_player(Proxy& p)
    {
        for(auto player : p.template select<PlayerInfo, PlayerInput, PlayerCamera>())
        {
            auto [info, input, cam] = player.components();
            if(info.seat_idx != 0 || info.is_remote())
                continue;
            Vecf3 const f     = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
            Vecf2 const angle = {std::atan2(f.y, f.x), std::asin(glm::clamp(f.z, -1.f, 1.f))};
            Vecf2 const last = m_tests.last.value_or(angle);
            m_tests.last     = angle;
            m_tests.turned += Vecf2{std::remainder(angle.x - last.x, glm::two_pi<f32>()), angle.y - last.y};
            m_tests.least = glm::min(m_tests.least, m_tests.turned);
            m_tests.most  = glm::max(m_tests.most, m_tests.turned);
            m_tests.left  = std::max(m_tests.left, m_tests.turned.x - m_tests.least.x);
            m_tests.right = std::max(m_tests.right, m_tests.most.x - m_tests.turned.x);
            m_tests.up    = std::max(m_tests.up, m_tests.turned.y - m_tests.least.y);
            m_tests.down  = std::max(m_tests.down, m_tests.most.y - m_tests.turned.y);
            m_tests.action |= input.intent.use;
            /* Presses; the controller has ended its frame, leaving what was
             * held in `previous` */
            m_accept_button = input.accept.previous;
            m_back_button   = input.back.previous || input.cancel.previous;
            m_tests.accept |= static_cast<bool>(m_accept_button);
            m_skip.pressed = m_skip.pressed || (m_skip.open && static_cast<bool>(m_accept_button));
            m_tests.back |= static_cast<bool>(m_back_button);
            m_accept_button.frame_end();
            m_back_button.frame_end();
            m_tests.primary |= input.intent.fire;
            m_tests.grenade |= input.intent.grenade || input.grenade.current;
            m_tests.zoom |= input.zoom.current || input.zoom.previous;
            m_tests.jump |= input.jump.current || input.jump.previous;
        }
    }

    /* ---- Custom animations ---- */

    struct custom_t
    {
        blam::antr::animation const* clip;
        i32                          frame{0};
        bool                         moves{false}; /* by its root motion */
    };

    blam::antr::header const* graph_of(value_t const& v) const
    {
        auto tag = m_tags.find(static_cast<u32>(v.integer));
        if(tag == m_tags.end() || !(*tag).matches(blam::tag_class_t::antr))
            return nullptr;
        auto header = (*tag).template data<blam::antr::header>(m_magic);
        return header.has_value() ? &header.value()[0] : nullptr;
    }

    /* Waiting on its object, a clip still has all of its frames */
    void queue_custom(value_t const& v, blam::antr::header const* graph, std::string_view name, i32 frame)
    {
        auto const spawning = spawning_of(v);
        if(spawning.empty() || !graph)
            return;
        auto anims = graph->animations.data(m_magic);
        if(!anims.has_value())
            return;
        for(auto const& clip : anims.value())
            if(lowered(clip.name.str()) == lowered(name))
                for(u32 net_id : spawning)
                    m_queued_custom[net_id] = std::max(0, clip.frame_count - frame);
    }

    void custom_animation(
        Proxy&                    p,
        u64                       id,
        blam::antr::header const* graph,
        std::string const&        name,
        bool                      blend,
        i32                       frame = 0)
    {
        if(!graph)
            return log(fmt::format("custom_animation: no graph for {}", name));
        auto anims = graph->animations.data(m_magic);
        if(!anims.has_value())
            return;
        for(i32 i = 0; i < static_cast<i32>(anims.value().size()); i++)
        {
            auto const& clip = anims.value()[i];
            if(lowered(clip.name.str()) != lowered(name))
                continue;
            /* Riding a marker, it keeps the clip until told otherwise */
            bool const held = std::ranges::any_of(m_attached, [id](attached_t const& a) { return a.child == id; });
            GameEvent               ev{.type = GameEvent::PlayModelAnimation};
            PlayModelAnimationEvent play{
                .entity    = id,
                .animation = i,
                .graph     = graph,
                .loop      = held,
                .fade      = blend ? .2f : 0.f,
                .time      = static_cast<f32>(frame) / tick_rate,
            };
            if(held)
                m_held.insert(id);
            else
                m_held.erase(id);
            p.template subsystem<GameEventBus>().inject(ev, &play);
            bool const moves = clip.frame_info_type_ != blam::antr::frame_info_type::none;
            m_custom[id]     = {.clip = &clip, .frame = frame, .moves = moves};
            if(auto const* net = p.template get<NetworkInfo>(id))
                m_queued_custom.erase(net->instance_id);
            /* Held still by the clip, or moved by its root */
            carry(p, id, carried(p, id));
            return;
        }
        log(fmt::format("custom_animation: no animation {}", name));
    }

    /* A unit's opening plays out and holds; closing too, or without one,
     * the opening's first frame */
    void unit_door(Proxy& p, u64 id, bool open)
    {
        auto const* anim = p.template get<AnimationPlayback>(id);
        if(!anim || !anim->graph)
            return;
        auto units = anim->graph->units.data(m_magic);
        if(!units.has_value() || units.value().empty())
            return;
        auto slots = units.value()[0].animations.data(m_magic);
        auto clip  = [&](u32 slot) -> i32 {
            return slots.has_value() && slot < slots.value().size() ? slots.value()[slot].animation
                                                                     : -1;
        };
        using Slot     = blam::antr::unit::animation_idx_t;
        i32 const shut = clip(Slot::closing);
        i32 const play = open ? clip(Slot::opening) : shut >= 0 ? shut : clip(Slot::opening);
        if(play < 0)
            return;
        GameEvent               ev{.type = GameEvent::PlayModelAnimation};
        PlayModelAnimationEvent door{
            .entity    = id,
            .animation = play,
            .fade      = 0.f,
            .rate      = open || shut >= 0 ? 1.f : 0.f,
        };
        p.template subsystem<GameEventBus>().inject(ev, &door);
    }

    void stop_custom(Proxy& p, u64 id)
    {
        auto it = m_custom.find(id);
        if(it == m_custom.end())
            return;
        bool const moves = it->second.moves;
        m_custom.erase(it);
        m_held.erase(id);
        GameEvent               ev{.type = GameEvent::PlayModelAnimation};
        PlayModelAnimationEvent stop{.entity = id};
        p.template subsystem<GameEventBus>().inject(ev, &stop);
        if(playing_recording(id) || m_hovering.contains(id))
            return;
        if(moves)
            stand(p, id);
        else if(!carried(p, id))
            carry(p, id, false);
    }

    bool playing_recording(u64 id) const
    {
        return std::any_of(m_recordings.begin(), m_recordings.end(), [id](recording_t const& r) {
            return r.entity == id;
        });
    }

    /* Held where the scripts put it, out of physics' hands */
    bool carried(Proxy& p, u64 id) const
    {
        auto const custom = m_custom.find(id);
        bool const moved  = (playing_recording(id) && !rolls(p, id)) ||
                           (custom != m_custom.end() && custom->second.moves);
        bool const still  = custom != m_custom.end() && !custom->second.moves;
        return m_hovering.contains(id) || riding(id) || listed(id) || still ||
               std::any_of(m_attached.begin(), m_attached.end(), [id](attached_t const& a) { return a.child == id; }) ||
               (moved && !walks(p, id));
    }

    /* A tick of each: the unit moves as the clip's root does */
    void play_custom(Proxy& p)
    {
        for(auto it = m_custom.begin(); it != m_custom.end();)
        {
            auto* model = p.template get<Model>(it->first);
            auto& state = it->second;
            if(!model || state.frame >= static_cast<i32>(frame_count(*state.clip)))
            {
                u64 const id = (it++)->first;
                if(model && m_held.contains(id))
                    m_custom.erase(id);
                else if(model)
                    stop_custom(p, id);
                else
                    m_custom.erase(id);
                continue;
            }
            if(state.moves && !riding(it->first))
            {
                auto const [move, yaw] = root_motion(*state.clip, state.frame);
                Vecf3 const step       = model->rotation * move;
                if(walks(p, it->first))
                    walk(p, it->first, step * tick_rate);
                else
                    model->position += step;
                model->rotation = glm::normalize(glm::angleAxis(yaw, Vecf3{0.f, 0.f, 1.f}) * model->rotation);
                model->update_matrix();
            }
            state.frame++;
            ++it;
        }
    }

    /* A frame of the clip's root: a move in the unit's space, and a turn */
    std::pair<Vecf3, f32> root_motion(blam::antr::animation const& clip, i32 frame) const
    {
        auto bytes = clip.frame_info.data(m_magic);
        if(!bytes.has_value())
            return {};
        return blam::antr::root_motion(clip, bytes.value(), frame);
    }

    /* Units on foot keep to the ground: physics walks them */
    static bool walks(Proxy& p, u64 id)
    {
        auto const* physics = p.template get<ObjectPhysics>(id);
        return physics && physics->upright;
    }

    bool riding(u64 id) const
    {
        return std::any_of(m_riders.begin(), m_riders.end(), [id](rider_t const& r) {
            return r.unit == id;
        });
    }

    /* A recording and a clip's root can both move a unit: summed, sent once */
    void walk(Proxy&, u64 id, Vecf3 const& velocity)
    {
        m_walking[id] += velocity;
    }

    void send_walks(Proxy& p)
    {
        for(auto const& [id, velocity] : std::exchange(m_walking, {}))
        {
            Physics::Event    ev{Physics::Event::Velocity};
            Physics::Velocity walking{.entity_id = id, .velocity = velocity, .preserve_z = true, .tick = m_tick_no};
            p.template subsystem<PhysicsBus>().process(ev, &walking);
        }
    }

    /* Done being moved: a unit stops, anything else is let go */
    void stand(Proxy& p, u64 id)
    {
        if(walks(p, id))
            walk(p, id, {});
        /* Let go unless something else still holds it */
        carry(p, id, carried(p, id));
    }

    /* ---- Attachments ---- */

    struct attached_t
    {
        u64            parent;
        u64            child;
        bound_marker_t marker;   /* on the parent */
        Matf4          at{1.f};  /* the child's own marker, undone */
    };

    void attach(Proxy& p, u64 parent, std::string const& marker, u64 child, std::string const& at)
    {
        auto const* model = p.template get<Model>(parent);
        auto const* held  = p.template get<Model>(child);
        if(!model || !held || !model->tag || !held->tag)
            return;
        auto bound = marker.empty() ? std::optional<bound_marker_t>(bound_marker_t{Matf4(1.f)})
                                    : bind_marker_node(*model->tag, marker, m_magic);
        if(!bound)
            return log(fmt::format("objects_attach: no marker {}", marker));
        auto own = at.empty() ? std::optional<Matf4>(Matf4(1.f)) : bind_marker(*held->tag, at, m_magic);
        detach(p, 0, child);
        m_attached.push_back({
            .parent = parent,
            .child  = child,
            .marker = *bound,
            .at     = glm::inverse(own.value_or(Matf4(1.f))),
        });
        carry(p, child, true);
        /* Placed now: scripts attach and detach at once to snap to a marker */
        place(p, m_attached.back(), false);
    }

    /* Every attachment of `child`, or only the one on `parent` */
    void detach(Proxy& p, u64 parent, u64 child)
    {
        auto const gone = std::erase_if(m_attached, [parent, child](attached_t const& a) {
            return a.child == child && (!parent || a.parent == parent);
        });
        if(gone && !playing_recording(child) && !m_hovering.contains(child))
            carry(p, child, false);
        if(gone && m_held.erase(child))
        {
            GameEvent               ev{.type = GameEvent::PlayModelAnimation};
            PlayModelAnimationEvent stop{.entity = child};
            p.template subsystem<GameEventBus>().inject(ev, &stop);
        }
    }

    void place_attached(Proxy& p, bool drawn)
    {
        for(auto const& a : m_attached)
            place(p, a, drawn);
    }

    void place(Proxy& p, attached_t const& a, bool drawn)
    {
        auto const* parent = p.template get<Model>(a.parent);
        auto*       child  = p.template get<Model>(a.child);
        if(!parent || !child)
            return;
        Matf4       at   = carrier(*parent, drawn);
        auto const* anim = p.template get<AnimationPlayback>(a.parent);
        auto const  node = static_cast<size_t>(a.marker.node);
        if(anim && a.marker.node >= 0 && node < anim->pose.size())
            at = at * anim->pose[node];
        at              = at * a.marker.transform * a.at;
        /* Scaled with its parent, turned as the marker is */
        Matf3 const turn(glm::normalize(Vecf3(at[0])), glm::normalize(Vecf3(at[1])), glm::normalize(Vecf3(at[2])));
        child->scale = parent->scale;
        put(*child, glm::translate(Matf4(1), Vecf3(at[3])) * glm::mat4_cast(glm::normalize(Quatf(turn))), drawn);
    }

    /* An effe (or snd!) tag the script names, played at a point */
    void spawn_effect(Proxy& p, value_t const& effect, Vecf3 const& at, Vecf3 const& forward)
    {
        auto tag = m_tags.find(static_cast<u32>(effect.integer));
        if(tag == m_tags.end() || !((*tag).matches(blam::tag_class_t::effe) || (*tag).matches(blam::tag_class_t::snd)))
            return log("effect_new: not an effect");
        GameEvent        ev{.type = GameEvent::SpawnEffect};
        SpawnEffectEvent spawn{.effect = (*tag).as_ref(), .position = at, .direction = forward};
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
    }

    /* Scales eased toward what the script set, a tick at a time */
    void scale_objects(Proxy& p)
    {
        for(auto it = m_scaling.begin(); it != m_scaling.end();)
        {
            auto* model = p.template get<Model>(it->first);
            auto& s     = it->second;
            if(!model)
            {
                it = m_scaling.erase(it);
                continue;
            }
            s.at++;
            model->scale = s.at >= s.ticks ? s.to : glm::mix(s.from, s.to, static_cast<f32>(s.at) / static_cast<f32>(s.ticks));
            model->update_matrix();
            it = s.at >= s.ticks ? m_scaling.erase(it) : std::next(it);
        }
    }

    /* ---- Command lists ---- */

    struct commands_t
    {
        blam::scn::ai::command_list const* list{nullptr};
        i32  at{0};       /* the atom it is on */
        i32  ticks{0};    /* spent on it */
        f32  radius{.5f}; /* near enough a point */
        bool looped{false};
        bool waiting{false};
        bool advanced{false}; /* advanced before reaching its wait: it passes the next one */
        bool done{false};
    };

    blam::scn::ai::command_list const* command_list(value_t const& v) const
    {
        if(auto const* list = named(m_scenario->ai.command_lists, text_of(v)))
            return list;
        auto lists = m_scenario->ai.command_lists.data(m_magic);
        if(!lists.has_value() || v.integer < 0 || static_cast<size_t>(v.integer) >= lists.value().size())
            return nullptr;
        return &lists.value()[static_cast<size_t>(v.integer)];
    }

    void start_commands(Proxy& p, u64 id, blam::scn::ai::command_list const& list)
    {
        m_commands[id] = {.list = &list};
        if(auto* actor = p.template get<Actor>(id))
        {
            using flags_t   = blam::scn::ai::command_list::flags_t;
            actor->scripted = true;
            actor->shoot_at.reset();
            actor->release  = false;
            actor->may_fight =
                (list.flags & (flags_t::allow_initiative | flags_t::allow_targeting)) != 0;
        }
        carry(p, id, true);
    }

    /* Following a command list still under way */
    bool listed(u64 id) const
    {
        auto it = m_commands.find(id);
        return it != m_commands.end() && !it->second.done;
    }

    void stop_commands(Proxy& p, u64 id)
    {
        if(auto* actor = p.template get<Actor>(id))
            actor->scripted = false, actor->shoot_at.reset();
        if(m_commands.erase(id) && !playing_recording(id) && !m_hovering.contains(id))
            stand(p, id);
    }

    /* ---- Vehicles ---- */

    /* Each free seat whose label holds `seat` is claimed by the nearest
     * of them not already on its way to a vehicle, who runs there and,
     * within its boarding radius, sits */
    void board(Proxy& p, std::vector<u64> const& units, u64 vehicle, std::string const& seat, bool passengers = false)
    {
        using seat_flags_t = blam::scn::unit::seat_t::seat_flags_t;
        auto const* model = p.template get<Model>(vehicle);
        if(!model || !model->origin_object)
            return;
        auto vehi = model->origin_object->template data<blam::scn::unit>(m_magic);
        if(!vehi.has_value())
            return;
        auto seats = vehi.value()[0].seats.data(m_magic);
        if(!seats.has_value())
            return;
        /* Its hull keeps them off its centre: near enough is its bound */
        f32 const radius = std::max(vehi.value()[0].ai_vehicle_radius, vehi.value()[0].bound_radius) + .5f;
        std::vector<std::tuple<f32, u64, Actor*>> idle;
        for(u64 id : units)
            if(auto* actor = p.template get<Actor>(id); actor && !actor->board)
                if(auto const* status = p.template get<BipedStatus>(id); status && status->dead)
                    continue;
                else if(auto const* at = p.template get<Model>(id);
                   at && std::none_of(m_riders.begin(), m_riders.end(), [id](rider_t const& r) { return r.unit == id; }))
                    idle.emplace_back(glm::distance(at->position, model->position), id, actor);
        std::sort(idle.begin(), idle.end(), [](auto const& a, auto const& b) { return std::get<0>(a) < std::get<0>(b); });
        std::set<std::string> claimed; /* seats others are on their way to */
        for(auto ent : p.template select<Actor>())
            if(auto const& other = ent.template get<Actor>(); other.board == vehicle)
                claimed.insert(std::string(other.board_seat.str()));
        /* Seats players sit in */
        std::set<i16> held;
        for(auto ent : p.template select<PlayerInfo>())
            if(auto const& info = ent.template get<PlayerInfo>(); info.riding.vehicle == vehicle)
                held.insert(info.riding.seat);
        /* Only a unit whose graph animates the seat takes it: no grunt
         * drives a ghost */
        auto const sits = [&p, this](u64 id, std::string const& label) {
            auto const* anim = p.template get<AnimationPlayback>(id);
            if(!anim || !anim->graph)
                return true;
            auto graph_units = anim->graph->units.data(m_magic);
            return graph_units.has_value() &&
                   std::any_of(graph_units.value().begin(), graph_units.value().end(),
                               [&](auto const& unit) { return lowered(unit.label.str()) == label; });
        };
        for(size_t seat_idx = 0; seat_idx < seats.value().size(); seat_idx++)
        {
            auto const& candidate = seats.value()[seat_idx];
            if(idle.empty())
                break;
            std::string const label = lowered(candidate.label.str());
            bool const        taken =
                label.find(lowered(seat)) == std::string::npos ||
                held.contains(static_cast<i16>(seat_idx)) ||
                (passengers && static_cast<u32>(candidate.flags) & static_cast<u32>(seat_flags_t::driver)) ||
                claimed.contains(label) ||
                std::any_of(m_riders.begin(), m_riders.end(), [&](rider_t const& r) {
                    return r.vehicle == vehicle && r.seat == label;
                });
            if(taken)
                continue;
            auto next = std::find_if(idle.begin(), idle.end(), [&](auto const& w) {
                auto const gave = m_gave_up.find(std::get<1>(w));
                return sits(std::get<1>(w), label) &&
                       (gave == m_gave_up.end() || gave->second.vehicle != vehicle || gave->second.seat != label ||
                        gave->second.until <= m_vm.now());
            });
            if(next == idle.end())
                continue;
            Actor& boarding       = *std::get<2>(*next);
            boarding.board        = vehicle;
            boarding.board_radius = radius;
            boarding.board_seat   = blam::bl_string::from(label).value_or(blam::bl_string{});
            idle.erase(next);
        }
    }

    /* Allies near a stopped vehicle a player sits in climb into its free
     * seats */
    void offer_vehicles(Proxy& p)
    {
        using team_t = blam::scn::unit::team_t;
        if(++m_offer_ticks < static_cast<u32>(tick_rate))
            return;
        m_offer_ticks = 0;
        for(auto ent : p.template select<PlayerInfo>())
        {
            auto const& info    = ent.template get<PlayerInfo>();
            auto const* vehicle = info.riding.vehicle ? p.template get<Model>(info.riding.vehicle) : nullptr;
            auto const* moving  = vehicle ? p.template get<ObjectPhysics>(info.riding.vehicle) : nullptr;
            /* Not a dropship the scripts are flying or holding */
            if(!vehicle || !moving || glm::length(moving->linear_velocity) > offer_speed ||
               m_hovering.contains(info.riding.vehicle) ||
               std::any_of(m_recordings.begin(), m_recordings.end(), [&](recording_t const& r) {
                   return r.entity == info.riding.vehicle;
               }))
                continue;
            std::vector<u64> near;
            for(auto other : p.template select<Actor, Model>())
            {
                auto const& actor = other.template get<Actor>();
                auto const  team  = static_cast<team_t>(actor.team);
                if(!actor.active() || actor.board || actor.scripted || (team != team_t::player && team != team_t::human))
                    continue;
                if(glm::distance(other.template get<Model>().position, vehicle->position) <= offer_radius)
                    near.push_back(other.id());
            }
            if(!near.empty())
                board(p, near, info.riding.vehicle, {}, true);
        }
    }

    /* ai_vehicle_enterable_*: free actors near it, of its kind and team
     * when it has them, get in on their own */
    void enter_enterable(Proxy& p)
    {
        using team_t = blam::scn::unit::team_t;
        if(m_offer_ticks != 0 || m_enterable.empty())
            return;
        std::erase_if(m_enterable, [&p](auto const& e) { return !p.template get<Model>(e.first); });
        for(auto const& [vehicle, enterable] : m_enterable)
        {
            auto const* model = p.template get<Model>(vehicle);
            auto        unit  = model->origin_object ? model->origin_object->template data<blam::scn::unit>(m_magic)
                                                     : decltype(model->origin_object->template data<blam::scn::unit>(m_magic)){};
            team_t const own  = unit.has_value() ? unit.value()[0].default_team : team_t::none;
            std::vector<u64> near;
            for(auto other : p.template select<Actor, Model>())
            {
                auto const& actor = other.template get<Actor>();
                if(!actor.active() || actor.board || actor.scripted || actor.braindead ||
                   (own != team_t::none && static_cast<team_t>(actor.team) != own) ||
                   glm::distance(other.template get<Model>().position, model->position) > enterable.distance)
                    continue;
                if(auto const* status = p.template get<BipedStatus>(other.id()); status && status->dead)
                    continue;
                if(enterable.actor_type >= 0 &&
                   actor_type_of(p, other.id()) != static_cast<blam::scn::actor_type_t>(enterable.actor_type))
                    continue;
                near.push_back(other.id());
            }
            if(!near.empty())
                board(p, near, vehicle, {});
        }
    }

    /* Those sent to a vehicle sit once they are at it; a seat already
     * taken is given up on */
    /* The dead do not keep their seats: a rider killed falls off its
     * vehicle, with its motion */
    void drop_dead_riders(Proxy& p)
    {
        std::vector<u64> dead;
        for(auto const& r : m_riders)
        {
            bool const gone = !p.template get<Model>(r.vehicle);
            if(auto const* status = p.template get<BipedStatus>(r.unit); (status && status->dead) || gone)
                dead.push_back(r.unit);
            /* Its vehicle taken away, it stands where it was, not under the
             * floor a toppled seat had sunk to */
            if(auto* model = gone ? p.template get<Model>(r.unit) : nullptr)
            {
                Vecf3 const forward = model->rotation * Vecf3{1, 0, 0};
                model->position.z   = std::max(model->position.z, r.base.z);
                model->rotation     = glm::angleAxis(std::atan2(forward.y, forward.x), Vecf3{0, 0, 1});
                model->update_matrix();
            }
        }
        for(u64 unit : dead)
            unseat(p, unit);
    }

    void board_vehicles(Proxy& p)
    {
        for(auto ent : p.template select<Actor, Model>())
        {
            auto [actor, model] = ent.components();
            if(!actor.board)
                continue;
            u64 const   id      = ent.id();
            auto const* vehicle = p.template get<Model>(actor.board);
            bool const  riding  = std::any_of(
                m_riders.begin(), m_riders.end(), [id](rider_t const& r) { return r.unit == id; });
            if(vehicle && !riding &&
               glm::distance(Vecf2(model.position), Vecf2(vehicle->position)) > actor.board_radius)
                continue;
            if(vehicle && !riding)
                seat_unit(p, id, actor.board, std::string(actor.board_seat.str()), true, true);
            actor.board = 0;
        }
    }

    /* ---- Conversations ---- */

    struct conversation_t
    {
        blam::scn::ai::conversation const* conv{nullptr};
        std::vector<u64> participants; /* by index, 0 = nobody: radio, disembodied */
        std::vector<u64> held;         /* actors standing still for it */
        i32              line{-1};
        libc_types::i64  until{0};     /* the tick its line is over */
        bool             waiting{false};
        bool             advanced{false};
        bool             done{false};
    };

    blam::scn::ai::conversation const* conversation_of(value_t const& v) const
    {
        if(auto const* conv = named(m_scenario->ai.conversations, text_of(v)))
            return conv;
        auto list = m_scenario->ai.conversations.data(m_magic);
        if(!list.has_value() || v.integer < 0 || static_cast<size_t>(v.integer) >= list.value().size())
            return nullptr;
        return &list.value()[static_cast<size_t>(v.integer)];
    }

    conversation_t* running_conversation(value_t const& v)
    {
        auto const* conv = conversation_of(v);
        auto        it   = conv ? m_conversations.find(conv) : m_conversations.end();
        return it == m_conversations.end() ? nullptr : &it->second;
    }

    /* The actr type of an actor, by its squad's palette entry */
    std::optional<blam::scn::actor_type_t> actor_type_of(Proxy& p, u64 id) const
    {
        auto const* actor      = p.template get<Actor>(id);
        auto        encounters = m_scenario->ai.encounters.data(m_magic);
        auto        palette    = m_scenario->ai.actor_palette.data(m_magic);
        if(!actor || !actor->active() || !encounters.has_value() || !palette.has_value() ||
           static_cast<size_t>(actor->encounter) >= encounters.value().size())
            return std::nullopt;
        auto squads = encounters.value()[actor->encounter].squads.data(m_magic);
        if(!squads.has_value() || actor->squad < 0 ||
           static_cast<size_t>(actor->squad) >= squads.value().size())
            return std::nullopt;
        i16 const type = actor->variant >= 0 ? actor->variant : squads.value()[actor->squad].actor_type;
        if(type < 0 || static_cast<size_t>(type) >= palette.value().size())
            return std::nullopt;
        auto variant = m_tags.find(palette.value()[type].tag_id);
        if(variant == m_tags.end())
            return std::nullopt;
        auto actv = (*variant).template data<blam::scn::actor_variant>(m_magic);
        if(!actv.has_value())
            return std::nullopt;
        auto definition = m_tags.find(actv.value()->actor_definition);
        if(definition == m_tags.end())
            return std::nullopt;
        auto actr = (*definition).template data<blam::scn::actor>(m_magic);
        if(!actr.has_value())
            return std::nullopt;
        return actr.value()->type;
    }

    /* Who may speak a part: its encounter's actors, or without one the
     * player's allies nearest the player, in or out of their vehicle as
     * the part asks */
    std::vector<u64> speakers_for(Proxy& p, blam::scn::ai::conversation_participant const& part)
    {
        using part_t = blam::scn::ai::conversation_participant;
        using team_t = blam::scn::unit::team_t;
        if(!part.encounter_name.str().empty())
            return ai_actors(p, lowered(part.encounter_name.str()));
        auto const player  = player_near(p, 0);
        u64        vehicle = 0;
        for(auto ent : p.template select<PlayerInfo>())
            if(!vehicle)
                vehicle = ent.template get<PlayerInfo>().riding.vehicle;
        auto riding = [this](u64 id) -> u64 {
            for(auto const& r : m_riders)
                if(r.unit == id)
                    return r.vehicle;
            return 0;
        };
        std::vector<std::pair<f32, u64>> found;
        for(auto ent : p.template select<Actor, Model>())
        {
            auto const& actor = ent.template get<Actor>();
            auto const  team  = static_cast<team_t>(actor.team);
            if(!actor.active())
                continue;
            if(part.selection_type != part_t::any_actor && team != team_t::player && team != team_t::human)
                continue;
            if(part.selection_type == part_t::in_players_vehicle && (!vehicle || riding(ent.id()) != vehicle))
                continue;
            if(part.selection_type == part_t::not_in_a_vehicle && riding(ent.id()))
                continue;
            f32 const d = player ? glm::distance(*player, ent.template get<Model>().position) : 0.f;
            found.emplace_back(d, ent.id());
        }
        std::sort(found.begin(), found.end());
        std::vector<u64> out;
        for(auto const& [d, id] : found)
            out.push_back(id);
        return out;
    }

    /* Its participants are gathered from their encounters, and its lines
     * then play one after another, each for its sound and delay */
    void start_conversation(Proxy& p, value_t const& v)
    {
        using part_t = blam::scn::ai::conversation_participant;
        using conv_t = blam::scn::ai::conversation;
        auto const* conv = conversation_of(v);
        if(!conv)
            return log(fmt::format("ai_conversation: no conversation {}", text_of(v)));
        if(auto it = m_conversations.find(conv); it != m_conversations.end())
            finish_conversation(p, it->second);
        conversation_t c{.conv = conv};
        auto           parts = conv->participants.data(m_magic);
        auto           names = m_scenario->objects.object_names.data(m_magic);
        std::set<u64>  taken;
        if(parts.has_value())
            for(auto const& part : parts.value())
            {
                u64        unit     = 0;
                bool const bodiless = part.selection_type == part_t::disembodied ||
                                      part.selection_type == part_t::radio_unit ||
                                      part.selection_type == part_t::radio_sergeant;
                if(part.use_this_object >= 0 && names.has_value() &&
                   static_cast<size_t>(part.use_this_object) < names.value().size())
                    unit = named_entity(
                        p, lowered(names.value()[static_cast<size_t>(part.use_this_object)].name.str()));
                else if(!bodiless)
                    for(u64 id : speakers_for(p, part))
                    {
                        auto const* status = p.template get<BipedStatus>(id);
                        if(taken.contains(id) || !status || status->dead)
                            continue;
                        auto const type = static_cast<blam::scn::actor_type_t>(part.actor_type);
                        if(type != blam::scn::actor_type_t::none && actor_type_of(p, id) != type)
                            continue;
                        unit = id;
                        break;
                    }
                bool const optional = (part.flags & (part_t::is_optional | part_t::is_alternative)) != 0;
                if(!unit && !bodiless && !optional)
                {
                    log(fmt::format(
                        "ai_conversation: {} has nobody for {} (selection {})",
                        conv->name.str(),
                        part.encounter_name.str(),
                        static_cast<int>(part.selection_type)));
                    c.done = true;
                }
                taken.insert(unit);
                c.participants.push_back(unit);
            }
        log(fmt::format("ai_conversation: {}{}", conv->name.str(), c.done ? " (nobody)" : ""));
        /* They hold still for it when it says so, unless a list has them */
        if(!c.done && (conv->flags & conv_t::stop_other_actions))
            for(u64 id : c.participants)
                if(auto* actor = id ? p.template get<Actor>(id) : nullptr;
                   actor && !actor->scripted && !listed(id))
                {
                    actor->scripted = true;
                    actor->moving   = false;
                    walk(p, id, {});
                    c.held.push_back(id);
                }
        m_conversations[conv] = std::move(c);
    }

    void finish_conversation(Proxy& p, conversation_t& c)
    {
        c.done = true;
        for(u64 id : c.held)
            if(auto* actor = p.template get<Actor>(id); actor && !listed(id))
                actor->scripted = false;
        c.held.clear();
    }

    /* As it was at a checkpoint. Its sounds were stopped, so the line it
     * was on is said again */
    void resume_conversation(Proxy& p, conversation_t& c, auto const& now)
    {
        for(auto* ids : {&c.participants, &c.held})
            for(u64& id : *ids)
                id = id ? now(id) : 0;
        if(c.done)
            return;
        if(!c.waiting && c.line >= 0)
        {
            c.line--;
            c.advanced = true;
            c.until    = m_vm.now();
        }
        for(u64 id : c.held)
            if(auto* actor = id ? p.template get<Actor>(id) : nullptr)
                actor->scripted = true;
    }

    /* A tick of each conversation: the next line once the last is over,
     * cut short by a death or a fight when its flags say so */
    void run_conversations(Proxy& p)
    {
        using conv_t = blam::scn::ai::conversation;
        using line_t = blam::scn::ai::conversation_line;
        for(auto& [conv, c] : m_conversations)
        {
            if(c.done)
                continue;
            auto lines = conv->lines.data(m_magic);
            if(!lines.has_value())
            {
                finish_conversation(p, c);
                continue;
            }
            for(u64 id : c.participants)
            {
                auto const* status = id ? p.template get<BipedStatus>(id) : nullptr;
                auto const* actor  = id ? p.template get<Actor>(id) : nullptr;
                if((conv->flags & conv_t::stop_if_death) && status && status->dead)
                    c.done = true;
                if((conv->flags & (conv_t::stop_if_visible_enemy | conv_t::stop_if_alerted_to_enemy)) &&
                   actor && actor->state == Actor::state_t::combat && actor->seen_ago < 1.f)
                    c.done = true;
            }
            if(c.done)
            {
                finish_conversation(p, c);
                continue;
            }
            if(c.waiting || m_vm.now() < c.until)
                continue;
            if(c.line >= 0 && (lines.value()[c.line].flags & line_t::wait_after_until_told_to_advance) &&
               !c.advanced)
            {
                c.waiting = true;
                continue;
            }
            c.advanced = false;
            if(++c.line >= static_cast<i32>(lines.value().size()))
            {
                finish_conversation(p, c);
                continue;
            }
            auto const& line = lines.value()[c.line];
            auto        who  = [&c](i16 i) -> u64 {
                return i >= 0 && static_cast<size_t>(i) < c.participants.size() ? c.participants[i] : 0;
            };
            u64 const speaker = who(line.participant);
            /* Addressed to the player (1) or a participant (2) */
            std::optional<Vecf3> at;
            if(line.addressee == 1)
                at = player_near(p, speaker);
            else if(line.addressee == 2)
                if(auto const* model = p.template get<Model>(who(line.addressee_participant)))
                    at = model->position;
            auto const* mouth = speaker ? p.template get<Model>(speaker) : nullptr;
            Vecf3 const eye{0.f, 0.f, eye_height};
            if(speaker && at)
                look_at(p, speaker, *at + eye, conversation_gaze);
            if((line.flags & line_t::addressee_looking_at_speaker) && mouth &&
               line.addressee == 2)
                look_at(
                    p,
                    who(line.addressee_participant),
                    mouth->position + eye,
                    conversation_gaze);
            for(u64 id : c.participants)
                if(id && id != speaker)
                {
                    if((line.flags & line_t::everyone_look_at_speaker) && mouth)
                        look_at(
                            p, id, mouth->position + eye, conversation_gaze);
                    else if(
                        (line.flags & line_t::everyone_look_at_addressee) && at)
                        look_at(p, id, *at + eye, conversation_gaze);
                }
            f32 seconds = line.line_delay_time;
            for(auto const& variant : line.variants)
            {
                if(!variant.valid())
                    continue;
                value_t sound;
                sound.integer = static_cast<i32>(variant.tag_id.value());
                if(!sound_tag(sound))
                    continue;
                play(p, sound, speaker ? std::vector<u64>{speaker} : std::vector<u64>{}, false);
                seconds += length_of(p, sound);
                if(speaker && p.template get<AnimationPlayback>(speaker))
                    m_speakers[speaker] = {.mouth = mouth_of(p, sound), .from = m_vm.now()};
                break;
            }
            c.until = m_vm.now() + static_cast<libc_types::i64>(seconds * tick_rate);
        }
    }

    /* The player nearest a unit */
    std::optional<Vecf3> player_near(Proxy& p, u64 from)
    {
        auto const*          origin  = from ? p.template get<Model>(from) : nullptr;
        std::optional<Vecf3> best;
        f32                  nearest = 1e30f;
        for(auto ent : p.template select<PlayerInfo, Model>())
        {
            auto const& model = ent.template get<Model>();
            f32 const   d     = origin ? glm::distance(origin->position, model.position) : 0.f;
            if(d < nearest)
            {
                nearest = d;
                best    = model.position;
            }
        }
        return best;
    }

    /* A unit looks at a point for `hold` seconds, turning its body only
     * when its head and aim can't reach; players look where they please */
    void look_at(Proxy& p, u64 who, Vecf3 const& at, f32 hold)
    {
        auto* model = p.template get<Model>(who);
        auto* anim  = p.template get<AnimationPlayback>(who);
        if(!model || p.template get<PlayerInfo>(who))
            return;
        Vecf3 const d = at - (model->position + Vecf3{0.f, 0.f, eye_height});
        if(d.x * d.x + d.y * d.y <= 1e-4f)
            return;
        Vecf3 const body = model->rotation * Vecf3{1.f, 0.f, 0.f};
        f32 const   off  = std::abs(
            std::atan2(
                body.x * d.y - body.y * d.x, body.x * d.x + body.y * d.y));
        if(!anim || off > look_reach)
            turn(p, who, at);
        if(anim)
            anim->gaze(glm::normalize(d), glm::normalize(d), hold);
    }

    /* A unit faces a point; players look where they please */
    void turn(Proxy& p, u64 who, Vecf3 const& at)
    {
        auto* model = p.template get<Model>(who);
        if(!model || p.template get<PlayerInfo>(who))
            return;
        Vecf3 const d = at - model->position;
        if(d.x * d.x + d.y * d.y > 1e-4f)
            model->rotation = glm::angleAxis(std::atan2(d.y, d.x), Vecf3{0.f, 0.f, 1.f});
    }

    /* A tick of each list: instant atoms run through, moving and looking
     * ones take their time */
    void run_commands(Proxy& p)
    {
        using atom   = blam::scn::ai::command_list_command::atom_type_t;
        constexpr f32 dt = 1.f / tick_rate;
        for(auto it = m_commands.begin(); it != m_commands.end();)
        {
            /* An enemy in sight and a list that allows it: the actors fight */
            if(auto* actor = p.template get<Actor>(it->first); actor && actor->release)
            {
                u64 const id    = it->first;
                actor->scripted = false;
                actor->release  = false;
                it              = m_commands.erase(it);
                /* The list held its body too */
                if(!playing_recording(id) && !m_hovering.contains(id))
                    stand(p, id);
                continue;
            }
            /* The dead follow no list */
            if(auto const* status = p.template get<BipedStatus>(it->first); status && status->dead)
            {
                if(auto* actor = p.template get<Actor>(it->first))
                    actor->scripted = false;
                walk(p, it->first, {});
                it = m_commands.erase(it);
                continue;
            }
            /* On its way to a vehicle: the list waits */
            if(auto const* actor = p.template get<Actor>(it->first); actor && actor->board)
            {
                ++it;
                continue;
            }
            auto* model = p.template get<Model>(it->first);
            auto  cmds  = it->second.list->commands.data(m_magic);
            auto  pts   = it->second.list->points.data(m_magic);
            if(!model || !cmds.has_value())
            {
                if(auto* actor = p.template get<Actor>(it->first))
                    actor->scripted = false;
                it = m_commands.erase(it);
                continue;
            }
            auto& run   = it->second;
            /* Its list played out, the actor is its own again; the list is
             * kept for ai_command_list_status */
            if(run.done)
            {
                if(auto* actor = p.template get<Actor>(it->first); actor && actor->scripted)
                {
                    actor->scripted = false;
                    if(!playing_recording(it->first) && !m_hovering.contains(it->first))
                        stand(p, it->first);
                }
                ++it;
                continue;
            }
            auto point  = [&](i16 i) -> std::optional<Vecf3> {
                if(!pts.has_value() || i < 0 || static_cast<size_t>(i) >= pts.value().size())
                    return std::nullopt;
                return pts.value()[static_cast<size_t>(i)].position;
            };
            auto object = [&](i16 i) -> std::optional<Vecf3> {
                auto names = m_scenario->objects.object_names.data(m_magic);
                if(!names.has_value() || i < 0 || static_cast<size_t>(i) >= names.value().size())
                    return std::nullopt;
                auto const* target = p.template get<Model>(named_entity(p, lowered(names.value()[static_cast<size_t>(i)].name.str())));
                return target ? std::optional(target->position) : std::nullopt;
            };
            auto face = [&](Vecf3 const& at) {
                Vecf3 const d = at - model->position;
                if(d.x * d.x + d.y * d.y > 1e-4f)
                    model->rotation = glm::angleAxis(std::atan2(d.y, d.x), Vecf3{0.f, 0.f, 1.f});
            };
            auto next = [&run] {
                run.at++;
                run.ticks = 0;
            };
            /* Instant atoms run on; a bound keeps a loop of them from spinning */
            for(u32 step = 0; step < 16 && !run.done; step++)
            {
                if(run.at < 0 || static_cast<size_t>(run.at) >= cmds.value().size())
                {
                    run.done = true;
                    break;
                }
                auto const& c = cmds.value()[static_cast<size_t>(run.at)];
                bool waits = false;
                switch(c.atom_type)
                {
                case atom::set_radius:
                    run.radius = c.param1 > 0.f ? c.param1 : run.radius;
                    next();
                    break;
                case atom::pause:
                    if(run.ticks++ >= static_cast<i32>(c.param1 * tick_rate))
                        next();
                    else
                        waits = true;
                    break;
                case atom::go_to:
                case atom::goto_and_face: {
                    auto const to = point(c.point_1);
                    Vecf3 const d = to ? *to - model->position : Vecf3{};
                    f32 const   left = glm::length(d);
                    auto* actor = p.template get<Actor>(it->first);
                    /* An actor is there by its feet, or when it gave up; a
                     * vehicle needs more room to turn in */
                    bool const seated = riding(it->first);
                    bool const there = actor && walks(p, it->first)
                                           ? glm::length(Vecf2(d)) <= (seated ? std::max(run.radius, drive_radius) : run.radius) ||
                                                 (actor->walk_to == to && actor->walk_done)
                                           : left <= run.radius;
                    if(!to || there)
                    {
                        if(actor)
                            actor->walk_to.reset();
                        next();
                        break;
                    }
                    /* An actor walks it by its routes, on its feet; anything
                     * else is carried straight there */
                    if(actor && walks(p, it->first))
                    {
                        if(actor->walk_to != to)
                            actor->walk_best = std::numeric_limits<f32>::max(), actor->walk_stall = 0.f,
                            actor->walk_done = false;
                        actor->walk_to     = *to;
                        actor->walk_radius = run.radius;
                        /* At the wheel it drives there */
                        if(!seated)
                            carry(p, it->first, false);
                    } else
                    {
                        f32 const step = std::min(left, walk_speeds(p, it->first).x * dt);
                        face(*to);
                        model->position += d / left * step;
                    }
                    waits = true;
                    break;
                }
                case atom::move_immediate:
                case atom::teleport:
                    if(auto const to = point(c.point_1))
                        model->position = *to;
                    next();
                    break;
                case atom::look:
                case atom::look_object:
                case atom::look_player: {
                    auto const at =
                        c.atom_type == atom::look_object ? object(c.object_name)
                        : c.atom_type == atom::look_player
                            ? player_near(p, it->first).transform([](Vecf3 v) {
                                  return v + Vecf3{0.f, 0.f, eye_height};
                              })
                            : point(c.point_1);
                    if(at)
                        look_at(p, it->first, *at, gaze_ticks / tick_rate);
                    if(run.ticks++ >= static_cast<i32>(c.param1 * tick_rate))
                        next();
                    else
                        waits = true;
                    break;
                }
                case atom::shoot: {
                    /* Its gun fires at the point for param1 seconds */
                    auto* actor = p.template get<Actor>(it->first);
                    auto const at = point(c.point_1);
                    if(!actor || !at || run.ticks++ >= static_cast<i32>(c.param1 * tick_rate))
                    {
                        if(actor)
                            actor->shoot_at.reset();
                        next();
                        break;
                    }
                    actor->shoot_at = *at;
                    waits           = true;
                    break;
                }
                case atom::wait:
                    if(std::exchange(run.advanced, false))
                    {
                        next();
                        break;
                    }
                    run.waiting = true;
                    waits       = true;
                    break;
                case atom::loop:
                    run.looped = true;
                    run.at     = c.command >= 0 ? c.command : 0;
                    run.ticks  = 0;
                    waits      = true;
                    break;
                default:
                    next();
                    break;
                }
                if(waits)
                    break;
            }
            model->update_matrix();
            ++it;
        }
    }

    /* ---- Recordings ---- */

    enum class end_t
    {
        stop,
        hover,
        destroy,
    };

    struct recording_t
    {
        u64                             entity;
        blam::scn::recorded::playback   play;
        std::string                     name; /*!< The scenario's recording */
        i32                             length;
        end_t                           end;
        Vecf3                           velocity{};
        /*! A dropship's own flight, in Halo's per-tick units */
        struct flight_t
        {
            Vecf3 velocity{}; /*!< wu/tick */
            f32   speed{0.f}; /*!< What the throttle asks for, wu/tick */
            f32   hover{0.f};
            Vecf2 facing{};   /*!< Yaw, pitch the body points */
            Vecf2 turning{};  /*!< rad/tick */
            f32   roll{0.f};
            f32   rolling{0.f};
            f32   power{0.f}; /*!< The pilot's seat, powering up */
        };
        std::optional<flight_t> flight;
        /*! Flying: the pose before the last tick, to draw between */
        std::optional<std::pair<Vecf3, Quatf>> from;
        /*! A biped's body yaw, which lags the recorded facing */
        std::optional<f32> body;
        bool               turning{false};
        /*! Put in its alert stance by the recording's force_alert */
        bool alerted{false};
        /*! As drawn last frame, which the game seated its riders off */
        std::optional<Matf4> drawn;
        /*! From last frame's drawing to this one's */
        Matf4 moved{1.f};
    };

    recording_t const* flown(u64 vehicle) const
    {
        auto it = std::find_if(m_recordings.begin(), m_recordings.end(), [vehicle](auto const& r) {
            return vehicle && r.entity == vehicle && r.drawn;
        });
        return it != m_recordings.end() ? &*it : nullptr;
    }

    void start_recording(Proxy& p, u64 id, std::string_view name, end_t end)
    {
        auto const* recording = named(m_scenario->recorded_animations, name);
        if(!recording)
            return log(fmt::format("recording_play: no recording {}", name));
        auto stream = recording->stream(m_magic);
        if(stream.has_error())
            return log(fmt::format("recording_play: {} unreadable", name));
        stop_recording(p, id, end_t::stop);
        if(auto const* net = p.template get<NetworkInfo>(id))
            m_queued_recordings.erase(net->instance_id);
        m_recordings.push_back({
            .entity = id,
            .play   = blam::scn::recorded::playback(stream.value()),
            .name   = std::string(name),
            .length = recording->length_of_animation,
            .end    = end,
        });
        if(!walks(p, id) && !rolls(p, id))
            carry(p, id, true);
        /* Choreographed: where it meets someone, it does not run them down */
        if(auto* physics = p.template get<ObjectPhysics>(id); physics && rolls(p, id))
            physics->recorded = true;
    }

    /* Wheels and treads, which physics drives along the ground */
    static bool rolls(Proxy& p, u64 id)
    {
        auto const* physics = p.template get<ObjectPhysics>(id);
        return physics && physics->drive && physics->mass_points &&
               (physics->drive->type == VehicleDrive::human_jeep ||
                physics->drive->type == VehicleDrive::human_tank);
    }

    void stop_recording(Proxy& p, u64 id, end_t end)
    {
        if(auto* anim = p.template get<AnimationPlayback>(id))
            for(auto& r : m_recordings)
                if(r.entity == id)
                    force_alert(*anim, r, false);
        std::erase_if(m_recordings, [id](recording_t const& r) { return r.entity == id; });
        if(auto* physics = p.template get<ObjectPhysics>(id))
            physics->recorded = false;
        switch(end)
        {
        case end_t::destroy:
            despawn(p, id);
            break;
        case end_t::hover:
            break;
        case end_t::stop:
            if(!m_hovering.contains(id))
                stand(p, id);
            break;
        }
    }

    /* Held where it is, or let go to fall */
    void hover(Proxy& p, u64 id, bool on)
    {
        if(on)
            m_hovering.insert(id);
        else
            m_hovering.erase(id);
        bool const playing = std::any_of(
            m_recordings.begin(), m_recordings.end(), [id](recording_t const& r) {
                return r.entity == id;
            });
        carry(p, id, on || (playing && !rolls(p, id)));
    }

    void carry(Proxy& p, u64 id, bool scripted)
    {
        scripted = scripted || m_suspended.contains(id);
        /* A player's body is held by its PlayerInfo instead */
        if(auto const* info = p.template get<PlayerInfo>(id); info && info->suspended != scripted)
        {
            GameEvent          ev{.type = GameEvent::PlayerSuspend};
            PlayerSuspendEvent suspend{.entity_id = id, .suspended = scripted};
            p.template subsystem<GameEventBus>().inject(ev, &suspend);
        }
        auto* physics = p.template get<ObjectPhysics>(id);
        if(!physics || physics->scripted == scripted)
            return;
        physics->scripted   = scripted;
        physics->teleported = true;
    }

    /* A tick of each recording: the unit faces where it says and moves at
     * its throttle, within what its tag lets it */
    void play_recordings(Proxy& p)
    {
        constexpr f32 dt = 1.f / tick_rate;
        for(auto it = m_recordings.begin(); it != m_recordings.end();)
        {
            auto* model   = p.template get<Model>(it->entity);
            auto* physics = p.template get<ObjectPhysics>(it->entity);
            if(!model)
            {
                it = m_recordings.erase(it);
                continue;
            }
            using namespace blam::scn::recorded;
            auto const& input  = it->play.state();
            auto const& facing = input.facing();
            f32 const   yaw    = facing.yaw_radians();
            Vecf3 const ahead{std::cos(yaw), std::sin(yaw), 0.f};
            Vecf3 const right{std::sin(yaw), -std::cos(yaw), 0.f};
            auto const* drive = physics && physics->drive ? &*physics->drive : nullptr;
            /* A lifepod cannot back up, which tells it from a banshee */
            bool const falls = drive && drive->type == VehicleDrive::alien_fighter && drive->reverse_speed <= 0.f &&
                               physics->mass_points;
            bool const plane = drive && drive->type == VehicleDrive::human_plane &&
                               physics->mass_points;
            if(plane)
            {
                it->from = std::pair{model->position, model->rotation};
                fly(p, it->entity, *it, *model, *drive, *physics->mass_points, input);
                if(it->play.advance())
                {
                    ++it;
                    continue;
                }
                u64 const   id  = it->entity;
                end_t const end = it->end;
                it              = m_recordings.erase(it);
                if(end == end_t::hover)
                    m_hovering.insert(id);
                stop_recording(p, id, end);
                continue;
            }
            if(drive && rolls(p, it->entity))
            {
                /* Driven as a player drives it: throttle against the motion
                 * brakes, the wheels steer toward the facing */
                it->from = std::nullopt;
                Physics::Event ev{Physics::Event::Drive};
                Physics::Drive steer{
                    .vehicle  = it->entity,
                    .throttle = input.movement.x,
                    .steer    = input.movement.y,
                    .aim      = facing.direction(),
                    .brake    = input.held(blam::scn::recorded::control_jump),
                    .recorded = true,
                };
                p.template subsystem<PhysicsBus>().inject(ev, &steer);
                if(it->play.advance())
                {
                    ++it;
                    continue;
                }
                u64 const   id  = it->entity;
                end_t const end = it->end;
                it              = m_recordings.erase(it);
                if(end == end_t::hover)
                    m_hovering.insert(id);
                stop_recording(p, id, end);
                continue;
            }
            auto const  feet  = drive ? Vecf2{} : walk_speeds(p, it->entity);
            f32 const   top   = drive ? drive->forward_speed : feet.x;
            f32 const   slide = drive ? drive->slide_speed : feet.y;
            f32 const   accel = drive && drive->acceleration > 0.f ? drive->acceleration : default_acceleration;
            Vecf3 const want  = ahead * (input.movement.x * top) +
                               right * (input.movement.y * slide);
            Vecf3 const delta = want - it->velocity;
            f32 const   step  = accel * dt;
            if(falls)
                fall(*it, *physics->mass_points, input);
            else
                it->velocity += glm::length(delta) > step ? glm::normalize(delta) * step : delta;

            /* Bipeds stay upright and on the ground */
            bool const upright = physics && physics->upright;
            it->from = upright ? std::nullopt : std::optional(std::pair{model->position, model->rotation});
            if(upright)
                walk(p, it->entity, it->velocity);
            else
                model->position += it->velocity * dt;
            auto* anim = upright ? p.template get<AnimationPlayback>(it->entity)
                                 : nullptr;
            f32 const body  = anim ? body_yaw(*it, *model, yaw, input) : yaw;
            model->rotation = glm::angleAxis(body, Vecf3{0.f, 0.f, 1.f}) *
                              glm::angleAxis(
                                  upright ? 0.f : -facing.pitch_radians(),
                                  Vecf3{0.f, 1.f, 0.f});
            model->update_matrix();
            if(anim)
                force_alert(*anim, *it, input.held(control_force_alert));
            /* The head and aim follow the recording; the body lags it */
            if(anim)
                anim->gaze(
                    input.aiming().direction(),
                    input.looking().direction(),
                    gaze_ticks / tick_rate);

            if(it->play.advance())
            {
                ++it;
                continue;
            }
            u64 const  id  = it->entity;
            end_t const end = it->end;
            it              = m_recordings.erase(it);
            if(end == end_t::hover)
                m_hovering.insert(id);
            stop_recording(p, id, end);
        }
    }

    /* A standing biped walks a recording's force_alert in its graph's
     * alert stance, standing again once the flag drops */
    static void force_alert(AnimationPlayback& anim, recording_t& r, bool on)
    {
        if(on && !r.alerted && anim.stance == "stand")
        {
            anim.stance = "alert";
            r.alerted   = true;
        } else if(!on && r.alerted)
        {
            if(anim.stance == "alert")
                anim.stance = "stand";
            r.alerted = false;
        }
    }

    /* A biped turns its body toward where it faces at its moving turning
     * speed while it walks; standing, only once the facing strays past its
     * stationary turning threshold, and then all the way round */
    f32 body_yaw(
        recording_t&                            r,
        Model const&                            model,
        f32                                     facing,
        blam::scn::recorded::input_state const& input)
    {
        using namespace blam::scn::recorded;
        auto const exact = [&] {
            r.body    = facing;
            r.turning = false;
            return facing;
        };
        if(!model.origin_object || input.held(control_exact_facing) || !r.body)
            return exact();
        auto biped =
            model.origin_object->template data<blam::scn::biped>(m_magic);
        if(!biped.has_value())
            return exact();
        auto const& tag = biped.value()[0];
        f32 const   off =
            glm::mod(facing - *r.body + glm::pi<f32>(), glm::two_pi<f32>()) -
            glm::pi<f32>();
        bool const moving = input.movement.x != 0.f || input.movement.y != 0.f;
        if(moving || std::abs(off) > tag.stationary_turning_threshold)
            r.turning = true;
        if(r.turning)
        {
            f32 const speed = tag.moving_turning_speed > 0.f
                                  ? tag.moving_turning_speed
                                  : glm::two_pi<f32>();
            f32 const step  = speed / tick_rate;
            *r.body += std::clamp(off, -step, step);
            r.turning = moving || std::abs(off) > step;
        }
        return *r.body;
    }

    /* A human plane as Halo flies one: the throttle sets a speed the nose
     * thrusts toward, lift comes from airspeed and a hover that fades as the
     * thrust rises (crouch lowers it, jump raises it and brakes), drag is
     * the mass points' air friction along each body axis, and the body is
     * torqued toward the pilot's facing, so it lags it. Per tick throughout */
    void fly(
        Proxy&                                    p,
        u64                                       id,
        recording_t&                              r,
        Model&                                    model,
        VehicleDrive const&                       drive,
        MassPoints const&                         body,
        blam::scn::recorded::input_state const&   input)
    {
        using namespace blam::scn::recorded;
        auto const& facing = input.facing();
        Vecf2 const want{facing.yaw_radians(), facing.pitch_radians()};
        if(!r.flight)
            r.flight = typename recording_t::flight_t{.facing = want};
        auto& f = *r.flight;
        /* Lift and thrust come up with the pilot's seat; gravity is there
         * from the start */
        f32 const powerup = seat_powerup(model);
        f.power           = powerup > 0.f ? std::min(f.power + 1.f / (powerup * tick_rate), 1.f) : 1.f;

        f32 const top   = drive.forward_speed / tick_rate;
        f32 const back  = drive.reverse_speed / tick_rate;
        f32 const accel = drive.acceleration / (tick_rate * tick_rate);
        f32 const brake = drive.deceleration_or_accel() / (tick_rate * tick_rate);
        bool const jump   = input.held(control_jump);
        bool const crouch = input.held(control_crouch);
        f.speed = seek(f.speed, jump ? 0.f : input.movement.x, top, back, accel, brake);

        f32 const thrust =
            (top > 0.f ? glm::pow(std::clamp(f.speed, 0.f, top) / top, 2.f) : 0.f) * f.power;
        f32 const hold = (crouch ? hover_low : jump ? hover_high : hover_cruise) *
                         (1.f - thrust / std::max(f.power, 1e-3f)) * f.power;
        f.hover += std::clamp(hold - f.hover, -hover_rate, hover_rate);

        /* Turned toward the facing: aiming to close the gap over
         * turn_ticks, as fast as the torque lets the inertia follow */
        f32 const reach = body.radius * body.radius * body.mass * torque_scale;
        Vecf2 const gain{
            body.moments.z > 0.f ? std::min(reach / body.moments.z, 1.f) : 1.f,
            body.moments.y > 0.f ? std::min(reach / body.moments.y, 1.f) : 1.f};
        Vecf2 const gap{
            glm::mod(want.x - f.facing.x + glm::pi<f32>(), glm::two_pi<f32>()) - glm::pi<f32>(),
            want.y - f.facing.y};
        f.turning += (gap / turn_ticks - f.turning) * gain;
        f.facing += f.turning;

        Vecf3 const nose{
            std::cos(f.facing.y) * std::cos(f.facing.x),
            std::cos(f.facing.y) * std::sin(f.facing.x),
            std::sin(f.facing.y)};
        Vecf3 up = Vecf3{-nose.z * nose.x, -nose.z * nose.y, 1.f - nose.z * nose.z};
        up       = glm::length(up) > 1e-4f ? glm::normalize(up) : Vecf3{1.f, 0.f, 0.f};
        /* Banked into a sideways slip, which turns its lift into the turn */
        f32 const slip = top > 0.f ? (f.velocity.y * std::cos(want.x) - f.velocity.x * std::sin(want.x)) *
                                         glm::half_pi<f32>() / top
                                   : 0.f;
        f32 const roll_gain = body.moments.x > 0.f ? std::min(reach / body.moments.x, 1.f) : 1.f;
        f.rolling += ((slip - f.roll) / turn_ticks - f.rolling) * roll_gain;
        f.roll += f.rolling;
        up = up * std::cos(f.roll) + glm::cross(nose, up) * std::sin(f.roll);
        Vecf3 const left = glm::cross(up, nose);

        f32 const airspeed = glm::dot(f.velocity, nose);
        f32 const gravity  = halo_gravity * body.gravity_scale;
        f32 const lift = ((top > 0.f ? std::abs(airspeed / top) : 0.f) * speed_lift +
                          f.hover * hover_lift) *
                         gravity * f.power;
        Vecf3 const drag = air_drag(body);
        f.velocity += nose * ((f.speed - airspeed) * thrust * drive_rate) + up * lift -
                      Vecf3{0.f, 0.f, gravity} -
                      body.air_friction *
                          (nose * (drag.x * airspeed) + left * (drag.y * glm::dot(f.velocity, left)) +
                           up * (drag.z * glm::dot(f.velocity, up)));

        Physics::Event ev{Physics::Event::Raycast};
        /* Its hull slides along a wall, rather than being set up on top */
        if(f32 const speed = glm::length(f.velocity); speed > 1e-4f)
        {
            Physics::Raycast wall{
                .from   = model.position,
                .to     = model.position + f.velocity * (1.f + hull_reach / speed),
                .ignore = id,
            };
            p.template subsystem<PhysicsBus>().process(ev, &wall);
            if(wall.hit && wall.entity_id == 0 && std::abs(wall.normal.z) < wall_slope)
                f.velocity -= wall.normal * std::min(glm::dot(f.velocity, wall.normal), 0.f);
        }
        model.position += f.velocity;
        /* Its mass points rest on what is below, not on bodies */
        Physics::Raycast ray{
            .from   = model.position + Vecf3{0.f, 0.f, ground_probe},
            .to     = model.position - Vecf3{0.f, 0.f, ground_probe},
            .ignore = id,
        };
        for(u32 pass = 0; pass < max_rider_passes; pass++)
        {
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            /* A body aboard, seated or standing in the bay, is no ground:
             * resting on one lifts the ship, and the body with it */
            if(!ray.hit || (!rides(p, ray.entity_id, id) && !p.template get<BipedStatus>(ray.entity_id)))
                break;
            ray = {.from = ray.point - Vecf3{0.f, 0.f, rider_skip}, .to = ray.to, .ignore = id};
        }
        if(f32 const floor = ray.point.z + resting_height(body); ray.hit && model.position.z < floor)
        {
            model.position.z = floor;
            f.velocity.z     = std::max(f.velocity.z, 0.f);
        }
        model.rotation = glm::angleAxis(f.facing.x, Vecf3{0.f, 0.f, 1.f}) *
                         glm::angleAxis(-f.facing.y, Vecf3{0.f, 1.f, 0.f}) *
                         glm::angleAxis(f.roll, Vecf3{1.f, 0.f, 0.f});
        model.update_matrix();
        r.velocity = f.velocity * tick_rate;
    }

    /* A lifepod on its way down: pushed along its nose while the throttle is
     * on, slowed by its mass points' friction, and falling all the while */
    void fall(recording_t& r, MassPoints const& body, blam::scn::recorded::input_state const& input)
    {
        auto const& facing = input.facing();
        f32 const   yaw    = facing.yaw_radians();
        Vecf3 const nose   = facing.direction();
        Vecf3 const left{-std::sin(yaw), std::cos(yaw), 0.f};
        Vecf3 const up   = glm::cross(nose, left);
        Vecf3 const drag = air_drag(body) * body.air_friction;
        Vecf3       v    = r.velocity / tick_rate;
        v += nose * (input.movement.x * pod_thrust - drag.x * glm::dot(v, nose)) - left * (drag.y * glm::dot(v, left)) -
             up * (drag.z * glm::dot(v, up)) - Vecf3{0.f, 0.f, halo_gravity * pod_weight};
        r.velocity = v * tick_rate;
    }

    /* Seated in `vehicle`, by the script or the game */
    bool rides(Proxy& p, u64 unit, u64 vehicle) const
    {
        if(unit == 0)
            return false;
        for(auto const& r : m_riders)
            if(r.unit == unit && r.vehicle == vehicle)
                return true;
        auto const* info = p.template get<PlayerInfo>(unit);
        return info && info->riding.vehicle == vehicle;
    }

    /* Seconds the driver's seat takes to power up, 0 if it has none */
    f32 seat_powerup(Model const& model) const
    {
        if(!model.origin_object)
            return 0.f;
        auto unit = model.origin_object->template data<blam::scn::unit>(m_magic);
        if(!unit.has_value())
            return 0.f;
        auto seats = unit.value()[0].powered_seats.data(m_magic);
        return seats.has_value() && !seats.value().empty() ? seats.value()[0].driver_powerup_time : 0.f;
    }

    /* How far its origin sits above the ground its lowest mass point
     * touches */
    static f32 resting_height(MassPoints const& body)
    {
        f32 lowest = 0.f;
        for(auto const& point : body.points)
            lowest = std::min(lowest, point.position.z - point.radius);
        return -lowest;
    }

    /* Toward the target speed, as fast as the tag accelerates or brakes,
     * never past the top speed either way */
    static f32 seek(f32 speed, f32 target, f32 top, f32 back, f32 accel, f32 brake)
    {
        if(speed < target)
        {
            speed = speed < -brake ? speed + brake : speed >= 0.f ? speed + accel : (speed / brake + 1.f) * accel;
            return std::min({speed, target, top});
        }
        if(speed > target)
        {
            speed = speed > brake ? speed - brake : speed <= 0.f ? speed - accel : (speed / brake - 1.f) * accel;
            return std::max({speed, target, -back});
        }
        return speed;
    }

    /* Each body axis's share of air friction: point masses drag every way
     * alike, the others scale along and across their own axis */
    static Vecf3 air_drag(MassPoints const& body)
    {
        Matf3 sum(0.f);
        f32   mass = 0.f;
        for(auto const& point : body.points)
        {
            using friction_t = MassPoints::point_t::friction_t;
            Matf3 scale(1.f);
            if(point.friction != friction_t::point)
            {
                Vecf3 axis = point.friction == friction_t::forward ? point.forward
                             : point.friction == friction_t::up   ? point.up
                                                                  : glm::cross(point.up, point.forward);
                axis              = glm::normalize(axis);
                Matf3 const along = glm::outerProduct(axis, axis);
                scale = along * point.parallel + (Matf3(1.f) - along) * point.perpendicular;
            }
            sum += scale * point.mass;
            mass += point.mass;
        }
        return mass > 0.f ? Vecf3{sum[0][0], sum[1][1], sum[2][2]} / mass : Vecf3{1.f};
    }

    /* Recordings step a tick at a time; flying ones are drawn between their
     * last two poses, so they glide at any frame rate */
    void draw_recordings(Proxy& p)
    {
        f32 const alpha = p.template subsystem<TickClock>().alpha();
        for(auto& r : m_recordings)
            if(auto* model = r.from ? p.template get<Model>(r.entity) : nullptr)
            {
                model->transform =
                    glm::translate(Matf4(1), glm::mix(r.from->first, model->position, alpha)) *
                    glm::mat4_cast(glm::slerp(r.from->second, model->rotation, alpha));
                r.moved = r.drawn ? model->transform * glm::inverse(*r.drawn) : Matf4(1.f);
                r.drawn = model->transform;
            }
    }

    /* A unit on foot covers the ground its move clips do */
    Vecf2 walk_speeds(Proxy& p, u64 id)
    {
        using Slot        = blam::antr::unit_weapon::animation_idx_t;
        auto const* anim  = p.template get<AnimationPlayback>(id);
        auto const* graph = anim ? anim->graph : nullptr;
        if(!graph)
            return Vecf2(default_speed);
        /* It strides as it holds its weapon */
        auto const* equip  = p.template get<BipedEquipment>(id);
        auto const* gun    = equip ? equip->held(p.template subsystem<BlamFiles<halo_version>>().load_generation) : nullptr;
        std::string weapon = gun ? std::string(gun->weapon->label.str()) : std::string("unarmed");
        auto [it, fresh]   = m_walk_speeds.try_emplace(std::tuple{graph, anim->stance, weapon});
        if(fresh)
        {
            f32 front = move_speed(*graph, Slot::move_front, m_magic, anim->stance, weapon);
            f32 side  = move_speed(*graph, Slot::move_left, m_magic, anim->stance, weapon);
            if(front <= 0.f)
                front = move_speed(*graph, Slot::move_front, m_magic, "stand", weapon);
            if(side <= 0.f)
                side = move_speed(*graph, Slot::move_left, m_magic, "stand", weapon);
            it->second      = {front > 0.f ? front : default_speed, side > 0.f ? side : default_speed};
        }
        return it->second;
    }

    /* The title's text from the scenario's cutscene title strings */
    void set_title(Proxy& p, std::string_view name)
    {
        auto const* title = named(m_scenario->cutscene.titles, name);
        auto        list  = m_tags.find(m_scenario->ui_text.cutscene_titles);
        if(!title || !m_scenario->ui_text.cutscene_titles.valid() || list == m_tags.end())
            return log(fmt::format("cinematic_set_title: no title {}", name));
        auto strings = (*list).template data<blam::ui::unicode_string_list>(m_magic);
        if(!strings.has_value())
            return;
        auto entries     = strings.value()->data.data(m_magic);
        i32 const string = static_cast<i32>(title->string_index);
        if(!entries.has_value() || string < 0 || static_cast<size_t>(string) >= entries.value().size())
            return;
        auto text = entries.value()[string].str(m_magic);
        if(text.has_error())
            return;
        auto const& c = title->text_color;
        p.template subsystem<CinematicState>().title = CinematicState::title_t{
            .text     = std::u16string(text.value()),
            .bounds   = Vecf4(title->text_bounds),
            .align    = title->justification == blam::scn::cutscene_title::center ? .5f
                        : title->justification == blam::scn::cutscene_title::right ? 1.f
                                                                                   : 0.f,
            .color    = (c.r | c.g | c.b) ? Vecf4(c.r, c.g, c.b, 255.f) / 255.f : Vecf4(1.f),
            /* Some tags leave a time at -FLT_MAX */
            .fade_in  = std::max(title->fade_time, 0.f) / tick_rate,
            .hold     = std::max(title->up_time, 0.f) / tick_rate,
            .fade_out = std::max(title->fade_out_time, 0.f) / tick_rate,
        };
    }

    template<typename Fn>
    void for_local_seats(Proxy& p, Fn&& fn)
    {
        for(auto player : p.template select<PlayerInfo>())
            if(!player.template get<PlayerInfo>().is_remote())
                fn(player.template get<PlayerInfo>().seat_idx);
    }

    /* A view along yaw and pitch, rolled about its line of sight, built as
     * the player camera's rotation is */
    static Quatf camera_look(f32 yaw, f32 pitch, f32 roll)
    {
        return glm::normalize(
            glm::angleAxis(roll, Vecf3{0.f, 0.f, -1.f}) *
            glm::angleAxis(pitch, Vecf3{-1.f, 0.f, 0.f}) *
            glm::angleAxis(glm::pi<f32>() - yaw, Vecf3{0.f, 1.f, 0.f}));
    }

    /* Halo's is across a 4:3 screen, the camera's is up it */
    static f32 vertical_fov(f32 across)
    {
        return glm::degrees(2.f * std::atan(std::tan(glm::radians(across) / 2.f) * .75f));
    }

    /* A camera point's field of view of 0 is the default */
    static constexpr f32 default_camera_fov = 70.f;

    /* To a cutscene camera point over `ticks`, in an object's space if
     * given */
    void camera_set(Proxy& p, std::string_view point_name, f32 ticks, u64 relative_to)
    {
        auto const* point = named(m_scenario->cutscene.camera_points, point_name);
        if(!point)
            return log(fmt::format("camera_set: no camera point {}", point_name));
        Vecf3 const position = point->position;
        /* Turned by the yaw, then about the world's y and x in that order */
        Matf3 const turned = Matf3(
            glm::mat4_cast(glm::angleAxis(point->rotation.z, Vecf3{1.f, 0.f, 0.f}) *
                           glm::angleAxis(-point->rotation.y, Vecf3{0.f, 1.f, 0.f}) *
                           glm::angleAxis(point->rotation.x, Vecf3{0.f, 0.f, 1.f})));
        Quatf const rotation = camera_look(
            std::atan2(turned[0].y, turned[0].x),
            std::asin(std::clamp(turned[0].z, -1.f, 1.f)),
            -std::atan2(turned[1].z, turned[2].z));
        for_local_seats(p, [&](u32 seat) {
            GameEvent             ev{.type = GameEvent::PlayerCameraLerp};
            PlayerCameraLerpEvent lerp{
                .seat_idx    = seat,
                .position    = position,
                .rotation    = rotation,
                .duration    = std::chrono::milliseconds(static_cast<libc_types::i64>(ticks * 1000.f / tick_rate)),
                .cinematic   = true,
                .fov         = vertical_fov(point->fov > 0.f ? glm::degrees(point->fov) : default_camera_fov),
                .relative_to = relative_to,
            };
            p.template subsystem<GameEventBus>().inject(ev, &lerp);
        });
    }

    /* The cutscene camera through a unit's eyes, looking where its
     * recording has it look */
    void look_first_person(Proxy& p)
    {
        p.template subsystem<CinematicState>().first_person = m_first_person;
        auto const* model = m_first_person ? p.template get<Model>(m_first_person) : nullptr;
        if(!model)
            return;
        Vecf2 facing{std::atan2(model->transform[0].y, model->transform[0].x), 0.f};
        for(auto const& r : m_recordings)
            if(r.entity == m_first_person)
                facing = {r.play.state().facing().yaw_radians(), r.play.state().facing().pitch_radians()};
        Vecf3 const eye = Vecf3(model->transform * Vecf4(0.f, 0.f, eye_height, 1.f));
        for_local_seats(p, [&](u32 seat) {
            GameEvent             ev{.type = GameEvent::PlayerCameraLerp};
            PlayerCameraLerpEvent lerp{
                .seat_idx  = seat,
                .position  = eye,
                .rotation  = camera_look(facing.x, facing.y, 0.f),
                .duration  = std::chrono::milliseconds(0),
                .cinematic = true,
                .fov       = vertical_fov(first_person_fov),
            };
            p.template subsystem<GameEventBus>().inject(ev, &lerp);
        });
    }

    /* Ticks left of the cutscene camera's move */
    /* Ticks left of the last camera_set: by the script's clock, as the
     * lerps run on frame time and scripts sleeping on this must not */
    f32 camera_time(Proxy&) const
    {
        return static_cast<f32>(std::max<libc_types::i64>(m_camera_end - m_vm.now(), 0));
    }

    /* `encounter` or `encounter/squad`: each squad's actors at its own
     * starting locations */
    /* The encounter a path names, and its index */
    std::pair<blam::scn::ai::encounter const*, i16> encounter_named(std::string_view name) const
    {
        if(auto list = m_scenario->ai.encounters.data(m_magic); list.has_value())
            for(size_t i = 0; i < list.value().size(); i++)
                if(lowered(list.value()[i].name.str()) == lowered(name))
                    return {&list.value()[i], static_cast<i16>(i)};
        return {nullptr, -1};
    }

    /* Encounters not flagged otherwise are there from the start */
    void place_initial(Proxy& p)
    {
        if(std::exchange(m_placed_initial, true))
            return;
        using flags_t = blam::scn::ai::encounter::flags_t;
        if(auto list = m_scenario->ai.encounters.data(m_magic); list.has_value())
            for(auto const& encounter : list.value())
                if(!(encounter.flags & flags_t::not_initially_created))
                    ai_place(p, std::string(encounter.name.str()), true);
    }

    /* A respawning encounter's squads are kept at strength: each one short
     * gets an actor back at one of its starts after the respawn delay */
    void respawn_encounters(Proxy& p)
    {
        using flags_t = blam::scn::ai::encounter::flags_t;
        auto list     = m_scenario->ai.encounters.data(m_magic);
        if(!list.has_value())
            return;
        for(size_t ei = 0; ei < list.value().size(); ei++)
        {
            auto const& encounter = list.value()[ei];
            auto        squads    = encounter.squads.data(m_magic);
            if(!(encounter.flags & flags_t::respawn_enabled) || !squads.has_value())
                continue;
            auto const name = lowered(encounter.name.str());
            for(size_t si = 0; si < squads.value().size(); si++)
            {
                auto const& squad  = squads.value()[si];
                auto        starts = squad.start_locations.data(m_magic);
                if(!starts.has_value() || starts.value().empty())
                    continue;
                size_t const want = std::min<size_t>(std::max<u32>(squad.normal_diff_count, 1), starts.value().size()) *
                                    flood_count(p, encounter, squad);
                auto const   path = fmt::format("{}/{}", name, lowered(squad.name.str()));
                auto const   key  = std::pair{ei, si};
                if(ai_living(p, path) >= want)
                {
                    m_respawn_in.erase(key);
                    continue;
                }
                auto [it, fresh] = m_respawn_in.try_emplace(key, 0.f);
                if(fresh)
                    it->second = std::uniform_real_distribution<f32>(
                        encounter.respawn_delay.x, std::max(encounter.respawn_delay.x, encounter.respawn_delay.y))(m_spawn_random);
                if((it->second -= 1.f / tick_rate) > 0.f)
                    continue;
                m_respawn_in.erase(it);
                place_actor(p, name, encounter, static_cast<i16>(ei), si,
                            starts.value()[m_spawn_random() % starts.value().size()]);
            }
        }
    }

    /* `initial`: created with the map, where a squad of none places none */
    void ai_place(Proxy& p, std::string const& path, bool initial = false)
    {
        auto const slash = path.find('/');
        auto const name  = std::string_view(path).substr(0, slash);
        auto const which = slash == std::string::npos
                               ? std::string_view{}
                               : std::string_view(path).substr(slash + 1);
        auto const [encounter, encounter_idx] = encounter_named(name);
        if(!encounter)
            return log(fmt::format("ai_place: no encounter {}", path));
        log(fmt::format("ai_place: {}", path));
        auto squads = encounter->squads.data(m_magic);
        if(!squads.has_value())
            return;
        /* A squad by name, else the squads of a platoon by its name */
        bool const by_squad = which.empty() || std::any_of(squads.value().begin(), squads.value().end(), [&](auto const& s) {
            return lowered(s.name.str()) == lowered(which);
        });
        for(size_t si = 0; si < squads.value().size(); si++)
        {
            auto const& squad = squads.value()[si];
            if(!which.empty() && (by_squad ? lowered(squad.name.str()) != lowered(which)
                                           : platoon_name(*encounter, squad) != lowered(which)))
                continue;
            auto starts = squad.start_locations.data(m_magic);
            if(!starts.has_value() || starts.value().empty())
                continue;
            u32 const count = initial ? squad.normal_diff_count : std::max<u32>(squad.normal_diff_count, 1);
            u32 const size  = static_cast<u32>(starts.value().size());
            /* More than it has starts for gather round those */
            for(u32 i = 0; i < std::min(count, size) * flood_count(p, *encounter, squad); i++)
                place_actor(p, name, *encounter, encounter_idx, si, beside(p, starts.value()[i % size], i / size), i == 0);
        }
    }

    /* How many come for each the squad asks for */
    u32 flood_count(Proxy& p, blam::scn::ai::encounter const& encounter, blam::scn::ai::squad const& squad) const
    {
        using team_t = blam::scn::unit::team_t;
        auto team    = static_cast<team_t>(encounter.team_index);
        /* An encounter of no team has its units' own */
        auto const starts = squad.start_locations.data(m_magic);
        if(auto palette = m_scenario->ai.actor_palette.data(m_magic); team == team_t::none && palette.has_value())
        {
            i16 const type = squad.actor_type >= 0                                ? squad.actor_type
                             : starts.has_value() && !starts.value().empty() ? starts.value()[0].actor_type
                                                                             : i16{-1};
            auto const* unit = type >= 0 && static_cast<size_t>(type) < palette.value().size()
                                   ? unit_of(palette.value()[type])
                                   : nullptr;
            auto const tag = unit ? m_tags.find(unit->tag_id) : m_tags.end();
            if(tag != m_tags.end())
                if(auto data = (*tag).template data<blam::scn::unit>(m_magic); data.has_value())
                    team = data.value()[0].default_team;
        }
        if(team != team_t::flood)
            return 1;
        return static_cast<u32>(std::clamp(p.template subsystem<GameState>().flood_count, 1, 50));
    }

    /* The starting location, or the nth place around it with clear ground */
    static blam::scn::ai::squad_location beside(Proxy& p, blam::scn::ai::squad_location const& start, u32 n)
    {
        auto out = start;
        if(n == 0)
            return out;
        f32 const   turn = static_cast<f32>(n) * 2.4f;
        Vecf3 const lift{0.f, 0.f, .5f};
        Vecf3       at    = start.position + Vecf3{std::cos(turn), std::sin(turn), 0.f} * (.6f * std::sqrt(static_cast<f32>(n)));
        auto const  trace = [&p](Vecf3 const& from, Vecf3 const& to) {
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{.from = from, .to = to, .structure_only = true};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            return ray;
        };
        /* Short of a wall in the way */
        if(auto const wall = trace(start.position + lift, at + lift); wall.hit)
            at = glm::mix(start.position, at, wall.fraction * .8f);
        if(auto const ground = trace(at + lift, at - lift * 2.f); ground.hit)
            out.position = ground.point;
        return out;
    }

    /* One more actor of a squad, or of any of the encounter's squads, at
     * one of its starting locations: the Flood pouring out of vents */
    void ai_spawn_actor(Proxy& p, std::string const& path)
    {
        auto const slash = path.find('/');
        auto const name  = std::string_view(path).substr(0, slash);
        auto const which = slash == std::string::npos
                               ? std::string_view{}
                               : std::string_view(path).substr(slash + 1);
        auto const [encounter, encounter_idx] = encounter_named(name);
        auto squads = encounter ? encounter->squads.data(m_magic) : decltype(encounter->squads.data(m_magic)){};
        if(!encounter || !squads.has_value())
            return log(fmt::format("ai_spawn_actor: no encounter {}", path));
        std::vector<size_t> fits;
        for(size_t si = 0; si < squads.value().size(); si++)
            if(auto starts = squads.value()[si].start_locations.data(m_magic);
               starts.has_value() && !starts.value().empty() &&
               (which.empty() || lowered(squads.value()[si].name.str()) == lowered(which) ||
                platoon_name(*encounter, squads.value()[si]) == lowered(which)))
                fits.push_back(si);
        if(fits.empty())
            return log(fmt::format("ai_spawn_actor: no squad {}", path));
        size_t const si     = fits[m_spawn_random() % fits.size()];
        auto         starts = squads.value()[si].start_locations.data(m_magic);
        auto const&  start  = starts.value()[m_spawn_random() % starts.value().size()];
        for(u32 i = 0; i < flood_count(p, *encounter, squads.value()[si]); i++)
            place_actor(p, name, *encounter, encounter_idx, si, beside(p, start, i));
    }

    /* An actor of the squad at a starting location, its names, its slot,
     * and once it is there its state's stance and the location's list */
    /* The permutation number of the sergeant who leads a squad, 0 for none */
    u16 leader_permutation(blam::scn::ai::squad const& squad)
    {
        using leader_t = blam::scn::ai::squad::unique_leader_t;
        switch(squad.unique_leader)
        {
        case leader_t::sgt_johnson:
            return 100;
        case leader_t::sgt_lehto:
            return 101;
        case leader_t::random:
            return static_cast<u16>(100 + m_spawn_random() % 2);
        default:
            return 0;
        }
    }

    void place_actor(
        Proxy&                              p,
        std::string_view                    name,
        blam::scn::ai::encounter const&     encounter,
        i16                                 encounter_idx,
        size_t                              si,
        blam::scn::ai::squad_location const& start,
        bool                                leader = false)
    {
        auto squads  = encounter.squads.data(m_magic);
        auto palette = m_scenario->ai.actor_palette.data(m_magic);
        auto lists   = m_scenario->ai.command_lists.data(m_magic);
        if(!squads.has_value() || !palette.has_value())
            return;
        auto const& squad = squads.value()[si];
        /* A location's own actor type beats the squad's */
        i16 const type = start.actor_type >= 0 ? start.actor_type : squad.actor_type;
        if(type < 0 || static_cast<size_t>(type) >= palette.value().size())
            return;
        /* Some come as their variant's major: red, gold or cloaked */
        blam::tagref_t const& placed  = palette.value()[type];
        blam::tagref_t const  variant = major_of(p, placed, squad.major_upgrade).value_or(placed);
        auto const* unit = unit_of(variant);
        if(!unit)
            return;
        u32 const        net_id = script_net_id_base | m_next_actor++;
        GameEvent        ev{.type = GameEvent::SpawnObject};
        SpawnObjectEvent spawn{
            .object        = *unit,
            .position      = start.position,
            .rotation      = glm::angleAxis(start.facing, Vecf3{0.f, 0.f, 1.f}),
            .net_id        = net_id,
            .server_owned  = true,
            .held          = weapon_of(variant),
            .change_colors = colors_of(variant),
            .camouflaged   = camouflaged(variant),
            .permutation   = leader ? leader_permutation(squad) : u16{0},
        };
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
        m_spawning.insert(net_id);
        using state_t     = blam::scn::ai::state_t;
        auto const  state = start.initial_state != state_t::none ? start.initial_state : squad.initial_state;
        m_actor_slots[net_id] = {
            .encounter  = encounter_idx,
            .squad      = static_cast<i16>(si),
            .variant    = type,
            .team       = static_cast<u16>(encounter.team_index),
            .post       = start.position,
            .idle_state = static_cast<i16>(state),
            .actv       = variant.tag_id == placed.tag_id ? 0u : variant.tag_id.value()};
        /* The encounter, its squad and its platoon name it */
        m_actors[lowered(name)].push_back(net_id);
        m_actors[fmt::format("{}/{}", lowered(name), lowered(squad.name.str()))].push_back(net_id);
        if(auto toon = platoon_name(encounter, squad); !toon.empty())
            m_actors[fmt::format("{}/{}", lowered(name), toon)].push_back(net_id);
        auto const* list = lists.has_value() && start.command_list >= 0 &&
                                   static_cast<size_t>(start.command_list) < lists.value().size()
                               ? &lists.value()[static_cast<size_t>(start.command_list)]
                               : nullptr;
        m_deferred.push_back({net_id, [this, state, list](Proxy& p, u64 id) {
                                  if(auto* anim = p.template get<AnimationPlayback>(id))
                                      anim->stance = stance_of(state);
                                  if(list)
                                      start_commands(p, id, *list);
                              }});
    }

    /* The unit (stance) an actor animates from in a state */
    static char const* stance_of(blam::scn::ai::state_t state)
    {
        using state_t = blam::scn::ai::state_t;
        switch(state)
        {
        case state_t::sleeping:
            return "asleep";
        case state_t::alert:
            return "alert";
        case state_t::fleeing:
            return "flee";
        default:
            return "stand";
        }
    }

    /* One spawned elsewhere joins as ai_place's do, by the names of `like` */
    void recruit_spawned(EnlistActorEvent const& recruit)
    {
        i16 variant = -1;
        if(auto palette = m_scenario->ai.actor_palette.data(m_magic); palette.has_value())
            for(size_t i = 0; i < palette.value().size() && variant < 0; i++)
                if(palette.value()[i].tag_id == recruit.variant.tag_id)
                    variant = static_cast<i16>(i);
        m_actor_slots[recruit.net_id] = {
            .encounter = recruit.encounter,
            .squad     = recruit.squad,
            .variant   = variant,
            .team      = recruit.team,
            .post      = recruit.post,
            /* One the scenario has no use for, or outside any encounter */
            .actv      = variant < 0 || recruit.encounter < 0 ? recruit.variant.tag_id.value() : 0u};
        m_spawning.insert(recruit.net_id);
        for(auto& [_, ids] : m_actors)
            if(std::find(ids.begin(), ids.end(), recruit.like) != ids.end())
                ids.push_back(recruit.net_id);
    }

    /* A placed unit is told its squad once it exists, and fights by it */
    void enlist(Proxy& p, u64 id, u32 net_id)
    {
        auto slot = m_actor_slots.find(net_id);
        if(slot == m_actor_slots.end())
            return;
        if(auto* actor = p.template get<Actor>(id))
        {
            using team_t = blam::scn::unit::team_t;
            actor->encounter = slot->second.encounter;
            actor->squad     = slot->second.squad;
            actor->variant   = slot->second.variant;
            actor->idle_state = slot->second.idle_state;
            actor->post      = slot->second.post;
            actor->team      = slot->second.team;
            actor->actv      = slot->second.actv;
            /* The encounter's default is the unit tag's own team */
            if(actor->team == 0)
                if(auto const* model = p.template get<Model>(id); model && model->origin_object)
                    if(auto unit = model->origin_object->template data<blam::scn::unit>(m_magic);
                       unit.has_value())
                        actor->team = static_cast<u16>(unit.value()[0].default_team);
        }
        /* A built-in gunner takes its seat */
        if(auto const& s = slot->second; s.vehicle != 0)
            if(auto const* model = p.template get<Model>(s.vehicle); model && model->origin_object && model->tag)
                if(auto u = model->origin_object->template data<blam::scn::unit>(m_magic); u.has_value())
                    if(auto seats = u.value()[0].seats.data(m_magic);
                       seats.has_value() && s.seat >= 0 && static_cast<size_t>(s.seat) < seats.value().size())
                        sit(p, id, s.vehicle, *model, seats.value()[s.seat], s.seat);
        m_actor_slots.erase(slot);
    }

    blam::tagref_t const* unit_of(blam::tagref_t const& variant_ref) const
    {
        auto tag = m_tags.find(variant_ref.tag_id);
        if(tag == m_tags.end())
            return nullptr;
        auto variant = (*tag).template data<blam::scn::actor_variant>(m_magic);
        if(!variant.has_value() || !variant.value()->unit.valid())
            return nullptr;
        return &static_cast<blam::tagref_t const&>(variant.value()->unit);
    }

    /* Born unseen: the variant's active camouflage flag */
    bool camouflaged(blam::tagref_t const& variant_ref) const
    {
        using flags_t = blam::scn::actor_variant::flags_t;
        auto tag = m_tags.find(variant_ref.tag_id);
        if(tag == m_tags.end())
            return false;
        auto variant = (*tag).template data<blam::scn::actor_variant>(m_magic);
        return variant.has_value() &&
               (variant.value()->flags & (flags_t::active_camouflage | flags_t::super_active_camouflage)) != flags_t::none;
    }

    /* The variant's major, if the squad's upgrade and the difficulty's
     * chance make this one of them */
    std::optional<blam::tagref_t> major_of(
        Proxy& p, blam::tagref_t const& variant_ref, blam::scn::ai::squad::major_upgrade_t upgrade)
    {
        using upgrade_t = blam::scn::ai::squad::major_upgrade_t;
        auto tag = m_tags.find(variant_ref.tag_id);
        if(tag == m_tags.end() || upgrade == upgrade_t::none)
            return std::nullopt;
        auto variant = (*tag).template data<blam::scn::actor_variant>(m_magic);
        if(!variant.has_value() || !variant.value()->major_variant.valid())
            return std::nullopt;
        auto const* block = difficulty_block(p.template subsystem<BlamFiles<halo_version>>());
        u16 const   level = p.template subsystem<GameState>().difficulty;
        f32 const   odds  = upgrade == upgrade_t::all  ? 1.f
                            : upgrade == upgrade_t::few  ? difficulty_scale(block, &blam::globals::difficulty::major_upgrade_few, level)
                            : upgrade == upgrade_t::many ? difficulty_scale(block, &blam::globals::difficulty::major_upgrade_many, level)
                                                         : difficulty_scale(block, &blam::globals::difficulty::major_upgrade_normal, level);
        if(std::uniform_real_distribution<f32>(0.f, 1.f)(m_spawn_random) >= odds)
            return std::nullopt;
        return static_cast<blam::tagref_t const&>(variant.value()->major_variant);
    }

    /* The variant's change colours, each somewhere between its bounds: a
     * major's red, a commander's gold */
    std::array<u32, 4> colors_of(blam::tagref_t const& variant_ref)
    {
        std::array<u32, 4> out{};
        auto tag = m_tags.find(variant_ref.tag_id);
        if(tag == m_tags.end())
            return out;
        auto variant = (*tag).template data<blam::scn::actor_variant>(m_magic);
        if(!variant.has_value())
            return out;
        std::uniform_real_distribution<f32> roll(0.f, 1.f);
        if(auto colors = variant.value()->change_colors.data(m_magic); colors.has_value())
            for(size_t i = 0; i < out.size() && i < colors.value().size(); i++)
                out[i] = pack_color(
                    glm::mix(colors.value()[i].lower_bound, colors.value()[i].upper_bound, roll(m_spawn_random)));
        /* What it leaves out comes from the unit's own: a permutation by
         * weight, somewhere between its bounds (a jackal's shield) */
        auto const* unit_ref = unit_of(variant_ref);
        auto        unit_tag = unit_ref ? m_tags.find(unit_ref->tag_id) : m_tags.end();
        if(unit_tag == m_tags.end())
            return out;
        auto unit = (*unit_tag).template data<blam::scn::unit>(m_magic);
        if(!unit.has_value())
            return out;
        auto own = unit.value()[0].change_colors.data(m_magic);
        if(!own.has_value())
            return out;
        for(size_t i = 0; i < out.size() && i < own.value().size(); i++)
        {
            if(out[i] != 0)
                continue;
            auto const& color = own.value()[i];
            Vecf3       lower = color.lower_bound, upper = color.upper_bound;
            if(auto perms = color.permutations.data(m_magic); perms.has_value() && !perms.value().empty())
            {
                f32 total = 0.f;
                for(auto const& perm : perms.value())
                    total += std::max(perm.weight, 0.f);
                f32  pick   = roll(m_spawn_random) * total;
                auto chosen = &perms.value().back();
                for(auto const& perm : perms.value())
                    if((pick -= std::max(perm.weight, 0.f)) < 0.f)
                    {
                        chosen = &perm;
                        break;
                    }
                lower = chosen->lower_bound;
                upper = chosen->upper_bound;
            }
            out[i] = pack_color(glm::mix(lower, upper, roll(m_spawn_random)));
        }
        return out;
    }

    /* What the variant fights with, if anything */
    blam::tagref_t weapon_of(blam::tagref_t const& variant_ref) const
    {
        auto tag = m_tags.find(variant_ref.tag_id);
        if(tag == m_tags.end())
            return {};
        auto variant = (*tag).template data<blam::scn::actor_variant>(m_magic);
        if(!variant.has_value() || !variant.value()->weapon.valid())
            return {};
        return variant.value()->weapon;
    }

    /* The lowered name of a squad's platoon, empty without one */
    std::string platoon_name(blam::scn::ai::encounter const& encounter, blam::scn::ai::squad const& squad) const
    {
        auto platoons = encounter.platoons.data(m_magic);
        if(!platoons.has_value() || squad.platoon >= platoons.value().size())
            return {};
        return lowered(platoons.value()[squad.platoon].name.str());
    }

    std::vector<u32> ai_spawning(std::string_view path) const
    {
        std::vector<u32> out;
        if(auto it = m_actors.find(lowered(path)); it != m_actors.end())
            for(u32 net_id : it->second)
                if(m_spawning.contains(net_id))
                    out.push_back(net_id);
        return out;
    }

    /* Those of them still alive; their bodies stay on as objects */
    static constexpr f32 seen_recently = 2.f; /* seconds */

    /* Placed this tick counts too: the scripts read it the line after */
    size_t ai_living(Proxy& p, std::string_view path) const
    {
        auto const units = ai_actors(p, path);
        return ai_spawning(path).size() +
               static_cast<size_t>(std::count_if(units.begin(), units.end(), [&p](u64 id) {
                   auto const* status = p.template get<BipedStatus>(id);
                   return !status || !status->dead;
               }));
    }

    std::vector<u64> ai_actors(Proxy& p, std::string_view path) const
    {
        std::vector<u64> out;
        auto             it = m_actors.find(lowered(path));
        if(it == m_actors.end())
        {
            return out;
        }
        for(u32 net_id : it->second)
            if(u64 const id = live_entity(p, net_id))
                out.push_back(id);
        return out;
    }

    void log(std::string const& line)
    {
        cDebug("script: {}", line);
        if(m_log.size() >= max_log_lines)
            m_log.erase(m_log.begin());
        m_log.push_back(line);
    }

#if defined(FEATURE_ENABLE_ImGui)
    void render_tabs()
    {
        if(!ImGui::BeginTabBar("scripting"))
            return;
        if(ImGui::BeginTabItem("Console"))
        {
            if(ImGui::Button(m_running ? "Pause" : "Run"))
                m_running = !m_running;
            ImGui::SameLine();
            if(ImGui::Button("Stop all"))
                m_stop_all = true;
            ImGui::BeginChild("conlog");
            for(auto const& line : m_log)
                ImGui::TextDisabled("%s", line.c_str());
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if(ImGui::BeginTabItem("Threads"))
        {
            auto const& threads = m_vm.threads();
            for(size_t i = 0; i < threads.size(); i++)
            {
                auto const& thread = threads[i];
                ImGui::PushID(static_cast<int>(i));
                if(thread.status == script_vm::status_t::dormant)
                {
                    if(ImGui::SmallButton("Wake"))
                        m_vm.wake(i);
                } else if(thread.status != script_vm::status_t::finished)
                {
                    if(ImGui::SmallButton("Stop"))
                        m_vm.stop(i);
                } else
                    ImGui::TextDisabled("    ");
                ImGui::SameLine();
                ImGui::Text(
                    "%-32s %-10s %-9s",
                    thread.script->name.str().data(),
                    blam::hsc::to_string(thread.script->schedule).data(),
                    magic_enum::enum_name(thread.status).data());
                ImGui::PopID();
            }
            ImGui::EndTabItem();
        }
        if(ImGui::BeginTabItem("HaloScript"))
        {
            auto lines = blam::hsc::to_halo_script(*m_scenario, m_magic);
            for(auto const& line :
                stl_types::str::split::spliterator<char>(lines, '\n'))
                ImGui::Text("%.*s", static_cast<int>(line.size()), line.data());
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
#endif

    static constexpr f32 tick_rate = 30.f;
    /* Recordings on something without a drive of its own */
    static constexpr f32 default_speed        = 2.f;  /* wu/s */
    static constexpr f32 default_acceleration = 4.f; /* wu/s^2 */
    /* Human planes: hover lift with crouch, at rest and with jump, its
     * rate, the lift scales, how hard the drive closes on the speed, and
     * the torque toward the facing */
    static constexpr f32 hover_low    = .25f;
    static constexpr f32 hover_cruise = .75f;
    static constexpr f32 hover_high   = 1.f;
    static constexpr f32 hover_rate   = .05f; /* per tick */
    static constexpr f32 hover_lift   = 1.3f;
    static constexpr f32 speed_lift   = 1.05f;
    static constexpr f32 drive_rate   = .05f;
    static constexpr f32 turn_ticks   = 30.f;
    static constexpr f32 torque_scale = .05f;
    static constexpr f32 drive_radius = 4.f; /* wu, a driver is at its point within */
    static constexpr f32 ground_probe = 2.f; /* wu, either way of the origin */
    /* Measured off the Xbox's a30 intro, by the ground behind the pod */
    static constexpr f32 pod_thrust = .017f; /* wu/tick^2 */
    static constexpr f32 pod_weight = .5f;   /* Of its gravity, the rest is held up */
    static constexpr f32 hull_reach   = 2.f; /* wu, from the origin to its side */
    static constexpr f32 wall_slope   = .7f; /* A face as steep or steeper, by its normal's z */
    static constexpr u32 max_rider_passes = 8;
    static constexpr f32 rider_skip       = .01f; /* wu past a rider to look again */
    static constexpr f32 halo_gravity = .0035651792f; /* wu/tick^2 */
    /* Where a body is tested against volumes, above its feet */
    static constexpr f32 body_middle = .3f;
    static constexpr f32 eye_height  = .6f;
    static constexpr f32 first_person_fov = 70.f;
    /* Off the body a gaze reaches without turning it, radians */
    static constexpr f32 look_reach = 1.5708f;
    /* Ticks a gaze renewed every tick outlasts its last renewal */
    static constexpr f32 gaze_ticks = 3.f;
    /* How long a conversation's listeners keep looking, seconds */
    static constexpr f32 conversation_gaze = 4.f;
    /* How far a look test wants the view turned, radians */
    static constexpr f32 look_test = .25f;

    blam::map_container<Ver> const* m_map{nullptr};
    blam::tag_index_view<Ver>       m_tags{};
    blam::map_ptr                   m_magic{};
    blam::scn::scenario<Ver> const* m_scenario{nullptr};
    blam::string_segment_ref        m_strings{};

    vm_t                                    m_vm;
    std::map<std::string, placement_t>      m_named;
    std::map<std::string, std::vector<u32>> m_actors;
    u32                                     m_next_actor{1};
    u64                                     m_next_impulse{1};
    std::map<u32, u64>                      m_impulse_ids; /*!< The last playing of each impulse */
    std::vector<recording_t>                m_recordings;
    std::vector<rider_t>                    m_riders;
    std::map<std::pair<blam::tag_t const*, i16>, std::optional<Matf4>> m_seat_markers;
    std::vector<attached_t>                 m_attached;
    std::set<u32>                           m_spawning;
    std::vector<std::pair<u32, std::function<void(Proxy&, u64)>>> m_deferred;
    std::set<u64>                           m_hovering;
    u64                                     m_first_person{0};
    std::string                             m_camera_point;      /*!< The last camera_set's point */
    u64                                     m_camera_relative{0}; /*!< And what it was relative to */
    u32                                     m_camera_gen{0}; /*!< Bumped as the camera is set */
    libc_types::i64                         m_camera_end{0}; /*!< Tick the last camera_set arrives */
    std::map<u64, custom_t>                 m_custom;
    std::map<u64, commands_t>               m_commands;
    std::map<blam::scn::ai::conversation const*, conversation_t> m_conversations;
    static constexpr f32 offer_radius = 6.f; /* wu from a stopped vehicle allies climb in from */
    static constexpr f32 offer_speed  = 1.f; /* wu/s a vehicle counts as stopped below */
    u32                  m_offer_ticks{0};
    static constexpr libc_types::i64 player_claim_ticks = 60;
    std::map<std::pair<u64, std::string>, libc_types::i64> m_player_claims; /* vehicle, seat: tick asked */
    /* Riders who left their seat to a player, and stay out of it a while */
    struct gave_up_t
    {
        u64             vehicle{0};
        std::string     seat;
        libc_types::i64 until{0};
    };
    static constexpr libc_types::i64 gave_up_ticks = 300;
    static constexpr libc_types::i64 gave_up_hold  = 90; /* past player_claim_ticks */
    static constexpr f32             exit_lift     = .1f; /* wu above the seat's entry point */
    static constexpr f32             exit_aside    = .8f; /* wu from there, when a player stands on it */
    static constexpr f32             exit_clear    = .5f; /* wu between it and a player */
    std::map<u64, gave_up_t>         m_gave_up;
    std::minstd_rand              m_spawn_random{4321};
    libc_types::u32 m_random_seen{0}; /*!< GameRandom generation it was seeded for */
    libc_types::u32 m_vm_random_seen{0};
    struct scaling_t
    {
        f32 from{1.f};
        f32 to{1.f};
        i32 ticks{0};
        i32 at{0};
    };
    std::map<u64, scaling_t> m_scaling;
    std::set<u64>            m_suspended;
    struct enterable_t
    {
        f32 distance{0.f};
        i32 actor_type{-1}; /*!< Any, unless set */
    };
    std::map<u64, enterable_t> m_enterable; /*!< ai_vehicle_enterable_* */
    std::map<u64, std::string> m_vehicle_squads; /*!< ai_vehicle_encounter */
    std::set<u64>                           m_held; /* attached, looping their custom clip */
    u32                                     m_tick_no{0}; /*!< Of the frame's ticks, the one being run */
    std::map<u64, Vecf3>                    m_walking;
    struct speaker_t
    {
        std::vector<u8> mouth;
        libc_types::i64 from{0};
    };
    std::map<u64, speaker_t> m_speakers;
    std::set<u32>                           m_despawning;
    std::set<u32>                           m_recreate;
    std::map<u32, i32>                      m_queued_recordings; /* spawning net id: its recording's length */
    std::map<u32, i32>                      m_queued_custom;     /* spawning net id: its custom clip's frames left */
    std::map<std::tuple<blam::antr::header const*, std::string, std::string>, Vecf2> m_walk_speeds;
    /* Squads of the units ai_place is spawning, by net id */
    struct actor_slot_t
    {
        i16   encounter{-1};
        i16   squad{-1};
        i16   variant{-1};
        u16   team{0};
        Vecf3 post{};
        i16   idle_state{0};
        u32   actv{0};    /*!< Its variant's tag, outside the palette */
        u64   vehicle{0}; /*!< The vehicle it is the built-in gunner of */
        i16   seat{-1};
    };
    std::map<u32, actor_slot_t> m_actor_slots;
    std::set<u64>               m_crewed; /*!< Vehicles whose built-in gunners were made */
    bool                        m_placed_initial{false};
    std::map<std::pair<size_t, size_t>, f32> m_respawn_in; /*!< s until a squad gets an actor back */
    action_tests_t                          m_tests;
    std::map<u32, libc_types::i64>          m_impulses; /* tag, tick started */
    std::set<u32>                           m_loops;
    struct
    {
        bool open{false};    /*!< Between the skip ops */
        u32  saves{0};       /*!< Checkpoints when it opened */
        bool pressed{false}; /*!< Asked to skip */
    } m_skip;
    std::map<u32, libc_types::i64>          m_one_shots; /*!< Loops played once, by the tick each began */
    std::set<u32>                           m_unhandled;

    /* What a checkpoint keeps of the scripts: their threads and globals,
     * and what they set going */
    struct saved_t
    {
        vm_t                                    vm;
        std::map<std::string, std::vector<u32>> actors;
        u32                                     next_actor;
        std::vector<recording_t>                recordings;
        std::vector<rider_t>                    riders;
        std::vector<attached_t>                 attached;
        std::set<u64>                           hovering;
        std::map<u64, custom_t>                 custom;
        std::map<u64, speaker_t>                speakers;
        action_tests_t                          tests;
        std::map<u32, libc_types::i64>          impulses;
        std::set<u32>                           loops;
        std::vector<std::pair<u32, std::function<void(Proxy&, u64)>>> deferred;
        std::set<u32>                           spawning;
        std::map<u32, i32>                      queued;
        std::map<u32, i32>                      queued_custom;
        std::map<u32, actor_slot_t>             slots;
        std::map<u64, u32>                      nets; /*!< Entities it names, by net id */
        std::string                             objective;
        decltype(AllegianceState::pairs)        allegiances;
        decltype(AllegianceState::grudges)      grudges;
        CinematicState::timer_t                 timer;
        std::vector<GameState::nav_point_t>     nav_points;
        scene_t                                 scene;
        bool                                    skip_open{false};
        std::map<blam::scn::ai::conversation const*, conversation_t> conversations;
    };
    std::optional<saved_t> m_saved;
    bool                   m_save_now{false};
    bool                   m_restore_now{false};
    u32                    m_restore_wait{0}; /*!< Frames left to wait for respawns */
    /* How long a revert waits for the checkpoint's objects */
    static constexpr u32 restore_frames = 30;
    std::shared_ptr<GameEventBus::queue_type<WorldSaveEvent>>    m_save_queue;
    std::shared_ptr<GameEventBus::queue_type<WorldRestoreEvent>> m_restore_queue;
    std::shared_ptr<GameEventBus::queue_type<ScriptCallEvent>>   m_call_queue;
    std::vector<ScriptCallEvent>                                 m_calls;
    std::shared_ptr<GameEventBus::queue_type<EnlistActorEvent>>  m_enlist_queue;
    std::vector<EnlistActorEvent>                                m_recruits;
    std::shared_ptr<GameEventBus::queue_type<UnitExitVehicleEvent>> m_exit_queue;
    std::vector<UnitExitVehicleEvent>                            m_exits;
    Proxy*                                  m_proxy{nullptr};

    std::vector<std::string>   m_log;
    bool                       m_running{false};
    bool                       m_stop_all{false};
    std::unique_ptr<TickQueue> m_ticks;
};

void alloc_scripting(compo::EntityContainer& e)
{
    auto& cinematic = e.register_subsystem_inplace<CinematicState>();
    auto& script    = e.register_subsystem_inplace<BlamScript<halo_version>>();
    auto& gbus     = e.subsystem_cast<GameEventBus>();
    script.m_ticks = std::make_unique<TickQueue>(gbus);
    gbus.addEventFunction<MapLoadEvent>(
        0, [&e, &script, &cinematic](auto&, auto*) {
            e.subsystem_cast<GameState>().nav_points.clear();
            script.m_scenario = nullptr;
            script.m_saved.reset();
            cinematic.objective.clear();
            cinematic.hud_parts = {};
            cinematic.hud_blink = {};
            cinematic.timer     = {};
        });
    script.m_save_queue = gbus.addQueuedEventFunction<WorldSaveEvent>(
        0, [&script](GameEvent&, WorldSaveEvent*) { script.m_save_now = true; });
    script.m_restore_queue = gbus.addQueuedEventFunction<WorldRestoreEvent>(
        0, [&script](GameEvent&, WorldRestoreEvent*) { script.m_restore_now = true; });
    script.m_call_queue = gbus.addQueuedEventFunction<ScriptCallEvent>(
        0, [&script](GameEvent&, ScriptCallEvent* call) { script.m_calls.push_back(*call); });
    script.m_enlist_queue = gbus.addQueuedEventFunction<EnlistActorEvent>(
        0, [&script](GameEvent&, EnlistActorEvent* recruit) { script.m_recruits.push_back(*recruit); });
    script.m_exit_queue = gbus.addQueuedEventFunction<UnitExitVehicleEvent>(
        0, [&script](GameEvent&, UnitExitVehicleEvent* exit) { script.m_exits.push_back(*exit); });
    gbus.addEventFunction<MapChangedEvent<halo_version>>(
        0, [&script](auto&, MapChangedEvent<halo_version>* changed) {
            script.load_from(changed->container, changed->scenario);
        });
    e.subsystem_cast<SaveState>().persist(
        "scripts",
        [&script](compo::EntityContainer& e) { return script.write(e); },
        [&script](compo::EntityContainer& e, nlohmann::json const& j) { script.read(e, j); });
}
