#pragma once

#include "../components.h"
#include "../game_events.h"
#include "../world/decal_clip.h"
#include "../world/types.h"
#include "particle_sim.h"

#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>

#include <numeric>
#include <random>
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
    bool    ribbon{false};        /*!< Contrail segments: as long as the gap they span */
    /*! Palettized: the base map indexes `palette`, and `alpha_map` shapes the billboard */
    bool           palettized{false};
    world::Texture palette;
    world::Texture alpha_map;
    bool           hidden{false}; /*!< Not drawn */
    f32            distortion{0.f}; /*!< Above 0: bends the scene behind it this much, instead of colour */
    multiply_t     multiply{multiply_t::none};
    i32            model{-1};   /*!< Model particles: into library_t::models, drawn as meshes */
    /*! The base map's sprites on a sheet: left, right, top, bottom; each
     * particle draws one, the whole map without any */
    std::vector<typing::vector_types::Vecf4> sprites;
};

/*! Sprites strung behind what carries them, as a light volume's */
struct volume_t
{
    struct sprite_t
    {
        f32   back{0.f}; /*!< World units behind the head */
        f32   size{0.f};
        Vecf4 color{1.f};
    };

    u32                   look{0};
    std::vector<sprite_t> sprites;
};

/*! A model particle's triangles, object space, with their coordinates */
struct model_t
{
    std::vector<Vecf3> positions;
    std::vector<Vecf2> uv;
};

/*! A mark an effect leaves on the surface it lands on */
struct decal_t
{
    u32   look{0};
    Vecf2 radius{0.f};
    Vecf2 lifespan{0.f};
    Vecf2 decay{0.f};
    Vecf3 color_lower{1.f};
    Vecf3 color_upper{1.f};
};

/*! A map's particles: systems, their looks, and the effects that spawn them */
struct library_t
{
    std::vector<system_t>                                 systems;
    std::vector<model_t>                                  models;
    std::vector<decal_t>                                  decals;
    std::unordered_map<libc_types::u32, std::vector<u32>> decals_of;    /*!< effe tag to decals */
    world::decal_surfaces_t                               surfaces;     /*!< What decals are clipped to */

    /*! A collision mesh's triangles, for decals to lie on */
    void add_surfaces(world::CollisionMesh const& mesh)
    {
        for(size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
            surfaces.add({mesh.vertices[mesh.indices[i]], mesh.vertices[mesh.indices[i + 1]], mesh.vertices[mesh.indices[i + 2]]});
    }
    std::vector<look_t>                                   looks;
    std::vector<volume_t>                                 volumes;
    std::unordered_map<libc_types::u32, std::vector<u32>> effects;      /*!< effe tag to systems */
    std::unordered_map<libc_types::u32, std::vector<u32>> volumes_of;   /*!< MGS2 tag to volumes */

    void clear()
    {
        systems.clear();
        models.clear();
        decals.clear();
        decals_of.clear();
        surfaces.clear();
        looks.clear();
        volumes.clear();
        effects.clear();
        volumes_of.clear();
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

    std::shared_ptr<GameEventBus::queue_type<ImpactEffectEvent>>     queue;
    std::shared_ptr<GameEventBus::queue_type<ProjectileFlightEvent>> flight_queue;
    std::vector<ImpactEffectEvent>                                   impacts;
    std::vector<ProjectileFlightEvent>                               launches;

    /*! A projectile in the air: where it is, and the systems riding on it */
    struct flight_t
    {
        Vecf3            position{0.f};
        Vecf3            direction{0.f, 0.f, 1.f};
        f32              remaining{0.f}; /*!< World units to where it lands */
        f32              speed{0.f};
        bool             started{false};
        std::vector<u32> riders;
        std::vector<u32> volumes; /*!< Into library_t::volumes */
    };

    std::vector<flight_t> flights;
    std::optional<Vecf3>  muzzle; /*!< The local view model's barrel, world space, this frame */

    /*! A decal lying on a surface, square across its normal */
    struct mark_t
    {
        Vecf3 position{0.f};
        Vecf3 normal{0.f, 0.f, 1.f};
        Vecf3 color{1.f};
        f32   size{0.f};
        f32   rotation{0.f};
        f32   age{0.f};
        f32   lifespan{0.f};
        f32   decay{0.f};
        u32   look{0};
        f32   frame{0.f};
        /*! Clipped to the surfaces it covers; empty draws the square */
        std::vector<Vecf3> positions;
        std::vector<Vecf2> uv;
    };

    /*! A clipped mark's corner, drawn as a record of its own */
    struct corner_t
    {
        Vecf3 position{0.f};
        Vecf2 uv{0.f};
        Vecf4 color{1.f};
        u32   look{0};
        f32   frame{0.f};
    };

    static constexpr size_t max_marks     = 256;
    static constexpr f32    mark_facing   = .3f; /*!< Surfaces turned further away are not marked */
    std::vector<corner_t>   corners;
    static constexpr f32    mark_lift = .005f; /*!< Off the surface, against z-fighting */

    std::vector<mark_t> marks;
    std::mt19937        mark_random{0xdeca1};

    void mark(library_t const& library, ImpactEffectEvent const& impact)
    {
        auto it = library.decals_of.find(impact.effect.tag);
        if(it == library.decals_of.end())
            return;
        auto between = [this](Vecf2 const& r) { return glm::mix(r.x, r.y, std::uniform_real_distribution<f32>(0.f, 1.f)(mark_random)); };
        for(u32 index : it->second)
        {
            auto const& decal = library.decals[index];
            if(marks.size() >= max_marks)
                marks.erase(marks.begin());
            mark_t m{
                .position = impact.position + impact.normal * mark_lift,
                .normal   = impact.normal,
                .color    = glm::mix(decal.color_lower, decal.color_upper, between({0.f, 1.f})),
                .size     = 2.f * between(decal.radius),
                .rotation = between({0.f, glm::two_pi<f32>()}),
                .lifespan = between(decal.lifespan),
                .decay    = between(decal.decay),
                .look     = decal.look,
                .frame    = between({0.f, 1.f}),
            };
            if(!library.surfaces.empty() && m.size > 0.f)
            {
                Vecf3 const n      = glm::normalize(impact.normal);
                Vecf3 const helper = std::abs(n.z) < .9f ? Vecf3(0.f, 0.f, 1.f) : Vecf3(1.f, 0.f, 0.f);
                Vecf3 const x      = glm::normalize(glm::cross(n, helper)), y = glm::cross(n, x);
                Vecf3 const t      = x * std::cos(m.rotation) + y * std::sin(m.rotation);
                world::clip_decal(library.surfaces, impact.position, n, t, glm::cross(n, t), m.size * .5f, mark_lift, mark_facing, m.positions, m.uv, true);
            }
            marks.push_back(std::move(m));
        }
    }

    /* Model particles become their model's triangles, tumbling about the
     * axis across their travel and scaled by their size */
    void tumble_models(library_t const& library)
    {
        std::erase_if(sprites, [&](sprite_t const& s) {
            look_t const* style = s.look < library.looks.size() ? &library.looks[s.look] : nullptr;
            if(!style || style->model < 0 || static_cast<size_t>(style->model) >= library.models.size())
                return false;
            auto const& model = library.models[static_cast<size_t>(style->model)];
            Vecf3 const side  = glm::cross(s.axis, Vecf3(0.f, 0.f, 1.f));
            Vecf3 const turn  = glm::length(side) > 1e-3f ? glm::normalize(side) : Vecf3(1.f, 0.f, 0.f);
            Matf4 const frame = glm::translate(Matf4(1.f), s.position) * glm::mat4_cast(glm::angleAxis(s.rotation, turn)) *
                                glm::scale(Matf4(1.f), Vecf3(s.size));
            for(size_t i = 0; i < model.positions.size(); i++)
                corners.push_back({Vecf3(frame * Vecf4(model.positions[i], 1.f)), model.uv[i], s.color, s.look, s.frame});
            return true;
        });
    }

    /* Marks age and fade over their decay, then go */
    void age_marks(f32 dt)
    {
        for(auto& m : marks)
        {
            m.age += dt;
            f32 const fade = m.age <= m.lifespan ? 1.f : 1.f - (m.age - m.lifespan) / std::max(m.decay, 1e-3f);
            if(fade <= 0.f)
                continue;
            if(!m.positions.empty())
            {
                for(size_t i = 0; i < m.positions.size(); i++)
                    corners.push_back({m.positions[i], m.uv[i], Vecf4(m.color, fade), m.look, m.frame});
                continue;
            }
            sprites.push_back({
                .position = m.position,
                .velocity = m.normal,
                .axis     = m.normal,
                .size     = m.size,
                .rotation = m.rotation,
                .color    = Vecf4(m.color, fade),
                .look     = m.look,
                .frame    = m.frame,
            });
        }
        std::erase_if(marks, [](mark_t const& m) { return m.age > m.lifespan + m.decay; });
    }

    /*! Takes `game`'s impact effects off the bus, for draw() to spawn */
    void listen(compo::EntityContainer& e, MapGameEvent::game_t game)
    {
        queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<ImpactEffectEvent>(
            0, [this, game](GameEvent&, ImpactEffectEvent* impact) {
                if(impact->effect.game == game)
                    impacts.push_back(*impact);
            });
        flight_queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<ProjectileFlightEvent>(
            0, [this, game](GameEvent&, ProjectileFlightEvent* launch) {
                if(launch->effect.game == game)
                    launches.push_back(*launch);
            });
    }

    /*! Starts and moves projectiles in flight, their riders with them */
    void fly(library_t const& library, f32 dt)
    {
        for(auto const& launch : std::exchange(launches, {}))
        {
            auto       it      = library.effects.find(launch.effect.tag);
            auto const volumes = library.volumes_of.find(launch.effect.tag);
            if((it == library.effects.end() && volumes == library.volumes_of.end()) || launch.speed <= 0.f)
                continue;
            Vecf3 const from = launch.from_view && muzzle ? *muzzle : launch.from;
            Vecf3 const path = launch.to - from;
            f32 const   span = glm::length(path);
            if(span <= 0.f)
                continue;
            flight_t flight{
                .position  = from,
                .direction = path / span,
                .remaining = span,
                .speed     = launch.speed,
            };
            if(it != library.effects.end())
                for(u32 system : it->second)
                    if(u32 id = sim.spawn(&library.systems[system], from, flight.direction, true))
                        flight.riders.push_back(id);
            if(volumes != library.volumes_of.end())
                flight.volumes = volumes->second;
            flights.push_back(std::move(flight));
        }
        for(auto& flight : flights)
        {
            bool const  first = !flight.started;
            Vecf3 const from  = flight.position;
            f32 const   step  = std::min(flight.speed * dt, flight.remaining);
            flight.position += flight.direction * step;
            flight.remaining -= step;
            flight.started = true;
            bool const last = flight.remaining <= 0.f;
            for(u32 id : flight.riders)
            {
                sim.ride(id, from, flight.position, flight.speed > 0.f ? step / flight.speed : 0.f, first, last);
                if(last)
                    sim.stop(id);
            }
        }
        std::erase_if(flights, [](flight_t const& flight) { return flight.remaining <= 0.f; });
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
        /*! The opaque scene this frame, for distortion; none hides it */
        std::shared_ptr<gfx::sampler_t>             scene{};
    };

    bool distorting{false}; /*!< Distortion was drawn last frame: the scene must be copied for it */

    void draw(library_t const& library, libc_types::u32 loaded, PlayerCamera const& camera, target_t const& out, time_point const& now)
    {
        using stage_t = typing::graphics::ShaderStage;
        using libc_types::i32;
        if(generation != loaded)
        {
            sim.clear();
            marks.clear();
            impacts.clear();
            launches.clear();
            flights.clear();
            generation = loaded;
        }
        if(queue)
            queue->poll();
        if(flight_queue)
            flight_queue->poll();
        for(auto const& impact : std::exchange(impacts, {}))
        {
            if(auto it = library.effects.find(impact.effect.tag); it != library.effects.end())
                for(u32 system : it->second)
                {
                    /* A ripple across the shot (shields) faces the shooter, the rest leave the surface */
                    look_t const* style = library.systems[system].look < library.looks.size() ? &library.looks[library.systems[system].look] : nullptr;
                    bool const    faces = style && style->distortion > 0.f && style->billboard == billboard_t::across_travel && glm::length(impact.incoming) > 1e-4f;
                    sim.spawn(&library.systems[system], impact.position, faces ? -glm::normalize(impact.incoming) : impact.normal);
                }
            mark(library, impact);
        }
        f32 const dt = last == time_point{} ? 0.f : std::clamp(std::chrono::duration<f32>(now - last).count(), 0.f, .1f);
        last = now;
        fly(library, dt);
        sim.step(dt);
        sprites.clear();
        corners.clear();
        age_marks(dt);
        sim.sprites(sprites);
        tumble_models(library);
        /* Light volumes string out behind their flights */
        for(auto const& flight : flights)
            for(u32 v : flight.volumes)
                if(v < library.volumes.size())
                    for(auto const& sprite : library.volumes[v].sprites)
                        sprites.push_back({
                            .position = flight.position - flight.direction * sprite.back,
                            .velocity = flight.direction * flight.speed,
                            .axis     = flight.direction,
                            .size     = sprite.size,
                            .color    = sprite.color,
                            .look     = library.volumes[v].look,
                        });
        distorting = std::ranges::any_of(sprites, [&](sprite_t const& s) {
            return s.look < library.looks.size() && library.looks[s.look].distortion > 0.f;
        });
        if((sprites.empty() && corners.empty()) || !out.program || !out.api)
            return;
        std::stable_sort(sprites.begin(), sprites.end(), [](auto const& a, auto const& b) { return a.look < b.look; });
        /* Whole triangles of one look stay together */
        std::vector<u32> order(corners.size() / 3);
        std::iota(order.begin(), order.end(), 0u);
        std::stable_sort(order.begin(), order.end(), [this](u32 a, u32 b) { return corners[a * 3].look < corners[b * 3].look; });

        /* Three texels a particle: position and size, colour, velocity and rotation */
        /* Four texels a record: position and size, colour, motion and rotation, sprite and black point */
        constexpr u32 stride  = 4;
        constexpr u32 width   = stride * 1024;
        size_t const  count   = std::min(sprites.size(), sim.budget);
        size_t const  records = count + corners.size();
        u32 const     need    = static_cast<u32>((records * stride + width - 1) / width);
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
            texels[i * stride]     = Vecf4(s.position, s.size);
            texels[i * stride + 1] = s.color;
            texels[i * stride + 2] = Vecf4(s.axis * std::max(glm::length(s.velocity), 1e-4f), s.rotation);
            texels[i * stride + 3] = Vecf4(s.frame, s.black_point, 0.f, 0.f);
        }
        for(size_t k = 0; k < order.size() * 3; k++)
        {
            auto const&  c = corners[order[k / 3] * 3 + k % 3];
            size_t const i = count + k;
            texels[i * stride]     = Vecf4(c.position, 0.f);
            texels[i * stride + 1] = c.color;
            texels[i * stride + 2] = Vecf4(c.uv, 0.f, 0.f);
            texels[i * stride + 3] = Vecf4(c.frame, 0.f, 0.f, 0.f);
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
        i32         first = 0, billboard = 0, palettized = 0, multiply = 0;
        f32         distortion = 0.f;
        Vecf2 const screen{static_cast<f32>(out.size.x), static_cast<f32>(out.size.y)};
        constexpr size_t                                 max_sprites = 16;
        std::array<typing::vector_types::Vecf4, max_sprites> sprite_rects{};
        i32                                              sprite_count = 0;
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
            gfx::uniform_pair<const f32>{{"stretch"}, semantic::SpanOne<const f32>(stretch)},
            gfx::uniform_pair<const i32>{{"sprite_count"}, semantic::SpanOne<const i32>(sprite_count)},
            gfx::uniform_pair<typing::vector_types::Vecf4 const>{
                {"sprites", 17}, semantic::Span<const typing::vector_types::Vecf4>(sprite_rects.data(), sprite_rects.size())});
        auto frag_u = gfx::make_uniform_list(
            stage_t::Fragment,
            gfx::uniform_pair<const f32>{{"exposure"}, semantic::SpanOne<const f32>(exposure)},
            gfx::uniform_pair<const f32>{{"diffuse_curve"}, semantic::SpanOne<const f32>(curve)},
            gfx::uniform_pair<const i32>{{"palettized"}, semantic::SpanOne<const i32>(palettized)},
            gfx::uniform_pair<const i32>{{"multiply"}, semantic::SpanOne<const i32>(multiply)},
            gfx::uniform_pair<const f32>{{"distortion", 34}, semantic::SpanOne<const f32>(distortion)},
            gfx::uniform_pair<Vecf2 const>{{"screen", 36}, semantic::SpanOne<const Vecf2>(screen)});
        auto view = gfx::view_state{
            .view  = typing::vector_types::Veci4{0, 0, out.size.x, out.size.y},
            .depth = gfx::depth_state{.range = typing::vector_types::Vecd2{0.0, 1.0}, .reversed = true},
        };
        /* One look's records, from `from` to `to`: instanced quads, or a vertex each */
        auto submit = [&](u32 look, size_t from, size_t to, bool mesh) {
            look_t const* style = look < library.looks.size() ? &library.looks[look] : nullptr;
            if(style && (style->hidden || (style->distortion > 0.f && !out.scene)))
                return;
            distortion = style ? style->distortion : 0.f;
            first               = static_cast<i32>(from);
            palettized          = style && style->palettized ? 1 : 0;
            multiply            = style ? static_cast<i32>(style->multiply) : 0;
            sprite_count = style ? static_cast<i32>(std::min(style->sprites.size(), max_sprites)) : 0;
            for(i32 k = 0; k < sprite_count; k++)
                sprite_rects[static_cast<size_t>(k)] = style->sprites[static_cast<size_t>(k)];
            curve               = style ? style->curve : 2.f;
            billboard           = static_cast<i32>(mesh                    ? billboard_t::triangles
                                                   : !style         ? billboard_t::screen_facing
                                                   : style->ribbon ? billboard_t::along_travel
                                                                    : style->billboard);
            /* Motion blur as the games frame it: the distance of a 30 Hz frame */
            stretch       = style ? (style->ribbon ? 1.f : style->stretch / 30.f) : 0.f;
            auto samplers = gfx::make_sampler_list(
                gfx::sampler_definition_t{stage_t::Vertex, {"instances", 0}, instances_sampler},
                gfx::sampler_definition_t{
                    stage_t::Fragment, {"diffuse", 1}, style && style->texture.sampler ? style->texture.sampler : out.white},
                gfx::sampler_definition_t{
                    stage_t::Fragment, {"palette", 2}, style && style->palette.sampler ? style->palette.sampler : out.white},
                gfx::sampler_definition_t{
                    stage_t::Fragment, {"alpha_map", 3}, style && style->alpha_map.sampler ? style->alpha_map.sampler : out.white},
                gfx::sampler_definition_t{stage_t::Fragment, {"scene", 4}, out.scene ? out.scene : out.white});
            draw_data.resize(1);
            draw_data[0].arrays    = {.count = mesh ? static_cast<u32>(to - from) : 6u, .offset = 0};
            draw_data[0].instances = {.count = mesh ? 1u : static_cast<u32>(to - from), .offset = 0};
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
                gfx::blend_state{
                    .additive = !style || (style->additive && style->multiply == multiply_t::none && distortion <= 0.f),
                    .multiply = style && style->multiply != multiply_t::none});
        };
        /* Decals under what flies above them */
        for(size_t from = 0; from < order.size() * 3;)
        {
            u32 const look = corners[order[from / 3] * 3].look;
            size_t    to   = from;
            while(to < order.size() * 3 && corners[order[to / 3] * 3].look == look)
                to += 3;
            submit(look, count + from, count + to, true);
            from = to;
        }
        for(size_t from = 0; from < count;)
        {
            u32 const look = sprites[from].look;
            size_t    to   = from;
            while(to < count && sprites[to].look == look)
                to++;
            submit(look, from, to, false);
            from = to;
        }
    }
};

} // namespace particles
