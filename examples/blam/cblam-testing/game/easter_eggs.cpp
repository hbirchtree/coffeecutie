#include "game/easter_eggs.h"

#include "components.h"
#include "crunched/loading_screen.h"
#include "game/wasp.h"
#include "game_events.h"
#include "graphics_api.h"
#include "physics.h"
#include "render/rendering.h"
#include "selected_version.h"
#include "ticks.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/CFiles>
#include <coffee/graphics/apis/gleam/rhi_buffer.h>
#include <coffee/graphics/apis/gleam/rhi_draw_command.h>
#include <coffee/graphics/apis/gleam/rhi_program.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>
#include <coffee/graphics/apis/gleam/rhi_vertex.h>
#include <nlohmann/json.hpp>

#if defined(FEATURE_ENABLE_OAF)
#include <oaf/api_system.h>
#include <oaf/ogg/ogg_decode.h>
#endif

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

using EasterEggsManifest = compo::SubsystemManifest<
    type_list_t<const PlayerCamera, const PlayerInfo, const PlayerInput>,
    type_list_t<PhysicsBus, const TickClock>,
    empty_list_t>;

struct EasterEggs
    : compo::RestrictedSubsystem<EasterEggs, EasterEggsManifest>
    , RenderHook
{
    using type  = EasterEggs;
    using Proxy = compo::proxy_of<EasterEggsManifest>;

    EasterEggs(gfx::api* api)
        : m_api(api)
    {
        /* Its rays would otherwise fence off the physics step (3070) */
        priority = 3066;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    struct spot_t
    {
        Vecf3 from;
        Vecf3 towards;
    };

    struct egg_t
    {
        std::string                                name;
        std::string                                picture;
        Vecf2                                      size{1.f, 1.f};
        std::string                                sound;
        bool                                       on_use{true};
        bool                                       on_shot{true};
        f32                                        chance{1.f};
        std::map<std::string, std::vector<spot_t>> maps;
    };

    /* An egg on the current map, once its ray has found a surface */
    struct placed_t
    {
        egg_t const*         egg{nullptr};
        spot_t               spot{};
        std::optional<Matf4> model{}; /*!< Unit quad onto the surface */
        Vecf3                center{};
        Vecf3                normal{};
        Vecf3                right{};
        Vecf3                up{};
        u32                  tries{0};
    };

    static constexpr f32 use_reach   = 2.f;   /* wu from the eye: walls keep it a body width off */
    static constexpr f32 shot_reach  = 300.f; /* wu */
    static constexpr f32 place_reach = 20.f;  /* wu along `towards` */
    static constexpr f32 wall_gap    = .02f;  /* wu off the surface */
    static constexpr u32 place_tries = 600;   /* frames, while the level's collision comes in */

    std::vector<egg_t>    m_eggs;
    std::vector<placed_t> m_placed;
    std::string           m_map;
    std::map<u64, bool>   m_using;

    std::shared_ptr<GameEventBus::queue_type<WeaponFireEvent>> m_shot_queue;
    std::vector<WeaponFireEvent>                               m_shots;

    void load_definitions()
    {
        using namespace Coffee::resource_literals;
        auto file = "eggs.json"_rsc;
        if(!Coffee::FileMap(file))
        {
            cWarning("Easter eggs: no eggs.json");
            return;
        }
        auto const json = nlohmann::json::parse(
            std::string_view(file.data_ro.data(), file.data_ro.size()), nullptr, false);
        if(json.is_discarded() || !json.contains("eggs"))
        {
            cWarning("Easter eggs: eggs.json does not parse");
            return;
        }
        auto const vec3 = [](nlohmann::json const& v) {
            return Vecf3(v.at(0).get<f32>(), v.at(1).get<f32>(), v.at(2).get<f32>());
        };
        for(auto const& def : json["eggs"])
        {
            egg_t egg{
                .name    = def.value("name", std::string()),
                .picture = def.value("picture", std::string()),
                .sound   = def.value("sound", std::string()),
                .chance  = def.value("chance", 1.f),
            };
            if(def.contains("size"))
                egg.size = Vecf2(def["size"].at(0).get<f32>(), def["size"].at(1).get<f32>());
            if(def.contains("triggers"))
            {
                auto const& triggers = def["triggers"];
                egg.on_use  = std::find(triggers.begin(), triggers.end(), "use") != triggers.end();
                egg.on_shot = std::find(triggers.begin(), triggers.end(), "shoot") != triggers.end();
            }
            for(auto const& [map, spots] : def.value("maps", nlohmann::json::object()).items())
                for(auto const& spot : spots)
                {
                    /* Two points in the world: from, and one it faces */
                    Vecf3 const from = vec3(spot.at("from"));
                    Vecf3 const way  = vec3(spot.at("towards")) - from;
                    if(glm::length(way) < 1e-4f)
                    {
                        cWarning("Easter eggs: {} on {}: towards is where it starts", egg.name, map);
                        continue;
                    }
                    egg.maps[map].push_back({.from = from, .towards = glm::normalize(way)});
                }
            m_eggs.push_back(std::move(egg));
        }
        cDebug("Easter eggs: {} defined", m_eggs.size());
    }

    /* The same pick on every peer: it hangs on the map and egg alone */
    void map_loaded(std::string const& map)
    {
        m_map = map;
        m_placed.clear();
        m_using.clear();
        m_wasp = {};
        for(auto const& egg : m_eggs)
        {
            auto spots = egg.maps.find(map);
            if(spots == egg.maps.end() || spots->second.empty())
                continue;
            size_t const hash = std::hash<std::string>{}(map + "/" + egg.name);
            f32 const    roll = static_cast<f32>(hash % 10000) / 10000.f;
            if(roll >= egg.chance)
                continue;
            auto const& spot = spots->second[(hash / 10000) % spots->second.size()];
            m_placed.push_back({.egg = &egg, .spot = spot});
        }
    }

    void place(Proxy& p, placed_t& egg)
    {
        if(egg.model || egg.tries >= place_tries)
            return;
        ++egg.tries;
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from           = egg.spot.from,
            .to             = egg.spot.from + egg.spot.towards * place_reach,
            .structure_only = true,
        };
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        if(!ray.hit)
            return;
        Vecf3 const n  = glm::normalize(ray.normal);
        Vecf3 const up = std::abs(n.z) < .9f ? glm::normalize(Vecf3{0, 0, 1} - n * n.z) : Vecf3{1, 0, 0};
        egg.normal     = n;
        egg.up         = up;
        egg.right      = glm::cross(up, n);
        egg.center     = ray.point + n * wall_gap;
        Matf4 model(1.f);
        model[0]  = Vecf4(egg.right * egg.egg->size.x, 0.f);
        model[1]  = Vecf4(egg.up * egg.egg->size.y, 0.f);
        model[2]  = Vecf4(n, 0.f);
        model[3]  = Vecf4(egg.center, 1.f);
        egg.model = model;
        cDebug("Easter eggs: {} placed at {}", egg.egg->name, egg.center);
    }

    /* Where a ray crosses the egg's picture, as a distance along it */
    static std::optional<f32> crossing(placed_t const& egg, Vecf3 const& from, Vecf3 const& dir)
    {
        f32 const facing = glm::dot(dir, egg.normal);
        if(std::abs(facing) < 1e-4f)
            return std::nullopt;
        f32 const t = glm::dot(egg.center - from, egg.normal) / facing;
        if(t < 0.f)
            return std::nullopt;
        Vecf3 const at = from + dir * t - egg.center;
        if(std::abs(glm::dot(at, egg.right)) > egg.egg->size.x * .5f ||
           std::abs(glm::dot(at, egg.up)) > egg.egg->size.y * .5f)
            return std::nullopt;
        return t;
    }

    bool shot_reaches(Proxy& p, placed_t const& egg, WeaponFireEvent const& shot)
    {
        Vecf3 const dir = glm::normalize(shot.direction);
        auto const  t   = crossing(egg, shot.position, dir);
        if(!t || *t > shot_reach)
            return false;
        /* Nothing of the level in between */
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from           = shot.position,
            .to             = shot.position + dir * std::max(*t - wall_gap * 2.f, 0.f),
            .structure_only = true,
        };
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        return !ray.hit;
    }

    wasp_t     m_wasp;
    time_point m_last{};

    void bother(Proxy& p, f32 dt, std::vector<WeaponFireEvent> const& shots)
    {
        bool const paused = p.template subsystem<TickClock>().paused();
        Vecf3      eye{};
        for(auto player : p.template select<PlayerCamera, PlayerInfo, PlayerInput>())
        {
            auto [cam, info, input] = player.components();
            if(info.seat_idx != 0 || info.is_remote() || paused || m_map == "ui")
                continue;
            eye = cam.camera.position;
            auto const& view = cam.camera_.cached;
            for(auto const& shot : shots)
                if(shot.melee && shot.shooter == player.id() && m_wasp.swat(cam.camera.position, view.forward))
                    cDebug("Easter eggs: wasp swatted");
            auto const was = m_wasp.phase;
            m_wasp.update(dt, cam.camera.position, view.right, view.up,
                          info.mode.physics && info.spawned && !info.suspended && !info.riding.vehicle && !cam.cinematic);
            if(was == wasp_t::away && m_wasp.visible())
                cDebug("Easter eggs: a wasp comes by");
        }
        buzz(m_wasp.buzzes() && !paused, eye);
    }

    void start_restricted(Proxy& p, time_point const& t)
    {
        m_shot_queue->poll();
        auto shots = std::exchange(m_shots, {});
        bother(p, m_last == time_point{} ? 0.f : std::clamp(std::chrono::duration<f32>(t - m_last).count(), 0.f, .1f), shots);
        m_last = t;
        for(auto& egg : m_placed)
        {
            place(p, egg);
            if(!egg.model)
                continue;
            bool sounded = false;
            if(egg.egg->on_shot)
                for(auto const& shot : shots)
                    if(!shot.melee && !shot.windup && shot_reaches(p, egg, shot))
                        sounded = true;
            if(egg.egg->on_use)
                for(auto player : p.template select<PlayerCamera, PlayerInfo, PlayerInput>())
                {
                    auto [cam, info, input] = player.components();
                    if(info.is_remote())
                        continue;
                    bool& was = m_using[player.id()];
                    if(input.intent.use && !was && glm::distance(cam.camera.position, egg.center) < use_reach)
                        sounded = true;
                    was = input.intent.use;
                }
            if(sounded)
                play(egg);
        }
    }

#if defined(FEATURE_ENABLE_OAF)
    oaf::system*                     m_audio{nullptr};
    std::map<std::string, std::shared_ptr<oaf::buffer_t>> m_sounds;
    std::shared_ptr<oaf::source_t>   m_source;
    std::shared_ptr<oaf::buffer_t>   m_buzz;
    std::shared_ptr<oaf::source_t>   m_buzz_source;

    std::shared_ptr<oaf::buffer_t> sound(std::string const& name)
    {
        if(auto it = m_sounds.find(name); it != m_sounds.end())
            return it->second;
        auto& out = m_sounds[name];
        Coffee::Resource file(name.c_str());
        if(!Coffee::FileMap(file))
        {
            cWarning("Easter eggs: no sound {}", name);
            return out;
        }
        out = m_audio->alloc_buffer();
        oaf::decode::ogg::decoder decoder;
        if(!decoder.decode(
               gsl::span<const char>(file.data_ro.data(), file.data_ro.size()), {}, {}, *out))
        {
            cWarning("Easter eggs: {} does not decode", name);
            out.reset();
        }
        return out;
    }
#endif

    /* Follows the wasp while `on`, many times louder right by the ear */
    void buzz([[maybe_unused]] bool on, [[maybe_unused]] Vecf3 const& eye)
    {
#if defined(FEATURE_ENABLE_OAF)
        if(!on || !m_audio)
        {
            m_buzz_source.reset();
            return;
        }
        if(!m_buzz)
        {
            oaf::format_t format;
            format.frequency   = wasp_t::buzz_rate;
            format.bits        = 16;
            auto const samples = wasp_t::buzz();
            m_buzz             = m_audio->alloc_buffer();
            m_buzz->upload(gsl::span<const i16>(samples), format);
        }
        bool const fresh = !m_buzz_source;
        if(fresh)
        {
            m_buzz_source = m_audio->alloc_source();
            m_buzz_source->set_property<oaf::source_property::reference_distance>(.06f);
            m_buzz_source->set_property<oaf::source_property::gain>(.7f);
            m_buzz_source->set_property<oaf::source_property::looping>(true);
        }
        m_buzz_source->set_property<oaf::source_property::position>(m_wasp.at);
        m_buzz_source->set_property<oaf::source_property::pitch>(m_wasp.pitch(eye));
        if(fresh)
            m_buzz_source->queue(*m_buzz);
#endif
    }

    void play(placed_t const& egg)
    {
        cDebug("Easter eggs: {} found", egg.egg->name);
#if defined(FEATURE_ENABLE_OAF)
        if(!m_audio || egg.egg->sound.empty())
            return;
        auto buffer = sound(egg.egg->sound);
        if(!buffer)
            return;
        if(!m_source)
            m_source = m_audio->alloc_source();
        /* Once heard out it may play again; not over itself */
        auto const [queued, processed] = m_source->buffer_queue();
        if(queued > processed)
            return;
        m_source->unqueue_processed(processed);
        m_source->set_property<oaf::source_property::position>(egg.center);
        m_source->queue(*buffer);
#endif
    }

    /* The picture, depth tested against the opaque world */
    gfx::api*                            m_api;
    std::shared_ptr<gfx::buffer_t>       m_vbo;
    std::shared_ptr<gfx::buffer_t>       m_ebo;
    std::shared_ptr<gfx::vertex_array_t> m_vao;
    std::shared_ptr<gfx::program_t>      m_program;
    bool                                 m_failed{false};

    struct picture_t
    {
        std::shared_ptr<gfx::texture_2d_t> texture;
        std::shared_ptr<gfx::sampler_t>    sampler;
    };
    std::map<std::string, std::optional<picture_t>> m_pictures; /*!< nullopt: no such crunched texture */

    /* A crunched texture by name, uploaded the first time it is drawn */
    picture_t const* picture(std::string const& name)
    {
        auto [it, fresh] = m_pictures.try_emplace(name);
        if(!fresh)
            return it->second ? &*it->second : nullptr;
        auto const found = std::find_if(blam::loading::textures.begin(), blam::loading::textures.end(), [&name](auto const& t) {
            return t.name == name;
        });
        if(found == blam::loading::textures.end())
        {
            cWarning("Easter eggs: no crunched picture {}", name);
            return nullptr;
        }
        auto const& desc = *found->desc;
        using fmt_t      = typing::pixels::pix_fmt;
        fmt_t const fmt  = desc.format == crunch::pixel_format::rgb565 ? fmt_t::RGB565
                           : desc.format == crunch::pixel_format::r8  ? fmt_t::R8
                                                                       : fmt_t::RGBA8;
        picture_t out{.texture = m_api->alloc_texture(gfx::textures::d2, fmt, 1)};
        out.texture->alloc(size_3d<u32>(desc.width, desc.height, 1));
        auto const size = size_2d<i32>(desc.width, desc.height);
        if(desc.format == crunch::pixel_format::rgb565)
            out.texture->upload(
                gsl::span(static_cast<u16 const*>(found->data), found->size / sizeof(u16)), Veci2{0, 0}, size);
        else
            out.texture->upload(gsl::span(static_cast<u8 const*>(found->data), found->size), Veci2{0, 0}, size);
        out.sampler = out.texture->sampler();
        out.sampler->alloc();
        it->second = std::move(out);
        return &*it->second;
    }

    struct vertex_t
    {
        Vecf3 position;
        Vecf2 tex;
    };

    bool load_graphics()
    {
        if(m_program)
            return true;
        if(m_failed)
            return false;
        /* The picture's top row comes first */
        static std::array<vertex_t, 4> const quad = {{
            {{-.5f, -.5f, 0.f}, {0.f, 1.f}},
            {{.5f, -.5f, 0.f}, {1.f, 1.f}},
            {{.5f, .5f, 0.f}, {1.f, 0.f}},
            {{-.5f, .5f, 0.f}, {0.f, 0.f}},
        }};
        static std::array<u16, 6> const indices = {{0, 1, 2, 0, 2, 3}};
        m_vbo = m_api->alloc_buffer(gfx::buffers::vertex, semantic::RSCA::ReadOnly);
        m_ebo = m_api->alloc_buffer(gfx::buffers::element, semantic::RSCA::ReadOnly);
        m_vbo->alloc();
        m_ebo->alloc();
        m_vbo->commit(gsl::span(quad));
        m_ebo->commit(gsl::span(indices));
        m_vao = m_api->alloc_vertex_array();
        m_vao->alloc();
        m_vao->add(gfx::vertex_attribute::from_member(&vertex_t::position).at(0));
        m_vao->add(gfx::vertex_attribute::from_member(&vertex_t::tex).at(1));
        m_vao->set_attribute_names({{"pos", 0}, {"tex", 1}});
        m_vao->force_attribute_names();
        m_vao->set_buffer(gfx::buffers::element, m_ebo);
        m_vao->set_buffer(gfx::buffers::vertex, m_vbo, 0);

        auto program = m_api->alloc_program();
        program->add(
            gfx::program_t::stage_t::Vertex,
            m_api->alloc_shader(semantic::mem_chunk<const char>::ofContainer(blam::loading::egg_vert)));
        program->add(
            gfx::program_t::stage_t::Fragment,
            m_api->alloc_shader(semantic::mem_chunk<const char>::ofContainer(blam::loading::egg_frag)));
        if(auto res = program->compile(); res.has_error())
        {
            cWarning("Easter eggs: program failed: {}", res.error());
            m_failed = true;
            return false;
        }
        m_program = program;
        return true;
    }

    void draw(stage_t, view_t const& view) override
    {
        using namespace std::string_view_literals;
        bool const any = std::any_of(m_placed.begin(), m_placed.end(), [](auto const& egg) { return egg.model.has_value(); });
        if(!(any || m_wasp.visible()) || !load_graphics())
            return;
        for(auto const& egg : m_placed)
        {
            if(!egg.model)
                continue;
            auto const* pic = picture(egg.egg->picture);
            if(!pic)
                continue;
            if(!draw_picture(view, *pic, *egg.model))
                return;
        }
        if(m_wasp.visible())
            draw_wasp(view);
    }

    std::array<std::optional<picture_t>, 4> m_wasp_pictures; /*!< Wings down, up; the same facing left */
    u32                                     m_wasp_frame{0};

    void draw_wasp(view_t const& view)
    {
        /* Faces the view, its head the way it flies */
        Vecf3 const to = view.position - m_wasp.at;
        if(glm::length(to) < 1e-3f)
            return;
        Vecf3 const n    = glm::normalize(to);
        Vecf3 const r    = glm::normalize(glm::cross(std::abs(n.z) < .99f ? Vecf3{0, 0, 1} : Vecf3{1, 0, 0}, n));
        Vecf3 const u    = glm::cross(n, r);
        bool const  left = glm::dot(m_wasp.velocity, r) < 0.f;
        bool const  high = m_wasp_frame++ / 2 % 2;
        auto&       pic  = m_wasp_pictures[(high ? 1 : 0) + (left ? 2 : 0)];
        if(!pic)
        {
            constexpr auto size   = wasp_t::picture_size;
            auto const     pixels = wasp_t::picture(high, left);
            pic.emplace(picture_t{.texture = m_api->alloc_texture(gfx::textures::d2, typing::pixels::pix_fmt::RGBA8, 1)});
            pic->texture->alloc(size_3d<u32>(size, size, 1));
            pic->texture->upload(gsl::span(pixels), Veci2{0, 0}, size_2d<i32>(size, size));
            pic->sampler = pic->texture->sampler();
            pic->sampler->alloc();
        }
        f32 const   c = std::cos(m_wasp.roll), s = std::sin(m_wasp.roll);
        Matf4       model(1.f);
        model[0] = Vecf4((r * c + u * s) * m_wasp.size, 0.f);
        model[1] = Vecf4((u * c - r * s) * m_wasp.size, 0.f);
        model[2] = Vecf4(n, 0.f);
        model[3] = Vecf4(m_wasp.at, 1.f);
        draw_picture(view, *pic, model);
    }

    bool draw_picture(view_t const& view, picture_t const& pic, Matf4 const& model)
    {
        using namespace std::string_view_literals;
        gfx::view_state    state   = view.state;
        gfx::stencil_state stencil = view.stencil;
        if(auto res = m_api->submit(
               {
                   .program       = m_program,
                   .vertices      = m_vao,
                   .render_target = view.target,
                   .call          = {.indexed = true, .mode = gfx::drawing::primitive::triangle},
                   .data          = {{.elements = {.count = 6, .type = semantic::type_t::u16}}},
               },
               gfx::make_uniform_list(
                   typing::graphics::ShaderStage::Vertex,
                   gfx::uniform_pair{{"camera"sv}, semantic::SpanOne(view.camera)},
                   gfx::uniform_pair{{"model"sv}, semantic::SpanOne(model)}),
               gfx::make_sampler_list(gfx::sampler_definition_t{
                   typing::graphics::ShaderStage::Fragment, {"picture", 0}, pic.sampler}),
               gfx::cull_state{.front_face = false},
               gfx::blend_state{},
               state,
               stencil))
        {
            auto [err, msg] = *res;
            cWarning("Easter eggs: draw failed: {}: {}", gleam::detail::draw_error_to_string(err), msg);
            return false;
        }
        return true;
    }
};

void alloc_easter_eggs(compo::EntityContainer& e, [[maybe_unused]] bool with_audio)
{
    auto& eggs = e.register_subsystem_inplace<EasterEggs>(&e.subsystem_cast<gfx::system>());
    eggs.load_definitions();
#if defined(FEATURE_ENABLE_OAF)
    if(with_audio)
        eggs.m_audio = &e.subsystem_cast<oaf::system>();
#endif
    auto& bus         = e.subsystem_cast<GameEventBus>();
    eggs.m_shot_queue = bus.addQueuedEventFunction<WeaponFireEvent>(
        0, [&eggs](GameEvent&, WeaponFireEvent* shot) { eggs.m_shots.push_back(*shot); });
    bus.addEventFunction<MapLoadFinishedEvent<halo_version>>(
        0, [&eggs](GameEvent&, MapLoadFinishedEvent<halo_version>* load) { eggs.map_loaded(load->map_name); });
    e.subsystem_cast<RenderHooks>().add(RenderHook::AfterOpaque, &eggs);
}
