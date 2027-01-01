#include "combat/projectiles.h"
#include "combat/landing.h"
#include "game/random.h"

#include <glm/gtx/rotate_vector.hpp>

#include "loading/blam_files.h"
#include "components.h"
#include "data.h"
#include "game/difficulty.h"
#include "game/game_mode.h"
#include "network/networking.h"
#include "world/object_functions.h"
#include "physics.h"
#include "game/save_state.h"
#include "selected_version.h"
#include "audio/sounds.h"
#include "ticks.h"

#include <blam/volta/blam_shaders.h>
#include <blam/volta/blam_unit.h>

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>

#include <random>
#include <set>

using ProjectileManifest = compo::SubsystemManifest<
    type_list_t<Projectile, Model, const ObjectPhysics, const PlayerInfo, const PlayerCamera, const BipedStatus, const Actor>,
    world::with_game_maps_t<
        const GameRandom,
        PhysicsBus,
        GameEventBus,
        const NetworkState,
        const GameState>,
    type_list_t<comp_app::EventBus<SoundEvent>>>;

struct ProjectileSystem
    : compo::RestrictedSubsystem<ProjectileSystem, ProjectileManifest>
{
    using type  = ProjectileSystem;
    using Proxy = compo::proxy_of<ProjectileManifest>;

    using proj_t     = blam::scn::projectile;
    using flight_t   = blam::projectile_flight_t;
    using response_t = flight_t::response_t;
    using starts_t   = flight_t::timer_starts_t;
    using material_t = blam::shader::radiosity_properties::physics_material;

    ProjectileSystem()
    {
        this->priority = 903;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        p.template subsystem<GameRandom>().sync(m_rng, m_random_seen, "projectiles");
        if(auto const generation = files(p).load_generation; generation != m_generation)
        {
            m_generation = generation;
            m_motions.clear();
        }
        for(auto ent : p.template select<Projectile>())
            if(auto& flight = ent.template get<Projectile>(); !flight.motion && flight.id.valid())
            {
                flight.motion = motion_of(p, flight.id);
                if(flight.motion && flight.motion->timer_starts == starts_t::immediately)
                    start_timer(flight);
            }
        m_blast_queue->poll();
        for(auto const& blast : std::exchange(m_blasts, {}))
            thrown(p, blast);
        /* Spent last frame */
        std::set<u64> spent;
        for(auto ent : p.template select<Projectile>())
            if(ent.template get<Projectile>().spent)
                spent.insert(ent.id());
        for(auto const& tick : m_ticks->take())
            for(auto ent : p.template select<Projectile, Model>())
            {
                auto [flight, model] = ent.components();
                if(!flight.spent && (!flight.motion || !fly(p, flight, model, tick.seconds)))
                    flight.spent = true;
            }
        hum(p);
        if(spent.empty())
            return;
        std::set<u64> doomed = spent;
        for(auto id : spent)
            if(auto const* model = p.template get<Model>(id))
                for(auto const& part : model->parts)
                    doomed.insert(part.id());
        p.remove_entity_if([&doomed](compo::Entity const& e) {
            return doomed.contains(e.id);
        });
    }

    /* How a projectile flies, read from its tag once a map */
    std::shared_ptr<flight_t const> motion_of(Proxy& p, GameTag<blam::tag_class_t::proj> const& id)
    {
        auto [it, fresh] = m_motions.try_emplace(id.key());
        if(fresh)
            world::with_map(p, id.game, [&](auto const& map) {
                using map_t = std::decay_t<decltype(map)>;
                if(auto const proj = world::lookup<typename world::game_of<map_t>::projectile>(map, id))
                    it->second = std::make_shared<flight_t const>(flight_of(*proj, map));
            });
        return it->second;
    }

    /* f(map, proj) for another game's projectile; not called for Halo 1's */
    template<typename F>
    void with_other(Proxy& p, Projectile const& flight, F&& f)
    {
        if(flight.tag)
            return;
        world::with_map(p, flight.id.game, [&](auto const& map) {
            using map_t = std::decay_t<decltype(map)>;
            if constexpr(world::game_of<map_t>::game != MapGameEvent::halo1)
                if(auto const proj = world::lookup<typename world::game_of<map_t>::projectile>(map, flight.id))
                    f(map, *proj);
        });
    }

    /* What it carries as it flies, a nuke's whistle: its looping sound
     * attachments, at it, until it is spent */
    void hum(Proxy& p)
    {
        auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>();
        if(!sounds)
            return;
        auto const&   magic = files(p).container.magic;
        std::set<u64> flying;
        for(auto ent : p.template select<Projectile, Model>())
        {
            auto [flight, model] = ent.components();
            if(flight.spent || !model.origin_object)
                continue;
            flying.insert(ent.id());
            auto [it, fresh] = m_hums.try_emplace(ent.id());
            if(fresh)
                if(auto object = model.origin_object->template data<blam::scn::object>(magic); object.has_value())
                    if(auto attachments = object.value()[0].attachments.data(magic); attachments.has_value())
                        for(size_t j = 0; j < attachments.value().size() && j < 16; j++)
                        {
                            auto const& sound = static_cast<blam::tagref_t const&>(attachments.value()[j].type);
                            if(!sound.matches(blam::tag_class_t::lsnd))
                                continue;
                            u64 const      loop = hum_base | (ent.id() << 4) | j;
                            auto const     scale = static_cast<size_t>(attachments.value()[j].primary_scale);
                            SoundEvent     ev{.type = SoundEvent::play_sound, .entity_id = loop};
                            PlaySoundEvent play{.sound = &sound, .position = model.position, .looping = true};
                            sounds->inject(ev, &play);
                            it->second.push_back({loop, scale});
                        }
            for(auto const [loop, scale] : it->second)
            {
                SoundEvent       ev{.type = SoundEvent::update_sound, .entity_id = loop};
                f32 const        value = scale == 0 || scale > 4 ? -1.f : std::clamp(model.object_function[scale - 1], 0.f, 1.f);
                UpdateSoundEvent update{.position = model.position, .gain = 1.f, .scale = value};
                sounds->inject(ev, &update);
            }
        }
        for(auto it = m_hums.begin(); it != m_hums.end();)
        {
            if(flying.contains(it->first))
            {
                ++it;
                continue;
            }
            for(auto const [loop, scale] : it->second)
            {
                SoundEvent ev{.type = SoundEvent::stop_sound, .entity_id = loop};
                sounds->inject(ev, nullptr);
            }
            it = m_hums.erase(it);
        }
    }

    void drive_functions(Proxy& p, Projectile const& flight, Model& model)
    {
        proj_t const& tag       = *flight.tag;
        auto          functions = tag.functions.data(files(p).container.magic);
        if(!functions.has_value() || functions.value().empty())
            return;
        std::array<f32, 4> in{};
        for(size_t i = 0; i < in.size(); i++)
            switch(tag.function_inputs[i])
            {
            case 1: /* range remaining */
                in[i] = tag.maximum_range > 0.f ? 1.f - std::min(flight.travelled / tag.maximum_range, 1.f) : 1.f;
                break;
            case 2: /* time remaining */
                in[i] = flight.timer < 0.f ? 1.f : tag.timer.y > 0.f ? std::clamp(flight.timer / tag.timer.y, 0.f, 1.f) : 0.f;
                break;
            default:
                break;
            }
        model.object_function = blam_functions::evaluate_all(functions.value(), in, flight.age);
    }

    /* One step of flight; false once it is spent */
    bool fly(Proxy& p, Projectile& flight, Model& model, f32 dt)
    {
        proj_t const*   tag    = flight.tag;
        flight_t const& motion = *flight.motion;
        flight.age += dt;
        flight.end = model.position;
        /* Its functions drive its animation, change colours and attachments */
        if(tag)
            drive_functions(p, flight, model);
        if(flight.combined)
            return false;

        if(flight.timer >= 0.f)
        {
            flight.timer -= dt;
            if(flight.timer <= 0.f)
            {
                /* Stuck in something, it hurts that, not what is near */
                if(flight.attached && flight.attached_to)
                    hit(p, flight, model, {flight.attached_to, model.position, {0, 0, 1}}, true);
                /* Loose, its blast goes up, not whichever way it rolled to;
                 * stuck, it faces out as it stuck */
                Vecf3 const facing = flight.attached ? model.rotation * Vecf3{1.f, 0.f, 0.f} : Vecf3{0.f, 0.f, 1.f};
                return detonate(p, flight, model.position, facing, surface_below(p, flight, model.position, -facing));
            }
        }
        /* Gone off on its own, its effect faces the way it does */
        if(motion.maximum_range > 0.f && flight.travelled >= motion.maximum_range)
            return detonate(
                p, flight, model.position, model.rotation * Vecf3{1.f, 0.f, 0.f}, {});

        /* Speed eases from initial to final over the range, until it bounces */
        f32 const speed = glm::length(flight.velocity);
        if(flight.bounces == 0 && speed > 0.f &&
           motion.initial_velocity != motion.final_velocity && motion.maximum_range > 0.f)
        {
            f32 const along =
                std::min(flight.travelled / motion.maximum_range, 1.f);
            /* Negative tag speeds fire backwards; the heading is set */
            flight.velocity *=
                std::abs(glm::mix(motion.initial_velocity, motion.final_velocity, along)) / speed;
        }
        if(flight.resting)
            return true;
        if(flight.attached)
        {
            /* Stuck to a unit, it goes where the unit goes */
            if(auto const* host = flight.attached_to ? p.template get<Model>(flight.attached_to) : nullptr)
                place(flight, model, Vecf3(host->placed() * Vecf4(flight.attach_offset, 1.f)));
            return true;
        }
        flight.velocity.z -= halo_gravity * motion.gravity * dt;
        seek(p, flight, model.position, dt);

        Vecf3 const from = model.position;
        Vecf3 const to   = from + flight.velocity * dt;
        Physics::Event   ev{Physics::Event::Raycast};
        /* A vehicle's shot passes its own shooter, who may sit in its path */
        Physics::Raycast ray{
            .from            = from,
            .to              = to,
            .ignore          = flight.owner,
            .ignore_also     = flight.shooter,
            .through_corpses = !hitscan(flight),
        };
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        for(auto const& corpse : ray.corpses)
            hit(p, flight, model, {corpse.entity_id, corpse.point, corpse.normal, corpse.part, corpse.head});

        fly_by(p, flight, from, ray.hit ? ray.point : to);
        flight.end = ray.hit ? ray.point : to;
        if(!ray.hit)
        {
            flight.travelled += glm::distance(from, to);
            place(flight, model, to);
            return true;
        }
        flight.travelled += glm::distance(from, ray.point);
        return impact(p, flight, model, ray);
    }

    bool impact(
        Proxy&                  p,
        Projectile&             flight,
        Model&                  model,
        Physics::Raycast const& ray)
    {
        i16 const                   material = material_of(p, flight, ray);
        flight_t::material_t const& response = flight.motion->on(material);

        response_t what = response.response;
        /* The potential response takes over where the tag conditions it:
         * against (or away from) units, within a speed or an angle to the
         * surface, or a fraction of the time */
        if(response.conditional)
        {
            bool const unit      = ray.entity_id != 0 && is_unit(p, ray.entity_id);
            f32 const  speed     = glm::length(flight.velocity);
            f32 const  incidence =
                std::acos(std::clamp(-glm::dot(direction(flight), ray.normal), -1.f, 1.f));
            bool apply = (!response.only_units || unit) && (!response.never_units || !unit);
            if(response.velocity.y > 0.f)
                apply = apply && speed >= response.velocity.x &&
                        speed <= response.velocity.y;
            if(response.angle.y > 0.f)
                apply = apply && incidence >= response.angle.x &&
                        incidence <= response.angle.y;
            if(response.skip_fraction > 0.f)
                apply = apply && std::uniform_real_distribution<f32>(0.f, 1.f)(m_rng) >=
                                     response.skip_fraction;
            if(apply)
                what = response.potential;
        }
        /* Along what it fell onto: it slides, without a clatter each
         * step, and settles once slow */
        if(what == response_t::reflect && level(p, ray) &&
           -glm::dot(flight.velocity, ray.normal) < rest_speed)
        {
            Vecf3 const along = flight.velocity - ray.normal * glm::dot(flight.velocity, ray.normal);
            flight.velocity   = along * (1.f - response.parallel_friction);
            place(flight, model, ray.point + ray.normal * surface_gap);
            if(glm::length(flight.velocity) < rest_speed)
            {
                flight.velocity = {};
                flight.resting  = true;
                start_timer(flight);
            }
            return true;
        }
        if(!level(p, ray))
            struck(p, flight, model, ray);
        landed(p, flight, material, ray, what);

        switch(what)
        {
        case response_t::reflect: {
            Vecf3 const n      = ray.normal;
            Vecf3 const v      = flight.velocity;
            Vecf3 const normal = n * glm::dot(v, n);
            Vecf3 const along  = v - normal;
            f32 const   keep_n =
                1.f - response.perpendicular_friction;
            f32 const keep_t =
                1.f - response.parallel_friction;
            flight.velocity = along * keep_t - normal * keep_n;
            flight.bounces++;
            if(auto const starts = flight.motion->timer_starts;
               starts == starts_t::after_first_bounce ||
               (starts == starts_t::after_first_bounce_off_floor && n.z > floor_slope))
                start_timer(flight);
            /* Off the surface a little, so the next step starts clear */
            place(flight, model, ray.point + n * surface_gap);
            if(glm::length(flight.velocity) < rest_speed)
            {
                flight.velocity = {};
                start_timer(flight);
            }
            return true;
        }
        case response_t::attach:
            flight.velocity = {};
            flight.attached = true;
            place(flight, model, ray.point + ray.normal * surface_gap);
            if(auto const* host = ray.entity_id ? p.template get<Model>(ray.entity_id) : nullptr)
            {
                flight.attached_to   = ray.entity_id;
                flight.attach_offset = Vecf3(glm::inverse(host->placed()) * Vecf4(model.position, 1.f));
                if(super_combine(p, flight, *host))
                    return false;
            }
            start_timer(flight);
            return true;
        case response_t::overpenetrate:
            if(!level(p, ray))
            {
                flight.owner = ray.entity_id;
                place(flight, model, ray.point);
                return true;
            }
            [[fallthrough]];
        case response_t::detonate:
            return detonate(p, flight, ray.point, ray.normal, {material, true});
        case response_t::disappear:
        default:
            /* Gone, yet a shot with a detonation of its own still sets it
             * off: fuel rods, charged plasma */
            if(flight.tag && flight.tag->detonation_effect.valid())
                return detonate(p, flight, ray.point, ray.normal, {});
            return false;
        }
    }

    /* The surface struck, in its own game's terms */
    i16 material_of(Proxy& p, Projectile const& flight, Physics::Raycast const& ray)
    {
        return static_cast<i16>(flight.tag ? static_cast<i32>(struck_material(p, ray, files(p))) : static_cast<i32>(ray.material_type));
    }

    /* The level, whichever game's body holds it */
    static bool level(Proxy& p, Physics::Raycast const& ray)
    {
        return ray.entity_id == 0 ||
               (!p.template get<Model>(ray.entity_id) && !p.template get<PlayerInfo>(ray.entity_id));
    }

    static bool hitscan(Projectile const& flight)
    {
        return flight.tag && Projectile::hitscan(*flight.tag);
    }

    /* Halo 1's answer to landing on a material */
    proj_t::material_response_t const* response_of(Proxy& p, Projectile const& flight, i16 material)
    {
        auto responses = flight.tag->material_responses.data(files(p).container.magic);
        return responses.has_value() && material >= 0 && static_cast<size_t>(material) < responses.value().size()
                   ? &responses.value()[static_cast<size_t>(material)]
                   : nullptr;
    }

    /* What landing somewhere sounds and looks like */
    void landed(Proxy& p, Projectile const& flight, i16 material, Physics::Raycast const& ray, response_t what)
    {
        if(flight.tag)
        {
            if(auto const* response = response_of(p, flight, material))
                play(p, response->default_effect, ray.point, ray.normal, {}, &flight, direction(flight));
            return;
        }
        /* A detonation shows its own */
        using slot_t = blam::landing_effect_t;
        if(what == response_t::detonate)
            return;
        slot_t const slot = what == response_t::reflect         ? slot_t::bounce
                            : what == response_t::attach        ? slot_t::attach
                            : what == response_t::overpenetrate ? slot_t::overpenetrate
                                                                : slot_t::fizzle;
        with_other(p, flight, [&](auto const& map, auto const& proj) {
            landing::land_on(p, map, proj, material, ray.point, ray.normal, direction(flight), slot);
        });
    }

    /* Its whizz, once, where it passes nearest a local player it was not
     * fired by */
    void fly_by(Proxy& p, Projectile& flight, Vecf3 const& from, Vecf3 const& to)
    {
        if(flight.flew_by || !flight.tag || !flight.tag->flyby_sound.valid())
            return;
        Vecf3 const step   = to - from;
        f32 const   length = glm::dot(step, step);
        for(auto ent : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, cam] = ent.components();
            if(info.is_remote() || !cam.is_active() || ent.id() == flight.shooter ||
               ent.id() == flight.owner)
                continue;
            Vecf3 const ear = cam.camera.position;
            f32 const   t =
                length > 0.f ? std::clamp(glm::dot(ear - from, step) / length, 0.f, 1.f) : 0.f;
            Vecf3 const nearest = from + step * t;
            if(glm::distance(nearest, ear) > flyby_reach)
                continue;
            flight.flew_by = true;
            if(auto* sounds = p.template service<comp_app::EventBus<SoundEvent>>())
            {
                SoundEvent     ev{.type = SoundEvent::play_sound};
                PlaySoundEvent play{
                    .sound    = &static_cast<blam::tagref_t const&>(flight.tag->flyby_sound),
                    .position = nearest,
                };
                sounds->inject(ev, &play);
            }
            return;
        }
    }

    /* A biped or a vehicle: what a grenade sticks to */
    /* A guided projectile turns toward the unit it was fired at, as fast
     * as its tag lets it */
    void seek(Proxy& p, Projectile& flight, Vecf3 const& from, f32 dt)
    {
        f32 rate = flight.motion->guided_velocity;
        if(!flight.target || rate <= 0.f)
            return;
        /* The Flood's home on players only as well as the difficulty lets them */
        if(auto const* actor = p.template get<Actor>(flight.shooter);
           actor && actor->team == static_cast<u16>(blam::scn::unit::team_t::flood) && p.template get<PlayerInfo>(flight.target))
            rate *= difficulty_scale(
                difficulty_block(p.template subsystem<BlamFiles<halo_version>>()),
                &blam::globals::difficulty::guidance_vs_player,
                p.template subsystem<GameState>().difficulty);
        auto const* target = p.template get<Model>(flight.target);
        auto const* status = p.template get<BipedStatus>(flight.target);
        if(!target || (status && status->dead))
        {
            flight.target = 0;
            return;
        }
        f32 const speed = glm::length(flight.velocity);
        Vecf3 const to  = target->position + Vecf3{0.f, 0.f, aim_height(p, *target)} - from;
        if(speed < 1e-4f || glm::dot(to, to) < 1e-6f)
            return;
        Vecf3 const have  = flight.velocity / speed;
        Vecf3 const want  = glm::normalize(to);
        f32 const   angle = std::acos(std::clamp(glm::dot(have, want), -1.f, 1.f));
        f32 const   turn  = rate * dt;
        Vecf3 const axis  = glm::cross(have, want);
        if(angle <= turn || glm::dot(axis, axis) < 1e-8f)
            flight.velocity = (angle <= turn ? want : have) * speed;
        else
            flight.velocity = glm::rotate(have, turn, glm::normalize(axis)) * speed;
    }

    /* The middle of a biped, so a grunt is not overshot; other targets by a
     * fixed height */
    f32 aim_height(Proxy& p, Model const& target)
    {
        if(!target.origin_object || !target.origin_object->matches(blam::tag_class_t::bipd))
            return seek_height;
        auto biped = target.origin_object->template data<blam::scn::biped>(files(p).container.magic);
        return biped.has_value() ? biped.value()[0].middle() : seek_height;
    }

    bool is_unit(Proxy& p, u64 id)
    {
        if(p.template get<PlayerInfo>(id))
            return true;
        auto const* physics = p.template get<ObjectPhysics>(id);
        return physics && (physics->upright || physics->drive);
    }

    /* Hits on bodies, from the authority's copy; bullets fired as hitscan
     * were resolved when the trigger was pulled */
    void struck(
        Proxy&                  p,
        Projectile const&       flight,
        Model const&            model,
        Physics::Raycast const& ray)
    {
        if(hitscan(flight))
            return;
        hit(p, flight, model, {ray.entity_id, ray.point, ray.normal, ray.part, ray.head});
    }

    /* Where on what a projectile lands */
    struct mark_t
    {
        u64   entity{0};
        Vecf3 point{};
        Vecf3 normal{};
        i16   part{-1};
        bool  head{false};
    };

    /* Does its impact's damage, or `stuck` its attached detonation's */
    void hit(Proxy& p, Projectile const& flight, Model const& model, mark_t const& mark, bool stuck = false)
    {
        if(p.template subsystem<NetworkState>().replica)
            return;
        auto const* target  = p.template get<PlayerInfo>(mark.entity);
        auto const* shooter = p.template get<PlayerInfo>(flight.shooter);
        ObjectHitEvent hit{
            .target     = mark.entity,
            .shooter    = flight.shooter,
            .power      = flight.power,
            .target_player =
                target ? target->player_idx : ObjectHitEvent::no_player,
            .shooter_player =
                shooter ? shooter->player_idx : ObjectHitEvent::no_player,
            .point     = mark.point,
            .normal    = mark.normal,
            .direction = direction(flight),
            .part      = mark.part,
            .head      = mark.head,
        };
        if(flight.tag)
        {
            blam::tagref_t const& damage = stuck ? static_cast<blam::tagref_t const&>(flight.tag->attached_detonation_damage)
                                                 : static_cast<blam::tagref_t const&>(flight.tag->impact_damage);
            if(!damage.valid())
                return;
            hit.damage = damage;
            if(model.origin_object)
                hit.projectile = model.origin_object->as_ref();
        } else
        {
            hit.amount = 0.f;
            with_other(p, flight, [&](auto const& map, auto const& proj) {
                auto const damage = stuck ? attached_damage(proj, map) : shot_damage(proj, map);
                hit.amount        = glm::mix(damage.damage.x, damage.damage.y, roll());
                hit.kind          = damage.kind;
            });
            if(hit.amount <= 0.f)
                return;
        }
        GameEvent ev{.type = GameEvent::ObjectHit};
        p.template subsystem<GameEventBus>().inject(ev, &hit);
    }

    /* Within a damage's range */
    f32 roll()
    {
        return std::uniform_real_distribution<f32>(0.f, 1.f)(m_rng);
    }

    /* Enough of a super-combining kind stuck in one unit go off together,
     * as one super detonation in its middle */
    bool super_combine(Proxy& p, Projectile const& flight, Model const& host)
    {
        if(!flight.tag ||
           (flight.tag->projectile_flags & proj_t::flags_t::has_super_combining_explosion) ==
               proj_t::flags_t::none ||
           !flight.tag->super_detonation.valid())
            return false;
        std::vector<Projectile*> stuck;
        for(auto ent : p.template select<Projectile>())
        {
            auto& other = ent.template get<Projectile>();
            if(&other != &flight && other.attached && !other.combined &&
               other.attached_to == flight.attached_to && other.tag == flight.tag)
                stuck.push_back(&other);
        }
        if(stuck.size() + 1 < super_combine_count)
            return false;
        for(auto* other : stuck)
            other->combined = true;
        play(p, flight.tag->super_detonation, host.position + Vecf3{0.f, 0.f, aim_height(p, host)}, {0, 0, 1}, {},
             &flight);
        return true;
    }

    /* The surface a detonation is on, if any */
    struct surface_t
    {
        i16  material{-1};
        bool found{false};
    };

    /* What it lies on as it goes off; the struck path has it from its impact */
    surface_t surface_below(Proxy& p, Projectile const& flight, Vecf3 const& at, Vecf3 const& down)
    {
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from           = at,
            .to             = at + down * ground_reach,
            .ignore         = flight.owner,
            .structure_only = true,
        };
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        if(!ray.hit)
            return {};
        return {material_of(p, flight, ray), true};
    }

    /* Plays its own detonation, and what the material adds to it: dirt
     * kicked up, sparks off metal */
    bool detonate(Proxy& p, Projectile const& flight, Vecf3 const& at, Vecf3 const& normal, surface_t const& surface)
    {
        if(flight.tag)
        {
            blam::tagref_t const& own = flight.tag->detonation_effect;
            play(p, own, at, normal, {}, &flight);
            if(auto const* response = surface.found ? response_of(p, flight, surface.material) : nullptr;
               response && response->detonation_effect.valid() && response->detonation_effect.tag_id != own.tag_id)
                play(p, response->detonation_effect, at, normal, {}, &flight);
            return false;
        }
        with_other(p, flight, [&](auto const& map, auto const& proj) {
            for(auto const* effect : detonation_effects(proj, map, surface.found))
                landing::play_effect(p, map, *effect, at, normal, -normal);
            if(surface.found)
                landing::land_on(p, map, proj, surface.material, at, normal, -normal);
            landing::explode(p, map, proj, at, flight.shooter, roll());
        });
        return false;
    }

    /* What falls is thrown by a blast, as on every peer; what flies straight
     * or is stuck somewhere stays its course */
    void thrown(Proxy& p, Physics::Blast const& blast)
    {
        f32 const inner = std::min(blast.radius.x, blast.radius.y);
        for(auto ent : p.template select<Projectile, Model>())
        {
            auto [flight, model] = ent.components();
            if(!flight.motion || flight.spent || flight.attached || flight.motion->gravity <= 0.f)
                continue;
            Vecf3 const away = model.position - blast.position;
            f32 const   d    = glm::length(away);
            if(d > blast.radius.y)
                continue;
            f32 const scale =
                d <= inner ? 1.f : 1.f - (d - inner) / std::max(blast.radius.y - inner, 1e-3f);
            Vecf3 dir = d > 1e-3f ? away / d : Vecf3{0, 0, 1};
            /* Thrown up off the ground, not slid along it */
            if(blast.speed > 0.f && dir.z < blast_lean)
            {
                Vecf2 const flat = Vecf2(dir);
                dir = glm::normalize(
                    Vecf3(glm::length(flat) > 1e-3f ? glm::normalize(flat) : Vecf2{1, 0}, 1.f));
            }
            flight.velocity += dir * (blast.speed * scale);
            flight.resting = false;
        }
    }

    /* Once; a zero timer means it never goes off by itself */
    void start_timer(Projectile& flight)
    {
        Vecf2 const timer = flight.motion->timer;
        if(flight.timer >= 0.f || timer.y <= 0.f)
            return;
        flight.timer = std::uniform_real_distribution<f32>(
            std::min(timer.x, timer.y), timer.y)(m_rng);
    }

    void place(Projectile const& flight, Model& model, Vecf3 const& at)
    {
        model.position = at;
        if(flight.motion->oriented)
        {
            Vecf3 const dir = direction(flight);
            if(glm::length(dir) > 0.f)
                model.rotation =
                    glm::angleAxis(std::atan2(dir.y, dir.x), Vecf3{0, 0, 1}) *
                    glm::angleAxis(
                        -std::asin(std::clamp(dir.z, -1.f, 1.f)),
                        Vecf3{0, 1, 0});
        }
        model.update_matrix();
    }

    static Vecf3 direction(Projectile const& flight)
    {
        f32 const speed = glm::length(flight.velocity);
        return speed > 0.f ? flight.velocity / speed : Vecf3{};
    }

    /* The structure's shader says; bodies go by what they are */
    void play(
        Proxy&                p,
        blam::tagref_t const& effect,
        Vecf3 const&          at,
        Vecf3 const&          direction,
        Vecf3 const&          velocity,
        Projectile const*     shot     = nullptr,
        Vecf3 const&          incident = {})
    {
        if(!effect.valid())
            return;
        GameEvent        ev{.type = GameEvent::SpawnEffect};
        SpawnEffectEvent spawn{
            .effect    = effect,
            .position  = at,
            .direction = direction,
            .velocity  = velocity,
            .shooter   = shot ? shot->shooter : 0,
            .power     = shot ? shot->power : 1.f,
            .incident  = incident,
        };
        p.template subsystem<GameEventBus>().inject(ev, &spawn);
    }

    BlamFiles<halo_version> const& files(Proxy& p)
    {
        return p.template subsystem<BlamFiles<halo_version>>();
    }

    static constexpr f32 halo_gravity     = 9.81f / 3.048f; /* wu/s^2 */
    static constexpr f32 floor_slope      = .5f;  /* Least upward normal of a floor */
    static constexpr f32 surface_gap      = .01f;
    static constexpr f32 ground_reach     = .3f; /* How far below a detonation the ground counts */
    static constexpr f32 seek_height      = .6f; /* wu above a non-biped's origin aimed for */
    static constexpr size_t super_combine_count = 7; /* stuck in one unit */
    static constexpr f32 rest_speed       = .3f; /* wu/s */
    static constexpr f32 flyby_reach      = 1.5f; /* wu, from the ear */
    static constexpr u64 hum_base         = 0x50524f4a00000000ULL; /* 'PROJ' */
    /*! Its looping sounds and their scale sources, by projectile */
    std::map<u64, std::vector<std::pair<u64, size_t>>> m_hums;
    static constexpr f32 blast_lean       = .7071f; /* sin 45 */

    std::map<u64, std::shared_ptr<flight_t const>> m_motions; /*!< By tag, of the map loaded as `m_generation` */
    u32                        m_generation{0};

    std::minstd_rand           m_rng{std::random_device{}()};

    libc_types::u32 m_random_seen{0}; /*!< GameRandom generation it was seeded for */
    std::unique_ptr<TickQueue> m_ticks;
    std::shared_ptr<PhysicsBus::queue_type<Physics::Blast>> m_blast_queue;
    std::vector<Physics::Blast>                             m_blasts;

    friend void alloc_projectiles(compo::EntityContainer& e);
};

void alloc_projectiles(compo::EntityContainer& e)
{
    auto& projectiles = e.register_subsystem_inplace<ProjectileSystem>();
    /* Shots in flight, grenades and casings lying about go on a restore */
    e.subsystem_cast<SaveState>().on_restore([](compo::EntityContainer& e) {
        std::set<u64> doomed;
        for(auto const& ent : e.select<Model>())
        {
            auto const& model = ent.template get<Model>();
            bool const  spent = e.get<Projectile>(ent.id()) ||
                               (model.tag && model.tag->matches(blam::tag_class_t::garb));
            if(!spent)
                continue;
            doomed.insert(ent.id());
            for(auto const& part : model.parts)
                doomed.insert(part.id());
        }
        e.remove_entity_if([&doomed](compo::Entity const& entity) { return doomed.contains(entity.id); });
    });
    projectiles.m_ticks =
        std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
    projectiles.m_blast_queue =
        e.subsystem_cast<PhysicsBus>().addQueuedEventFunction<Physics::Blast>(
            0, [&projectiles](Physics::Event&, Physics::Blast* blast) {
                projectiles.m_blasts.push_back(*blast);
            });
}
