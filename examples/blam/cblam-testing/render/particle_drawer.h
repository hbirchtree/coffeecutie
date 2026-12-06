#pragma once

#include "../components.h"
#include "../game_events.h"
#include "../world/types.h"
#include "particle_sim.h"

#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>

#include <unordered_map>

/* Particles as the Halo 2 and 3 renderers draw them: each scene holds the
 * systems its map's effects spawn, and a drawer ages and draws them */
namespace particles {

/*! How a particle's quad stands, as h3_particle.vert numbers them; each
 * game's loader maps its own styles here */
enum class billboard_t : libc_types::i32
{
    screen_facing = 0,
    along_travel  = 2,
    across_travel = 3,
    upright       = 4,
    flat          = 5,
    triangles     = 7, /*!< Meshes and clipped decals, a record a vertex */
};

/*! Scaling what is behind by its colour, as most decals */
enum class multiply_t : libc_types::i32
{
    none,
    once,
    doubled,
};

/*! How a particle tag draws */
struct look_t
{
    world::Texture texture;
    f32     curve{2.f}; /*!< Gamma its base map is decoded with */
    bool    additive{true};
    billboard_t billboard{billboard_t::screen_facing};
    f32     stretch{0.f};         /*!< Lengthens along its travel by speed, as motion blur */
};

/*! A map's particles: systems, their looks, and the effects that spawn them */
struct library_t
{
    std::vector<system_t>                               systems;
    std::vector<look_t>                                 looks;
    std::unordered_map<libc_types::u32, std::vector<u32>> effects; /*!< effe tag to systems */

    void clear()
    {
        systems.clear();
        looks.clear();
        effects.clear();
    }
};

/*! Ages one game's particles and draws them into its scene target */
struct drawer_t
{
    using time_point = compo::time_point;

    simulation_t                           sim;
    std::vector<sprite_t>                  sprites;
    std::vector<Vecf4>                     texels;
    std::shared_ptr<gfx::texture_2d_t>     instances;
    std::shared_ptr<gfx::sampler_t>        instances_sampler;
    std::vector<gfx::draw_command::data_t> draw_data;
    libc_types::u32                        rows{0};
    libc_types::u32                        generation{~0u};
    time_point                             last{};

    std::shared_ptr<GameEventBus::queue_type<ImpactEffectEvent>> queue;
    std::vector<ImpactEffectEvent>                               impacts;

    /*! Takes `game`'s impact effects off the bus, for draw() to spawn */
    void listen(compo::EntityContainer& e, MapGameEvent::game_t game)
    {
        queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<ImpactEffectEvent>(
            0, [this, game](GameEvent&, ImpactEffectEvent* impact) {
                if(impact->effect.game == game)
                    impacts.push_back(*impact);
            });
    }

    struct target_t
    {
        gfx::api*                                   api{nullptr};
        std::shared_ptr<gfx::program_t> const&      program;
        std::shared_ptr<gfx::vertex_array_t> const& vertices;
        std::shared_ptr<gfx::rendertarget_t> const& target;
        typing::vector_types::Veci2                 size;
        std::shared_ptr<gfx::sampler_t> const&      white;
        f32                                         exposure{1.f};
    };

    void draw(library_t const& library, libc_types::u32 loaded, PlayerCamera const& camera, target_t const& out, time_point const& now)
    {
        using stage_t = typing::graphics::ShaderStage;
        using libc_types::i32;
        if(generation != loaded)
        {
            sim.clear();
            impacts.clear();
            generation = loaded;
        }
        if(queue)
            queue->poll();
        for(auto const& impact : std::exchange(impacts, {}))
            if(auto it = library.effects.find(impact.effect.tag); it != library.effects.end())
                for(u32 system : it->second)
                    sim.spawn(&library.systems[system], impact.position, impact.normal);
        f32 const dt = last == time_point{} ? 0.f : std::clamp(std::chrono::duration<f32>(now - last).count(), 0.f, .1f);
        last = now;
        sim.step(dt);
        sprites.clear();
        sim.sprites(sprites);
        if(sprites.empty() || !out.program || !out.api)
            return;
        std::stable_sort(sprites.begin(), sprites.end(), [](auto const& a, auto const& b) { return a.look < b.look; });

        /* Three texels a particle: position and size, colour, velocity and rotation */
        constexpr u32 width = 3 * 1024;
        size_t const  count = std::min(sprites.size(), sim.budget);
        u32 const     need  = static_cast<u32>((count * 3 + width - 1) / width);
        if(!instances || rows < need)
        {
            rows      = std::max<u32>(need, 2);
            instances = out.api->alloc_texture(gfx::textures::d2, typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA32F), 1);
            instances->alloc(size_3d<u32>{width, rows, 1});
            instances_sampler = instances->sampler();
            instances_sampler->alloc();
            instances_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
        }
        texels.assign(size_t(need) * width, Vecf4(0.f));
        for(size_t i = 0; i < count; i++)
        {
            auto const& s    = sprites[i];
            texels[i * 3]     = Vecf4(s.position, s.size);
            texels[i * 3 + 1] = s.color;
            texels[i * 3 + 2] = Vecf4(s.axis * std::max(glm::length(s.velocity), 1e-4f), s.rotation);
        }
        auto const* bytes = reinterpret_cast<libc_types::u8 const*>(texels.data());
        instances->upload(
            std::vector<libc_types::u8>(bytes, bytes + texels.size() * sizeof(Vecf4)),
            typing::vector_types::Veci2{0, 0},
            typing::vector_types::Veci2{static_cast<i32>(width), static_cast<i32>(need)},
            0);

        auto const& basis = camera.camera_.cached;
        Vecf3 const right = basis.right, up = basis.up;
        Vecf3 const eye   = camera.camera.position;
        i32         first = 0, billboard = 0;
        f32         curve = 2.f, stretch = 0.f, exposure = out.exposure;
        auto vert_u = gfx::make_uniform_list(
            stage_t::Vertex,
            gfx::uniform_pair<typing::vector_types::Matf4 const>{
                {"camera"}, semantic::SpanOne<const typing::vector_types::Matf4>(camera.matrix)},
            gfx::uniform_pair<Vecf3 const>{{"right"}, semantic::SpanOne<const Vecf3>(right)},
            gfx::uniform_pair<Vecf3 const>{{"up"}, semantic::SpanOne<const Vecf3>(up)},
            gfx::uniform_pair<const i32>{{"first_instance"}, semantic::SpanOne<const i32>(first)},
            gfx::uniform_pair<Vecf3 const>{{"eye"}, semantic::SpanOne<const Vecf3>(eye)},
            gfx::uniform_pair<const i32>{{"billboard"}, semantic::SpanOne<const i32>(billboard)},
            gfx::uniform_pair<const f32>{{"stretch"}, semantic::SpanOne<const f32>(stretch)});
        auto frag_u = gfx::make_uniform_list(
            stage_t::Fragment,
            gfx::uniform_pair<const f32>{{"exposure"}, semantic::SpanOne<const f32>(exposure)},
            gfx::uniform_pair<const f32>{{"diffuse_curve"}, semantic::SpanOne<const f32>(curve)});
        auto view = gfx::view_state{
            .view  = typing::vector_types::Veci4{0, 0, out.size.x, out.size.y},
            .depth = gfx::depth_state{.range = typing::vector_types::Vecd2{0.0, 1.0}, .reversed = true},
        };
        for(size_t from = 0; from < count;)
        {
            u32 const look = sprites[from].look;
            size_t    to   = from;
            while(to < count && sprites[to].look == look)
                to++;
            look_t const* style = look < library.looks.size() ? &library.looks[look] : nullptr;
            first               = static_cast<i32>(from);
            curve               = style ? style->curve : 2.f;
            billboard           = static_cast<i32>(style ? style->billboard : billboard_t::screen_facing);
            /* Motion blur as the games frame it: the distance of a 30 Hz frame */
            stretch       = style ? style->stretch / 30.f : 0.f;
            auto samplers = gfx::make_sampler_list(
                gfx::sampler_definition_t{stage_t::Vertex, {"instances", 0}, instances_sampler},
                gfx::sampler_definition_t{
                    stage_t::Fragment, {"diffuse", 1}, style && style->texture.sampler ? style->texture.sampler : out.white});
            draw_data.resize(1);
            draw_data[0].arrays    = {.count = 6, .offset = 0};
            draw_data[0].instances = {.count = static_cast<u32>(to - from), .offset = 0};
            out.api->submit(
                {
                    .program       = out.program,
                    .vertices      = out.vertices,
                    .render_target = out.target,
                    .call          = {.indexed = false, .instanced = true},
                    .data          = draw_data,
                },
                vert_u,
                frag_u,
                samplers,
                view,
                gfx::depth_extended_state{.depth_write = false},
                gfx::blend_state{.additive = !style || style->additive});
            from = to;
        }
    }
};

} // namespace particles
