#pragma once

#include <blam/common/mapping_function.h>
#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <limits>
#include <array>
#include <random>
#include <vector>

/* Particles as Halo 2 and 3 describe them, which Halo 1's fit inside: every
 * property is a curve of an input (the particle's age, a random number, an
 * effect scale ...) between a range input. Each game decodes its tags into
 * these and draws what step() leaves; `look` is that game's own index. */
namespace particles {

using libc_types::f32;
using libc_types::u32;
using libc_types::u8;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

/*! What a property reads; Halo 3's list, which the others map onto */
enum class input_t : u8
{
    particle_age,
    system_age,
    particle_random,
    system_random,
    particle_correlation_1,
    particle_correlation_2,
    particle_correlation_3,
    particle_correlation_4,
    system_correlation_1,
    system_correlation_2,
    emission_time,
    location_lod,
    game_time,
    effect_a,
    effect_b,
    particle_rotation,
    location_random,
    distance_from_emitter,
    explosion_animation,
    explosion_rotation,
    count,
};

using inputs_t = std::array<f32, static_cast<size_t>(input_t::count)>;

enum class modifier_t : u8
{
    none,
    plus,
    times,
};

struct property_t
{
    input_t                input{input_t::particle_age};
    input_t                range{input_t::particle_random};
    modifier_t             modifier{modifier_t::none};
    input_t                modifier_input{input_t::particle_age};
    blam::mapping_function curve{};

    static f32 read(inputs_t const& in, input_t i)
    {
        auto const at = static_cast<size_t>(i);
        return at < in.size() ? in[at] : 0.f;
    }

    f32 value(inputs_t const& in) const
    {
        f32 out = curve.scalar(read(in, input), read(in, range));
        switch(modifier)
        {
        case modifier_t::plus:
            return out + read(in, modifier_input);
        case modifier_t::times:
            return out * read(in, modifier_input);
        default:
            return out;
        }
    }

    Vecf4 color(inputs_t const& in) const
    {
        return curve.color(read(in, input), read(in, range));
    }
};

/*! A vector moved from one end to the other by its property */
struct vector_property_t
{
    property_t mapping;
    Vecf3      from{0.f};
    Vecf3      to{0.f};

    Vecf3 value(inputs_t const& in) const
    {
        return glm::mix(from, to, mapping.value(in));
    }
};

enum class shape_t : u8
{
    sprayer,
    disc,
    globe,
    implode,
    tube,
    halo,
    impact_contour,
    impact_area,
    debris,
    line,
    breakable_surface,
};

struct emitter_t
{
    shape_t           shape{shape_t::sprayer};
    vector_property_t offset;
    property_t        emission_radius;
    property_t        emission_angle; /*!< Degrees off the emitter's axis */
    property_t        starting_count;
    property_t        maximum_count; /*!< 0 = unlimited */
    property_t        emission_rate; /*!< Per second */
    property_t        lifespan;      /*!< Seconds */
    vector_property_t self_acceleration;
    property_t        initial_velocity;
    property_t        rotation;      /*!< Turns */
    property_t        rotation_rate; /*!< Turns per second */
    property_t        size;          /*!< World units */
    property_t        scale;
    property_t        tint;
    property_t        alpha;
    property_t        alpha_black_point; /*!< Base map alpha at or below it is clear */
    property_t        gravity; /*!< Times the world's; below 0 rises */
    property_t        drag;    /*!< Of its speed, per second */
};

constexpr f32 world_gravity = 9.81f / 3.048f; /*!< wu/s^2 */

/*! A particle system: one look and its emitters */
struct system_t
{
    u32                    look{0};
    f32                    duration{0.f}; /*!< Seconds its emitters run, as its effect event */
    f32                    rate_scale{1.f}; /*!< Emission rate to per second (Halo 2's is per tick) */
    bool                   ribbon{false};   /*!< A contrail: its particles joined in order */
    std::vector<emitter_t> emitters;
};

/*! What a game draws: a camera-facing sprite */
struct sprite_t
{
    Vecf3 position{0.f};
    Vecf3 velocity{0.f};
    Vecf3 axis{0.f, 0.f, 1.f}; /*!< Its travel, else the emitter's */
    f32   size{0.f};
    f32   rotation{0.f}; /*!< Radians */
    Vecf4 color{1.f};
    u32   look{0};
    f32   frame{0.f};       /*!< 0..1: which of its look's sprites */
    f32   black_point{0.f}; /*!< Base map alpha at or below it is clear */
};

/*! Running systems and their particles; deterministic per seed */
struct simulation_t
{
    struct particle_t
    {
        u32      system{0};
        u32      emitter{0};
        Vecf3    position{0.f};
        Vecf3    velocity{0.f};
        f32      age{0.f};
        f32      life{1.f};
        f32      frame{0.f}; /*!< Its sprite on a sheet, 0..1 */
        inputs_t in{};
    };

    struct running_t
    {
        system_t const* def{nullptr};
        u32             id{0};
        bool            riding{false}; /*!< Emits along what carries it, until stop() */
        Vecf3           position{0.f};
        Vecf3           axis{0.f, 0.f, 1.f};
        f32             age{0.f};
        f32             duration{0.f}; /*!< Seconds it keeps emitting */
        f32             effect_a{1.f}, effect_b{1.f};
        f32             system_random{0.f};
        std::vector<f32> owed; /*!< Fractional particles per emitter */
        std::vector<u32> alive;
    };

    std::vector<running_t>  systems;
    std::vector<particle_t> live;
    u32                     next_id{1};
    std::minstd_rand        rng{1};
    size_t                  budget{4096}; /*!< Particles alive at once */
    f32                     density{1.f}; /*!< Share of the tags' particles spawned, from the particles setting */

    f32 unit()
    {
        return std::uniform_real_distribution<f32>(0.f, 1.f)(rng);
    }

    inputs_t system_inputs(running_t const& s) const
    {
        inputs_t in{};
        in[size_t(input_t::system_age)]           = s.duration > 0.f ? std::min(s.age / s.duration, 1.f) : 0.f;
        in[size_t(input_t::system_random)]        = s.system_random;
        in[size_t(input_t::system_correlation_1)] = s.system_random;
        in[size_t(input_t::system_correlation_2)] = s.system_random;
        in[size_t(input_t::effect_a)]             = s.effect_a;
        in[size_t(input_t::effect_b)]             = s.effect_b;
        in[size_t(input_t::location_lod)]         = 1.f;
        return in;
    }

    /*! Starts `def` at `position`, emitting along `axis`; one that rides
     * on something emits until stop(). Its id, 0 when nothing started */
    u32 spawn(system_t const* def, Vecf3 const& position, Vecf3 const& axis, bool rides = false, f32 effect_a = 1.f, f32 effect_b = 1.f)
    {
        if(!def || def->emitters.empty())
            return 0;
        running_t s{
            .def           = def,
            .id            = next_id++,
            .position      = position,
            .axis          = glm::length(axis) > 0.f ? glm::normalize(axis) : Vecf3(0.f, 0.f, 1.f),
            .duration      = rides ? 0.f : def->duration,
            .effect_a      = effect_a,
            .effect_b      = effect_b,
            .system_random = unit(),
        };
        s.riding = rides;
        s.owed.assign(def->emitters.size(), 0.f);
        s.alive.assign(def->emitters.size(), 0);
        systems.push_back(std::move(s));
        auto&      running = systems.back();
        auto const in      = system_inputs(running);
        for(u32 e = 0; e < def->emitters.size(); e++)
        {
            i32 const count = static_cast<i32>(std::lround(def->emitters[e].starting_count.value(in) * density));
            for(i32 i = 0; i < count; i++)
                emit(static_cast<u32>(systems.size() - 1), e);
        }
        return running.id;
    }

    running_t* find(u32 id)
    {
        for(auto& s : systems)
            if(s.id == id)
                return &s;
        return nullptr;
    }

    /*! Carries a riding system from `from` to `to` over `seconds`, leaving
     * what it emits along the way; `ends` adds one at each end, so even a
     * flight over in a frame leaves a trail */
    void ride(u32 id, Vecf3 const& from, Vecf3 const& to, f32 seconds, bool first, bool last)
    {
        auto* found = find(id);
        if(!found)
            return;
        u32 const   index = static_cast<u32>(found - systems.data());
        Vecf3 const path  = to - from;
        if(glm::length(path) > 0.f)
            found->axis = glm::normalize(path);
        auto const in = system_inputs(*found);
        for(u32 e = 0; e < found->def->emitters.size(); e++)
        {
            auto at = [&](f32 t) {
                systems[index].position = from + path * t;
                emit(index, e);
            };
            if(first)
                at(0.f);
            f32& owed = systems[index].owed[e];
            owed += systems[index].def->emitters[e].emission_rate.value(in) * systems[index].def->rate_scale * seconds;
            u32 const count = static_cast<u32>(owed);
            for(u32 k = 0; k < count; k++)
                at((k + 1.f) / (count + 1.f));
            owed -= static_cast<f32>(count);
            if(last)
                at(1.f);
        }
        systems[index].position = to;
    }

    /*! Ends a riding system; its particles live out their lives */
    void stop(u32 id)
    {
        if(auto* s = find(id))
            s->riding = false;
    }

    /*! A direction within `degrees` of `axis` */
    Vecf3 cone(Vecf3 const& axis, f32 degrees)
    {
        f32 const   spread = glm::radians(std::clamp(degrees, 0.f, 180.f));
        f32 const   z      = 1.f - unit() * (1.f - std::cos(spread));
        f32 const   turn   = unit() * glm::two_pi<f32>();
        f32 const   r      = std::sqrt(std::max(1.f - z * z, 0.f));
        Vecf3 const helper = std::abs(axis.z) < .9f ? Vecf3(0.f, 0.f, 1.f) : Vecf3(1.f, 0.f, 0.f);
        Vecf3 const u      = glm::normalize(glm::cross(axis, helper));
        Vecf3 const v      = glm::cross(axis, u);
        return axis * z + (u * std::cos(turn) + v * std::sin(turn)) * r;
    }

    void emit(u32 system, u32 emitter)
    {
        if(live.size() >= static_cast<size_t>(static_cast<f32>(budget) * density))
            return;
        auto&       s   = systems[system];
        auto const& def = s.def->emitters[emitter];
        inputs_t    in  = system_inputs(s);
        if(f32 const most = def.maximum_count.value(in); most >= 1.f && s.alive[emitter] >= most)
            return;
        particle_t p{.system = system, .emitter = emitter};
        for(auto i : {input_t::particle_random,
                      input_t::particle_correlation_1,
                      input_t::particle_correlation_2,
                      input_t::particle_correlation_3,
                      input_t::particle_correlation_4,
                      input_t::location_random})
            in[size_t(i)] = unit();
        in[size_t(input_t::emission_time)] = in[size_t(input_t::system_age)];
        Vecf3 const dir = cone(s.axis, def.emission_angle.value(in));
        Vecf3       at  = s.position + def.offset.value(in);
        f32 const   radius = def.emission_radius.value(in);
        switch(def.shape)
        {
        case shape_t::globe:
        case shape_t::implode:
            at += cone(s.axis, 180.f) * radius * std::cbrt(unit());
            break;
        case shape_t::disc:
        case shape_t::halo:
        case shape_t::impact_area:
            at += glm::normalize(dir - s.axis * glm::dot(dir, s.axis) + Vecf3(1e-6f)) * radius *
                  (def.shape == shape_t::halo ? 1.f : std::sqrt(unit()));
            break;
        default:
            break;
        }
        f32 const speed = def.initial_velocity.value(in);
        p.position      = at;
        p.velocity      = (def.shape == shape_t::implode ? -dir : dir) * speed;
        p.life          = std::max(def.lifespan.value(in), 1e-3f);
        p.frame         = unit();
        p.in            = in;
        s.alive[emitter]++;
        live.push_back(p);
    }

    /*! Ages everything by `dt` seconds: emits, moves, retires */
    void step(f32 dt)
    {
        for(u32 i = 0; i < systems.size(); i++)
        {
            auto&     s    = systems[i];
            f32 const from = s.age;
            s.age += dt;
            /* The part of the frame before it stops emitting */
            f32 const span = std::min(s.age, s.duration) - from;
            if(span <= 0.f)
                continue;
            auto const in = system_inputs(s);
            for(u32 e = 0; e < s.def->emitters.size(); e++)
            {
                s.owed[e] += s.def->emitters[e].emission_rate.value(in) * s.def->rate_scale * span * density;
                for(; s.owed[e] >= 1.f; s.owed[e] -= 1.f)
                    emit(i, e);
            }
        }
        for(auto& p : live)
        {
            auto const& def = systems[p.system].def->emitters[p.emitter];
            p.age += dt;
            p.in[size_t(input_t::particle_age)] = std::min(p.age / p.life, 1.f);
            p.velocity += (def.self_acceleration.value(p.in) - Vecf3(0.f, 0.f, def.gravity.value(p.in) * world_gravity)) * dt;
            p.velocity *= std::exp(-std::max(def.drag.value(p.in), 0.f) * dt);
            p.position += p.velocity * dt;
        }
        for(auto& p : live)
            if(p.age >= p.life)
                systems[p.system].alive[p.emitter]--;
        std::erase_if(live, [](particle_t const& p) { return p.age >= p.life; });
        /* Systems done emitting with nothing left go; indices shift */
        std::vector<u32> remap(systems.size());
        std::vector<running_t> kept;
        for(u32 i = 0; i < systems.size(); i++)
        {
            bool const any = std::any_of(systems[i].alive.begin(), systems[i].alive.end(), [](u32 n) { return n > 0; });
            if(systems[i].riding || systems[i].age <= systems[i].duration || any)
            {
                remap[i] = static_cast<u32>(kept.size());
                kept.push_back(std::move(systems[i]));
            }
        }
        for(auto& p : live)
            p.system = remap[p.system];
        systems = std::move(kept);
    }

    /*! The live particles as sprites; a ribbon's as segments between them */
    void sprites(std::vector<sprite_t>& out) const
    {
        std::vector<particle_t const*> previous(systems.size(), nullptr);
        for(auto const& p : live)
        {
            if(systems[p.system].def->ribbon)
            {
                auto const& def  = systems[p.system].def->emitters[p.emitter];
                auto*&      from = previous[p.system];
                if(from)
                {
                    Vecf3 const span = p.position - from->position;
                    f32 const   gap  = glm::length(span);
                    Vecf4 const color(Vecf3(def.tint.color(p.in)), def.alpha.value(p.in));
                    if(gap > 1e-4f && color.a > 0.f)
                        out.push_back({
                            .position = (p.position + from->position) * .5f,
                            .velocity = span,
                            .axis     = span / gap,
                            .size     = def.size.value(p.in) * def.scale.value(p.in),
                            .color    = color,
                            .look     = systems[p.system].def->look,
                        });
                }
                from = &p;
                continue;
            }
            auto const& s   = systems[p.system];
            auto const& def = s.def->emitters[p.emitter];
            Vecf4 const color(Vecf3(def.tint.color(p.in)), def.alpha.value(p.in));
            if(color.a <= 0.f)
                continue;
            f32 const speed = glm::length(p.velocity);
            out.push_back({
                .position = p.position,
                .velocity = p.velocity,
                .axis     = speed > 1e-4f ? p.velocity / speed : s.axis,
                .size     = def.size.value(p.in) * def.scale.value(p.in),
                .rotation    = (def.rotation.value(p.in) + def.rotation_rate.value(p.in) * p.age) * glm::two_pi<f32>(),
                .color       = color,
                .look        = s.def->look,
                .frame       = p.frame,
                .black_point = std::clamp(def.alpha_black_point.value(p.in), 0.f, .99f),
            });
        }
    }

    void clear()
    {
        systems.clear();
        live.clear();
    }
};

} // namespace particles
