#include "animation/animation_controller.h"

#include "loading/blam_files.h"
#include "caching/caching.h"
#include "components.h"
#include "data.h"
#include "physics.h"
#include "selected_version.h"
#include "animation/model_markers.h"
#include "audio/sounds.h"
#include "ticks.h"
#include "network/networking.h"

#include <blam/volta/blam_effects.h>
#include <blam/volta/blam_shaders.h>

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <map>
#include <set>
#include <tuple>
#include <vector>

using AnimationControllerManifest = compo::SubsystemManifest<
    type_list_t<
        const PlayerInfo,
        const PlayerCamera,
        const NetworkInfo,
        const Model,
        const ObjectPhysics,
        const PhysicsData,
        const Attachment,
        const BipedEquipment,
        const BipedStatus,
        const Actor,
        HeldObject,
        AnimationPlayback>,
    type_list_t<
        PhysicsBus,
        GameEventBus,
        ModelCache<halo_version>,
        const BlamFiles<halo_version>,
        const LoadingStatus,
        const NetworkState,
        const TickClock>,
    type_list_t<comp_app::EventBus<SoundEvent>>>;

struct AnimationController
    : compo::RestrictedSubsystem<AnimationController, AnimationControllerManifest>
{
    using type  = AnimationController;
    using Proxy = compo::proxy_of<AnimationControllerManifest>;

    AnimationController()
    {
        this->priority = 900;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        /* Playback steps with the simulation, and is drawn between ticks */
        auto const ticks = m_ticks->take();
        f32        dt    = 0.f;
        for(auto const& tick : ticks)
            dt += tick.seconds;
        f32 const lookahead =
            p.template subsystem<TickClock>().alpha() * TickClock::tick_seconds;

        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        if(files.load_generation != m_generation)
        {
            m_stances.clear();
            m_names.clear();
            m_walkers.clear();
            m_custom.clear();
            m_generation = files.load_generation;
            /* Players outlive the load, their layers point into the old map.
             * A fast load can finish before we ever see it unloaded. */
            for(auto player :
                p.template select<PlayerInfo, AnimationPlayback>())
            {
                auto& anim = player.template get<AnimationPlayback>();
                anim.stop_all();
                anim.graph = nullptr;
            }
        }

        for(auto const& play : std::exchange(m_requests, {}))
            apply(p, play);
        m_fire_queue->poll();
        for(auto const& shot : std::exchange(m_shots, {}))
            recoil(p, shot, files);
        if(dt > 0.f)
        {
            animate_bipeds(p, dt);
            animate_vehicles(p, dt);
        }
        animate_first_person(p, files, dt);
        animate_faces(p);
        animate_turrets(p);
        animate_objects(p, files);
        end_actions(p);
        reach_for_held(p, files);

        auto& cache = p.template subsystem<ModelCache<halo_version>>();
        std::optional<Vecf3> watched;
        if constexpr(compile_info::low_memory)
            for(auto player : p.template select<PlayerInfo, PlayerCamera>())
                if(player.template get<PlayerInfo>().seat_idx == 0)
                    watched = player.template get<PlayerCamera>().camera.position;
        m_frame++;
        for(auto ent : p.template select<AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            if(anim.posed_elsewhere)
                continue;
            for(auto const& tick : ticks)
            {
                cache.advance_playback(anim, tick.seconds);
                hear(p, ent.id(), anim);
            }
            anim.lookahead = lookahead;
            /* Biped and device hulls follow the pose */
            auto const* info    = p.template get<PlayerInfo>(ent.id());
            auto const* physics = p.template get<ObjectPhysics>(ent.id());
            auto const* model   = p.template get<Model>(ent.id());
            if(model)
                anim.object_inverse = glm::inverse(model->placed());
            /* First-person models too, for markers such as the muzzle, and
             * riders, whose view is at their camera marker */
            bool const posed = (info && (info->biped.collision || info->riding.vehicle)) ||
                               (physics && (physics->upright || physics->animated)) ||
                               p.template get<Attachment>(ent.id()) != nullptr ||
                               m_aimed.contains(ent.id());
            /* Far off, a small machine lets the last pose stand for a while */
            if(posed && model && !info && watched && !anim.pose.empty() && anim.graph &&
               anim.pose.size() == cache.bone_count(model->model))
            {
                f32 const away  = glm::distance(model->position, *watched);
                u32 const every = away > 35.f ? 4 : away > 12.f ? 2 : 1;
                if((m_frame + ent.id()) % every != 0)
                    continue;
            }
            if(posed && model && anim.graph)
            {
                anim.pose.assign(cache.bone_count(model->model), Matf4(1));
                cache.evaluate_pose(
                    model->model,
                    anim,
                    Span<Matf4>(anim.pose.data(), anim.pose.size()));
            } else
                anim.pose.clear();
        }

        for(auto const& hit : std::exchange(m_steps, {}))
            footstep(p, hit);
    }

    using Slot       = blam::antr::unit_weapon::animation_idx_t;
    using UnitSlot   = blam::antr::unit::animation_idx_t;
    using WeaponSlot = blam::antr::weapon_animation_idx_t;

    /* A unit's animations in one stance holding one weapon: the antr
     * unit/weapon slot table, so new behaviour only names a Slot */
    struct stance_t
    {
        std::array<i32, Slot::zapping + 1>      slots{};
        std::array<i32, UnitSlot::hovering + 1> unit_slots{};
        std::array<i32, 10>                     weapon_slots{};
        blam::antr::screen_bounds               aim{};
        blam::antr::screen_bounds               look{};

        stance_t()
        {
            slots.fill(-1);
            unit_slots.fill(-1);
            weapon_slots.fill(-1);
        }

        i32 operator[](Slot slot) const
        {
            return slots[slot];
        }

        /* Whatever the weapon held: enter, exit, look, accelerations */
        i32 operator[](UnitSlot slot) const
        {
            return unit_slots[slot];
        }

        /* The held weapon's own: fire, reload, melee */
        i32 operator[](WeaponSlot slot) const
        {
            return weapon_slots[static_cast<size_t>(slot)];
        }
    };

    /* `unit` is the stance ("stand", "crouch", a seat), `weapon` the held
     * weapon's label: a weapon type ("ar") within a class ("rifle"), or the
     * class itself; the first class stands in when neither is there */
    stance_t const& stance(
        Proxy&                    p,
        blam::antr::header const* graph,
        std::string const&        unit  = "stand",
        std::string const&        weapon = unarmed)
    {
        auto key = std::tuple{graph, unit, weapon};
        if(auto it = m_stances.find(key); it != m_stances.end())
            return it->second;
        auto&       out   = m_stances[key];
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto units = graph->units.data(magic);
        if(!units.has_value())
            return out;
        /* Seat labels and the graph's units differ in case: ct-driver, CT-driver */
        blam::antr::unit const* found = nullptr;
        auto const same = [](std::string_view a, std::string_view b) {
            return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
                return std::tolower(x) == std::tolower(y);
            });
        };
        for(auto const& candidate : units.value())
            if(same(candidate.label.str(), unit))
                found = &candidate;
        /* A stance the graph lacks falls back to standing */
        if(!found)
            return unit == "stand" ? out : (out = stance(p, graph, "stand", weapon));
        if(auto refs = found->animations.data(magic); refs.has_value())
            for(size_t i = 0;
                i < out.unit_slots.size() && i < refs.value().size();
                i++)
                out.unit_slots[i] = refs.value()[i].animation;
        out.look     = found->looking_bounds;
        auto weapons = found->weapons.data(magic);
        if(!weapons.has_value() || weapons.value().empty())
            return out;
        blam::antr::unit_weapon const* held = &weapons.value()[0];
        blam::antr::weapon_type const* type = nullptr;
        for(auto const& candidate : weapons.value())
        {
            if(!type && candidate.name.str() == weapon)
                held = &candidate;
            if(auto types = candidate.weapon_types.data(magic); types.has_value())
                for(auto const& t : types.value())
                    if(t.label.str() == weapon)
                    {
                        held = &candidate;
                        type = &t;
                    }
        }
        if(type)
            if(auto refs = type->animations.data(magic); refs.has_value())
                for(size_t i = 0; i < out.weapon_slots.size() && i < refs.value().size(); i++)
                    out.weapon_slots[i] = refs.value()[i].animation;
        auto refs = held->animations.data(magic);
        if(!refs.has_value())
            return out;
        for(size_t i = 0; i < out.slots.size() && i < refs.value().size(); i++)
            out.slots[i] = refs.value()[i].animation;
        out.aim = held->aiming_bounds;
        return out;
    }

    /* A biped walks the way its camera moves and aims where it looks */
    void animate_bipeds(Proxy& p, f32 dt)
    {
        auto const& files   = p.template subsystem<BlamFiles<halo_version>>();
        auto const& loading = p.template subsystem<LoadingStatus>();
        bool const  loaded  = loading.loaded_map == LoadingStatus::loaded;
        std::set<u64> seen;

        for(auto player : p.template select<
                          PlayerInfo,
                          PlayerCamera,
                          NetworkInfo,
                          AnimationPlayback>())
        {
            auto [info, cam, net, anim] = player.components();
            auto const& biped           = info.biped;
            /* Graphs from an unloaded map must not be touched */
            if(!loaded || !biped.anim_graph ||
               biped.load_generation != files.load_generation ||
               !biped_shown(info, cam, net))
            {
                anim.stop_all();
                anim.graph = nullptr;
                continue;
            }
            anim.graph = biped.anim_graph;
            seen.insert(player.id());

            Vecf3 const look =
                glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
            std::string const weapon = held_label(p, player.id(), files);
            auto const* equip = p.template get<BipedEquipment>(player.id());
            auto const* held =
                equip ? equip->held(files.load_generation) : nullptr;
            auto* in_hand = held ? p.template get<HeldObject>(held->held) : nullptr;
            if(info.riding.vehicle != 0)
            {
                animate_rider(p, player.id(), info, anim, look, weapon, in_hand, dt);
                continue;
            }
            if(in_hand)
                in_hand->shown = true;
            /* A new weapon is drawn */
            auto& drawn = m_walkers[player.id()].weapon;
            if(!drawn.empty() && drawn != weapon)
                if(i32 const ready = stance(p, biped.anim_graph, "stand", weapon)[Slot::ready];
                   ready >= 0)
                    apply(p, {.entity = player.id(), .animation = ready, .fade = .1f});
            drawn = weapon;
            /* Reloads, in both views */
            bool const reloading = equip && equip->reloading;
            auto&      walker    = m_walkers[player.id()];
            if(reloading && (!walker.reloading || equip->reloads != walker.reloads))
                reload(p, player.id(), biped.anim_graph, weapon, held, files);
            walker.reloading = reloading;
            walker.reloads   = equip ? equip->reloads : 0;
            /* And grenade throws */
            bool const throwing = equip && equip->throwing;
            if(throwing && !m_walkers[player.id()].throwing)
                toss(p, player.id(), biped.anim_graph, weapon, files);
            m_walkers[player.id()].throwing = throwing;
            m_walkers[player.id()].seat         = {};
            m_walkers[player.id()].exiting      = false;
            m_walkers[player.id()].seen_vehicle = false;
            for(u32 i = 0; i < 3; i++)
                anim.stop(AnimationPlayback::lean_slot + i);
            auto const* data = p.template get<PhysicsData>(player.id());
            /* Only a body in physics mode can leave the ground */
            bool const grounded =
                !info.mode.physics || !data || data->grounded;
            animate_unit(
                p,
                player.id(),
                anim,
                cam.camera.position - Vecf3{0.f, 0.f, info.eye_height()},
                look,
                weapon,
                info.mode.physics && !info.is_remote() && data
                    ? std::optional(data->walking)
                    : std::nullopt,
                grounded,
                dt,
                info.crouched ? "crouch" : "stand",
                dead(p, player.id()));
        }

        update_gazes(p, dt);
        for(auto npc : p.template select<Model, ObjectPhysics, AnimationPlayback>())
        {
            auto [model, physics, anim] = npc.components();
            if(!loaded || !physics.upright || !anim.graph)
                continue;
            seen.insert(npc.id());
            /* Aimed wherever its body faces, as a player's aim follows the
             * camera */
            Vecf3 look = model.rotation * Vecf3{1.f, 0.f, 0.f};
            f32   yaw  = 0.f;
            if(Vecf3 const to = anim.aiming; glm::length(Vecf2(to)) > 1e-3f)
            {
                f32 const pitch = std::atan2(to.z, glm::length(Vecf2(to)));
                yaw  = std::atan2(look.x * to.y - look.y * to.x, look.x * to.x + look.y * to.y);
                look = Vecf3{Vecf2(look) * std::cos(pitch), std::sin(pitch)};
            }
            animate_unit(
                p,
                npc.id(),
                anim,
                model.position,
                look,
                held_label(p, npc.id(), files),
                physics.authority == ObjectPhysics::Simulated
                    ? std::optional(physics.walking)
                    : std::nullopt,
                /* Carried by a script, seated or acting, it isn't falling */
                physics.grounded || physics.scripted,
                dt,
                anim.stance,
                dead(p, npc.id()),
                yaw);
        }

        for(auto it = m_walkers.begin(); it != m_walkers.end();)
            it = seen.contains(it->first) ? std::next(it) : m_walkers.erase(it);
    }

    /* An actor aims at what it fights, and peers are sent that; any gaze
     * lapses unless renewed */
    void update_gazes(Proxy& p, f32 dt)
    {
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        for(auto ent : p.template select<Actor, Model, AnimationPlayback>())
        {
            auto [actor, model, anim] = ent.components();
            Vecf3 const to =
                actor.target ? actor.last_seen - model.position : Vecf3{};
            bool const has = glm::dot(anim.aiming, anim.aiming) > 1e-6f;
            if(glm::length(Vecf2(to)) <= 1e-3f && !has)
                continue;
            /* Its aim swings round at its unit's aiming speed, and back to
             * where it faces once it has nothing to aim at */
            f32 speed = default_aim_speed;
            if(model.origin_object)
                if(auto unit = model.origin_object->template data<blam::scn::unit>(magic);
                   unit.has_value() && unit.value()[0].aiming_velocity_maximum > 0.f)
                    speed = unit.value()[0].aiming_velocity_maximum;
            if(auto const* status = p.template get<BipedStatus>(ent.id()))
                speed *= status->turn_scale();
            Vecf3 const facing = model.rotation * Vecf3{1.f, 0.f, 0.f};
            Vecf3 const want   = glm::length(Vecf2(to)) > 1e-3f ? glm::normalize(to) : facing;
            Vecf3 const from   = has ? glm::normalize(anim.aiming) : facing;
            f32 const   apart  = std::acos(std::clamp(glm::dot(from, want), -1.f, 1.f));
            f32 const   step   = speed * dt;
            Vecf3       axis   = glm::cross(from, want);
            if(glm::dot(axis, axis) < 1e-8f)
                axis = Vecf3{0.f, 0.f, 1.f};
            Vecf3 const now = apart <= step ? want : glm::normalize(glm::angleAxis(step, glm::normalize(axis)) * from);
            if(!actor.target && apart <= step)
                anim.gaze({}, anim.looking, anim.gaze_hold);
            else
                anim.gaze(now, {}, actor_gaze_hold);
        }
        for(auto ent : p.template select<AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            if(anim.gaze_hold <= 0.f)
                continue;
            anim.gaze_hold = std::max(anim.gaze_hold - dt, 0.f);
            if(anim.gaze_hold <= 0.f)
                anim.gaze({}, {}, 0.f);
        }
    }

    /* Base layers from how a unit moves */
    void animate_unit(
        Proxy&             p,
        u64                id,
        AnimationPlayback& anim,
        Vecf3 const&       feet,
        Vecf3 const&       look,
        std::string const& weapon,
        std::optional<Vecf3> const& walking, /* its own stride, when simulated here */
        bool               grounded,
        f32                dt,
        std::string const& unit = "stand",
        bool               dead = false,
        f32                yaw  = 0.f) /* aim, counter-clockwise from `look` */
    {
        auto& walker = m_walkers[id];
        if(dead)
            return die(p, id, anim, stance(p, anim.graph, unit, weapon), grounded, dt);
        /* Revived: back on its feet, the death clip fading as idle takes over */
        if(walker.state == walker_t::dead)
        {
            walker.state  = walker_t::ground;
            walker.killed = false;
            /* One that played dead gets up, off its back or its front */
            auto const* status = p.template get<BipedStatus>(id);
            if(status && status->felled > 0.f)
            {
                walker.pings     = status->pings;
                bool const back  = status->blow.x * look.x + status->blow.y * look.y < 0.f;
                i32 const  clip  = stance(p, anim.graph, "stand", "unarmed")[back ? Slot::resurrect_back : Slot::resurrect_front];
                if(clip >= 0)
                    apply(p, {.entity = id, .animation = clip, .fade = blend_time});
            }
        }
        /* A new blow it flinches from */
        if(auto const* status = p.template get<BipedStatus>(id); status && status->pings != walker.pings)
        {
            walker.pings = status->pings;
            ping(p, id, anim);
        }
        settle_ping(p, id, anim);
        dodge(p, id, anim, unit, weapon);
        Vecf3 velocity{};
        if(walker.seen && dt > 0.f)
            velocity = (feet - walker.feet) / dt;
        walker.feet = feet;
        walker.seen = true;
        /* Smoothed: remote cameras arrive in steps. A body walked here
         * strides by what it was told, so a push slides it instead */
        walker.velocity = glm::mix(walker.velocity, velocity, .3f);
        Vecf3 const flat = walking ? Vecf3{walking->x, walking->y, 0.f}
                                   : Vecf3{walker.velocity.x, walker.velocity.y, 0.f};
        f32 const speed = glm::length(flat);

        Vecf3 forward{look.x, look.y, 0.f};
        forward = glm::dot(forward, forward) > 1e-6f ? glm::normalize(forward)
                                                     : Vecf3{1.f, 0.f, 0.f};
        Vecf3 const left{-forward.y, forward.x, 0.f};

        auto const* graph = anim.graph;
        auto const& st    = stance(p, graph, unit, weapon);
        /* 0 standing, 1 walking; between, idle and stride blend */
        f32 const moving =
            std::clamp((speed - walk_threshold) / walk_threshold, 0.f, 1.f);

        /* Brief gaps (steps, seams) are not a fall */
        walker.air_time = grounded ? 0.f : walker.air_time + dt;
        /* The tag's "lean" animations are a leap's */
        auto const* actor   = p.template get<Actor>(id);
        bool const  leaping = actor && actor->leaping;
        i32 const   aloft   = leaping && st[Slot::lean_airborne] >= 0 ? st[Slot::lean_airborne] : st[Slot::airborne];
        if(walker.state != walker_t::air && walker.air_time > (leaping ? 0.f : air_delay) && aloft >= 0)
        {
            walker.state      = walker_t::air;
            walker.fall_speed = 0.f;
            if(!custom_playing(id, anim))
                anim.crossfade(graph, aloft, blend_time);
        }
        if(walker.state == walker_t::air)
        {
            walker.fall_speed = std::max(walker.fall_speed, -velocity.z);
            if(grounded)
            {
                i32 const land = walker.fall_speed > hard_landing_speed
                                     ? st[Slot::land_hard]
                                     : st[Slot::land_soft];
                walker.state = walker_t::ground;
                if(land >= 0 && !custom_playing(id, anim))
                {
                    anim.crossfade(graph, land, land_blend_time, false);
                    walker.state          = walker_t::landing;
                    walker.land_animation = land;
                    walker.hard_landing   = land == st[Slot::land_hard];
                }
            }
        }
        if(walker.state == walker_t::landing)
        {
            /* Moving off cuts a soft landing short, not a hard one */
            bool done = moving > 0.f && !walker.hard_landing;
            for(u32 i = AnimationPlayback::base_slot;
                i < AnimationPlayback::base_slot + AnimationPlayback::base_slots;
                i++)
            {
                auto const& layer = anim.layers[i];
                if(layer.graph == graph &&
                   layer.animation == static_cast<u32>(walker.land_animation) &&
                   layer.target != 0.f)
                    done = done || layer.finished;
            }
            if(done)
                walker.state = walker_t::ground;
        }

        if(walker.state == walker_t::ground && !custom_playing(id, anim))
        {
            f32 const ahead = glm::dot(flat, forward);
            f32 const side  = glm::dot(flat, left);
            f32 const sum   = std::abs(ahead) + std::abs(side);
            f32 const share[4] = {
                sum > 0.f ? std::max(ahead, 0.f) / sum : 0.f,
                sum > 0.f ? std::max(-ahead, 0.f) / sum : 0.f,
                sum > 0.f ? std::max(side, 0.f) / sum : 0.f,
                sum > 0.f ? std::max(-side, 0.f) / sum : 0.f,
            };
            /* Whatever else is in the base slots fades out */
            for(u32 i = AnimationPlayback::base_slot;
                i < AnimationPlayback::base_slot + AnimationPlayback::base_slots;
                i++)
            {
                auto& layer = anim.layers[i];
                if(layer.graph && !owns(st, layer))
                {
                    layer.target = 0.f;
                    layer.fade   = 1.f / blend_time;
                }
            }
            /* Without strides to blend to, it idles on the move */
            bool const strides = std::ranges::any_of(moves, [&st](auto m) {
                return st[m] >= 0 && st[m] != st[Slot::idle];
            });
            if(st[Slot::idle] >= 0)
                anim.blend(graph, st[Slot::idle], strides ? 1.f - moving : 1.f, blend_time);
            for(u32 i = 0; i < 4; i++)
            {
                i32 const move = st[moves[i]];
                if(move < 0 || move == st[Slot::idle])
                    continue;
                /* Jitter in the velocity must not keep strides alive */
                f32 const weight = share[i] > .05f ? moving * share[i] : 0.f;
                auto*     layer  = anim.blend(graph, move, weight, blend_time);
                if(!layer)
                    continue;
                layer->sync = true;
                layer->rate = std::clamp(speed / stride_speed, .5f, 2.f);
            }
        }

        f32 const pitch = std::asin(std::clamp(look.z, -1.f, 1.f));
        aim(anim.layers[AnimationPlayback::aim_slot],
            graph,
            st[Slot::aim_still],
            st.aim,
            pitch,
            1.f - moving,
            yaw);
        aim(anim.layers[AnimationPlayback::aim_move_slot],
            graph,
            st[Slot::aim_move],
            st.aim,
            pitch,
            moving,
            yaw);

        /* Feet are probed for once the clocks have moved */
        walker.running = speed > run_threshold;
    }

    static bool dead(Proxy& p, u64 id)
    {
        auto const* status = p.template get<BipedStatus>(id);
        return status && (status->dead || status->felled > BipedStatus::rise_time);
    }

    /* Falls while airborne, lands dead, then lies there. One found dead,
     * such as a body placed by the map, starts out lying down */
    void die(Proxy& p, u64 id, AnimationPlayback& anim, stance_t const& st, bool grounded, f32 dt)
    {
        auto&      walker = m_walkers[id];
        bool const found  = !walker.seen;
        /* Once down, brief gaps (bumps, seams) are not a fall */
        walker.air_time     = grounded ? 0.f : walker.air_time + dt;
        bool const airborne = !grounded && (walker.state != walker_t::dead || walker.air_time > air_delay ||
                                            walker.land_animation == st[UnitSlot::airborne_dead]);
        i32        clip     = !airborne || st[UnitSlot::airborne_dead] < 0
                                  ? st[UnitSlot::landing_dead]
                                  : st[UnitSlot::airborne_dead];
        /* Killed on its feet: how the blow struck picks the fall, which then
         * plays out unless a blast throws the body */
        if(walker.state == walker_t::dead && walker.killed && !airborne)
            return;
        if(!found && walker.state != walker_t::dead && clip == st[UnitSlot::landing_dead])
            if(auto const killed = kill_clip(p, id, anim); killed >= 0)
                clip = killed;
        walker.seen      = true;
        if(clip < 0 || (walker.state == walker_t::dead && walker.land_animation == clip))
            return;
        walker.state          = walker_t::dead;
        walker.land_animation = clip;
        walker.killed         = clip != st[UnitSlot::landing_dead] && clip != st[UnitSlot::airborne_dead];
        anim.stop(AnimationPlayback::aim_slot);
        anim.stop(AnimationPlayback::aim_move_slot);
        anim.stop(AnimationPlayback::ping_slot);
        /* A reload, throw or dodge under way ends with it */
        apply(p, {.entity = id, .fade = blend_time});
        if(auto* layer = anim.crossfade(anim.graph, clip, found ? 0.f : blend_time, false);
           layer && found)
            layer->time = std::numeric_limits<f32>::max();
    }

    i32 kill_clip(Proxy& p, u64 id, AnimationPlayback const& anim)
    {
        auto const* status = p.template get<BipedStatus>(id);
        return status ? damage_clip(p, id, anim, status->blow_flags & BipedStatus::blow_hard ? 3u : 2u) : -1;
    }

    /* Its flinch from the last blow, over whatever it is doing: one of the
     * ping's variants, chained after the first */
    void ping(Proxy& p, u64 id, AnimationPlayback& anim)
    {
        auto& walker = m_walkers[id];
        auto const* status = p.template get<BipedStatus>(id);
        if(!status)
            return;
        bool const hard = status->blow_flags & BipedStatus::blow_hard;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto        clips = anim.graph->animations.data(magic);
        /* A flinch under way plays out unless a harder blow lands; restarted
         * by every round of a burst it would never get past its first frames */
        if(auto const& now = anim.layers[AnimationPlayback::ping_slot];
           now.active() && clips.has_value() && now.animation < clips.value().size() && (walker.ping_hard || !hard))
        {
            auto const& playing = clips.value()[now.animation];
            if(now.time < playing.frame_count / playing.frame_rate() * (2.f / 3.f))
                return;
        }
        i32 clip = damage_clip(p, id, anim, hard ? 1u : 0u);
        if(clip < 0)
            return;
        if(clips.has_value())
        {
            std::vector<i32> variants;
            for(i32 at = clip; at >= 0 && static_cast<size_t>(at) < clips.value().size() && variants.size() < 8;
                at = clips.value()[at].next_animation)
                variants.push_back(at);
            clip = variants[m_ping_pick++ % variants.size()];
        }
        /* A hard ping is a base clip: it takes over the nodes it animates */
        anim.layers[AnimationPlayback::ping_slot] = AnimationLayer{
            .graph         = anim.graph,
            .animation     = static_cast<u32>(clip),
            .animated_only = true,
            .loop          = false,
        };
        walker.ping_clip = clip;
        walker.ping_hard = hard;
    }

    /* An actor's dodge: it evades a shot to one side and dives from a
     * grenade, by where it is getting away to. Peers play what it is sent */
    void dodge(Proxy& p, u64 id, AnimationPlayback& anim, std::string const& unit, std::string const& weapon)
    {
        auto& walker = m_walkers[id];
        auto& layer  = anim.layers[AnimationPlayback::action_slot];
        if(auto const* actor = p.template get<Actor>(id); actor && !p.template subsystem<NetworkState>().replica)
        {
            if(actor->dodges != walker.dodges)
            {
                walker.dodges     = actor->dodges;
                auto const* model = p.template get<Model>(id);
                anim.dodge        = model ? dodge_slot(p, anim, *model, *actor, unit, weapon) : 0;
                walker.dodge      = 0;
            } else if(anim.dodge && walker.dodge == anim.dodge &&
                      (!layer.graph || layer.finished || layer.target == 0.f))
                anim.dodge = 0;
        }
        if(anim.dodge == walker.dodge)
            return;
        walker.dodge = anim.dodge;
        if(!anim.dodge)
            return;
        i32 const clip = stance(p, anim.graph, unit, weapon)[static_cast<Slot>(anim.dodge - 1)];
        if(clip < 0)
            return;
        /* Over the walk it moves by, in full */
        layer = AnimationLayer{
            .graph         = anim.graph,
            .animation     = static_cast<u32>(clip),
            .weight        = 0.f,
            .target        = 1.f,
            .fade          = 1.f / .1f,
            .animated_only = true,
            .loop          = false,
        };
    }

    u8 dodge_slot(
        Proxy& p, AnimationPlayback const& anim, Model const& model, Actor const& actor, std::string const& unit,
        std::string const& weapon)
    {
        auto const& st  = stance(p, anim.graph, unit, weapon);
        Vecf3 const away = model.position - actor.dodge_from;
        f32 const   ahead = glm::dot(away, model.rotation * Vecf3{1.f, 0.f, 0.f});
        f32 const   left  = glm::dot(away, model.rotation * Vecf3{0.f, 1.f, 0.f});
        Slot const  evade = left >= 0.f ? Slot::evade_left : Slot::evade_right;
        Slot const  side  = left >= 0.f ? Slot::dive_left : Slot::dive_right;
        Slot const  dive  = std::abs(ahead) <= std::abs(left) ? side : ahead >= 0.f ? Slot::dive_front : Slot::dive_back;
        for(Slot slot : actor.diving ? std::array{dive, side, evade} : std::array{evade, side, side})
            if(st[slot] >= 0)
                return static_cast<u8>(slot + 1);
        return 0;
    }

    /* The flinch fades out as it ends, rather than chaining into its other
     * variants or holding its last frame */
    void settle_ping(Proxy& p, u64 id, AnimationPlayback& anim)
    {
        auto const& walker = m_walkers[id];
        auto& layer = anim.layers[AnimationPlayback::ping_slot];
        if(!layer.graph || layer.target == 0.f)
            return;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto        clips = layer.graph->animations.data(magic);
        if(!clips.has_value() || static_cast<i32>(layer.animation) != walker.ping_clip ||
           layer.animation >= clips.value().size())
        {
            anim.stop(AnimationPlayback::ping_slot);
            return;
        }
        auto const& clip     = clips.value()[layer.animation];
        f32 const   length   = clip.frame_count / clip.frame_rate();
        f32 const   fade_out = std::min(.15f, length * .25f);
        if(layer.finished || layer.time >= length - fade_out)
        {
            layer.target = 0.f;
            layer.fade   = 1.f / fade_out;
        }
    }

    /* The graph's unit damage clip for a blow: soft or hard ping (0, 1) or
     * kill (2, 3), from the front, left, right or back, to the gut, chest
     * or head */
    i32 damage_clip(Proxy& p, u64 id, AnimationPlayback const& anim, u32 type)
    {
        auto const* status = p.template get<BipedStatus>(id);
        auto const* model  = p.template get<Model>(id);
        if(!status || !model || !anim.graph || glm::dot(status->blow, status->blow) < 1e-8f)
            return -1;
        auto const& magic  = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto        clips  = anim.graph->unit_damages.data(magic);
        if(!clips.has_value())
            return -1;
        /* Where it came from, in the unit's own frame: x ahead, y to its left */
        Vecf3 const from  = glm::inverse(model->rotation) * -status->blow;
        f32 const   angle = glm::degrees(std::atan2(from.y, from.x));
        u32 const   side  = std::abs(angle) <= 45.f ? 0u : angle > 45.f && angle <= 135.f ? 1u : angle < -45.f && angle >= -135.f ? 2u : 3u;
        u32 const   part  = status->blow_flags & BipedStatus::blow_head ? 2u : status->blow_flags & BipedStatus::blow_high ? 1u : 0u;
        size_t const at   = type * unit_damage_types + side * unit_damage_parts + part;
        return at < clips.value().size() ? clips.value()[at] : -1;
    }

    /* A rider plays its seat's animations: the seat's label names a unit in
     * the rider's graph, entered once, then idled in, aiming where it looks
     * relative to the vehicle */
    void animate_rider(
        Proxy&             p,
        u64                id,
        PlayerInfo const&  info,
        AnimationPlayback& anim,
        Vecf3 const&       look,
        std::string const& weapon,
        HeldObject*        in_hand,
        f32                dt)
    {
        auto const* vehicle = p.template get<Model>(info.riding.vehicle);
        if(!vehicle || !vehicle->origin_object)
            return;
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto unit = vehicle->origin_object->data<blam::scn::unit>(magic);
        if(!unit.has_value())
            return;
        auto seats = unit.value()[0].seats.data(magic);
        if(!seats.has_value() || info.riding.seat < 0 ||
           static_cast<size_t>(info.riding.seat) >= seats.value().size())
            return;
        using seat_flags_t = blam::scn::unit::seat_t::seat_flags_t;
        auto const& seat_tag = seats.value()[info.riding.seat];
        /* Drivers put their weapon away */
        bool const armed = (seat_tag.flags & seat_flags_t::allows_weapons) !=
                           seat_flags_t::none;
        if(in_hand)
            in_hand->shown = armed;
        auto const* graph = anim.graph;
        auto const& st    = stance(
            p, graph, std::string(seat_tag.label.str()), armed ? weapon : unarmed);

        auto&      walker = m_walkers[id];
        auto const seat   = std::pair{info.riding.vehicle, info.riding.seat};
        /* Velocity starts over once it stands again */
        walker.seen  = false;
        walker.state = walker_t::ground;
        if(walker.seat != seat)
        {
            walker.seat     = seat;
            walker.entering = st[UnitSlot::enter] >= 0;
            if(walker.entering)
                anim.crossfade(graph, st[UnitSlot::enter], blend_time, false);
        }
        if(walker.entering)
        {
            walker.entering = false;
            for(u32 i = AnimationPlayback::base_slot;
                i < AnimationPlayback::base_slot + AnimationPlayback::base_slots;
                i++)
            {
                auto const& layer = anim.layers[i];
                if(layer.graph == graph &&
                   layer.animation == static_cast<u32>(st[UnitSlot::enter]) &&
                   !layer.finished)
                    walker.entering = true;
            }
        }
        if(info.riding.exiting && st[UnitSlot::exit] >= 0)
        {
            /* Played once; Gameplay stands it up when it has run out */
            if(!walker.exiting)
                anim.crossfade(graph, st[UnitSlot::exit], blend_time, false);
            walker.exiting  = true;
            walker.entering = false;
        } else if(!walker.entering && st[Slot::idle] >= 0)
            anim.crossfade(graph, st[Slot::idle], blend_time);

        Vecf3 const ahead = vehicle->rotation * Vecf3{1.f, 0.f, 0.f};
        f32 const   yaw   = std::remainder(
            std::atan2(look.y, look.x) - std::atan2(ahead.y, ahead.x),
            2.f * glm::pi<f32>());
        f32 const pitch = std::asin(std::clamp(look.z, -1.f, 1.f));
        aim(anim.layers[AnimationPlayback::aim_slot],
            graph,
            st[Slot::aim_still],
            st.aim,
            pitch,
            1.f,
            yaw);
        anim.stop(AnimationPlayback::aim_move_slot);

        /* Leaning with the vehicle's acceleration, in its own frame */
        auto const* physics = p.template get<ObjectPhysics>(info.riding.vehicle);
        Vecf3 accel{};
        if(physics && dt > 0.f && walker.seen_vehicle)
            accel = glm::conjugate(vehicle->rotation) *
                    ((physics->linear_velocity - walker.vehicle_velocity) / dt);
        walker.vehicle_velocity = physics ? physics->linear_velocity : Vecf3{};
        walker.seen_vehicle     = physics != nullptr;
        walker.lean = glm::mix(walker.lean, accel, std::min(1.f, lean_rate * dt));
        UnitSlot const leans[3] = {
            UnitSlot::acc_front_back,
            UnitSlot::acc_left_right,
            UnitSlot::acc_up_down};
        for(u32 i = 0; i < 3; i++)
        {
            f32 const amount =
                std::clamp(walker.lean[i] / lean_full, -1.f, 1.f);
            frame_strip(
                anim.layers[AnimationPlayback::lean_slot + i],
                graph,
                st[leans[i]],
                .5f + .5f * amount,
                magic);
        }
    }

    /* Vehicle pose from physics. Layers: 0 canopy, 1 steering, 2 wheels,
     * 3.. suspension. */
    void animate_vehicles(Proxy& p, f32 dt)
    {
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        std::set<u64> driven;
        for(auto rider : p.template select<PlayerInfo>())
            if(auto const& riding = rider.template get<PlayerInfo>().riding;
               riding.vehicle != 0 && riding.driver)
                driven.insert(riding.vehicle);

        for(auto ent : p.template select<Model, ObjectPhysics, AnimationPlayback>())
        {
            auto [model, physics, anim] = ent.components();
            if(!physics.drive || !physics.mass_points || !anim.graph)
                continue;
            auto const* graph    = anim.graph;
            auto        vehicles = graph->vehicles.data(magic);
            if(!vehicles.has_value() || vehicles.value().empty())
                continue;
            auto const& vehicle = vehicles.value()[0];
            auto        slots   = vehicle.animations.data(magic);
            auto slot = [&](u32 i) -> i32 {
                return slots.has_value() && i < slots.value().size()
                           ? slots.value()[i].animation
                           : -1;
            };
            using V = blam::antr::vehicle;

            /* Canopy shut with a driver, open without one */
            auto const& st = stance(p, graph, "stand", "");
            i32 const   canopy = driven.contains(ent.id())
                                     ? st[UnitSlot::closing]
                                     : st[UnitSlot::opening];
            auto& base = anim.layers[0];
            if(canopy < 0)
                base = AnimationLayer{};
            else if(base.graph != graph ||
                    base.animation != static_cast<u32>(canopy))
                base = AnimationLayer{
                    .graph         = graph,
                    .animation     = static_cast<u32>(canopy),
                    .animated_only = true,
                    .loop          = false,
                };

            /* Steering: the wheels' angle, or a hovercraft's turning */
            auto const& v     = physics.vehicle;
            f32 const   steer = physics.drive->type == VehicleDrive::human_jeep
                                    ? v.steering
                                    : physics.angular_velocity.z * hover_lean;
            aim(anim.layers[1],
                graph,
                slot(V::steering),
                vehicle.steering_bounds,
                0.f,
                1.f,
                steer);

            /* Wheels turn a frame per fraction of their circumference */
            Vecf3 const forward = model.rotation * Vecf3{1.f, 0.f, 0.f};
            auto&       spin    = m_wheel_turn[ent.id()];
            if(physics.drive->wheel_circumference > 0.f)
                spin = std::fmod(
                    spin + glm::dot(physics.linear_velocity, forward) * dt /
                               physics.drive->wheel_circumference + 1.f,
                    1.f);
            frame_strip(anim.layers[2], graph, slot(V::ground_speed), spin, magic);
            anim.layers[2].grid_wrap = true;
            blur_wheels(p, ent.id(), std::abs(glm::dot(physics.linear_velocity, forward)), physics.drive->blur_speed);

            /* Suspension; airborne wheel = fully extended */
            u32  layer = 3;
            auto suspension = vehicle.suspension_animations.data(magic);
            for(size_t i = 0; suspension.has_value() &&
                              i < suspension.value().size() &&
                              layer < AnimationPlayback::talk_slot;
                i++, layer++)
            {
                auto const& s     = suspension.value()[i];
                auto const& point = s.mass_point_index;
                /* Hanging wheels drop toward the ground, up to full
                 * extension; tag depth is the centre's height below it */
                f32 depth = s.full_extension_ground_depth;
                if(point >= 0 &&
                   static_cast<size_t>(point) < v.ground_height.size() &&
                   v.ground_height[point] >= 0.f)
                    depth = -v.ground_height[point];
                else if(
                    point >= 0 &&
                    static_cast<size_t>(point) < v.ground_depth.size() &&
                    static_cast<size_t>(point) <
                        physics.mass_points->points.size() &&
                    v.ground_depth[point] > 0.f)
                    depth = v.ground_depth[point] -
                            physics.mass_points->points[point].radius;
                f32 const span = s.full_compression_ground_depth -
                                 s.full_extension_ground_depth;
                f32 const travel =
                    span != 0.f
                        ? std::clamp(
                              (depth - s.full_extension_ground_depth) / span,
                              0.f,
                              1.f)
                        : 0.f;
                frame_strip(anim.layers[layer], graph, s.animation.animation, travel, magic);
            }
            for(; layer < AnimationPlayback::talk_slot; layer++)
                anim.layers[layer] = AnimationLayer{};
        }
    }

    /* A gunner's look turns the vehicle's gun: its aim-still grid, in the
     * vehicle's own frame */
    void animate_turrets(Proxy& p)
    {
        using seat_flags  = blam::scn::unit::seat_t::seat_flags_t;
        using unit_flags  = blam::scn::unit::unit_flags_t;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        m_aimed.clear();
        for(auto rider : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = rider.components();
            u64 const   id   = info.riding.vehicle;
            auto*       anim = id ? p.template get<AnimationPlayback>(id) : nullptr;
            auto const* model = id ? p.template get<Model>(id) : nullptr;
            if(!anim || !anim->graph || !model || !model->origin_object || info.riding.exiting)
                continue;
            auto unit = model->origin_object->template data<blam::scn::unit>(magic);
            if(!unit.has_value())
                continue;
            auto seats = unit.value()[0].seats.data(magic);
            if(!seats.has_value() || info.riding.seat < 0 ||
               static_cast<size_t>(info.riding.seat) >= seats.value().size() ||
               (seats.value()[info.riding.seat].flags & seat_flags::gunner) == seat_flags::none)
                continue;
            auto const& st = stance(p, anim->graph, "stand", "fixed");
            Vecf3 const look  = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
            Vecf3 const local = glm::conjugate(model->rotation) * look;
            auto&       layer = anim->layers[AnimationPlayback::turret_slot];
            aim(layer,
                anim->graph,
                st[Slot::aim_still],
                st.aim,
                std::asin(std::clamp(local.z, -1.f, 1.f)),
                1.f,
                std::atan2(local.y, local.x));
            layer.grid_wrap = (unit.value()[0].unit_flags & unit_flags::circular_aiming) !=
                              unit_flags::none;
            m_aimed.insert(id);
        }
        /* Anyone else at the gun turns it where they aim */
        for(auto rider : p.template select<ObjectPhysics, AnimationPlayback>())
        {
            auto const& physics = rider.template get<ObjectPhysics>();
            Vecf3 const aiming = rider.template get<AnimationPlayback>().aiming;
            u64 const   id = physics.seated && glm::dot(aiming, aiming) > 1e-6f
                                 ? physics.seated_in
                                 : 0;
            auto* anim = id ? p.template get<AnimationPlayback>(id) : nullptr;
            auto const* model = id ? p.template get<Model>(id) : nullptr;
            if(!anim || !anim->graph || !model || !model->origin_object ||
               m_aimed.contains(id))
                continue;
            auto unit = model->origin_object->template data<blam::scn::unit>(magic);
            if(!unit.has_value())
                continue;
            auto seats = unit.value()[0].seats.data(magic);
            if(!seats.has_value() || physics.seat < 0 || static_cast<size_t>(physics.seat) >= seats.value().size() ||
               (seats.value()[physics.seat].flags & seat_flags::gunner) == seat_flags::none)
                continue;
            auto const& st    = stance(p, anim->graph, "stand", "fixed");
            Vecf3 const local = glm::conjugate(model->rotation) * aiming;
            auto&       layer = anim->layers[AnimationPlayback::turret_slot];
            aim(layer,
                anim->graph,
                st[Slot::aim_still],
                st.aim,
                std::asin(std::clamp(local.z, -1.f, 1.f)),
                1.f,
                std::atan2(local.y, local.x));
            layer.grid_wrap = (unit.value()[0].unit_flags & unit_flags::circular_aiming) !=
                              unit_flags::none;
            m_aimed.insert(id);
        }
    }

    /* An overlay posed at `at` (0..1) along its frames, by grid */
    static void frame_strip(
        AnimationLayer&           layer,
        blam::antr::header const* graph,
        i32                       animation,
        f32                       at,
        blam::map_ptr const&      magic)
    {
        auto anims = graph->animations.data(magic);
        if(animation < 0 || !anims.has_value() ||
           static_cast<size_t>(animation) >= anims.value().size())
        {
            layer = AnimationLayer{};
            return;
        }
        i32 const frames = static_cast<i32>(frame_count(anims.value()[animation]));
        if(frames <= 0)
        {
            layer = AnimationLayer{};
            return;
        }
        if(layer.graph != graph || layer.animation != static_cast<u32>(animation))
            layer = AnimationLayer{
                .graph        = graph,
                .animation    = static_cast<u32>(animation),
                .grid_columns = static_cast<u16>(frames),
            };
        layer.cell = {
            at * static_cast<f32>(layer.grid_wrap ? frames : frames - 1), 0.f};
    }

    /* Stride directions, in the order movement shares are worked out */
    static constexpr Slot moves[4] = {
        Slot::move_front, Slot::move_back, Slot::move_left, Slot::move_right};

    static bool owns(stance_t const& st, AnimationLayer const& layer)
    {
        auto const a = static_cast<i32>(layer.animation);
        if(a == st[Slot::idle])
            return true;
        for(auto move : moves)
            if(a == st[move])
                return true;
        return false;
    }

    /* Within `below` under zero and `above` over it */
    static f32 clamp_to(f32 v, f32 below, f32 above)
    {
        return std::clamp(v, -below, above);
    }

    /* Aim grids are columns right to left, rows bottom to top */
    static void aim(
        AnimationLayer&                  layer,
        blam::antr::header const*        graph,
        i32                              animation,
        blam::antr::screen_bounds const& bounds,
        f32                              pitch,
        f32                              weight,
        f32                              yaw = 0.f)
    {
        i32 const cols = bounds.right_frame_count + bounds.left_frame_count + 1;
        if(animation < 0 || cols <= 0)
        {
            layer = AnimationLayer{};
            return;
        }
        if(layer.graph != graph || layer.animation != static_cast<u32>(animation))
            layer = AnimationLayer{
                .graph        = graph,
                .animation    = static_cast<u32>(animation),
                .grid_columns = static_cast<u16>(cols),
            };
        f32 row = static_cast<f32>(bounds.down_pitch_frame_count);
        if(pitch >= 0.f && bounds.up_pitch_per_frame > 0.f)
            row += pitch / bounds.up_pitch_per_frame;
        else if(pitch < 0.f && bounds.down_pitch_per_frame > 0.f)
            row += pitch / bounds.down_pitch_per_frame;
        /* Yaw is counter-clockwise, toward the left columns */
        f32 col = static_cast<f32>(bounds.right_frame_count);
        if(yaw >= 0.f && bounds.left_yaw_per_frame > 0.f)
            col += yaw / bounds.left_yaw_per_frame;
        else if(yaw < 0.f && bounds.right_yaw_per_frame > 0.f)
            col += yaw / bounds.right_yaw_per_frame;
        layer.cell   = {col, row};
        layer.weight = weight;
    }

    /* Talking opens the mouth as far as the line says; emotions hold a
     * frame of their own overlay */
    void animate_faces(Proxy& p)
    {
        for(auto ent : p.template select<AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            if(!anim.graph)
                continue;
            auto const& st    = stance(p, anim.graph, "stand", unarmed);
            auto        frame = [&](u32 slot, i32 clip, f32 time, f32 weight) {
                auto& layer = anim.layers[slot];
                if(clip < 0 || weight <= 0.f)
                {
                    if(layer.graph)
                        anim.stop(slot);
                    return;
                }
                if(layer.graph != anim.graph || layer.animation != static_cast<u32>(clip))
                    layer = AnimationLayer{
                        .graph     = anim.graph,
                        .animation = static_cast<u32>(clip),
                        .loop      = false,
                        .paused    = true,
                    };
                layer.time   = time;
                layer.weight = weight;
            };
            frame(AnimationPlayback::talk_slot, st[UnitSlot::talk], 0.f, anim.mouth);
            /* The head turns from where the unit aims toward where it looks */
            auto const* model = p.template get<Model>(ent.id());
            Vecf3 const gaze  = anim.looking;
            if(!model || glm::dot(gaze, gaze) < 1e-6f || st[UnitSlot::look] < 0)
            {
                if(anim.layers[AnimationPlayback::look_slot].graph)
                    anim.stop(AnimationPlayback::look_slot);
            } else
            {
                Vecf3 const body   = model->rotation * Vecf3{1.f, 0.f, 0.f};
                Vecf3 const from   = glm::dot(anim.aiming, anim.aiming) > 1e-6f
                                         ? anim.aiming
                                         : body;
                auto const  angles = [](Vecf3 const& v) {
                    return Vecf2{
                        std::atan2(v.y, v.x),
                        std::atan2(v.z, glm::length(Vecf2(v)))};
                };
                Vecf2 const at = angles(gaze) - angles(from);
                f32 const   yaw =
                    glm::mod(at.x + glm::pi<f32>(), glm::two_pi<f32>()) -
                    glm::pi<f32>();
                aim(anim.layers[AnimationPlayback::look_slot],
                    anim.graph,
                    st[UnitSlot::look],
                    st.look,
                    clamp_to(
                        at.y,
                        st.look.down_pitch_per_frame *
                            st.look.down_pitch_frame_count,
                        st.look.up_pitch_per_frame *
                            st.look.up_pitch_frame_count),
                    1.f,
                    clamp_to(
                        yaw,
                        st.look.right_yaw_per_frame * st.look.right_frame_count,
                        st.look.left_yaw_per_frame * st.look.left_frame_count));
            }
            frame(
                AnimationPlayback::emotion_slot,
                st[UnitSlot::emotions],
                std::max<f32>(anim.emotion, 0.f) / 30.f,
                anim.emotion >= 0 ? 1.f : 0.f);
        }
    }

    /* The graph's object animation follows an object function: its frame,
     * or its weight */
    void animate_objects(Proxy& p, BlamFiles<halo_version> const& files)
    {
        using controls_t  = blam::antr::object::function_controls_t;
        auto const& magic = files.container.magic;
        for(auto ent : p.template select<Model, AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            if(!anim.graph || anim.graph->objects.count == 0)
                continue;
            auto objects = anim.graph->objects.data(magic);
            auto clips   = anim.graph->animations.data(magic);
            if(!objects.has_value() || objects.value().empty() || !clips.has_value())
                continue;
            auto const& object = objects.value()[0];
            auto const  fn     = static_cast<u32>(object.function);
            i32 const   clip   = object.animation.animation;
            f32 const   value =
                fn < 4 ? ent.template get<Model>().object_function[fn] : -1.f;
            if(value < 0.f || clip < 0 || static_cast<size_t>(clip) >= clips.value().size())
                continue;
            /* Without units the idle picked is this same clip, running free */
            auto& idle = anim.layers[AnimationPlayback::base_slot];
            if(idle.graph == anim.graph && idle.animation == static_cast<u32>(clip) && !idle.paused)
                anim.stop(AnimationPlayback::base_slot);
            auto& layer = anim.layers[AnimationPlayback::object_slot];
            bool const by_frame = object.function_controls == controls_t::frame;
            if(layer.graph != anim.graph || layer.animation != static_cast<u32>(clip))
                layer = AnimationLayer{
                    .graph     = anim.graph,
                    .animation = static_cast<u32>(clip),
                    .loop      = !by_frame,
                    .paused    = by_frame,
                };
            auto const& animation = clips.value()[clip];
            if(by_frame)
                layer.time = value * std::max(animation.frame_count - 1, 0) / animation.frame_rate();
            layer.weight = by_frame ? 1.f : value;
        }
    }

    /* A custom base animation holds the unit's own movement off */
    bool custom_playing(u64 entity, AnimationPlayback const& anim)
    {
        auto it = m_custom.find(entity);
        if(it == m_custom.end())
            return false;
        for(u32 i = AnimationPlayback::base_slot;
            i < AnimationPlayback::base_slot + AnimationPlayback::base_slots;
            i++)
        {
            auto const& layer = anim.layers[i];
            if(layer.graph == it->second.graph &&
               layer.animation == it->second.animation && !layer.finished &&
               layer.target != 0.f)
                return true;
        }
        m_custom.erase(it);
        return false;
    }

    /* Each holder's left hand on its weapon's grip */
    void reach_for_held(Proxy& p, BlamFiles<halo_version> const& files)
    {
        if(m_reach_generation != files.load_generation)
        {
            m_reach_generation = files.load_generation;
            m_grips.clear();
        }
        for(u64 id : std::exchange(m_reaching, {}))
            if(auto* anim = p.template get<AnimationPlayback>(id))
                anim->reach.reset();
        for(auto ent : p.template select<HeldObject, Model>())
        {
            auto [held, model] = ent.components();
            auto*       anim   = p.template get<AnimationPlayback>(held.holder);
            auto const* body   = p.template get<Model>(held.holder);
            if(!held.shown || !anim || !body || !body->tag || !model.tag || held.node < 0)
                continue;
            /* A scripted animation already places the hands */
            if(custom_playing(held.holder, *anim))
                continue;
            auto [it, fresh] = m_grips.try_emplace({body->tag, model.tag});
            if(fresh)
                it->second = grip(*body->tag, *model.tag, held, files.container.magic);
            if(!it->second)
                continue;
            anim->reach = it->second;
            m_reaching.push_back(held.holder);
        }
    }

    /* Weapons mark where each kind of holder's left hand goes, "left hand
     * cyborg", "left hand marine": the one the body's model is named for */
    static std::optional<AnimationPlayback::reach_t> grip(
        blam::tag_t const& body, blam::tag_t const& weapon, HeldObject const& held, blam::map_ptr const& magic)
    {
        constexpr std::string_view prefix = "left hand";
        auto const                 name   = body.to_name().to_string(magic);
        auto const                 mod2   = weapon.data<blam::mod2::header<halo_version>>(magic);
        if(!mod2.has_value())
            return std::nullopt;
        auto markers = mod2.value()[0].markers.data(magic);
        if(!markers.has_value())
            return std::nullopt;
        std::string marker;
        for(auto const& m : markers.value())
        {
            std::string_view const label = m.name.str();
            if(!label.starts_with(prefix))
                continue;
            auto const kind = label.substr(prefix.size());
            if(kind.empty() ? marker.empty() : (kind.size() > 1 && name.find(kind.substr(1)) != std::string::npos))
                marker = std::string(label);
        }
        auto const target = marker.empty() ? std::nullopt : bind_marker_node(weapon, marker, magic);
        auto const bones  = body.data<blam::mod2::header<halo_version>>(magic);
        if(!target || !bones.has_value())
            return std::nullopt;
        auto const nodes = bones.value()[0].bones.data(magic);
        if(!nodes.has_value())
            return std::nullopt;
        /* The marker's frame is the hand's turned half about its x */
        AnimationPlayback::reach_t out{
            .anchor = static_cast<i16>(held.node),
            .target = held.offset * target->transform *
                      glm::mat4_cast(glm::angleAxis(glm::pi<f32>(), Vecf3{1.f, 0.f, 0.f})),
        };
        constexpr std::array<std::string_view, 3> arm{"bip01 l upperarm", "bip01 l forearm", "bip01 l hand"};
        for(size_t i = 0; i < nodes.value().size(); i++)
            for(size_t j = 0; j < arm.size(); j++)
                if(nodes.value()[i].name.str() == arm[j])
                    out.arm[j] = static_cast<i16>(i);
        if(std::ranges::find(out.arm, i16{-1}) != out.arm.end())
            return std::nullopt;
        return out;
    }

    bool owner_moving(u64 owner) const
    {
        auto const walker = m_walkers.find(owner);
        return walker != m_walkers.end() && glm::length(Vecf2(walker->second.velocity)) > walk_threshold;
    }

    /* First-person models return to idle once a requested clip ends */
    void animate_first_person(Proxy& p, BlamFiles<halo_version> const& files, f32 dt)
    {
        using fp_slot     = blam::antr::first_person_weapon;
        auto const& magic = files.container.magic;
        ++m_fp_frame;
        for(auto ent : p.template select<Attachment, AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            if(!anim.graph)
                continue;
            auto fp = anim.graph->first_person_weapons.data(magic);
            if(!fp.has_value() || fp.value().empty())
                continue;
            auto slots = fp.value()[0].animations.data(magic);
            if(!slots.has_value())
                continue;
            auto const clip = [&slots](size_t slot) {
                return slot < slots.value().size() ? slots.value()[slot].animation : i16{-1};
            };
            /* The weapon's state picks what the hands hold: vents open while
             * it cools, the charge while it is full, else idle */
            u64 const   owner = ent.template get<Attachment>().parent;
            auto const* equip = p.template get<BipedEquipment>(owner);
            auto const* gun     = equip ? equip->held(files.load_generation) : nullptr;
            bool const  venting = gun && gun->overheated;
            /* The hands and weapon sway with the walk: the graph's moving
             * overlay, weighted and paced by the owner's speed */
            if(i32 const sway = clip(fp_slot::moving); sway >= 0)
            {
                auto const walker = m_walkers.find(owner);
                f32 const  speed  = walker != m_walkers.end()
                                        ? glm::length(Vecf2(walker->second.velocity))
                                        : 0.f;
                f32 const moving =
                    std::clamp((speed - walk_threshold) / walk_threshold, 0.f, 1.f);
                auto& layer = anim.layers[AnimationPlayback::sway_slot];
                if(layer.graph != anim.graph || layer.animation != static_cast<u32>(sway))
                    layer = AnimationLayer{
                        .graph     = anim.graph,
                        .animation = static_cast<u32>(sway),
                        .weight    = 0.f,
                        .loop      = true,
                    };
                layer.target = moving;
                layer.fade   = 1.f / blend_time;
                layer.rate   = std::clamp(speed / stride_speed, .5f, 2.f);
            }
            first_person_lag(p, anim, owner, clip(fp_slot::overlays), dt);
            /* The ammunition overlay holds the frame of what is loaded: the
             * needler's needles leave as it fires, and sink and rise
             * through a reload */
            if(i32 const ammo = clip(fp_slot::ammunition); ammo >= 0 && gun)
                hold_ammunition(anim, static_cast<u32>(ammo), *equip, *gun, magic);
            if(bool& was = m_fp_venting[ent.id()]; venting != was)
            {
                was = venting;
                if(i32 const once = clip(venting ? fp_slot::overheating : fp_slot::o_h_exit);
                   once >= 0)
                {
                    apply(p, {.entity = ent.id(), .animation = once, .fade = blend_time});
                    continue;
                }
            }
            /* Left alone a while, the hands check the weapon over: one wait
             * for all of the owner's models, so hands and weapon start it on
             * the same frame */
            auto& idle = m_fp_idle[owner];
            if(idle.frame != m_fp_frame)
            {
                idle.frame  = m_fp_frame;
                idle.waited = std::exchange(idle.busy, false) ? 0.f : idle.waited + dt;
                idle.due    = idle.waited >= idle.wait;
                if(idle.due)
                {
                    idle.waited = 0.f;
                    idle.wait   = std::uniform_real_distribution<f32>(pose_wait_min, pose_wait_max)(m_pose_rng);
                }
            }
            /* Nor in a cutscene, where the hands aren't seen */
            auto const* cam      = p.template get<PlayerCamera>(owner);
            bool const  cutscene = cam && cam->cinematic && !cam->cinematic->theater;
            if(custom_playing(ent.id(), anim) || venting || (gun && gun->charging) || owner_moving(owner) || cutscene)
                idle.busy = true;
            else if(idle.due && clip(fp_slot::posing) >= 0)
            {
                apply(p, {.entity = ent.id(), .animation = clip(fp_slot::posing), .fade = blend_time});
                continue;
            }
            if(custom_playing(ent.id(), anim))
                continue;
            i32 const hold = venting                 ? clip(fp_slot::overheated)
                             : gun && gun->charging ? clip(fp_slot::overcharged)
                                                   : -1;
            if(i32 const pose = hold >= 0 ? hold : clip(fp_slot::idle); pose >= 0)
                anim.crossfade(anim.graph, static_cast<u32>(pose), blend_time);
        }
    }

    /* The hands trail the body: the graph's overlays clip is one pose per
     * direction, two frames to an axis (ahead/back, left/right, turning,
     * looking, falling), each weighted by how fast the owner moves that way
     * and posed the way the hands fall behind */
    void first_person_lag(Proxy& p, AnimationPlayback& anim, u64 owner, i32 clip, f32 dt)
    {
        auto const stop = [&anim] {
            for(u32 i = 0; i < AnimationPlayback::fp_sway_axes; i++)
                if(anim.layers[AnimationPlayback::fp_sway_slot + i].graph)
                    anim.stop(AnimationPlayback::fp_sway_slot + i);
        };
        auto const* cam = p.template get<PlayerCamera>(owner);
        /* A rider's hands go where the vehicle carries them */
        auto const* rider = p.template get<PlayerInfo>(owner);
        if(clip < 0 || !cam || (rider && rider->riding.vehicle))
            return stop();
        auto&       lag  = m_fp_lag[owner];
        Vecf3 const view = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
        f32 const   yaw  = std::atan2(view.y, view.x);
        f32 const   pitch = std::asin(std::clamp(view.z, -1.f, 1.f));
        Vecf2       turn{};
        if(lag.seen && dt > 0.f)
            turn = Vecf2(std::remainder(yaw - lag.yaw, glm::two_pi<f32>()), pitch - lag.pitch) / dt;
        lag.seen  = true;
        lag.yaw   = yaw;
        lag.pitch = pitch;
        /* A turn is jittery frame to frame; the hands ease after it */
        lag.turn += (turn - lag.turn) * (dt > 0.f ? 1.f - std::exp(-dt * lag_response) : 1.f);

        auto const  walker   = m_walkers.find(owner);
        Vecf3 const velocity = walker != m_walkers.end() ? walker->second.velocity : Vecf3{};
        Vecf2 const forward  = glm::dot(Vecf2(view), Vecf2(view)) > 1e-6f
                                   ? glm::normalize(Vecf2(view))
                                   : Vecf2{1.f, 0.f};
        Vecf2 const left{-forward.y, forward.x};
        /* Frames: 0/1 root back/ahead, 2/3 root left/right, 4/5 hands yawed
         * left/right, 6/7 hands pitched up/down, 8 root pulled back */
        struct axis_t
        {
            u32 positive, negative;
            f32 value, full;
        };
        axis_t const axes[AnimationPlayback::fp_sway_axes] = {
            {0, 1, glm::dot(Vecf2(velocity), forward), stride_speed},
            {3, 2, glm::dot(Vecf2(velocity), left), stride_speed},
            {5, 4, lag.turn.x, lag_turn_rate},
            {7, 6, lag.turn.y, lag_turn_rate},
            {8, 8, std::abs(velocity.z), lag_fall_speed},
        };
        for(u32 i = 0; i < AnimationPlayback::fp_sway_axes; i++)
        {
            auto const& axis   = axes[i];
            u32 const   slot   = AnimationPlayback::fp_sway_slot + i;
            auto&       layer  = anim.layers[slot];
            f32 const   weight = std::clamp(std::abs(axis.value) / axis.full, 0.f, 1.f);
            if(weight < 1e-3f)
            {
                if(layer.graph)
                    anim.stop(slot);
                continue;
            }
            if(layer.graph != anim.graph || layer.animation != static_cast<u32>(clip))
                layer = AnimationLayer{
                    .graph     = anim.graph,
                    .animation = static_cast<u32>(clip),
                    .loop      = false,
                    .paused    = true,
                };
            layer.time   = static_cast<f32>(axis.value >= 0.f ? axis.positive : axis.negative) / 30.f;
            layer.weight = weight;
        }
    }

    void hold_ammunition(
        AnimationPlayback&                    anim,
        u32                                   clip,
        BipedEquipment const&                 equip,
        BipedEquipment::weapon_t const&       gun,
        blam::map_ptr const&                  magic)
    {
        auto clips = anim.graph->animations.data(magic);
        if(!clips.has_value() || clip >= clips.value().size() || !gun.tag)
            return;
        auto weapon = gun.tag->template data<blam::scn::weapon>(magic);
        if(!weapon.has_value())
            return;
        auto triggers  = weapon.value()[0].triggers.data(magic);
        auto magazines = weapon.value()[0].magazines.data(magic);
        if(!triggers.has_value() || triggers.value().empty() || !magazines.has_value() ||
           triggers.value()[0].magazine < 0 ||
           static_cast<size_t>(triggers.value()[0].magazine) >= magazines.value().size())
            return;
        auto const& magazine = magazines.value()[triggers.value()[0].magazine];
        if(magazine.rounds_loaded_maximum <= 0)
            return;
        auto const share = [&magazine](u32 rounds) {
            return std::min(static_cast<f32>(rounds) / magazine.rounds_loaded_maximum, 1.f);
        };
        f32 loaded = share(gun.rounds_loaded);
        /* A reload sinks what is left, then raises what it loads */
        if(equip.reloading)
            loaded = equip.reload_progress < .5f
                         ? loaded * (1.f - 2.f * equip.reload_progress)
                         : share(gun.rounds_loaded + gun.rounds_total) * (2.f * equip.reload_progress - 1.f);
        auto const& animation = clips.value()[clip];
        auto&       layer     = anim.layers[AnimationPlayback::state_slot];
        layer.graph     = anim.graph;
        layer.animation = clip;
        layer.loop      = false;
        layer.paused    = true;
        layer.finished  = false;
        layer.weight    = 1.f;
        layer.time = loaded * std::max(animation.frame_count - 1, 0) / animation.frame_rate();
    }

    /* One-shot actions and overlays fade once they have played out */
    void end_actions(Proxy& p)
    {
        for(auto ent : p.template select<AnimationPlayback>())
        {
            auto& anim = ent.template get<AnimationPlayback>();
            for(auto slot :
                {AnimationPlayback::action_slot, AnimationPlayback::overlay_slot})
            {
                auto& layer = anim.layers[slot];
                if(layer.graph && layer.finished && layer.target != 0.f)
                {
                    layer.target = 0.f;
                    layer.fade   = 1.f / blend_time;
                }
            }
        }
    }

    void apply(Proxy& p, PlayModelAnimationEvent const& play)
    {
        auto* anim = p.template get<AnimationPlayback>(play.entity);
        if(!anim || !anim->graph)
            return;
        auto const* graph = play.graph ? play.graph : anim->graph;
        f32 const   fade  = play.fade > 0.f ? 1.f / play.fade : 0.f;

        if(play.animation < 0 && play.name.empty())
        {
            for(auto slot :
                {AnimationPlayback::action_slot, AnimationPlayback::overlay_slot})
                if(anim->layers[slot].graph)
                {
                    anim->layers[slot].target = 0.f;
                    anim->layers[slot].fade   = fade;
                }
            m_custom.erase(play.entity);
            return;
        }

        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        i32 const index =
            play.animation >= 0 ? play.animation : find(p, graph, play.name);
        auto anims = graph->animations.data(magic);
        if(index < 0 || !anims.has_value() ||
           static_cast<size_t>(index) >= anims.value().size())
        {
            cDebug("animation: no '{}' ({}) in graph", play.name, play.animation);
            return;
        }
        auto const animation = static_cast<u32>(index);

        AnimationLayer* layer = nullptr;
        switch(anims.value()[index].type)
        {
        case blam::antr::anim_type::base:
            layer = anim->crossfade(graph, animation, play.fade, play.loop);
            m_custom[play.entity] = {graph, animation};
            break;
        case blam::antr::anim_type::replacement:
            layer = &anim->layers[AnimationPlayback::action_slot];
            break;
        case blam::antr::anim_type::overlay:
            layer = &anim->layers[AnimationPlayback::overlay_slot];
            break;
        }
        if(!layer)
            return;
        if(layer->graph != graph || layer->animation != animation)
            *layer = AnimationLayer{
                .graph     = graph,
                .animation = animation,
                .weight    = fade > 0.f ? 0.f : play.weight,
            };
        layer->time     = play.time;
        layer->finished = false;
        layer->loop     = play.loop;
        layer->rate     = play.rate;
        layer->paused   = false;
        layer->target   = play.weight;
        layer->fade     = fade;
        if(layer->weight <= 0.f && fade <= 0.f)
            layer->weight = play.weight;
    }

    /* The label of what a player holds, which picks its animations */
    std::string held_label(Proxy& p, u64 id, BlamFiles<halo_version> const& files)
    {
        auto const* equip = p.template get<BipedEquipment>(id);
        auto const* held  = equip ? equip->held(files.load_generation) : nullptr;
        return held ? std::string(held->weapon->label.str()) : unarmed;
    }

    void toss(
        Proxy&                         p,
        u64                            id,
        blam::antr::header const*      graph,
        std::string const&             weapon,
        BlamFiles<halo_version> const& files)
    {
        if(i32 const clip = stance(p, graph, "stand", weapon)[Slot::throw_grenade]; clip >= 0)
            apply(p, {.entity = id, .animation = clip, .fade = .1f});
        first_person_clip(p, id, blam::antr::first_person_weapon::throw_grenade, files);
    }

    /* The same slot on each of a player's first-person models */
    void first_person_clip(
        Proxy&                                           p,
        u64                                              id,
        blam::antr::first_person_weapon::animation_idx_t slot,
        BlamFiles<halo_version> const&                   files)
    {
        auto const& magic = files.container.magic;
        for(auto ent : p.template select<Attachment, AnimationPlayback>())
        {
            auto const& anim = ent.template get<AnimationPlayback>();
            if(ent.template get<Attachment>().parent != id || !anim.graph)
                continue;
            auto fp = anim.graph->first_person_weapons.data(magic);
            if(!fp.has_value() || fp.value().empty())
                continue;
            auto slots = fp.value()[0].animations.data(magic);
            if(slots.has_value() && slots.value().size() > slot &&
               slots.value()[slot].animation >= 0)
                apply(p, {.entity = ent.id(), .animation = slots.value()[slot].animation, .fade = 0.f});
        }
    }

    void reload(
        Proxy&                          p,
        u64                             id,
        blam::antr::header const*       graph,
        std::string const&              weapon,
        BipedEquipment::weapon_t const* held,
        BlamFiles<halo_version> const&  files)
    {
        using fp_slot = blam::antr::first_person_weapon;
        if(i32 const clip = stance(p, graph, "stand", weapon)[WeaponSlot::reload_1];
           clip >= 0)
            apply(p, {.entity = id, .animation = clip, .fade = .1f});
        first_person_clip(
            p,
            id,
            held && held->rounds_loaded == 0 ? fp_slot::reload_empty : fp_slot::reload_full,
            files);
    }

    /* A body on foot kicks with each shot it fires, and swings its weapon's
     * own way with each strike */
    void recoil(Proxy& p, WeaponFireEvent const& shot, BlamFiles<halo_version> const& files)
    {
        auto const* info = p.template get<PlayerInfo>(shot.shooter);
        auto const* anim = p.template get<AnimationPlayback>(shot.shooter);
        if(shot.vehicle || shot.thrown || shot.gate || (info && info->riding.vehicle) || !anim || !anim->graph)
            return;
        /* Others' strikes swing as they wind up; the blow itself and their
         * shots leave the body as it is */
        if(!info && !shot.windup)
            return;
        auto const& clips = stance(p, anim->graph, "stand", held_label(p, shot.shooter, files));
        i32 clip = clips[shot.melee ? WeaponSlot::melee : WeaponSlot::fire_1];
        if(shot.melee && clip < 0)
            clip = clips[Slot::melee];
        auto anims = anim->graph->animations.data(files.container.magic);
        /* A base clip would stop a player walking */
        if(clip < 0 || !anims.has_value() ||
           static_cast<size_t>(clip) >= anims.value().size() ||
           (info && anims.value()[clip].type == blam::antr::anim_type::base))
            return;
        apply(p, {.entity = shot.shooter, .animation = clip, .fade = 0.f});
    }

    /* The animation called `name`, cached per graph */
    i32 find(Proxy& p, blam::antr::header const* graph, std::string const& name)
    {
        auto key = std::pair{graph, name};
        if(auto it = m_names.find(key); it != m_names.end())
            return it->second;
        auto& index = m_names[key];
        index       = -1;
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        if(auto anims = graph->animations.data(magic); anims.has_value())
            for(i32 i = 0; i < static_cast<i32>(anims.value().size()); i++)
                if(anims.value()[i].name.str() == name)
                {
                    index = i;
                    break;
                }
        return index;
    }

    /* Where an entity's feet are, or its model's origin */
    Vecf3 position_of(Proxy& p, u64 entity)
    {
        auto const* info = p.template get<PlayerInfo>(entity);
        auto const* cam  = p.template get<PlayerCamera>(entity);
        if(info && cam)
            return cam->camera.position -
                   Vecf3{0.f, 0.f, info->eye_height()};
        if(auto const* model = p.template get<Model>(entity))
            return model->position;
        return {};
    }

    /* Sound keys the clocks just passed, and feet that came down */
    void hear(Proxy& p, u64 entity, AnimationPlayback& anim)
    {
        if(anim.cue_count == 0 && !anim.footsteps)
            return;
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        /* A seat hears its first-person model at its ear, and not its own
         * body making the same sound */
        auto const* held   = p.template get<Attachment>(entity);
        auto const* owner  = held ? p.template get<PlayerInfo>(held->parent) : nullptr;
        auto const* self   = p.template get<PlayerInfo>(entity);
        bool const  at_ear = owner && owner->is_local_seat();
        if(self && self->is_local_seat() && !self->riding.vehicle && !dead(p, entity))
            anim.cue_count = 0;
        for(u32 i = 0; i < anim.cue_count && sounds; i++)
        {
            auto const& cue  = anim.cues[i];
            auto        refs = cue.graph->sound_refs.data(magic);
            if(!refs.has_value() ||
               static_cast<size_t>(cue.sound) >= refs.value().size())
                continue;
            blam::tagref_t const& sound = refs.value()[cue.sound].sound;
            if(!sound.valid())
                continue;
            SoundEvent     ev{.type = SoundEvent::play_sound};
            PlaySoundEvent play{
                .sound    = &sound,
                .position = at_ear ? PlaySoundEvent::in_hand : position_of(p, entity),
                .relative = at_ear,
            };
            sounds->inject(ev, &play);
        }
        anim.cue_count = 0;

        auto const* info = p.template get<PlayerInfo>(entity);
        auto        walker = m_walkers.find(entity);
        if(anim.footsteps && info && info->biped.footsteps &&
           walker != m_walkers.end())
        {
            auto&       physics = p.template subsystem<PhysicsBus>();
            Vecf3 const feet    = position_of(p, entity);
            for(auto foot :
                {AnimationPlayback::left_foot, AnimationPlayback::right_foot})
            {
                if(!(anim.footsteps & foot))
                    continue;
                Physics::Event       ev{Physics::Event::GroundProbe};
                Physics::GroundProbe probe{
                    .entity_id = entity,
                    .from      = feet + Vecf3{0.f, 0.f, .3f},
                    .to        = feet - Vecf3{0.f, 0.f, .4f},
                    .user      = walker->second.running ? running : walking,
                };
                physics.process(ev, &probe);
            }
        }
        anim.footsteps = AnimationPlayback::no_feet;
    }

    /* foot tag: effects[walk|run].materials[the shader's physics material] */
    void footstep(Proxy& p, Physics::GroundHit const& hit)
    {
        auto const* info = p.template get<PlayerInfo>(hit.entity_id);
        if(!info || !info->biped.footsteps || !hit.shader ||
           !hit.shader->valid())
            return;
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const& magic = files.container.magic;
        blam::tag_index_view<halo_version> index(files.container);
        auto shader = index.find(*hit.shader);
        if(shader == index.end())
            return;
        auto surface =
            (*shader).template data<blam::shader::radiosity_properties>(magic);
        auto feet = info->biped.footsteps->template data<
            blam::scn::material_effects>(magic);
        if(!surface.has_value() || !feet.has_value())
            return;
        auto effects = feet.value()[0].effects.data(magic);
        if(!effects.has_value() || hit.user >= effects.value().size())
            return;
        auto materials = effects.value()[hit.user].materials.data(magic);
        auto material  = static_cast<size_t>(surface.value()[0].physics);
        if(!materials.has_value() || material >= materials.value().size())
            return;
        blam::tagref_t const& sound = materials.value()[material].sound;
        if(!sound.valid())
            return;
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        if(!sounds)
            return;
        SoundEvent     ev{.type = SoundEvent::play_sound};
        PlaySoundEvent play{.sound = &sound, .position = hit.point};
        sounds->inject(ev, &play);
    }

    /* Foot tag effect slots, how fast a stride goes, how long blends take */
    static inline std::string const unarmed = "unarmed";
    static constexpr u32 walking        = 0;
    static constexpr u32 running        = 1;
    static constexpr f32 walk_threshold = .25f; /* wu/s */
    static constexpr f32 run_threshold  = 2.5f;
    static constexpr f32 stride_speed   = 1.5f;
    static constexpr f32 blend_time     = .15f; /* s */
    /* A graph's unit damages: soft and hard ping then kill, each by front, left,
     * right and back, each by 11 body parts (gut, chest, head first) */
    static constexpr size_t unit_damage_parts = 11;
    static constexpr size_t unit_damage_types = 4 * unit_damage_parts;
    u32                     m_ping_pick{0}; /*!< Steps through a ping's variants */
    static constexpr f32 lag_response   = 10.f; /* 1/s, how fast the hands follow a turn */
    static constexpr f32 lag_turn_rate  = 3.f;  /* rad/s at which the hands trail fully */
    static constexpr f32 lag_fall_speed = 4.f;  /* wu/s */
    static constexpr f32 land_blend_time = .08f;
    static constexpr f32 air_delay       = .1f; /* s off the ground */
    static constexpr f32 actor_gaze_hold = .25f; /* s an actor's aim outlasts its last renewal */
    static constexpr f32 default_aim_speed = 3.14159265f; /* rad/s, for units whose tag gives none */
    /* About a 1.4 wu drop under Halo's gravity */
    static constexpr f32 hard_landing_speed = 3.f; /* wu/s */

    struct walker_t
    {
        enum state_t : u8
        {
            ground,
            air,
            landing,
            dead,
        } state{ground};

        Vecf3 feet{};
        Vecf3 velocity{};
        f32   air_time{0.f};
        f32   fall_speed{0.f}; /* fastest descent this fall, wu/s */
        i32   land_animation{-1};
        bool  killed{false}; /*!< Dead by a unit damage clip, kept to its end */
        u8    pings{0};      /*!< BipedStatus::pings last flinched at */
        u8    dodges{0};     /*!< Actor::dodges last animated */
        u8    dodge{0};      /*!< AnimationPlayback::dodge last played */
        i32   ping_clip{-1}; /*!< the flinch it plays */
        bool  ping_hard{false};
        /* The seat it sits in, {0, -1} standing */
        std::pair<u64, i16> seat{0, -1};
        bool                entering{false};
        bool                exiting{false};
        /* Rider lean: last vehicle velocity, smoothed acceleration */
        Vecf3 vehicle_velocity{};
        Vecf3 lean{};
        bool  seen_vehicle{false};
        bool  hard_landing{false};
        bool  seen{false};
        bool  running{false};
        std::string weapon; /* the label its stance was last drawn for */
        bool        reloading{false};
        u16         reloads{0};
        bool        throwing{false};
    };
    struct custom_t
    {
        blam::antr::header const* graph{nullptr};
        u32                       animation{0};
    };

    std::unique_ptr<TickQueue>                   m_ticks;
    u32                                          m_generation{0};
    u32                                          m_frame{0};
    std::map<
        std::tuple<blam::antr::header const*, std::string, std::string>,
        stance_t>
        m_stances;
    std::map<std::pair<blam::antr::header const*, std::string>, i32> m_names;
    std::map<u64, walker_t>                      m_walkers;
    std::map<u64, custom_t>                      m_custom;
    std::set<u64>                                m_aimed; /* turrets a gunner turns */
    /* Left-hand grips by (body, weapon) model, and who reached last frame */
    std::map<std::pair<blam::tag_t const*, blam::tag_t const*>, std::optional<AnimationPlayback::reach_t>> m_grips;
    std::vector<u64> m_reaching;
    u32              m_reach_generation{0};
    std::vector<PlayModelAnimationEvent>         m_requests;
    std::map<u64, bool>                          m_fp_venting; /*!< By fp model */
    /*! Seconds the hands wait idle before checking the weapon */
    static constexpr f32 pose_wait_min = 12.f, pose_wait_max = 24.f;
    struct fp_idle_t
    {
        f32  waited{0.f};
        f32  wait{pose_wait_min};
        u64  frame{0};
        bool busy{false}; /*!< Some model of the owner's was, this frame */
        bool due{false};  /*!< Its models check the weapon this frame */
    };
    std::map<u64, fp_idle_t> m_fp_idle; /*!< By owner */
    u64                      m_fp_frame{0};
    std::minstd_rand         m_pose_rng;
    struct fp_lag_t
    {
        bool  seen{false};
        f32   yaw{0.f}, pitch{0.f};
        Vecf2 turn{}; /*!< Eased yaw and pitch rates, rad/s */
    };
    std::map<u64, fp_lag_t> m_fp_lag; /*!< By owner */
    std::vector<WeaponFireEvent>                 m_shots;
    std::shared_ptr<GameEventBus::queue_type<WeaponFireEvent>> m_fire_queue;
    std::map<u64, f32>                           m_wheel_turn;
    std::set<u64>                                m_blurred;

    /* Past the tag's blur speed the wheels show their ~blur permutation;
     * a little under it they come back */
    void blur_wheels(Proxy& p, u64 id, f32 speed, f32 blur_speed)
    {
        if(blur_speed <= 0.f)
            return;
        bool const was = m_blurred.contains(id);
        bool const now = speed > blur_speed * (was ? .9f : 1.f);
        if(now == was)
            return;
        if(now)
            m_blurred.insert(id);
        else
            m_blurred.erase(id);
        GameEvent           ev{.type = GameEvent::SetPermutation};
        SetPermutationEvent change{.object = id, .permutation = now ? "~blur" : "__base", .from = now ? "" : "~blur"};
        p.template subsystem<GameEventBus>().inject(ev, &change);
    }
    /* Steering pose per rad/s a hovercraft turns at */
    static constexpr f32 hover_lean = .3f;
    /* Acceleration that leans a rider all the way, and how fast it follows */
    static constexpr f32 lean_full = 4.f; /* wu/s^2 */
    static constexpr f32 lean_rate = 6.f; /* 1/s */
    std::vector<Physics::GroundHit>              m_steps;
};

void alloc_animation_controller(compo::EntityContainer& e)
{
    auto& controller   = e.register_subsystem_inplace<AnimationController>();
    controller.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    e.subsystem_cast<PhysicsBus>().addEventFunction<Physics::GroundHit>(
        0, [&controller](Physics::Event&, Physics::GroundHit* hit) {
            controller.m_steps.push_back(*hit);
        });
    e.subsystem_cast<GameEventBus>().addEventFunction<PlayModelAnimationEvent>(
        1024, [&controller](GameEvent&, PlayModelAnimationEvent* play) {
            controller.m_requests.push_back(*play);
        });
    controller.m_fire_queue =
        e.subsystem_cast<GameEventBus>().addQueuedEventFunction<WeaponFireEvent>(
            0, [&controller](GameEvent&, WeaponFireEvent* shot) {
                controller.m_shots.push_back(*shot);
            });
}
