#include "gx/renderer.h"

#include "caching/caching.h"
#include "components.h"
#include "data.h"
#include "gx/effects.h"
#include "gx/faults.h"
#include "gx/geometry.h"
#include "gx/hud.h"
#include "gx/impostors.h"
#include "gx/materials.h"
#include "gx/menu.h"
#include "gx/textures.h"
#include "loading/blam_files.h"

#include <coffee/components/subsystem.h>
#include <coffee/core/CDebug>
#include <coffee/gexxo/gexxo_api.h>
#include <coffee/graphics/apis/gexxo/rhi.h>
#include <platforms/gekko/card.h>

namespace gx {
namespace {

using bind_t  = gexxo::texture_binding_t;
using stage_t = gexxo::program_t::stage_t;
using lens_t  = gexxo::draw_command::perspective_t;

using RendererManifest = compo::SubsystemManifest<
    type_list_t<
        const AnimationPlayback,
        const Attachment,
        const BipedStatus,
        const BspReference,
        const DrawState,
        const HeldObject,
        const Model,
        const PlayerCamera,
        const PlayerInfo,
        const SubModel,
        const Visibility>,
    type_list_t<
        BitmapCache<halo_version>,
        const BlamFiles<halo_version>,
        const BlamResources,
        const BSPCache<halo_version>,
        const EffectScene,
        FontCache<halo_version>,
        const HudScene,
        LoadingStatus,
        ModelCache<halo_version>,
        const RenderingParameters,
        ShaderCache<halo_version>,
        const UIQuads>,
    empty_list_t>;

constexpr f32 world_near = .0625f, world_far = 400.f;
constexpr f32 sky_near = 1.f, sky_far = 20000.f;
constexpr f32 fp_near = .01f, fp_far = 10.f;
constexpr u32 tick_millis  = 33;
constexpr u32 cover_millis = 10000;
constexpr u32 cover_reads  = 500'000; /*!< Microseconds of each frame under it */
constexpr u32 keep_free    = 3 * 1024 * 1024 / 4; /* for the game to work with */
constexpr u32 list_room    = 3 * 1024 * 1024 / 2; /* display lists are only for what is over this */
constexpr std::array<u8, 4> white{255, 255, 255, 255};
constexpr u32 geometry_block = 3 * 1024 * 1024 / 2;
constexpr u32 map_needs    = 41 * 1024 * 1024 / 8; /* past the first frame, but for these two */
constexpr f32 least_pixels  = 2.f;   /*!< An object smaller than this isn't drawn */
constexpr f32 picture_scale  = 1.3f; /*!< And one no larger than its picture times this, by that */
constexpr u32 picture_least  = 300;   /*!< Vertices that are worth one */
constexpr u32 picture_retry  = 30;    /*!< Frames until what it lacked may be there */
constexpr f32 fp_depth = .05f; /*!< The nearest slice of depth, which first person draws in */

GXColor to_gx(Vecf3 const& c)
{
    auto part = [](f32 v) { return static_cast<u8>(std::clamp(v, 0.f, 1.f) * 255.f); };
    return {part(c.r), part(c.g), part(c.b), 255};
}

bool pass_is_sky(Passes pass)
{
    return pass <= Pass_LastSky;
}

bool pass_is_opaque(Passes pass)
{
    return pass == Pass_Opaque || pass == Pass_Alphatest || pass == Pass_FP_Opaque;
}

gexxo::blend_state blend_of(Passes pass)
{
    switch(pass)
    {
    case Pass_Opaque:
    case Pass_Alphatest:
    case Pass_FP_Opaque:
    case Pass_SkyOpaque:
        return {.opaque = true};
    case Pass_SkyAdditive:
    case Pass_Additive:
    case Pass_FP_Additive:
    case Pass_Max: /* No max on GX; brightens like it */
    case Pass_FP_Max:
        return {.additive = true};
    case Pass_SkyMultiply:
    case Pass_Multiply:
    case Pass_FP_Multiply:
        return {.multiply = true};
    default:
        return {};
    }
}

} // namespace

/* The world as LegacyMeshRenderer walks it, drawn with BlamGX's TEV programs */
struct Renderer : compo::RestrictedSubsystem<Renderer, RendererManifest>
{
    using type  = Renderer;
    using Proxy = compo::proxy_of<RendererManifest>;

    Renderer()
        : geometry(api)
        , programs(api)
        , quads(api)
    {
        this->priority = 3072;
        api.load({});
        api.reserve_memory(list_room);
        target = api.default_rendertarget();
        gx_sotr::load_swap_table();
        quads_t::load_swap_tables();
        on_no_room([this] { return give_up_geometry(); });
        gexxo::drawAhead(true);
    }

    bool main_thread_only() const override
    {
        return true;
    }

    /* Something to draw this frame: a structure chunk, or a model part */
    struct item_t
    {
        Passes            pass;
        generation_idx_t  shader;
        f32               distance;
        BspReference const* structure{nullptr};
        DrawState const*    draw{nullptr};
        Model const*        model{nullptr};
        SubModel const*     sub{nullptr};
        blam::mod2::part const* part{nullptr};
        u32                 pose{~0u}; /*!< Into m_poses */
    };

    void start_restricted(Proxy& p, time_point const& time)
    {
        gexxo::finishFrame();
        auto& loading = p.subsystem<LoadingStatus>();
        loading.set_shader_progress(1, 1);
        loading.check_all_loaded(true);

        auto const& files = p.subsystem<BlamFiles<halo_version>>();
        if(std::exchange(m_generation, files.load_generation) != files.load_generation)
            forget_map();
        if(loading.loading || loading.loaded_map != LoadingStatus::loaded)
        {
            target->clear(Vecf4{0.f, 0.f, .15f, 1.f}, 1.f, 0);
            return;
        }

        PlayerCamera const* cam{};
        for(auto player : p.select<PlayerInfo, PlayerCamera>())
        {
            auto [info, camera] = player.components();
            if(info.seat_idx == 0)
                cam = &camera;
        }
        auto const& world = p.subsystem<BlamResources>().world;
        target->clear(Vecf4(Vecf3(world.fog.outdoor_color), 1.f), 1.f, 0);
        if(!cam)
            return;

        m_secs = std::fmod(stl_types::chrono::to_f32(time), 3600.f);
        m_eye  = cam->drawn_eye;
        /* build_camera_matrix() without its projection: rotation holds the
         * turn into view space with the axes swapped */
        m_view = glm::translate(
            glm::translate(Matf4(1), -cam->kick.shift) *
                glm::mat4_cast(glm::inverse(Quatf(cam->kick.turn))) * cam->rotation,
            -cam->drawn_eye);
        f32 const fov = cam->camera.fieldOfView, aspect = cam->camera.aspect;
        m_world_lens = {.fov_y = fov, .aspect = aspect, .z_near = world_near, .z_far = world_far};
        m_sky_lens   = {.fov_y = fov, .aspect = aspect, .z_near = sky_near, .z_far = sky_far};
        m_fp_lens    = {.fov_y = fov, .aspect = aspect, .z_near = fp_near, .z_far = fp_far};

        if(!geometry.held())
        {
            hold_cushion();
            geometry.hold(m_block);
        }
        m_drawing = true;
        if(!textures.held())
            textures.hold(free_memory(), map_needs);
        if(textures.short_of_room())
        {
            GX_DrawDone();
            materials.clear();
            effects.clear();
            hud.clear();
            menu.clear();
            textures.shrink();
        }
        u64 const now = SYS_Time();
        m_slow        = ticks_to_millisecs(now - std::exchange(m_began, now)) >= tick_millis;
        textures.begin_frame();
        geometry.begin_frame();
        textures.read_more();
        m_facing = facing();
        m_pixels = 240.f / std::tan(glm::radians(fov) * .5f);
        collect(p);
        load_lights(world);
        take_picture(p, world);

        textures.read_more();

        set_fog(nullptr);
        GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
        for(i32 pass = 0; pass <= Pass_LastSky; pass++)
            draw_pass(p, static_cast<Passes>(pass), m_sky_lens);
        GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);

        bool const foggy = p.subsystem<RenderingParameters>().render_fog;
        set_fog(foggy ? &world : nullptr);
        for(i32 pass = Pass_Opaque; pass <= Pass_LastOpaque; pass++)
            draw_pass(p, static_cast<Passes>(pass), m_world_lens);
        draw_pictures();
        for(i32 pass = Pass_LastOpaque + 1; pass <= Pass_Max; pass++)
            draw_pass(p, static_cast<Passes>(pass), m_world_lens);

        auto&       bitmaps = p.subsystem<BitmapCache<halo_version>>();
        auto const& scene   = p.subsystem<EffectScene>();
        /* A scene from before a map switch names the old map's bitmaps */
        bool const                shown  = scene.generation == files.load_generation;
        effects_t::viewer_t const viewer{.view = m_view, .eye = m_eye, .fov_y = fov, .aspect = aspect};
        if(shown)
        {
            effects.build(quads, scene, bitmaps, textures, viewer, false);
            quads.flush({
                .view  = &m_view,
                .lens  = m_world_lens,
                .depth = true,
                .fog   = [this](quads_t::kind_t kind) { fog_effects(kind); },
            });
        }
        set_fog(nullptr);

        if(!cam->cinematic && !cam->scoped)
        {
            gexxo::detail::depth_range(0.f, fp_depth);
            for(i32 pass = Pass_FP_Opaque; pass <= Pass_LastFP; pass++)
                draw_pass(p, static_cast<Passes>(pass), m_fp_lens);
            if(shown)
            {
                effects.build(quads, scene, bitmaps, textures, viewer, true);
                quads.flush({.view = &m_view, .lens = m_fp_lens, .depth = true});
            }
            gexxo::detail::depth_range(0.f, 1.f);
        }
        if(shown)
        {
            Matf4 const in_place(1.f);
            effects.build_flares(quads, scene, bitmaps, textures, viewer);
            quads.flush({.view = &in_place, .lens = m_world_lens});
        }
        auto const& params = p.subsystem<RenderingParameters>();
        if(auto const& overlay = p.subsystem<HudScene>();
           params.render_hud && !params.render_ui && overlay.generation == files.load_generation)
            hud.draw(quads, overlay, files, bitmaps, textures);
        if(params.render_ui)
            menu.draw(quads, p.subsystem<UIQuads>(), bitmaps, p.subsystem<FontCache<halo_version>>(), textures);
        textures.read_more();
        if(platform::file::gekko::card::g_errors != m_card_errors)
        {
            m_card_errors = platform::file::gekko::card::g_errors;
            cWarning("gx: {} card reads failed so far, {} MHz", m_card_errors, platform::file::gekko::card::g_mhz);
        }
        /* A new map stays covered while what it starts with is read */
        if(m_covered == 1)
            m_cover_start = SYS_Time();
        if(m_covered && m_covered++ > 2 &&
           (!textures.waiting() || ticks_to_millisecs(SYS_Time() - m_cover_start) > cover_millis))
        {
            cDebug("gx: map shown after {} frames, {} textures {} KiB", m_covered, textures.count(), textures.bytes() / 1024);
            namespace card = platform::file::gekko::card;
            if(auto const ms = ticks_to_millisecs(card::g_read_ticks); ms)
                cDebug("gx: card read {} KiB in {} ms at {} MHz", card::g_sectors_read / 2, ms, card::g_mhz);
            m_covered = 0;
        }
        if(m_covered)
        {
            textures.read_more(cover_reads, true);
            quads.use(quads_t::solid, nullptr);
            quads.add_rect({-1.f, 1.f, 1.f, -1.f}, {0, 0, 38, 255});
            quads.flush({});
        }

        if(m_frame++ % 8 == 0 || geometry.short_of_room())
        {
            u32 const have = free_memory();
            if(!hold_cushion() || geometry.short_of_room() || have < keep_free)
            {
                api.drop_display_lists();
                geometry.drop_unused();
            }
            /* By what the heap has too, which the api doesn't count */
            api.reserve_memory(have > list_room ? 0 : ~0u);
        }
        if(ticks_to_secs(SYS_Time() - m_reported) >= 6)
        {
            m_reported = SYS_Time();
            report_memory("drawing");
            cDebug(
                "gx: {} items, geometry {} KiB, {} textures {} KiB", m_items.size(), geometry.bytes() / 1024,
                textures.count(), textures.bytes() / 1024);
        }
        m_drawing = false;
    }

    void end_restricted(Proxy&, time_point const&)
    {
    }

    /* Between frames: the game has no room, and what is drawn can be copied
     * again. Less of it is kept from then on */
    bool give_up_geometry()
    {
        if(m_drawing || !geometry.held())
            return false;
        gexxo::finishFrame();
        GX_DrawDone();
        api.drop_display_lists();
        impostors.clear();
        geometry.clear();
        m_block = std::max(m_block - geometry_block / 4, geometry_block / 4);
        cDebug("gx: geometry given up, {} KiB free", free_memory() / 1024);
        return true;
    }

    void forget_map()
    {
        api.drop_display_lists();
        m_covered = 1;
        m_block   = geometry_block;
        m_items.clear();
        effects.clear();
        hud.clear();
        menu.clear();
        impostors.clear();
        geometry.clear();
        materials.clear();
        textures.start_map();
    }

    /* An object whose parts are drawn; no model when it isn't seen */
    struct object_t
    {
        Model const* model{nullptr};
        u32          lod_bit{0};
        bool         posing{false}; /*!< For its picture, */
        bool         shown{true};   /*!< and in the world too */
    };

    object_t view_object(Proxy& p, u64 id)
    {
        auto const* mod = p.get<Model>(id);
        if(!mod)
            return {};
        auto const& vis = p.ref<Proxy>(id).get<Visibility>();
        /* A chase camera sees its own biped and weapon, as the death camera does */
        auto dead = [&p](u64 entity) {
            auto const* status = p.get<BipedStatus>(entity);
            return status && status->dead;
        };
        auto const* held         = p.get<HeldObject>(id);
        u64 const   owner        = held ? held->holder : id;
        auto const* rider        = p.get<PlayerInfo>(owner);
        bool const  third_person = rider && (watches_from_behind(*rider) || (dead(owner) && clear_of_body(p, owner)));
        auto const* attached     = p.get<Attachment>(id);
        if((attached && dead(attached->parent)) || (held && !held->shown) || !vis.visible_for(0, false, third_person))
            return {};
        return {mod, 1u << mod->lod_resolve(vis.lod_for(0))};
    }

    /* The way the camera looks, along the ground */
    Vecf3 facing() const
    {
        Matf3 const back = glm::transpose(Matf3(m_view));
        Vecf3       out  = -back[2];
        if(std::abs(out.z) > .99f)
            out = back[1];
        return glm::normalize(Vecf3(out.x, out.y, 0.f));
    }

    /* Nothing is left of an object too small to see, and one far off becomes
     * a card with its picture */
    void simplify(Proxy& p, u64 id, object_t& object)
    {
        Model const* const mod = object.model;
        if(!mod || mod->render_radius <= 0.f)
            return;
        Vecf3 const to     = mod->position - m_eye;
        f32 const   far    = std::max(glm::length(to), .01f);
        f32 const   pixels = 2.f * mod->render_radius * mod->scale * m_pixels / far;
        if(pixels < least_pixels)
        {
            object = {};
            return;
        }
        if(mod->has_lods() || !(p.ref<Proxy>(id).tags() & ObjectScenery) ||
           std::abs(to.z) > far * .7f || glm::normalize(Vecf3(mod->transform[2])).z < .95f)
            return;
        auto& entry = impostors.of(*mod);
        if(entry.never || pixels > entry.height() * picture_scale)
            return;
        object.shown = !entry.texture;
        if(!object.shown)
            m_cards.push_back({&entry, mod});
        if(!m_posing && entry.stale(m_facing) && m_frame >= entry.retry_at)
        {
            m_posing      = {&entry, mod};
            object.posing = true;
        }
    }

    /* Of one model a frame: one not seen before, or not from here */
    void take_picture(Proxy& p, materials::world_data const& world)
    {
        if(!m_posing)
            return;
        auto& [entry, model] = m_posing;
        entry->retry_at      = m_frame + picture_retry;
        auto& models         = p.subsystem<ModelCache<halo_version>>();
        if(!entry->measured)
        {
            u32 count     = 0;
            entry->bottom = 1e6f, entry->top = -1e6f;
            for(auto const& item : m_pose_items)
                for(auto const& v : geometry_store::vertices(models, *item.part))
                {
                    entry->bottom = std::min(entry->bottom, v.pos[2]);
                    entry->top    = std::max(entry->top, v.pos[2]);
                    entry->reach  = std::max(entry->reach, std::hypot(v.pos[0], v.pos[1]));
                    count++;
                }
            entry->measured = true;
            entry->never    = count < picture_least || entry->top <= entry->bottom;
        }
        for(auto const& item : m_pose_items)
        {
            gexxo::draw_command cmd{};
            entry->never |= !pass_is_opaque(item.pass);
            if(entry->never || !dress(p, item, cmd) || cmd.textures.empty() ||
               !geometry.model(models, *item.part).array)
                return;
        }
        auto const shot = impostors.begin(*entry, *model, m_facing, geometry.memory());
        if(!shot)
            return;
        Matf4 const view = std::exchange(m_view, shot->view);
        load_lights(world);
        set_fog(nullptr);
        for(auto const& item : m_pose_items)
        {
            cut_out(item.pass == Pass_Alphatest);
            draw_item(p, item, shot->lens, {.opaque = true});
        }
        cut_out(false);
        m_view = view;
        load_lights(world);
        impostors.end(*entry, m_facing, to_gx(Vecf3(world.fog.outdoor_color)));
        entry->retry_at = 0;
    }

    void draw_pictures()
    {
        if(m_cards.empty())
            return;
        std::sort(m_cards.begin(), m_cards.end(), [](auto const& a, auto const& b) { return a.entry < b.entry; });
        for(auto const& [entry, model] : m_cards)
        {
            f32 const   scale  = glm::length(Vecf3(model->transform[2])) * impostors_t::margin;
            f32 const   half   = (entry->top - entry->bottom) * .5f;
            Vecf3 const base   = Vecf3(model->transform[3]);
            Vecf3 const to     = base - m_eye;
            Vecf3 const right  = glm::normalize(Vecf3(to.y, -to.x, 0.f)) * (entry->reach * scale);
            Vecf3 const up     = Vecf3(0.f, 0.f, half * scale);
            Vecf3 const middle = base + Vecf3(0.f, 0.f, (entry->bottom + half) * scale / impostors_t::margin);
            quads.use(quads_t::cutout, entry->texture);
            quads_t::vertex_t const tl{middle - right + up, white, {0.f, 0.f}}, tr{middle + right + up, white, {1.f, 0.f}},
                br{middle + right - up, white, {1.f, 1.f}}, bl{middle - right - up, white, {0.f, 1.f}};
            for(auto const& v : {tl, tr, br, tl, br, bl})
                quads.add_vertex(v.position, v.color, v.tex);
        }
        quads.flush({
            .view  = &m_view,
            .lens  = m_world_lens,
            .depth = true,
            .fog   = [this](quads_t::kind_t kind) { fog_effects(kind); },
        });
    }

    /* What the first player sees, as LegacyMeshRenderer chooses it */
    void collect(Proxy& p)
    {
        m_items.clear();
        m_poses.clear();
        m_posed.clear();
        m_cards.clear();
        m_pose_items.clear();
        m_posing = {};
        for(auto const& ent : p.select<BspReference, DrawState, Visibility>())
        {
            auto const& [bsp, draw, vis] = ent.components();
            if(!vis.visible_for(0) || !bsp.shader.valid() || draw.draw.data.empty())
                continue;
            m_items.push_back({
                .pass      = draw.current_pass,
                .shader    = bsp.shader,
                .distance  = glm::distance(bsp.sort_center, m_eye),
                .structure = &bsp,
                .draw      = &draw,
            });
        }

        auto&    models = p.subsystem<ModelCache<halo_version>>();
        object_t object;
        u64      last = ~0ull;
        for(auto ent : p.select<SubModel, DrawState>())
        {
            auto const& [sm, draw] = ent.components();
            if(pass_is_postprocess(draw.current_pass) || draw.draw.data.empty() || !sm.shader.valid())
                continue;
            if(std::exchange(last, sm.parent) != sm.parent)
            {
                object = view_object(p, sm.parent);
                simplify(p, sm.parent, object);
            }
            auto const* mod = object.model;
            if(!mod || !sm.shown(*mod) || !(sm.lod_mask & object.lod_bit))
                continue;
            auto const item = models.find(sm.model.valid() ? sm.model : mod->model);
            u32 const  part = draw.draw.data.front().elements.offset;
            if(item == models.end() || part >= item->second.mesh.sub.size())
                continue;
            item_t out{
                .pass     = draw.current_pass,
                .shader   = sm.shader,
                .distance = glm::distance(mod->position, m_eye),
                .draw     = &draw,
                .model    = mod,
                .sub      = &sm,
                .part     = item->second.mesh.sub[part].header,
            };
            if(object.posing)
                m_pose_items.push_back(out);
            if(!object.shown)
                continue;
            out.pose = pose(p, models, sm.parent, *mod);
            m_items.push_back(out);
        }
        /* Near to far where depth is written, so less is drawn over; far to
         * near where it blends */
        std::stable_sort(m_items.begin(), m_items.end(), [](item_t const& a, item_t const& b) {
            if(a.pass != b.pass)
                return a.pass < b.pass;
            return pass_is_opaque(a.pass) ? a.distance < b.distance : a.distance > b.distance;
        });
    }

    /* An animating object's bones, posed once a frame; ~0 without any */
    u32 pose(Proxy& p, ModelCache<halo_version>& models, u64 parent, Model const& mod)
    {
        auto [it, added] = m_posed.try_emplace(parent, ~0u);
        if(!added)
            return it->second;
        auto const* anim = p.get<AnimationPlayback>(parent);
        u32 const   bones = anim && anim->animating() ? models.bone_count(mod.model) : 0;
        if(!bones)
            return ~0u;
        std::vector<Matf4> out(bones, Matf4(1));
        /* The tick's own pose will do when frames are further apart */
        if(m_slow && anim->pose.size() == bones)
            std::copy(anim->pose.begin(), anim->pose.end(), out.begin());
        else
            models.evaluate_pose(mod.model, *anim, semantic::Span<Matf4>(out.data(), bones), anim->lookahead);
        m_poses.push_back(std::move(out));
        return it->second = static_cast<u32>(m_poses.size() - 1);
    }

    void load_lights(materials::world_data const& world)
    {
        u32         loaded = 0;
        Matf3 const turn(m_view);
        for(auto const& light : world.lighting)
        {
            Vecf3 const dir(light.light_direction);
            if(loaded == 2 || glm::dot(dir, dir) < 1e-6f || !(static_cast<u32>(light.light_direction.w) & 1))
                continue;
            /* A far point light is how GX does a directional one */
            Vecf3 const at = turn * glm::normalize(dir) * 1e5f;
            GXLightObj  sun;
            GX_InitLightPos(&sun, at.x, at.y, at.z);
            GX_InitLightColor(&sun, to_gx(Vecf3(light.light_color) * light.light_color.w));
            GX_LoadLightObj(&sun, loaded++ ? GX_LIGHT1 : GX_LIGHT0);
        }
        for(; loaded < 2; loaded++)
        {
            GXLightObj off;
            GX_InitLightPos(&off, 0.f, 0.f, 1.f);
            GX_InitLightColor(&off, GXColor{0, 0, 0, 0});
            GX_LoadLightObj(&off, loaded ? GX_LIGHT1 : GX_LIGHT0);
        }
        GX_SetChanAmbColor(
            GX_COLOR0A0, to_gx(Vecf3(world.fog.outdoor_ambient) * world.fog.outdoor_ambient.w));
    }

    /* Halo's fog thickens to its density at the opaque distance; GX's is full
     * at its end, so thin fog ends further out. Additive passes fade to black */
    void set_fog(materials::world_data const* world)
    {
        m_fog = {};
        if(world)
        {
            f32 const density = std::min(world->fog.outdoor_color.w, 1.f);
            f32 const start = world->fog.distances.z, opaque = world->fog.distances.w;
            if(density > 0.f && opaque > start)
                m_fog = {true, start, start + (opaque - start) / density, Vecf3(world->fog.outdoor_color)};
        }
        apply_fog(m_fog.color);
    }

    void apply_fog(Vecf3 const& color)
    {
        if(m_fog.on)
            GX_SetFog(GX_FOG_LIN, m_fog.start, m_fog.end, world_near, world_far, to_gx(color));
        else
            GX_SetFog(GX_FOG_NONE, 0.f, 1.f, world_near, world_far, GXColor{0, 0, 0, 255});
    }

    /* Toward the colour that leaves what is behind as it is */
    void fog_effects(quads_t::kind_t kind)
    {
        if(!m_fog.on)
            return;
        switch(kind)
        {
        case quads_t::multiply:
        case quads_t::double_multiply:
            return apply_fog(Vecf3{1.f});
        case quads_t::add:
            return apply_fog(Vecf3{0.f});
        default:
            return apply_fog(m_fog.color);
        }
    }

    void draw_pass(Proxy& p, Passes pass, lens_t const& lens)
    {
        auto const begin = std::lower_bound(
            m_items.begin(), m_items.end(), pass, [](item_t const& i, Passes at) { return i.pass < at; });
        if(begin == m_items.end() || begin->pass != pass)
            return;
        auto const blend = blend_of(pass);
        if(m_fog.on && blend.additive)
            apply_fog(Vecf3{0.f});
        cut_out(pass == Pass_Alphatest);
        for(auto it = begin; it != m_items.end() && it->pass == pass; ++it)
            draw_item(p, *it, lens, blend);
        cut_out(false);
        if(m_fog.on && blend.additive)
            apply_fog(m_fog.color);
    }

    /* Of the parts sharing a counter's shader, the later ones show the lower
     * digits */
    static u32 numeric_place(Proxy& p, item_t const& item)
    {
        u32  place = 0;
        bool after = false;
        for(auto const& part : item.model->parts)
        {
            auto const* other = p.get<SubModel>(part.id());
            if(other == item.sub)
                after = true;
            else if(other && after && other->shader == item.sub->shader)
                place++;
        }
        return place;
    }

    /* Fills in the program and textures; false when there is nothing to show */
    bool dress(Proxy& p, item_t const& item, gexxo::draw_command& cmd)
    {
        auto& bitmaps = p.subsystem<BitmapCache<halo_version>>();
        auto& mat     = materials.get(p.subsystem<ShaderCache<halo_version>>(), api, item.shader);
        auto  bind    = [&](texture_ptr const& texture, u32 map, u32 coord, u32 source) {
            cmd.textures.push_back(bind_t{
                    .texture  = texture,
                    .texmap   = static_cast<stage_t::texmap_t>(stage_t::texmap0 + map),
                    .texcoord = static_cast<stage_t::texcoord_t>(stage_t::texcoord0 + coord),
                    .gen_src  = static_cast<decltype(bind_t::gen_src)>(bind_t::src_tex0 + source),
            });
        };
        cmd.material_color = Vecf4{1.f};
        switch(mat.kind)
        {
        case material_t::environment: {
            texture_ptr const base   = textures.get(bitmaps, mat.maps[0].map);
            texture_ptr const detail = textures.get(bitmaps, mat.maps[1].map);
            texture_ptr const light =
                item.structure ? textures.get(bitmaps, item.structure->lightmap, GX_CLAMP) : nullptr;
            if(base && light)
            {
                cmd.program = detail ? programs.lightmapped_detail : programs.lightmapped;
                bind(base, 0, 0, 0);
                bind(light, 1, 1, 1);
                if(detail)
                    bind(detail, 2, 2, 2);
            } else if(base || light)
            {
                cmd.program = programs.texture;
                bind(base ? base : light, 0, 0, base ? 0 : 1);
            } else
                return false;
            return true;
        }
        case material_t::model: {
            texture_ptr const base = textures.get(bitmaps, mat.maps[0].map);
            bool const        sky  = pass_is_sky(item.pass);
            if(!base && sky)
                return false;
            cmd.program = sky ? programs.texture : base ? programs.lit : programs.lit_flat;
            if(base)
                bind(base, 0, 0, 0);
            return true;
        }
        case material_t::layers:
        case material_t::combiners: {
            for(u32 i = 0; i < mat.maps.size(); i++)
            {
                auto id = mat.maps[i].map;
                if(i == 0 && mat.counter.digits && item.model && item.model->object_function[0] >= 0.f)
                    id = bitmaps.resolve(
                        *mat.counter.digits,
                        mat.counter.digit(item.model->object_function[0], numeric_place(p, item)));
                texture_ptr const map = textures.get(bitmaps, id);
                if(!map)
                    return false;
                bind(map, i, i, 0);
                cmd.textures.back().gen_mtx = GX_TEXMTX0 + i * 3;
                m_uv[i]                     = mat.maps[i].matrix(m_secs);
            }
            cmd.program            = mat.program;
            cmd.texture_transforms = gsl::span<Matf4 const>(m_uv.data(), mat.maps.size());
            if(mat.kind == material_t::combiners)
            {
                cmd.material_color = gx_sotr::material_color();
                cmd.konst_colors =
                    mat.konst(m_secs, item.model ? item.model->object_function : std::array<f32, 4>{});
            }
            return true;
        }
        case material_t::water: {
            texture_ptr const base = textures.get(bitmaps, mat.maps[0].map);
            if(!base)
                return false;
            cmd.program        = programs.tinted;
            cmd.material_color = Vecf4{1.f, 1.f, 1.f, .6f};
            bind(base, 0, 0, 0);
            return true;
        }
        default:
            return false;
        }
    }

    void draw_item(Proxy& p, item_t const& item, lens_t const& lens, gexxo::blend_state const& blend)
    {
        gexxo::draw_command cmd{
            .call = {.indexed = true, .instanced = true},
            .data = {.elements = {.type = semantic::type_t::u16}, .instances = {.count = 1}},
        };
        cmd.perspective = lens;
        if(!dress(p, item, cmd))
            return;

        Matf4 modelview = m_view;
        m_batches.clear();
        if(item.structure)
        {
            auto const* bsp   = structure_of(p, item.structure->bsp);
            u32 const   index = item.draw->draw.data.front().elements.offset;
            if(!bsp || (index >> 16) >= bsp->groups.size() ||
               (index & 0xFFFF) >= bsp->groups[index >> 16].meshes.size())
                return;
            auto const& mesh = geometry.structure(*bsp, *bsp->groups[index >> 16].meshes[index & 0xFFFF].mesh);
            use(cmd, mesh);
            cmd.call.mode =
                mesh.strip ? gexxo::drawing::primitive::triangle_strip : gexxo::drawing::primitive::triangle;
        } else
        {
            modelview    = m_view * item.model->transform;
            auto& models = p.subsystem<ModelCache<halo_version>>();
            if(item.pose != ~0u)
            {
                auto const& mesh = geometry.skinned(models, *item.part);
                m_palettes.resize(mesh.batches.size() * gx_skin::palette_size);
                for(u32 i = 0; i < mesh.batches.size(); i++)
                {
                    auto const& batch   = mesh.batches[i];
                    Matf4*      palette = &m_palettes[i * gx_skin::palette_size];
                    for(u32 k = 0; k < batch.keys.size(); k++)
                        palette[k] = modelview * gx_skin::matrix(batch.keys[k], m_poses[item.pose]);
                    m_batches.push_back(
                        {batch.mesh.array.get(), batch.mesh.indices,
                         gsl::span<Matf4 const>(palette, batch.keys.size()), batch.strip});
                }
                if(m_batches.empty())
                    return;
                cmd.batches   = m_batches;
                cmd.call.mode = gexxo::drawing::primitive::triangle;
            } else
            {
                use(cmd, geometry.model(models, *item.part));
                cmd.call.mode = gexxo::drawing::primitive::triangle_strip;
            }
        }
        if(!cmd.vertices && cmd.batches.empty())
            return;
        cmd.instance_transforms = gsl::span<Matf4 const>(&modelview, 1);

        gexxo::cull_state const cull{.front_face = false};
        if(pass_is_sky(item.pass))
            api.submit(cmd, cull, blend);
        else
            api.submit(cmd, cull, blend, gexxo::depth_state{.write = pass_is_opaque(item.pass)});
    }

    static void use(gexxo::draw_command& cmd, mesh_t const& mesh)
    {
        cmd.vertices            = mesh.array;
        cmd.data.elements.count = mesh.indices;
        cmd.data.arrays.count   = mesh.vertices;
    }

    static BSPItem const* structure_of(Proxy& p, generation_idx_t id)
    {
        auto const& bsps = p.subsystem<BSPCache<halo_version>>();
        if(!id.valid() || id.gen != bsps.generation)
            return nullptr;
        auto const it = bsps.find(id);
        return it == bsps.m_cache.end() ? nullptr : &it->second;
    }

    struct card_t
    {
        impostors_t::entry_t* entry{nullptr};
        Model const*          model{nullptr};
        explicit operator bool() const
        {
            return entry;
        }
    };

    struct fog_t
    {
        bool  on{false};
        f32   start{0.f}, end{0.f};
        Vecf3 color{0.f};
    };

    gexxo::api                             api;
    std::shared_ptr<gexxo::rendertarget_t> target;
    texture_store                          textures;
    geometry_store                         geometry;
    impostors_t                            impostors;
    material_store                         materials;
    programs_t                             programs;
    quads_t                                quads;
    effects_t                              effects;
    hud_t                                  hud;
    menu_t                                 menu;

    std::vector<item_t>                               m_items;
    std::vector<card_t>                               m_cards;      /*!< Drawn by their pictures */
    card_t                                            m_posing;     /*!< Whose picture is next, */
    std::vector<item_t>                               m_pose_items; /*!< and its parts */
    std::vector<std::vector<Matf4>>                   m_poses;
    std::map<u64, u32>                                m_posed; /*!< By object, into m_poses */
    std::vector<Matf4>                                m_palettes;
    std::vector<gexxo::draw_command::batch_t>         m_batches;
    std::array<Matf4, 4>                              m_uv;
    Matf4                                             m_view{1.f};
    Vecf3                                             m_eye{};
    Vecf3                                             m_facing{};
    f32                                               m_pixels{0.f}; /*!< A unit's size on screen, a unit away */
    lens_t                                            m_world_lens, m_sky_lens, m_fp_lens;
    fog_t                                             m_fog;
    f32                                               m_secs{0.f};
    u32                                               m_generation{0};
    u32                                               m_covered{1}; /*!< Frames so far, 0 when it is over */
    u64                                               m_cover_start{0};
    u64                                               m_reported{0};
    u64                                               m_began{0};
    bool                                              m_slow{false};
    u32 m_card_errors = 0;
    u32                                               m_frame{0};
    u32                                               m_block{geometry_block};
    bool                                              m_drawing{false};
};

void alloc_renderer(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<Renderer>();
}

} // namespace gx
