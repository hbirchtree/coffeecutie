#include "h3_scene.h"
#include "h3_map.h"
#include "../world/player_bodies.h"
#include "../world/column_grid.h"
#include "../world/game_hud.h"
#include "../world/game_items.h"
#include "../world/squads.h"
#include "../scripting/level_scripts.h"
#include "../world/units.h"
#include "../world/vehicles.h"
#include "../world/placement.h"
#include "../world/texels.h"
#include "../world/map_lifecycle.h"
#include "../world/player_spawn.h"
#include "../world/static_collision.h"
#include "animation/animation.h"
#include "h3_sound.h"

#include "components.h"
#include "data.h"
#include "physics.h"
#include "caching/resource_creation.h"
#include "audio/sound_cache.h"
#include "audio/sounds.h"

#include <fmt/ranges.h>
#include <blam/elegy/animation.h>
#include <blam/elegy/bitmap.h>
#include <blam/elegy/decorator.h>
#include <blam/elegy/firing.h>
#include <blam/elegy/hud.h>
#include <blam/elegy/physics.h>
#include <blam/elegy/shader.h>
#include <blam/elegy/sound.h>
#include <blam/elegy/structure.h>
#include <blam/elegy/views.h>
#include <blam/volta/blam_bitm.h>
#include <peripherals/typing/enum/pixels/format_transform.h>

#include <coffee/components/proxy.h>
#include <coffee/components/subsystem.h>
#include <coffee/core/CDebug>
#include <coffee/core/CFiles>
#include <coffee/graphics/apis/gleam/rhi.h>
#include <coffee/graphics/apis/gleam/rhi_buffer.h>
#include <coffee/graphics/apis/gleam/rhi_system.h>
#include <coffee/graphics/apis/gleam/rhi_texture.h>

#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/packing.hpp>

#if defined(OAF_XMA2_DECODER_ENABLED)
#include <oaf/xma2/xma2_decode.h>
#endif

#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace h3 {

namespace el = blam::elegy;
using semantic::BytesConst;
using semantic::Span;

/* 'H3' in the high bytes of ids this loader makes, apart from other games' */
inline constexpr u64 h3_ids = 0x4833'0000'0000'0000ull;

/* The structure BSP's static body in the physics world */
inline constexpr u64 collision_body_id = h3_ids;

/* A weapon in a unit's hand: drawn where its Model is, carried by the unit */
static const auto held_recipe = compo::EntityRecipe{
    .components = {compo::type_hash_v<Model>()},
    .tags       = ObjectGC,
};

/* A grenade in the air: ProjectileSystem moves its Model */
static const auto flying_recipe = compo::EntityRecipe{
    .components = {compo::type_hash_v<Model>(), compo::type_hash_v<Projectile>()},
    .tags       = ObjectGC,
};

/* A placed object that moves: drawn where its Model is, simulated by physics */
static const auto object_recipe = compo::EntityRecipe{
    .components = {compo::type_hash_v<Model>(), compo::type_hash_v<ObjectPhysics>()},
    .tags       = ObjectGC,
};

/* A placed unit: hurt and killed like Halo 1's */
static const auto unit_recipe = compo::EntityRecipe{
    .components = {compo::type_hash_v<Model>(), compo::type_hash_v<ObjectPhysics>(), compo::type_hash_v<BipedStatus>(),
                   compo::type_hash_v<AnimationPlayback>()},
    .tags       = ObjectGC,
};

/* Collision polygons fanned into triangles, decoded out of the big-endian map */
using world::CollisionMesh;

/* The level's water surfaces: water is drawn, not collided with, so what
 * stands in it is found by height */
struct WaterSurfaces
{
    world::ColumnGrid<std::array<Vecf3, 3>> triangles;

    void add(std::array<Vecf3, 3> const& t)
    {
        triangles.add(t, t);
    }

    /*! The highest water surface above `point` that is below `ceiling` */
    std::optional<f32> surface_above(Vecf3 const& point, f32 ceiling) const
    {
        std::optional<f32> out;
        triangles.for_each_at(point, [&](std::array<Vecf3, 3> const& t) {
            Vecf2 const a = Vecf2(t[1] - t[0]), b = Vecf2(t[2] - t[0]), p = Vecf2(point - t[0]);
            f32 const   d = a.x * b.y - a.y * b.x;
            if(std::abs(d) < 1e-8f)
                return;
            f32 const u = (p.x * b.y - p.y * b.x) / d, v = (a.x * p.y - a.y * p.x) / d;
            if(u < 0.f || v < 0.f || u + v > 1.f)
                return;
            f32 const z = t[0].z + u * (t[1].z - t[0].z) + v * (t[2].z - t[0].z);
            if(z > point.z && z < ceiling && (!out || z > *out))
                out = z;
        });
        return out;
    }
};

/* The pixel formats Halo 1/2 already upload, by Halo 3 format */
static std::optional<blam::bitm::format_t> h1_format(el::bitmap_format_t format)
{
    using blam::bitm::format_t;
    using enum el::bitmap_format_t;
    switch(format)
    {
    case dxt1:
        return format_t::BC1;
    case dxt3:
        return format_t::BC2;
    case dxt5:
        return format_t::BC3;
    case a8:
        return format_t::A8;
    case y8:
        return format_t::Y8;
    case ay8:
        return format_t::AY8;
    case a8y8:
        return format_t::A8Y8;
    case r5g6b5:
        return format_t::R5G6B5;
    case a4r4g4b4:
        return format_t::ARGB4;
    case a8r8g8b8:
        return format_t::ARGB8;
    case x8r8g8b8:
        return format_t::XRGB8;
    case v8u8:
        return format_t::V8U8;
    default:
        return std::nullopt;
    }
}

/* The 360's one- and two-channel block formats: BC4/BC5 plus where the
 * channels go */
struct rgtc_t
{
    typing::pixels::PixDesc                    desc;
    std::array<gfx::textures::swizzle_t, 4>    swizzle;
};

static std::optional<rgtc_t> rgtc_format(el::bitmap_format_t format)
{
    using enum el::bitmap_format_t;
    using gfx::textures::swizzle_t;
    using typing::pixels::CompFmt;
    using typing::pixels::comp_flags;
    using typing::pixels::pix_fmt;
    auto bc4 = CompFmt(pix_fmt::BCn, comp_flags::BC4);
    auto bc5 = CompFmt(pix_fmt::BCn, comp_flags::BC5);
    constexpr auto r = swizzle_t::red, g = swizzle_t::green, one = swizzle_t::one,
                   zero = swizzle_t::zero;
    switch(format)
    {
    /* The plain one shapes sprites by its value, too */
    case dxt5a:
        return rgtc_t{bc4, {r, r, r, r}};
    case dxt5a_mono:
        return rgtc_t{bc4, {r, r, r, one}};
    case dxt5a_alpha:
        return rgtc_t{bc4, {one, one, one, r}};
    case dxn:
        return rgtc_t{bc5, {r, g, zero, one}};
    case dxn_mono_alpha:
        return rgtc_t{bc5, {r, r, r, g}};
    default:
        return std::nullopt;
    }
}

/* Parses a Halo 3 cache into H3Scene: the starting structure BSP from the
 * scenario lightmap, its instances and the scenery placed in it. Event
 * driven, no frame work */
struct H3MapLoader : compo::SubsystemBase
{
    using type = H3MapLoader;

    H3MapLoader(compo::EntityContainer& e, H3Scene& scene, H3Map& map, H3SoundBank& bank)
        : m_container(e)
        , m_scene(scene)
        , m_held(map)
        , m_bank(bank)
    {
    }

    /* True if the load is a Halo 3 map's; it is then loaded (or at least
     * attempted) here and no other loader must see it */
    bool on_map_load(MapLoadEvent const& load)
    {
        if(!load.file)
            return false;
        if(load.game != MapGameEvent::halo3)
        {
            if(m_fetch)
                m_fetch->cancel();
            m_fetch.reset();
            m_sides.reset();
            m_fonts.reset();
            unload();
            return false;
        }
        using comp_app::FileMapper;
        auto& mapper = m_container.subsystem_cast<comp_app::FileMapper>();
        if(m_fetch)
            m_fetch->cancel();
        m_fetch = mapper.fetch_set(
            {{.url = *load.file}},
            rq::runtime_queue::GetCurrentQueue().value(),
            [this, load](FileMapper::FetchSet& set, size_t) {
                auto file  = set.resource(0);
                auto bytes = file ? static_cast<BytesConst>(*file) : BytesConst{};
                if(!is_halo3_cache(bytes))
                {
                    cWarning("H3: {} could not be read", load.file->internUrl);
                    m_container.subsystem_cast<LoadingStatus>().end();
                    return;
                }
                if(!load_cache(load, bytes, std::move(file)))
                    m_container.subsystem_cast<LoadingStatus>().end();
            });
        m_container.subsystem_cast<LoadingStatus>().begin(m_fetch);
        return true;
    }

    static bool is_halo3_cache(BytesConst const& bytes)
    {
        if(!bytes.data || bytes.size < sizeof(el::file_header_t))
            return false;
        auto const* header = reinterpret_cast<el::file_header_t const*>(bytes.data);
        return header->valid() && header->version.value() == el::halo3_version;
    }

    void unload()
    {
        m_player_unit.reset();
        m_died.clear();
        m_water = {};
        m_footsteps = nullptr;
        m_step_from.reset();
        m_impact_sounds.clear();
        m_impacts.clear();
        if(m_bank.loaded)
        {
            m_bank.loaded = false;
            m_bank.music  = {};
            m_bank.generation++;
        }
        m_scene.loaded = false;
        m_scene.materials.clear();
        m_scene.lightprobe.reset();
        m_scene.lightprobe_sampler.reset();
        m_scene.cubemaps.clear();
        m_scene.cubemap_probes.clear();
        m_scene.lights.clear();
        m_scene.change_colors.clear();
        m_scene.spawned_lights.clear();
        m_scene.animations.clear();
        m_scene.units.clear();
        m_cube_textures.clear();
        m_scene.baked.clear();
        m_vertices.clear();
        m_object_lights.clear();
        m_decorator_texels.clear();
        m_scene.decorators.clear();
        m_scene.particles.clear();
        m_particle_looks.clear();
        m_particle_models.clear();
        m_container.subsystem_cast<world::GameItems>().clear();
        m_container.subsystem_cast<world::GameHud>().clear();
        m_indices.clear();
        m_material_index.clear();
        m_textures.clear();
        m_model_views.clear();
        m_unit_clips.clear();
        m_damage_table = nullptr;
        m_breakages.clear();
        m_side_maps.clear();
        m_side_files.clear();
        m_zone_masks.clear();
        m_switches.clear();
        m_zone_set = -1;
        stop_level_scripts(m_container);
        m_container.subsystem_cast<world::Squads>().clear();
        m_actor_looks.clear();
        m_held_weapons.clear();
        m_loader.reset();
        m_held.map = nullptr;
        m_map.reset();
        m_file.reset();
    }

    /* From the physics bus; heard in start_frame */
    void on_impact(Physics::Impact const& impact)
    {
        if(m_impact_sounds.contains(impact.entity_id))
            m_impacts.push_back(impact);
    }

  private:
    bool load_cache(
        MapLoadEvent const&                             load,
        BytesConst const&                               bytes,
        std::shared_ptr<comp_app::FileMapper::Resource> file)
    {
        world::announce_game(m_container, MapGameEvent::halo3);
        unload();
        /* The map stays mapped for as long as it is loaded */
        m_file = std::move(file);
        world::clear_world(m_container);
        ensure_gpu();
        m_scene.generation++;

        auto map = el::map_container::from_bytes(bytes);
        if(!map.has_value() || !map->has_tags())
        {
            cWarning("H3: not a loadable Halo 3 cache");
            return false;
        }
        m_map      = std::make_unique<el::map_container>(map.value());
        m_held.map = m_map.get();
        auto res   = el::resource_loader::create(*m_map);
        if(!res)
        {
            cWarning("H3: no resource tables");
            return false;
        }
        m_loader = std::make_unique<el::resource_loader>(*res);
        fetch_side_caches(load);
        return true;
    }

    /* The rest of a load, once the side caches are attached */
    bool finish_load(MapLoadEvent const& load)
    {
        struct end_loading_t
        {
            LoadingStatus& status;
            ~end_loading_t()
            {
                status.end();
            }
        } end_loading{m_container.subsystem_cast<LoadingStatus>()};
        bool ok = load_world();
        if(ok)
            load_music();
        if(ok)
            load_world_sounds();
        if(ok)
            load_weapon_sounds();
        if(ok)
            load_hud();
        m_loader->trim();
        if(!ok)
        {
            cWarning("H3: nothing loaded from {}", load.file->internUrl);
            return false;
        }
        if(auto window = m_container.service<comp_app::WindowInfo>())
            window->setName(fmt::format("Blam! : {}", m_map->name()));
        m_scene.loaded = true;
        WorldReadyEvent ready{
            .game        = MapGameEvent::halo3,
            .map_name    = load.file->path().fileBasename().removeExt().internUrl,
            .fingerprint = world::fingerprint_of(
                MapGameEvent::halo3, *m_map, [this](el::tag_t const& tag) {
                    auto const* group = m_map->group_of(tag);
                    return std::pair{group ? std::bit_cast<u32>(group->group) : 0u, m_map->id_of(tag).value()};
                }),
            .type        = static_cast<blam::maptype_t>(m_map->header->map_type.value()),
        };
        if(auto const scnr = m_map->find<el::scenario_t>())
        {
            for(auto const& start : m_map->span(scnr->starting_locations))
                ready.starts.push_back({.position = start.position, .yaw = start.facing.value().x});
            /* The multiplayer maps place theirs as objects */
            std::vector<WorldReadyEvent::start_t> placed;
            for(auto const& [placement, ref] : el::placements(*m_map, scnr->scenery, scnr->scenery_palette))
            {
                auto const view = ref ? el::object_view::of(*m_map, *ref) : el::object_view{};
                auto const mp   = view.object ? m_map->span(view.object->multiplayer) : Span<el::multiplayer_object_t const>();
                if(mp.empty() || mp[0].type != el::multiplayer_object_type_t::player_spawn_location)
                    continue;
                /* TODO: starts of the other game types */
                auto const engines = placement.game_engines.value();
                if(engines != el::game_engine_flags_t::none &&
                   !stl_types::any_flag_of(engines, el::game_engine_flags_t::slayer))
                    continue;
                Vecf3 const ahead = placement.object.orientation() * Vecf3(1.f, 0.f, 0.f);
                u16 const   team  = placement.team;
                placed.push_back({
                    .position = placement.object.position,
                    .yaw      = std::atan2(ahead.y, ahead.x),
                    .team     = team < el::scenery_placement_t::neutral_team ? team : WorldReadyEvent::start_t::any_team,
                });
            }
            if(!placed.empty())
                ready.starts = std::move(placed);
            auto const volumes = m_map->span(scnr->trigger_volumes);
            for(auto const& kill : m_map->span(scnr->kill_triggers))
                if(i16 const i = kill.trigger_volume; i >= 0 && static_cast<size_t>(i) < volumes.size())
                {
                    auto const& volume = volumes[static_cast<size_t>(i)];
                    ready.kills.push_back({volume.forward, volume.up, volume.position, volume.extents});
                }
        }
        world::announce_world_ready(m_container, std::move(ready));
        if(auto const scnr = m_map->find<el::scenario_t>())
            load_scripts(*scnr);
        /* The Halo 1 systems key off LoadingStatus; only the app state says
         * "loaded" (which is what the dummy plug waits for) */
        if(auto* app_info = m_container.service<comp_app::AppInfo>())
            app_info->setState(comp_app::interfaces::AppInfo::loaded);
        return true;
    }

    /* Halo 3 sounds play through the shared SoundSystem: decoded here into
     * SoundItems, registered under their tag */
    static u64 sound_key(el::tag_reference<> const& ref)
    {
        return ExternalSound{MapGameEvent::halo3, ref.tag_id.value()}.key();
    }
    static_assert(ExternalSound{MapGameEvent::halo3, 0}.key() == h3_ids);

    static f32 db_gain(f32 db)
    {
        return std::pow(10.f, db / 20.f);
    }

    /* Each pitch range's permutations decoded on their own; how loud and how
     * far it carries from the gestalt's playback */
    bool decode_sound(
        el::tag_reference<> const& ref, std::vector<SoundItem::pitch_range_t>& ranges, SoundItem::props_t& props)
    {
#if defined(FEATURE_ENABLE_OAF) && defined(OAF_XMA2_DECODER_ENABLED)
        auto&       cache   = m_container.subsystem_cast<SoundCache<halo_version>>();
        auto const& map     = *m_map;
        auto        magic   = map.magic();
        auto        gestalt = map.find<el::sound_gestalt_t>();
        auto        sound   = map.get<el::sound_t>(ref);
        if(!cache.api || !gestalt || !sound)
            return false;
        auto const* codec = sound->codec.resolve(gestalt->codecs.span(magic));
        if(!codec || codec->compression != el::sound_compression_t::xma2)
            return false;
        auto view = m_loader->load(sound->resource);
        if(!view.has_value())
            return false;
        for(auto const& range : sound->pitch_ranges(*gestalt, magic))
        {
            SoundItem::pitch_range_t out;
            for(auto const& perm : el::permutations_of(range, *gestalt, magic))
            {
                auto bytes = el::permutation_data(perm, *gestalt, magic, view.value());
                if(bytes.empty())
                    continue;
                auto                       buffer = cache.api->alloc_buffer();
                oaf::decode::xma2::decoder xma2;
                if(!xma2.decode(
                       gsl::span<const char>(reinterpret_cast<char const*>(bytes.data()), bytes.size()),
                       {.channels = codec->channels(), .rate = codec->rate(), .samples = perm.sample_count},
                       *buffer))
                    continue;
                m_sound_bytes += size_t(perm.sample_count) * codec->channels() * 2;
                out.permutations.push_back({.buffer = std::move(buffer)});
            }
            out.count = static_cast<u32>(out.permutations.size());
            if(!out.permutations.empty())
                ranges.push_back(std::move(out));
        }
        if(auto const* playback = sound->playback.resolve(gestalt->playbacks.span(magic)))
        {
            props.gain_modifier = db_gain(playback->gain_base);
            props.min_distance  = playback->minimum_distance;
            props.max_distance  = playback->maximum_distance;
        }
        /* Unset distances: audible across a room, gone across the level */
        if(props.min_distance <= 0.f)
            props.min_distance = 1.f;
        if(props.max_distance <= props.min_distance)
            props.max_distance = std::max(props.min_distance * 10.f, 20.f);
        return !ranges.empty();
#else
        (void)ref, (void)ranges, (void)props;
        return false;
#endif
    }

    /* Hands a decoded sound to the SoundCache under `key`; the key, 0 if it
     * does not play */
    u64 register_sound(u64 key, SoundItem&& item)
    {
        bool const ok = item.valid() &&
                        m_container.subsystem_cast<SoundCache<halo_version>>().add_external(key, std::move(item)).valid();
        m_sound_keys[key] = ok;
        return ok ? key : 0;
    }

    /* Every weapon a player can hold here: the starting profiles' and the
     * palette's, which can be picked up */
    std::vector<el::tag_reference<> const*> holdable_weapons(el::scenario_t const& scnr) const
    {
        std::vector<el::tag_reference<> const*> out;
        for(auto const& profile : m_map->span(scnr.starting_profiles))
            for(auto const* ref : {&profile.primary_weapon, &profile.secondary_weapon})
                out.push_back(ref);
        for(auto const& entry : m_map->span(scnr.weapon_palette))
            out.push_back(&entry.object);
        return out;
    }

    /* A bitmap's image as the HUD draws it, null for a format it has not */
    std::shared_ptr<world::HudImages::image_t const> read_hud_image(el::bitmap_t const& bitmap, size_t index)
    {
        using blam::bitm::format_t;
        auto const& map         = *m_map;
        auto const& image       = map.span(bitmap.images)[index];
        auto const  hardware    = map.span(bitmap.hardware_textures);
        auto const  interleaved = map.span(bitmap.interleaved_textures);
        bool const  in_pair     = index >= hardware.size() && image.interleaved_interop >= 0 &&
                             static_cast<size_t>(image.interleaved_interop) < interleaved.size();
        if((!in_pair && index >= hardware.size()) || image.type.value() != el::bitmap_type_t::texture_2d)
            return nullptr;
        auto const view = m_loader->load(
            in_pair ? interleaved[static_cast<size_t>(image.interleaved_interop)].resource : hardware[index].resource);
        if(!view.has_value())
            return nullptr;
        auto const      format = image.format.value();
        u32 const       width = static_cast<u32>(image.width.value()), height = static_cast<u32>(image.height.value());
        std::vector<u8> pixels;
        if(in_pair ? !el::linearize(
                         el::top_level_interleaved(view.value(), image), format, width, height, image.xbox_flags, pixels)
                   : !el::linearize_level(view.value(), image, 0, pixels))
            return nullptr;
        auto h1 = h1_format(format);
        if(format == el::bitmap_format_t::dxn_mono_alpha)
        {
            std::vector<u8> texels;
            el::decode_dxn(pixels, width, height, texels);
            pixels = std::move(texels);
            h1     = format_t::A8Y8;
        }
        if(!h1)
            return nullptr;
        if(*h1 == format_t::BC1 || *h1 == format_t::BC2 || *h1 == format_t::BC3)
            return world::HudImages::of_blocks(*h1, std::move(pixels), width, height);
        world::fix_channels(*h1, pixels);
        if(auto const swizzle = world::channel_swizzle(*h1))
            pixels = world::expand_rgba8(*h1, *swizzle, pixels, width, height);
        return world::HudImages::of_texels(pixels, width, height);
    }

    /* What a HUD sprite's sequence shows, read into `images` */
    std::optional<blam::hud::image_t> hud_image(world::HudImages& images, el::tag_reference<> const& ref, i32 sequence)
    {
        auto const& map    = *m_map;
        auto const  bitmap = map.get<el::bitmap_t>(ref);
        if(!bitmap)
            return std::nullopt;
        /* Without sequences it is the image itself */
        i32   at = sequence;
        Vecf4 rect{0.f, 0.f, 1.f, 1.f};
        if(auto const* from = el::at(map.span(bitmap->sequences), sequence))
        {
            at = from->first_bitmap.value();
            if(auto const sprites = map.span(from->sprites); !sprites.empty())
            {
                auto const& sprite = sprites[0];
                at                 = sprite.bitmap.value();
                rect = Vecf4(sprite.left.value(), sprite.top.value(), sprite.right.value(), sprite.bottom.value());
            }
        }
        auto const* image = el::at(map.span(bitmap->images), at);
        if(!image)
            return std::nullopt;
        return images.add(
            ref.tag_id.value(),
            static_cast<u32>(at),
            static_cast<u32>(image->width.value()),
            static_cast<u32>(image->height.value()),
            rect,
            [&] { return read_hud_image(*bitmap, static_cast<size_t>(at)); });
    }

    /* A font's digits for the HUD, null without the package */
    std::shared_ptr<blam::hud::digits_t const> hud_digits(world::HudImages& images, el::font::slot_t slot) const
    {
        using blam::from_le; /* Unlike the maps */
        auto const bytes   = m_fonts ? static_cast<BytesConst>(*m_fonts) : BytesConst{};
        auto const package = el::font::package_t::from_bytes(Span<const u8>(bytes.data, bytes.size));
        auto const font    = package ? package->font_of(slot) : std::nullopt;
        auto const metrics = font ? package->metrics(*font) : std::nullopt;
        if(!metrics)
            return nullptr;
        i32 const ascent = from_le(metrics->ascending_height);
        i32 const height = ascent + from_le(metrics->descending_height) + from_le(metrics->leading);
        return images.add_digits(static_cast<f32>(height), [&](char c) {
            std::optional<world::HudImages::glyph_t> out;
            auto const glyph = package->glyph(*font, static_cast<char16_t>(c));
            if(!glyph)
                return out;
            auto const& [shape, coded] = *glyph;
            u32 const width = from_le(shape.width), rows = from_le(shape.height);
            if(auto pixels = blam::decode_glyph(coded, width, rows))
                out = {
                    .width   = width,
                    .height  = rows,
                    .advance = static_cast<f32>(from_le(shape.advance)),
                    .bearing = Vecf2(from_le(shape.origin_x), ascent - from_le(shape.origin_y)),
                    .rgba    = std::move(*pixels),
                };
            return out;
        });
    }

    /* The player unit's HUD and that of each weapon that can be held, in the
     * default character's colours */
    void load_hud()
    {
        auto const& map = *m_map;
        auto&       hud = m_container.subsystem_cast<world::GameHud>();
        hud.clear();
        auto const scnr    = map.find<el::scenario_t>();
        auto const globals = map.find<el::hud::globals_t>();
        auto const skins   = globals ? map.span(globals->skins) : Span<el::hud::skin_t const>{};
        if(!scnr || skins.empty())
            return;
        world::HudImages images;
        auto const       image_of = [&](el::tag_reference<> const& bitmap, i32 sequence) {
            return hud_image(images, bitmap, sequence);
        };
        std::map<el::font::slot_t, std::shared_ptr<blam::hud::digits_t const>> fonts;
        auto const digits_of = [&](el::font::slot_t slot) {
            auto [it, fresh] = fonts.try_emplace(slot);
            if(fresh)
                it->second = hud_digits(images, slot);
            return it->second;
        };
        if(auto const* player = player_representation())
            if(auto const unit = map.get<el::biped_t>(player->third_person_unit))
                if(auto const interfaces = map.span(unit->hud_interfaces); !interfaces.empty())
                    if(auto const definition = map.get<el::hud::definition_t>(interfaces[0]))
                        hud.unit = hud_layout_of(*definition, map, skins[0], image_of, digits_of);
        for(auto const* ref : holdable_weapons(*scnr))
        {
            auto const weapon = map.get<el::weapon_t>(*ref);
            if(!weapon || hud.weapons.contains(ref->tag_id.value()))
                continue;
            auto const definition = map.get<el::hud::definition_t>(weapon->hud_interface);
            if(!definition)
                continue;
            auto const  modes = firing_modes(*weapon, map);
            auto const* magazine =
                modes.empty() ? nullptr : el::at(map.span(weapon->magazines), modes[0].barrel->magazine.value());
            hud.weapons[ref->tag_id.value()] = {
                .layout      = hud_layout_of(*definition, map, skins[0], image_of, digits_of),
                .loaded_most =
                    static_cast<u16>(magazine ? std::max<i16>(magazine->rounds_loaded_maximum.value(), 0) : 0),
            };
        }
        cDebug("H3: HUD: {} unit widgets, {} weapons, {} images", hud.unit.widgets.size(), hud.weapons.size(), images.images.size());
        world::publish_hud(m_container, std::move(images));
    }

    /* What those weapons play as they fire and land, decoded while the
     * resources are open */
    void load_weapon_sounds()
    {
        auto const scnr = m_map->find<el::scenario_t>();
        if(!scnr)
            return;
        u32 count = 0, impacts = 0;
        std::vector<u32> weapons = world::mounted_guns(m_container, MapGameEvent::halo3);
        for(auto const* ref : holdable_weapons(*scnr))
            weapons.push_back(ref->tag_id.value());
        for(u32 const tag : weapons)
            if(auto const weapon = m_map->get<el::weapon_t>(el::datum_index::of(tag)))
            {
                count += ensure_sound(pickup_sound(*weapon)) != 0;
                for(auto const& mode : firing_modes(*weapon, *m_map))
                {
                    for(auto const* sound : firing_sounds(mode, *m_map))
                        count += ensure_sound(*sound) != 0;
                    auto const* proj = projectile_of(mode, *m_map);
                    if(!proj)
                        continue;
                    for(auto const* sound : impact_sounds(*proj, *m_map, blam::landing_effect_t::detonate))
                        impacts += ensure_sound(*sound) != 0;
                    for(auto const* effect : impact_effects(*proj, *m_map, blam::landing_effect_t::detonate))
                        load_effect_particles(*effect);
                    for(auto const* effect : projectile_effects(*proj, *m_map))
                        load_effect_particles(*effect);
                }
            }
        /* Grenades leaving the hand, landing and going off */
        for(auto const& grenade : grenades_of(*m_map))
        {
            if(auto const lying = m_map->get<el::equipment_t>(grenade.equipment))
                count += ensure_sound(pickup_sound(*lying)) != 0;
            auto const proj = m_map->get<el::projectile_t>(grenade.projectile);
            if(!proj)
                continue;
            std::vector<el::tag_reference<> const*> effects;
            for(auto const slot : blam::landing_effects)
            {
                for(auto const* sound : impact_sounds(*proj, *m_map, slot))
                    impacts += ensure_sound(*sound) != 0;
                std::ranges::copy(impact_effects(*proj, *m_map, slot), std::back_inserter(effects));
            }
            for(bool const grounded : {false, true})
                std::ranges::copy(detonation_effects(*proj, *m_map, grounded), std::back_inserter(effects));
            effects.push_back(&grenade.throwing_effect);
            for(auto const* effect : effects)
            {
                for(auto const* sound : effect_sounds(*m_map, *effect))
                    impacts += ensure_sound(*sound) != 0;
                load_effect_particles(*effect);
            }
        }
        for(auto const& [_, breakage] : m_breakages)
            world::each_effect(breakage.get(), [&](blam::breakage_t::effect_t const& effect) {
                for(u32 const sound : effect.sounds)
                    impacts += ensure_sound(el::tag_reference<>::of(blam::tag_class_t::snd, sound)) != 0;
                load_effect_particles(el::tag_reference<>::of(blam::tag_class_t::effe, effect.tag));
            });
        cDebug("H3: {} weapon firing sounds, {} impact sounds", count, impacts);
        cDebug("H3: {} impact particle systems, {} decals, {} looks", m_scene.particles.systems.size(), m_scene.particles.decals.size(), m_scene.particles.looks.size());
    }

    static particles::input_t particle_input(el::particle_input_t input)
    {
        auto const value = static_cast<u8>(input);
        return value < static_cast<u8>(particles::input_t::count) ? static_cast<particles::input_t>(value)
                                                                  : particles::input_t::particle_age;
    }

    /* A contrail's inputs: its profiles are particles, the contrail the system */
    static particles::input_t particle_input(el::contrail_input_t input)
    {
        using in = particles::input_t;
        static constexpr std::array<in, 15> contrail{
            in::particle_age,
            in::particle_random,
            in::particle_correlation_1,
            in::particle_correlation_2,
            in::particle_correlation_3,
            in::particle_correlation_4,
            in::game_time,
            in::system_age,
            in::system_random,
            in::system_correlation_1,
            in::system_correlation_2,
            in::location_lod, /* Its speed: taken as full */
            in::location_lod,
            in::effect_a,
            in::effect_b,
        };
        auto const value = static_cast<size_t>(input);
        return value < contrail.size() ? contrail[value] : in::particle_age;
    }

    static particles::modifier_t particle_modifier(el::output_modifier_t modifier)
    {
        using from = el::output_modifier_t;
        return modifier == from::plus    ? particles::modifier_t::plus
               : modifier == from::times ? particles::modifier_t::times
                                         : particles::modifier_t::none;
    }

    /* The local styles stand by the world's axes; models draw no quad */
    static particles::billboard_t particle_billboard(el::particle_billboard_t style)
    {
        using from = el::particle_billboard_t;
        using to   = particles::billboard_t;
        switch(style)
        {
        case from::parallel_to_direction:
            return to::along_travel;
        case from::perpendicular_to_direction:
            return to::across_travel;
        case from::vertical:
        case from::local_vertical:
            return to::upright;
        case from::horizontal:
        case from::local_horizontal:
            return to::flat;
        default:
            return to::screen_facing;
        }
    }

    /* A property as the shared particles take it; a blob too short to read
     * stands for its stored constant */
    template<typename Input>
    particles::property_t particle_property(el::property_t<Input> const& in) const
    {
        particles::property_t out{
            .input          = particle_input(in.input),
            .range          = particle_input(in.range),
            .modifier       = particle_modifier(in.modifier),
            .modifier_input = particle_input(in.modifier_input),
            .curve          = in.decode(*m_map),
        };
        if(!out.curve.valid)
        {
            out.curve.valid = true;
            out.curve.lower = out.curve.upper = in.constant.value();
        }
        return out;
    }

    template<typename Input>
    particles::vector_property_t particle_vector(el::vector_property_t<Input> const& in) const
    {
        return {particle_property(in.mapping), in.from.value(), in.to.value()};
    }

    /* A render method's look: its base map and blending */
    particles::look_t method_look(el::tagged<el::render_method_t> method, i16 sequence = 0)
    {
        auto const&       map = *m_map;
        particles::look_t look;
        auto const        view    = el::render_method_view::of(map, method);
        auto              texture = [&](std::string_view name, f32* curve) -> world::Texture {
            if(auto const* slot = view ? view.texture(name) : nullptr)
                if(auto const bitmap = map.get<el::bitmap_t>(slot->bitmap))
                    if(auto tex = texture_for(*bitmap.tag))
                    {
                        if(curve)
                            *curve = curve_of(*bitmap.tag);
                        return *tex;
                    }
            return {};
        };
        look.palettized = view && view.option("albedo").starts_with("palettized");
        look.texture    = texture("base_map", look.palettized ? nullptr : &look.curve);
        /* A sheet of sprites: each particle draws one of its sequence's */
        if(auto const* slot = view ? view.texture("base_map") : nullptr)
            if(auto const bitmap = map.get<el::bitmap_t>(slot->bitmap))
                if(auto const sequences = map.span(bitmap->sequences);
                   sequence >= 0 && static_cast<size_t>(sequence) < sequences.size())
                    for(auto const& sprite : map.span(sequences[static_cast<size_t>(sequence)].sprites))
                        look.sprites.push_back({sprite.left.value(), sprite.right.value(), sprite.top.value(), sprite.bottom.value()});
        if(look.palettized)
        {
            look.palette   = texture("palette", &look.curve);
            look.alpha_map = texture("alpha_map", nullptr);
        }
        /* Distortion bends what is behind it by its base map, rather than adding colour */
        if(view && view.option("specialized_rendering") == "distortion")
            look.distortion = view.constant("distortion_scale").value_or(Vecf4(1.f)).x;
        auto const blend = view ? view.option("blend_mode") : std::string_view("additive");
        look.additive    = blend == "additive" || blend == "add_src_times_srcalpha";
        look.multiply    = blend == "multiply"          ? particles::multiply_t::once
                           : blend == "double_multiply" ? particles::multiply_t::doubled
                                                        : particles::multiply_t::none;
        return look;
    }

    /* A contrail system's contrails, as ribbons of profiles left behind */
    void load_contrails(el::tag_reference<> const& ref, std::vector<u32>& systems)
    {
        auto const& map    = *m_map;
        auto const  system = map.get<el::contrail_system_t>(ref);
        if(!system)
            return;
        for(auto const& contrail : map.span(system->contrails))
        {
            auto look   = method_look(el::tagged<el::render_method_t>{system.tag, &contrail.method});
            look.ribbon = true;
            particles::system_t out{.look = static_cast<u32>(m_scene.particles.looks.size()), .ribbon = true};
            m_scene.particles.looks.push_back(std::move(look));
            particles::property_t none{}, one{};
            none.curve = blam::mapping_function::between(0.f, 0.f);
            one.curve  = blam::mapping_function::between(1.f, 1.f);
            out.emitters.push_back({
                .emission_radius   = none,
                .emission_angle    = none,
                .starting_count    = none,
                .maximum_count     = none,
                .emission_rate     = particle_property(contrail.emission_rate),
                .lifespan          = particle_property(contrail.lifespan),
                .self_acceleration = particle_vector(contrail.self_acceleration),
                .initial_velocity  = none,
                .rotation          = none,
                .rotation_rate     = none,
                .size              = particle_property(contrail.size),
                .scale             = one,
                .tint              = particle_property(contrail.color),
                .alpha             = particle_property(contrail.alpha),
            });
            systems.push_back(static_cast<u32>(m_scene.particles.systems.size()));
            m_scene.particles.systems.push_back(std::move(out));
        }
    }

    /* A decal system's marks, lying across the surface an effect lands on */
    void load_decals(el::tag_reference<> const& ref, std::vector<u32>& decals)
    {
        auto const& map    = *m_map;
        auto const  system = map.get<el::decal_system_t>(ref);
        if(!system)
            return;
        for(auto const& decal : map.span(system->decals))
        {
            auto look      = method_look(el::tagged<el::render_method_t>{system.tag, &decal.method});
            look.billboard = particles::billboard_t::across_travel;
            /* Albedo laid under the lighting: darkens the surface by its colour */
            if(look.multiply == particles::multiply_t::none && el::render_method_view::of(map, el::tagged<el::render_method_t>{system.tag, &decal.method}).option("render_pass") == "pre_lighting")
                look.multiply = particles::multiply_t::once;
            decals.push_back(static_cast<u32>(m_scene.particles.decals.size()));
            m_scene.particles.decals.push_back({
                .look     = static_cast<u32>(m_scene.particles.looks.size()),
                .radius   = decal.radius.value(),
                .lifespan = decal.lifespan.value(),
                .decay    = decal.decay_time.value(),
            });
            m_scene.particles.looks.push_back(std::move(look));
        }
    }

    /* A pmdf's triangles, object space, once each; -1 without any */
    i32 particle_model(el::tag_reference<> const& ref)
    {
        auto const& map   = *m_map;
        auto const  model = map.get<el::particle_model_t>(ref);
        if(!model)
            return -1;
        if(auto it = m_particle_models.find(ref.tag_id.value()); it != m_particle_models.end())
            return it->second;
        m_particle_models[ref.tag_id.value()] = -1;
        auto const view = m_loader->load(model->geometry.resource);
        if(!view.has_value())
            return -1;
        auto const compression = map.span(model->geometry.compression);
        particles::model_t out;
        std::vector<el::vertex_t> vertices;
        std::vector<std::array<u16, 3>>   triangles;
        for(auto const& mesh : map.span(model->geometry.meshes))
        {
            auto buffers = el::mesh_buffers::from(view.value(), mesh);
            vertices.clear();
            if(!buffers.decode(compression.empty() ? nullptr : &compression[0], vertices) || vertices.empty())
                continue;
            /* Particle models have no parts: the whole index buffer is the mesh */
            triangles.clear();
            buffers.triangles(mesh.index_type, 0, buffers.index_count(), triangles);
            for(auto const& t : triangles)
                for(u16 c : {t[0], t[2], t[1]})
                    if(c < vertices.size())
                    {
                        out.positions.push_back(vertices[c].position);
                        out.uv.push_back(vertices[c].texcoord);
                    }
        }
        if(out.positions.empty())
            return -1;
        i32 const index = static_cast<i32>(m_scene.particles.models.size());
        m_scene.particles.models.push_back(std::move(out));
        m_particle_models[ref.tag_id.value()] = index;
        return index;
    }

    /* A prt3's look: its base map and blending, once each */
    u32 particle_look(el::tag_reference<> const& ref)
    {
        auto const& map = *m_map;
        auto const  particle = map.get<el::particle_t>(ref);
        if(!particle)
            return 0;
        if(auto it = m_particle_looks.find(ref.tag_id.value()); it != m_particle_looks.end())
            return it->second;
        auto look      = method_look(el::tagged<el::render_method_t>{particle.tag, &particle->method}, particle->first_sequence.value());
        look.billboard = particle_billboard(particle->billboard);
        /* Particle models draw their pmdf's meshes */
        auto const style = particle->billboard.value();
        bool const model = style == el::particle_billboard_t::world || style == el::particle_billboard_t::velocity_horizontal;
        if(model)
            look.model = particle_model(particle->model);
        /* Never seen: it carries what trails behind it (an explosion's ejecta) */
        bool const clear = stl_types::any_flag_of(particle->alpha.runtime_flags, el::property_flags_t::zero);
        look.hidden      = look.hidden || clear || (model && look.model < 0);
        look.stretch     = particle->fades_and_blur[2].value();
        u32 const index = static_cast<u32>(m_scene.particles.looks.size());
        m_scene.particles.looks.push_back(std::move(look));
        m_particle_looks.emplace(ref.tag_id.value(), index);
        return index;
    }

    /* A physics movement's parameter (0 gravity scale, 1 drag): the emitter's own, else its pmov's */
    particles::property_t movement_property(el::particle_emitter_t const& emitter, i32 id)
    {
        auto const& map  = *m_map;
        auto        find = [&](auto const& movements) -> el::particle_property_t const* {
            for(auto const& movement : map.span(movements))
                if(movement.type.value() == blam::particle_movement_type_t::physics)
                    for(auto const& parameter : map.span(movement.parameters))
                        if(parameter.id.value() == id)
                            return &parameter.value;
            return nullptr;
        };
        auto const* found = find(emitter.movements);
        if(auto const physics = map.get<el::particle_physics_t>(emitter.movement_template); !found && physics)
            found = find(physics->movements);
        return found ? particle_property(*found) : particles::property_t{};
    }

    /* An effe's particle systems, every event's, for spawning where it plays */
    void load_effect_particles(el::tag_reference<> const& ref)
    {
        auto const& map    = *m_map;
        auto const  effect = map.get<el::effect_t>(ref);
        if(!effect || m_scene.particles.effects.contains(ref.tag_id.value()))
            return;
        auto& systems = m_scene.particles.effects[ref.tag_id.value()];
        for(auto const& event : map.span(effect->events))
            for(auto const& part : map.span(event.parts))
                if(part.type.matches(blam::tag_class_t::cntl))
                    load_contrails(part.type, systems);
                else if(part.type.matches(blam::tag_class_t::decs))
                    load_decals(part.type, m_scene.particles.decals_of[ref.tag_id.value()]);
        for(auto const& event : map.span(effect->events))
            for(auto const& system : map.span(event.particle_systems))
            {
                particles::system_t out{
                    .look     = particle_look(system.particle),
                    .duration = std::max(event.duration.value().x, event.duration.value().y),
                };
                for(auto const& emitter : map.span(system.emitters))
                for(auto const& emitter : map.span(system.emitters))
                    out.emitters.push_back({
                        .shape             = static_cast<particles::shape_t>(std::min<u8>(static_cast<u8>(emitter.shape), 10)),
                        .offset            = particle_vector(emitter.offset),
                        .emission_radius   = particle_property(emitter.emission_radius),
                        .emission_angle    = particle_property(emitter.emission_angle),
                        .starting_count    = particle_property(emitter.starting_count),
                        .maximum_count     = particle_property(emitter.maximum_count),
                        .emission_rate     = particle_property(emitter.emission_rate),
                        .lifespan          = particle_property(emitter.lifespan),
                        .self_acceleration = particle_vector(emitter.self_acceleration),
                        .initial_velocity  = particle_property(emitter.initial_velocity),
                        .rotation          = particle_property(emitter.rotation),
                        .rotation_rate     = particle_property(emitter.rotation_rate),
                        .size              = particle_property(emitter.size),
                        .scale             = particle_property(emitter.scale),
                        .tint              = particle_property(emitter.tint),
                        .alpha             = particle_property(emitter.alpha),
                        .alpha_black_point = particle_property(emitter.alpha_black_point),
                        .gravity           = movement_property(emitter, 0),
                        .drag              = movement_property(emitter, 1),
                    });
                systems.push_back(static_cast<u32>(m_scene.particles.systems.size()));
                m_scene.particles.systems.push_back(std::move(out));
            }
    }

    /* A snd! as a one-shot; its key, 0 if it does not play */
    u64 ensure_sound(el::tag_reference<> const& ref)
    {
        if(!m_map->get<el::sound_t>(ref))
            return 0;
        u64 const key = sound_key(ref);
        if(auto it = m_sound_keys.find(key); it != m_sound_keys.end())
            return it->second ? key : 0;
        SoundItem          item{.name = std::string(m_map->name_of(ref))};
        SoundItem::track_t track;
        if(decode_sound(ref, track.buffers[SoundItem::main], track.props[SoundItem::main]))
            item.tracks.push_back(std::move(track));
        return register_sound(key, std::move(item));
    }

    /* A looping sound: its tracks' intro, loop and outro, and its details
     * as one-shots; its key, 0 if it does not play */
    u64 ensure_looping(el::tag_reference<> const& ref)
    {
        auto const looping = m_map->get<el::looping_sound_t>(ref);
        if(!looping)
            return 0;
        u64 const key = sound_key(ref);
        if(auto it = m_sound_keys.find(key); it != m_sound_keys.end())
            return it->second ? key : 0;
        auto const magic = m_map->magic();
        SoundItem  item{
             .name    = std::string(m_map->name_of(ref)),
             .looping = !enum_helpers::feval(looping->flags.value(), el::looping_sound_flags_t::not_a_loop),
        };
        for(auto const& source : looping->tracks.span(magic))
        {
            SoundItem::track_t track;
            for(auto [role, part] : {std::pair{SoundItem::start, &source.in},
                                     std::pair{SoundItem::loop, &source.loop},
                                     std::pair{SoundItem::end, &source.out}})
            {
                if(!m_map->get<el::sound_t>(*part))
                    continue;
                auto& props = track.props[role];
                if(!decode_sound(*part, track.buffers[role], props))
                {
                    track.buffers.erase(role);
                    track.props.erase(role);
                    continue;
                }
                props.gain_modifier *= db_gain(source.gain);
            }
            if(track.buffers.contains(SoundItem::loop) || track.buffers.contains(SoundItem::start))
                item.tracks.push_back(std::move(track));
        }
        for(auto const& detail : looping->details.span(magic))
            if(u64 const sound = ensure_sound(detail.sound))
                item.details.push_back({
                    .external = sound,
                    .period   = {detail.period.min, detail.period.max},
                    .gain     = db_gain(detail.gain),
                    .yaw      = {detail.yaw.min, detail.yaw.max},
                    .pitch    = {detail.pitch.min, detail.pitch.max},
                    .distance = {detail.distance.min, detail.distance.max},
                });
        return register_sound(key, std::move(item));
    }

    void inject_sound(SoundEvent ev, void const* payload)
    {
        if(auto* bus = m_container.service<comp_app::EventBus<SoundEvent>>())
            bus->inject(ev, const_cast<void*>(payload));
    }

    /* The small, medium and large impact sounds of the global material
     * making up most of an object's physics model */
    std::optional<std::array<el::tag_reference<> const*, 3>> impact_sweeteners(
        el::object_view const& view, el::tagged<el::phys::globals_t> const& globals)
    {
        auto const& map     = *m_map;
        auto const  magic   = map.magic();
        auto const& physics = view.physics_model;
        auto const  body    = physics ? el::phys::body_of(*physics, magic) : std::nullopt;
        if(!body || !globals || body->hulls.empty())
            return std::nullopt;
        auto const& heaviest = *std::ranges::max_element(body->hulls, {}, &el::phys::hull_t::mass);
        auto const* shape    = physics->material(magic, heaviest.material);
        auto const* material = shape ? globals->material(magic, shape->global_name()) : nullptr;
        if(!material)
            return std::nullopt;
        std::array<el::tag_reference<> const*, 3> out{};
        for(u32 size = 0; size < out.size(); size++)
            out[size] = material->sound_sweetener(*globals, magic, size);
        if(std::ranges::none_of(out, [](auto const* ref) { return ref != nullptr; }))
            return std::nullopt;
        return out;
    }

    /* Each object hit sounds by how hard: its momentum lost picks the size.
     * Only after a quiet spell, so a body grinding against another is heard
     * once */
    void play_impacts(time_point const& now)
    {
        for(auto const& impact : std::exchange(m_impacts, {}))
        {
            auto it = m_impact_sounds.find(impact.entity_id);
            if(it == m_impact_sounds.end())
                continue;
            bool const quiet = now - it->second.last_contact > std::chrono::milliseconds(300);
            it->second.last_contact = now;
            if(!quiet)
                continue;
            f32 const force = impact.speed * std::max(it->second.mass, 1.f);
            u32       size  = force < 40.f ? 0 : force < 400.f ? 1 : 2;
            while(size > 0 && !it->second.sweeteners[size])
                size--;
            auto const* sound = it->second.sweeteners[size];
            u64 const   key   = sound ? ensure_sound(*sound) : 0;
            if(!key)
                continue;
            PlaySoundEvent play{.external = key, .position = impact.point};
            inject_sound({.type = SoundEvent::play_sound, .entity_id = impact.entity_id}, &play);
        }
    }

    /* The player unit's footstep for the ground's global material: walking
     * or running, the material's own else its parents' */
    el::tag_reference<> const* footstep_sound(u16 material_index, bool submerged, bool running)
    {
        auto const& map     = *m_map;
        auto const  magic   = map.magic();
        auto const  globals = map.find<el::phys::globals_t>();
        auto const  effects = m_footsteps ? map.span(m_footsteps->effects) : Span<el::material_effect_t const>();
        if(!globals || effects.empty())
            return nullptr;
        auto const  materials = map.span(globals->materials);
        auto const& effect    = effects[running && effects.size() > 1 ? 1 : 0];
        auto const* material  = material_index < materials.size() ? &materials[material_index] : nullptr;
        /* Under water a material counts as its proxy, as the game reports it */
        if(submerged && material)
            material = material->underwater(*globals, magic);
        for(u32 depth = 0; material && depth < el::phys::global_material_t::max_lineage; depth++)
        {
            for(auto const& sound : map.span(effect.sounds))
                if(sound.material.raw.value() == material->name.raw.value() && sound.tag.valid())
                    return &sound.tag;
            material = material->parent_in(*globals, magic);
        }
        return nullptr;
    }

    /* The player in a body steps every stride it walks: a ray down finds the
     * ground's material, its footstep plays where it lands */
    void play_footsteps(time_point const& now)
    {
        if(!m_footsteps)
            return;
        std::optional<std::tuple<Vecf3, f32, u64>> body;
        for(auto entity : m_container.select<PlayerCamera, PlayerInfo>())
        {
            auto const& [camera, info] = entity.components();
            if(world::is_local_seat(info) && info.mode.physics)
                body = std::make_tuple(camera.camera.position, info.biped.eye_height, entity.id());
        }
        if(!body)
        {
            m_step_from.reset();
            return;
        }
        auto const [eye, eye_height, id] = *body;
        if(!m_step_from)
        {
            m_step_from = eye;
            m_step_time = now;
            return;
        }
        f32 const moved = glm::length(Vecf2(eye) - Vecf2(*m_step_from));
        if(moved < (m_running ? run_stride : walk_stride))
            return;
        f32 const seconds = std::max(std::chrono::duration<f32>(now - m_step_time).count(), 1e-3f);
        m_step_from       = eye;
        m_step_time       = now;
        m_running         = moved / seconds > run_speed;
        Physics::Raycast ray{.from = eye, .to = eye - Vecf3(0.f, 0.f, eye_height + 0.3f), .ignore = id};
        Physics::Event   event{Physics::Event::Raycast};
        m_container.subsystem_cast<PhysicsBus>().process(event, &ray);
        if(!ray.hit)
            return;
        bool const  submerged = m_water.surface_above(ray.point, eye.z).has_value();
        auto const* sound     = footstep_sound(ray.material_type, submerged, m_running);
        u64 const   key   = sound ? ensure_sound(*sound) : 0;
        if(!key)
            return;
        PlaySoundEvent play{.external = key, .position = ray.point};
        inject_sound({.type = SoundEvent::play_sound, .entity_id = id}, &play);
    }

    /* After the world: the shared SoundSystem drops the last map's sounds,
     * the sound scenery starts, and events stop queueing */
    void load_world_sounds()
    {
        m_sound_keys.clear();
        m_background = 0;
        m_sound_bytes = 0;
        m_container.subsystem_cast<SoundCache<halo_version>>().clear_external();
        auto& loading         = m_container.subsystem_cast<LoadingStatus>();
        loading.loaded_sounds = LoadingStatus::loaded;
        if(!m_scenario)
            return;
        auto const& map = *m_map;
        m_scenery_loops.clear();
        for(auto const& placed : el::placements(map, m_scenario->sound_scenery, m_scenario->sound_scenery_palette))
        {
            auto const& object = placed.placement.object;
            if(!placed.object || !object.placed_at_load() || !object.in_bsps(m_sound_bsps))
                continue;
            auto const tag = map.get<el::object_t>(*placed.object);
            if(!tag)
                continue;
            for(auto const& [j, attachment] : stl_types::enumerate(map.span(tag->attachments)))
                if(auto const looping = map.get<el::looping_sound_t>(attachment.type))
                {
                    f32 const reach = looping->distance.max;
                    m_scenery_loops.push_back({
                        .sound    = &attachment.type,
                        .position = object.position,
                        .entity   = SoundEvent::sound_scenery_base | (u64(placed.index) << 8) | u64(j),
                        .reach    = reach > 0.f ? reach : 30.f,
                    });
                }
        }
        cDebug("H3: sound: {} sound scenery loops, {} objects with impact sounds", m_scenery_loops.size(),
               m_impact_sounds.size());
    }

    /* Sound scenery plays while the listener is in reach, so only what is
     * near is decoded */
    void update_scenery_loops(Vecf3 const& eye)
    {
        for(auto& loop : m_scenery_loops)
        {
            f32 const distance = glm::distance(eye, loop.position);
            if(!loop.playing && distance < loop.reach)
            {
                u64 const key = ensure_looping(*loop.sound);
                if(!key)
                    continue;
                PlaySoundEvent play{.external = key, .position = loop.position, .looping = true};
                inject_sound({.type = SoundEvent::play_sound, .entity_id = loop.entity}, &play);
                loop.playing = true;
            } else if(loop.playing && distance > loop.reach * 1.25f)
            {
                inject_sound({.type = SoundEvent::stop_sound, .entity_id = loop.entity}, nullptr);
                loop.playing = false;
            }
        }
    }

    /* The background of the cluster the listener is in, crossfaded as it
     * changes; a few times a second */
    void update_background(time_point const& now)
    {
        if(now - m_background_checked < std::chrono::milliseconds(250) || !m_scenario)
            return;
        m_background_checked = now;
        std::optional<Vecf3> eye;
        for(auto entity : m_container.select<PlayerCamera, PlayerInfo>())
        {
            auto const& [camera, info] = entity.components();
            if(world::is_local_seat(info))
                eye = camera.camera.position;
        }
        if(!eye)
            return;
        update_scenery_loops(*eye);
        auto const& map = *m_map;
        u64         key = 0;
        for(i16 b = 0; b < 32 && !key; b++)
        {
            if(!(m_sound_bsps & (1u << b)))
                continue;
            auto const bsp = el::structure_bsp(map, *m_scenario, b);
            if(!bsp)
                continue;
            auto resources = m_loader->load(bsp->tag_resources);
            auto const* cluster = resources.has_value() ? el::cluster_at(map, *bsp, resources.value(), *eye) : nullptr;
            if(!cluster)
                continue;
            if(auto const* acoustics = cluster->acoustics.resolve(map.span(bsp->acoustics)))
                key = ensure_looping(acoustics->background_sound);
            break;
        }
        if(key == m_background)
            return;
        m_background = key;
        cDebug("H3: sound: {} sounds, {} MB decoded", m_sound_keys.size(), m_sound_bytes >> 20);
        BackgroundSoundTransitionEvent transition{.external = key};
        inject_sound({.type = SoundEvent::background_sound_transition}, &transition);
    }

    /* The menu's looping music: its first track's intro and every loop
     * permutation, as XMA2 for the sound system to decode */
    void load_music()
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        auto looping = map.find<el::looping_sound_t>("main_menu_music");
        if(!looping)
            for(auto const& tag : map.tags())
                if(tag.valid() && map.is(tag, blam::tag_class_t::lsnd) &&
                   map.name_of(tag).starts_with("sound\\music\\"))
                {
                    looping = map.get<el::looping_sound_t>(map.id_of(tag));
                    break;
                }
        auto gestalt = map.find<el::sound_gestalt_t>();
        if(!looping || !gestalt)
            return;
        auto tracks = looping->tracks.span(magic);
        if(tracks.empty())
            return;
        auto codecs = gestalt->codecs.span(magic);
        auto names  = gestalt->names.span(magic);

        auto permutations = [&](el::tag_reference<> const& ref) {
            std::vector<H3Sound> out;
            auto        sound = map.get<el::sound_t>(ref);
            auto const* codec = sound ? sound->codec.resolve(codecs) : nullptr;
            if(!codec || codec->compression != el::sound_compression_t::xma2)
                return out;
            auto view = m_loader->load(sound->resource);
            if(!view.has_value())
                return out;
            for(auto const& range : sound->pitch_ranges(*gestalt, magic))
                for(auto const& perm : el::permutations_of(range, *gestalt, magic))
                {
                    auto bytes = el::permutation_data(perm, *gestalt, magic, view.value());
                    if(bytes.empty())
                        continue;
                    auto const* name = perm.name.resolve(names);
                    out.push_back(H3Sound{
                        .name     = fmt::format(
                            "{}:{}",
                            map.name_of(*sound.tag),
                            name ? map.string(*name) : std::string_view("?")),
                        .data     = std::vector<char>(bytes.begin(), bytes.end()),
                        .rate     = codec->rate(),
                        .channels = codec->channels(),
                        .samples  = perm.sample_count,
                    });
                }
            return out;
        };

        auto const& track = tracks[0];
        auto        in    = permutations(track.in);
        m_bank.music      = H3LoopingSound{
                 .name  = std::string(map.name_of(*looping.tag)),
                 .in    = in.empty() ? H3Sound{} : std::move(in.front()),
                 .loops = permutations(track.loop),
                 .gain  = db_gain(track.gain.value()),
        };
        m_bank.loaded     = !m_bank.music.loops.empty();
        m_bank.generation = m_scene.generation;
        cDebug(
            "H3: music {}: intro {}, {} loop permutations, gain {}",
            m_bank.music.name,
            m_bank.music.in.data.empty() ? "none" : m_bank.music.in.name,
            m_bank.music.loops.size(),
            m_bank.music.gain);
    }

    /* Pages may live in mainmenu/shared/campaign.map next to the map: each
     * is attached as it lands, and the load finishes after the last */
    void fetch_side_caches(MapLoadEvent const& load)
    {
        using comp_app::FileMapper;
        auto caches = m_loader->external_caches();
        /* H3_SIDE_PREAD=1 reads them by range on desktop too */
        auto const mode = world::side_pread("H3_SIDE_PREAD") ? FileMapper::fetch_mode::ranged
                                                              : FileMapper::fetch_mode::memory;
        std::vector<FileMapper::fetch_entry> entries;
        std::vector<std::string>             names;
        for(auto const& cache : caches)
        {
            names.emplace_back(cache.file_name());
            entries.push_back({.url = world::sibling_url(load, names.back()), .mode = mode, .optional = true});
        }
        entries.push_back({.url = world::sibling_url(load, "fonts/font_package.bin"), .optional = true});
        auto& mapper = m_container.subsystem_cast<comp_app::FileMapper>();
        m_fetch      = mapper.fetch_set(
            std::move(entries),
            rq::runtime_queue::GetCurrentQueue().value(),
            [this, load, names](FileMapper::FetchSet& set, size_t i) {
                if(!m_loader)
                    return;
                if(i == names.size())
                    m_fonts = set.resource(i);
                else if(set.entry(i).mode == FileMapper::fetch_mode::ranged)
                    attach_ranged(names[i], set.ranged(i));
                else
                    attach_mapped(names[i], set.resource(i));
                if(i + 1 < set.size())
                    return;
                /* Held until the next map's are in, so shared ones carry over */
                m_sides = std::move(m_fetch);
                finish_load(load);
            });
        m_container.subsystem_cast<LoadingStatus>().download = m_fetch;
    }

    void attach_ranged(std::string const& name, std::shared_ptr<comp_app::FileMapper::RangedFile> file)
    {
        auto read = world::pread_reader(file);
        std::vector<u8> head(sizeof(el::file_header_t));
        auto source = file && file->size() && read(0, Span<u8>(head.data(), head.size()))
                          ? el::cache_source::from_header(
                                Span<u8 const>(head.data(), head.size()), read)
                          : std::nullopt;
        if(!source)
        {
            cWarning("H3: {} not found, its pages are skipped", name);
            return;
        }
        m_loader->attach(name, std::move(*source));
    }

    void attach_mapped(std::string const& name, std::shared_ptr<comp_app::FileMapper::Resource> file)
    {
        auto bytes = file ? static_cast<BytesConst>(*file) : BytesConst{};
        if(!bytes.data || !bytes.size)
        {
            cWarning("H3: {} not found, its pages are skipped", name);
            return;
        }
        auto side = el::map_container::from_bytes(bytes);
        if(!side.has_value())
            return;
        m_side_maps.push_back(std::make_unique<el::map_container>(side.value()));
        m_side_files.push_back(std::move(file));
        m_loader->attach(name, *m_side_maps.back());
    }

    void ensure_gpu()
    {
        if(m_api)
            return;
        m_api     = &m_container.subsystem_cast<gfx::system>();
        auto& api = *m_api;
        m_scene.vertex_buf =
            api.alloc_buffer(gfx::buffers::vertex, semantic::RSCA::ReadOnly);
        m_scene.element_buf =
            api.alloc_buffer(gfx::buffers::element, semantic::RSCA::ReadOnly);
        m_scene.first_person_buf =
            api.alloc_buffer(gfx::buffers::vertex, semantic::RSCA::Persistent | semantic::RSCA::WriteOnly);
        m_scene.vertex_buf->alloc();
        m_scene.element_buf->alloc();
        m_scene.first_person_buf->alloc();
    }

    bool load_world()
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        auto scnr = map.find<el::scenario_t>();
        if(!scnr)
            return false;

        m_player_unit = player_unit();
        Vecf3 eye{0.f, 0.f, 1.f};
        f32   yaw = 0.f;
        i16   bsp = 0;
        auto  starts = scnr->starting_locations.span(magic);
        if(!starts.empty())
        {
            eye = starts[0].position.value() + Vecf3{0.f, 0.f, m_player_unit ? m_player_unit->eye_height : 0.6f};
            yaw = starts[0].facing.value().x;
            bsp = std::max<i16>(starts[0].bsp.value(), 0);
        }

        /* Zone sets, and the triggers that commit them */
        m_zone_masks.clear();
        m_switches.clear();
        for(auto const& set : map.span(scnr->zone_sets))
            m_zone_masks.push_back(set.bsps);
        auto volumes = map.span(scnr->trigger_volumes);
        for(auto const& sw : map.span(scnr->zone_set_switch_triggers))
        {
            i16 const volume = sw.trigger_volume, commit = sw.commit_zone_set;
            if(commit >= 0 && static_cast<size_t>(commit) < m_zone_masks.size() && volume >= 0 &&
               static_cast<size_t>(volume) < volumes.size())
                m_switches.push_back({&volumes[static_cast<size_t>(volume)], commit, volumes[static_cast<size_t>(volume)].contains(eye)});
        }
        /* The first zone set holding the start; H3_ZONE_SET=<index> another */
        u32 bsps   = 1u << bsp;
        m_zone_set = -1;
        for(size_t i = 0; i < m_zone_masks.size(); i++)
            if(m_zone_masks[i] & bsps)
            {
                m_zone_set = static_cast<i32>(i), bsps = m_zone_masks[i];
                break;
            }
        if(auto forced = platform::env::var("H3_ZONE_SET"); forced.has_value())
            if(auto i = std::stoi(forced.value()); i >= 0 && static_cast<size_t>(i) < m_zone_masks.size())
                m_zone_set = i, bsps = m_zone_masks[static_cast<size_t>(i)];
        /* H3_BSP=<index> loads that structure BSP alone and stays there, for
         * comparing places away from the start */
        if(auto forced = platform::env::var("H3_BSP"); forced.has_value())
        {
            bsps       = 1u << std::stoi(forced.value());
            m_zone_set = -1;
            m_switches.clear();
        }
        if(!build_zone(*scnr, bsps, eye))
            return false;
        cDebug("H3: camera at ({}, {}, {}), yaw {}", eye.x, eye.y, eye.z, yaw);
        place_camera(eye, yaw);
        return true;
    }

    /* Crossing a zone set switch trigger loads that zone set's structure
     * BSPs; the camera stays where it is */
    void start_frame(compo::ContainerProxy&, time_point const& now) override
    {
        if(m_scene.loaded)
            animate_first_person(now);
        if(m_scene.loaded)
            carry_weapons(now);
        if(m_scene.loaded)
            pose_units(now);
        if(m_scene.loaded)
        {
            spawn_drops();
            spawn_launches();
        }
        if(m_scene.loaded)
        {
            arm_players();
            show_players();
        }
        if(m_scene.loaded)
            place_squads();
        if(m_scene.loaded)
            update_background(now);
        if(m_scene.loaded)
            play_impacts(now);
        if(m_scene.loaded)
            play_footsteps(now);
        auto* level = m_scene.loaded ? script_level(m_container) : nullptr;
        i32 const wanted = level && level->zone_wanted ? *std::exchange(level->zone_wanted, std::nullopt) : -1;
        if(!m_scene.loaded || (m_switches.empty() && wanted < 0))
            return;
        std::optional<Vecf3> eye;
        for(auto entity : m_container.select<PlayerCamera, PlayerInfo>())
        {
            auto const& [camera, info] = entity.components();
            if(world::is_local_seat(info))
                eye = camera.camera.position;
        }
        if(!eye)
            return;
        if(wanted >= 0 && wanted != m_zone_set)
        {
            switch_zone(wanted, *eye);
            return;
        }
        /* On entering, as the game commits them: overlapping triggers of two
         * zone sets would otherwise trade places every frame */
        for(auto& sw : m_switches)
        {
            bool const entered = sw.volume->contains(*eye) && !sw.inside;
            sw.inside          = sw.volume->contains(*eye);
            if(entered && sw.zone_set != m_zone_set)
            {
                switch_zone(sw.zone_set, *eye);
                return;
            }
        }
    }

    bool main_thread_only() const override
    {
        return true;
    }

    void switch_zone(i32 zone_set, Vecf3 const& eye)
    {
        auto const scnr = m_map->find<el::scenario_t>();
        auto const sets = scnr ? m_map->span(scnr->zone_sets) : Span<el::zone_set_t const>();
        if(zone_set < 0 || static_cast<size_t>(zone_set) >= sets.size())
            return;
        cDebug("H3: zone set {} '{}': bsps {:#x}", zone_set,
               m_map->string(sets[static_cast<size_t>(zone_set)].name), m_zone_masks[static_cast<size_t>(zone_set)]);
        m_zone_set = zone_set;
        if(auto* level = script_level(m_container))
            level->zone = zone_set;
        /* The world placed in the old BSPs goes; textures, cubes and model
         * geometry views are kept */
        m_container.subsystem_cast<world::Squads>().rebuild();
        world::clear_objects(m_container);
        m_scene.generation++;
        m_scene.materials.clear();
        m_material_index.clear();
        m_scene.cubemaps.clear();
        m_scene.cubemap_probes.clear();
        m_scene.lights.clear();
        m_scene.change_colors.clear();
        m_scene.spawned_lights.clear();
        m_scene.animations.clear();
        m_scene.units.clear();
        m_vertices.clear();
        m_object_lights.clear();
        m_decorator_texels.clear();
        m_scene.decorators.clear();
        m_scene.particles.clear();
        m_particle_looks.clear();
        m_particle_models.clear();
        m_container.subsystem_cast<world::GameItems>().clear();
        m_indices.clear();
        build_zone(*scnr, m_zone_masks[static_cast<size_t>(zone_set)], eye);
        load_weapon_sounds();
        m_loader->trim();
    }

    /* Everything of the structure BSPs in `bsps`: their geometry, baked
     * light, collision and cubemaps, and the objects, lights and sky placed
     * in them */
    bool build_zone(el::scenario_t const& scnr, u32 bsps, Vecf3 const& eye)
    {
        auto const& map = *m_map;
        m_water         = {};
        /* Fallback slot for parts whose render method is not usable */
        m_scene.materials.push_back(Material{.name = "(fallback)"});
        /* One lightprobe array for all of them: the largest lightmap's size,
         * smaller ones in its corner */
        m_probe_extent = Vecui2(0);
        m_probe_layers.clear();
        m_scene.baked.clear();
        m_scene.lightprobe.reset();
        m_scene.lightprobe_sampler.reset();
        for(i16 b = 0; b < 32; b++)
            if(bsps & (1u << b))
                if(auto const* lit = el::lightmap_of(map, b))
                    m_probe_extent = glm::max(m_probe_extent, lightprobe_extent(*lit));
        m_seam_users.clear();
        for(i16 b = 0; b < 32; b++)
        {
            auto bsp = bsps & (1u << b) ? el::structure_bsp(map, scnr, b) : el::tagged<el::structure_bsp_t>{};
            if(!bsp)
                continue;
            std::vector<u8> seams;
            for(auto const& material : bsp->collision_materials.span(map.magic()))
                if(material.seam_sealer())
                {
                    auto const seam = static_cast<size_t>(material.seam_mapping.value());
                    seams.resize(std::max(seams.size(), seam + 1));
                    seams[seam] = 1;
                }
            m_seam_users.resize(std::max(m_seam_users.size(), seams.size()));
            for(size_t i = 0; i < seams.size(); i++)
                m_seam_users[i] += seams[i];
        }
        u32 slot = 0;
        i16 first = -1, holding = -1;
        for(i16 b = 0; b < 32 && slot < max_bsp_slots; b++)
        {
            if(!(bsps & (1u << b)))
                continue;
            if(load_bsp(b, slot))
            {
                first = first < 0 ? b : first;
                if(holding < 0 && bsp_holds(scnr, b, eye))
                    holding = b;
            }
            slot++;
            /* One BSP's pages at a time, or a big zone set outgrows the web heap */
            m_loader->trim();
        }
        if(first < 0)
            return false;
        /* Exposure from the one the camera is in */
        i16 const here = holding >= 0 ? holding : first;
        upload_lightprobes();
        /* Where the sun is, for cast shadows: from the brightest baked light */
        {
            Vecf3 sum{0.f};
            for(auto const& bsp : m_scene.baked)
                if(auto sun = bsp.sun())
                    sum += *sun;
            m_scene.sun_direction = glm::length(sum) > 1e-6f ? glm::normalize(sum) : Vecf3(0.f, 0.f, 1.f);
        }
        cDebug("H3: sun towards ({}, {}, {})", m_scene.sun_direction.x, m_scene.sun_direction.y,
               m_scene.sun_direction.z);
        m_scene.exposure = exposure_at(scnr, here, eye);
        load_atmosphere();
        /* H3_EXPOSURE=<stops> overrides it, for comparing with captures */
        if(auto forced = platform::env::var("H3_EXPOSURE"); forced.has_value())
        {
            m_scene.exposure              = std::exp2(std::stof(forced.value()));
            m_scene.auto_exposure.enabled = false;
        }
        /* H3_BLOOM=<intensity> likewise */
        if(auto forced = platform::env::var("H3_BLOOM"); forced.has_value())
            m_scene.bloom.intensity = std::stof(forced.value());
        load_objects(scnr, bsps);
        load_squads(scnr, bsps);
        m_scenario   = &scnr;
        m_sound_bsps = bsps;
        load_first_person(scnr, eye);
        load_player_body();
        load_spawn_templates(scnr);
        load_sky(scnr, bsps);
        for(i16 b = 0; b < 32; b++)
            if(bsps & (1u << b))
                load_cubemaps(scnr, b);
        if(m_vertices.empty())
            return false;

        m_scene.vertex_buf->commit(
            Span<const Vertex>(m_vertices.data(), m_vertices.size()));
        commit_first_person();
        upload_object_lights();
        upload_decorator_instances();
        load_area_specular_tables();
        m_scene.element_buf->commit(Span<const u16>(m_indices.data(), m_indices.size()));
        size_t draws = 0;
        for(auto const& mat : m_scene.materials)
            draws += mat.draws.size();
        cDebug(
            "H3: {}: bsps {:#x}, {} vertices, {} indices, {} materials, {} draws, {} "
            "textures",
            map.name(),
            bsps,
            m_vertices.size(),
            m_indices.size(),
            m_scene.materials.size(),
            draws,
            m_textures.size());
        m_vertices = {};
        m_indices  = {};
        /* Model geometry is decoded; its pages need not stay */
        m_model_views.clear();
        m_unit_clips.clear();
        m_damage_table = nullptr;
        return true;
    }

    /* Whether `point` is in one of the structure BSP's clusters */
    bool bsp_holds(el::scenario_t const& scnr, i16 bsp_index, Vecf3 const& point)
    {
        auto const bsp = el::structure_bsp(*m_map, scnr, bsp_index);
        if(!bsp)
            return false;
        auto resources = m_loader->load(bsp->tag_resources);
        return resources.has_value() && el::cluster_at(*m_map, *bsp, resources.value(), point);
    }

    /* The structure BSP's render geometry lives in the scenario lightmap:
     * clusters in world space, instances placed from their definitions */
    bool load_bsp(i16 bsp_index, u32 slot)
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        auto scnr = map.find<el::scenario_t>();
        auto bsp  = scnr ? el::structure_bsp(map, *scnr, bsp_index) : el::tagged<el::structure_bsp_t>{};
        if(!bsp)
            return false;
        auto const* lit = el::lightmap_of(map, bsp_index);
        if(!lit)
        {
            cWarning("H3: no lightmap geometry for bsp {}", bsp_index);
            return false;
        }

        auto view = m_loader->load(lit->geometry.resource);
        if(!view.has_value())
        {
            cWarning("H3: bsp geometry resource failed: {}", static_cast<int>(view.error()));
            return false;
        }
        auto const& geometry    = lit->geometry;
        auto        meshes      = geometry.meshes.span(magic);
        auto        compression = geometry.compression.span(magic);
        auto materials = bsp->materials.span(magic);

        m_slot = slot;
        bool const have_lightprobes = load_lightprobes(*lit, slot);
        auto lit_clusters = lit->clusters.span(magic);
        auto lit_instances = lit->instances.span(magic);
        auto instance_texcoords = geometry.per_instance_lightmap_texcoords.span(magic);
        auto per_vertex = lit->per_vertex.span(magic);

        u32  clusters = 0, instances = 0;
        auto cluster_list = bsp->clusters.span(magic);
        m_structure       = true;
        for(size_t i = 0; i < cluster_list.size(); i++)
        {
            auto const* mesh = cluster_list[i].mesh.resolve(meshes);
            if(!mesh)
                continue;
            std::vector<Vecf2> uvs;
            if(have_lightprobes && i < lit_clusters.size() &&
               lit_clusters[i].texture_array_index.value() >= 0)
                uvs = el::lightmap_texcoords(view.value(), mesh->vertex_buffers[1]);
            clusters +=
                append_mesh(view.value(), *mesh, nullptr, Matf4(1.f), materials, uvs) > 0;
        }

        auto resources = m_loader->load(bsp->tag_resources);
        Span<el::instanced_geometry_definition_t const> definitions;
        Span<el::coll::collision_bsp_t const>           collision_bsps;
        if(resources.has_value())
            if(auto const* root = resources->root_as<el::structure_bsp_resources_t>())
            {
                definitions    = resources->block(root->instanced_geometry);
                collision_bsps = resources->block(root->collision_bsps);
            }
        /* Seams to another loaded BSP are walked through */
        auto              collision_materials = bsp->collision_materials.span(magic);
        std::vector<bool> open_seams(collision_materials.size());
        for(size_t i = 0; i < collision_materials.size(); i++)
            if(auto const& material = collision_materials[i]; material.seam_sealer())
                open_seams[i] = static_cast<size_t>(material.seam_mapping.value()) < m_seam_users.size() &&
                                m_seam_users[static_cast<size_t>(material.seam_mapping.value())] > 1;
        auto collision = std::make_shared<CollisionMesh>();
        if(!collision_bsps.empty())
            append_collision(
                el::coll::bsp_view_t::from(resources.value(), collision_bsps[0]),
                Matf4(1.f),
                *collision,
                collision_materials,
                open_seams);
        size_t const world_triangles = collision->indices.size() / 3;
        auto instance_list = bsp->instances.span(magic);
        for(size_t i = 0; i < instance_list.size(); i++)
        {
            auto const& instance   = instance_list[i];
            auto const* definition = instance.definition.resolve(definitions);
            if(!definition)
                continue;
            auto const* mesh = definition->mesh.resolve(meshes);
            if(!mesh)
                continue;
            Matf4 const transform = instance.transform();
            append_collision(
                el::coll::bsp_view_t::from(resources.value(), definition->collision),
                transform,
                *collision,
                collision_materials);
            /* An instance's texcoords are its own buffer, through the
             * lightmap's per-instance list */
            std::vector<Vecf2>              uvs;
            std::vector<el::vertex_light_t> lights;
            i16 texcoords = instance.lightmap_texcoords;
            if(have_lightprobes && i < lit_instances.size() &&
               lit_instances[i].target.texture_array_index.value() >= 0 && texcoords >= 0 &&
               static_cast<size_t>(texcoords) < instance_texcoords.size())
                uvs = el::lightmap_texcoords(
                    view.value(), instance_texcoords[static_cast<size_t>(texcoords)].vertex_buffer);
            else if(i < lit_instances.size() && lit_instances[i].target.per_vertex.value() >= 0 &&
                    static_cast<size_t>(lit_instances[i].target.per_vertex.value()) < per_vertex.size())
                lights = el::vertex_lights(
                    view.value(),
                    per_vertex[static_cast<size_t>(lit_instances[i].target.per_vertex.value())]
                        .vertex_buffer);
            instances += append_mesh(
                             view.value(),
                             *mesh,
                             definition->compression.resolve(compression),
                             transform,
                             materials,
                             uvs,
                             lights) > 0;
        }
        m_structure = false;
        cDebug(
            "H3: {}: {} clusters, {} instances; collision {} world + {} instance triangles, {} seams open",
            map.name_of(*bsp.tag),
            clusters,
            instances,
            world_triangles,
            collision->indices.size() / 3 - world_triangles,
            std::ranges::count(open_seams, true));
        submit_collision(std::move(collision), collision_body_id + static_cast<u64>(bsp_index));
        load_decorators(*bsp);
        return clusters + instances > 0;
    }

    /* The BSP's decorators: each set's mesh, to be drawn at every instance
     * its clusters' groups place */
    void load_decorators(el::structure_bsp_t const& bsp)
    {
        auto const& map  = *m_map;
        auto const  sets = map.span(bsp.decorator_sets);
        if(sets.empty())
            return;
        auto view = m_loader->load(bsp.decorator_geometry.resource);
        if(!view.has_value())
            return;
        std::vector<std::vector<el::decorator_instance_t>> placed(sets.size());
        for(auto const& cluster : map.span(bsp.clusters))
            for(auto const& group : map.span(cluster.decorator_groups))
                if(group.set >= 0 && static_cast<size_t>(group.set) < sets.size())
                {
                    auto instances = el::decorator_instances(view.value(), group);
                    auto& into     = placed[static_cast<size_t>(group.set)];
                    into.insert(into.end(), instances.begin(), instances.end());
                }
        u32 drawn = 0, total = 0;
        for(size_t s = 0; s < sets.size(); s++)
        {
            auto const set   = map.get<el::decorator_set_t>(sets[s]);
            auto const model = set ? map.get<el::render_model_t>(set->render_model) : el::tagged<el::render_model_t>{};
            auto const texture_tag = set ? map.tag_at(set->texture.tag_id) : nullptr;
            auto const meshes = model ? map.span(model->geometry.meshes) : Span<el::mesh_t const>();
            if(placed[s].empty() || meshes.empty() || !texture_tag)
                continue;
            auto mesh_view = m_loader->load(model->geometry.resource);
            auto texture   = texture_for(*texture_tag);
            if(!mesh_view.has_value() || !texture)
                continue;
            auto buffers = el::mesh_buffers::from(mesh_view.value(), meshes[0]);
            auto compression = map.span(model->geometry.compression);
            m_decoded.clear();
            if(!buffers.decode(compression.empty() ? nullptr : &compression[0], m_decoded) || m_decoded.empty())
                continue;
            u32 const vbase = static_cast<u32>(m_vertices.size());
            for(auto const& v : m_decoded)
                m_vertices.push_back({.position = v.position, .texcoord = v.texcoord, .normal = v.normal,
                                      .lightmap = Vecf3(0.f, 0.f, -1.f)});
            m_triangles.clear();
            buffers.triangles(meshes[0].index_type, 0, buffers.index_count(), m_triangles);
            DecoratorSet out{
                .diffuse        = *texture,
                .curve          = curve_of(*texture_tag),
                .fade           = Vecf2(set->start_fade, set->end_fade),
                .two_sided      = enum_helpers::feval(set->render_flags, el::decorator_render_flags_t::two_sided),
                .first_instance = static_cast<u32>(m_decorator_texels.size() / 3),
                .instance_count = static_cast<u32>(placed[s].size()),
            };
            out.draws.push_back({
                .elements =
                    {
                        .count         = static_cast<u32>(m_triangles.size() * 3),
                        .offset        = m_indices.size() * sizeof(u16),
                        .vertex_offset = vbase,
                        .type          = semantic::type_t::u16,
                    },
                .instances = {.count = out.instance_count, .offset = 0},
            });
            for(auto const& t : m_triangles)
                m_indices.insert(m_indices.end(), t.begin(), t.end());
            for(auto const& d : placed[s])
            {
                m_decorator_texels.push_back(Vecf4(d.position, d.motion));
                m_decorator_texels.push_back(Vecf4(d.rotation.x, d.rotation.y, d.rotation.z, d.rotation.w));
                m_decorator_texels.push_back(Vecf4(d.light, static_cast<f32>(d.type)));
            }
            m_scene.decorators.push_back(std::move(out));
            drawn++;
            total += static_cast<u32>(placed[s].size());
        }
        cDebug("H3: decorators: {} of {} sets, {} instances", drawn, sets.size(), total);
    }

    /* rasterizer\\cc0236 and dd0236: cook_torrance's pre-integrated area
     * specular, by view angle and roughness; half floats */
    void load_area_specular_tables()
    {
        auto const& map = *m_map;
        auto        out = m_scene.area_specular.begin();
        for(auto name : {"rasterizer\\cc0236", "rasterizer\\dd0236"})
        {
            auto& table = *out++;
            table       = {};
            auto const bitmap   = map.find<el::bitmap_t>(name);
            auto       images   = bitmap ? map.span(bitmap->images) : Span<el::bitmap_image_t const>();
            auto       hardware = bitmap ? map.span(bitmap->hardware_textures) : Span<el::hardware_texture_t const>();
            if(images.empty() || hardware.empty() || images[0].format.value() != el::bitmap_format_t::abgrfp16)
                continue;
            auto view = m_loader->load(hardware[0].resource);
            std::vector<u8> halves;
            if(!view.has_value() || !el::linearize_level(view.value(), images[0], 0, halves))
                continue;
            u32 const          width = static_cast<u32>(images[0].width.value());
            u32 const          height = static_cast<u32>(images[0].height.value());
            std::vector<f32>   texels(size_t(width) * height * 4);
            if(halves.size() < texels.size() * 2)
                continue;
            for(size_t i = 0; i < texels.size(); i++)
                texels[i] = glm::unpackHalf1x16(static_cast<u16>(halves[2 * i] | (halves[2 * i + 1] << 8)));
            auto tex = m_api->alloc_texture(
                gfx::textures::d2, typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA32F), 1);
            tex->alloc(size_3d<u32>{width, height, 1});
            auto const* bytes = reinterpret_cast<u8 const*>(texels.data());
            tex->upload(std::vector<u8>(bytes, bytes + texels.size() * sizeof(f32)), Veci2{0, 0},
                        Veci2{static_cast<i32>(width), static_cast<i32>(height)}, 0);
            table.texture = tex;
            table.sampler = tex->sampler();
            table.sampler->alloc();
            table.sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        }
    }

    /* Instances as texels, three each, rows a multiple of three wide */
    void upload_decorator_instances()
    {
        constexpr u32 width = 3 * 1024;
        if(m_decorator_texels.empty())
            m_decorator_texels.resize(3);
        u32 const rows = static_cast<u32>((m_decorator_texels.size() + width - 1) / width);
        m_decorator_texels.resize(size_t(rows) * width);
        auto tex = m_api->alloc_texture(gfx::textures::d2, typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA32F), 1);
        tex->alloc(size_3d<u32>{width, rows, 1});
        auto const* bytes = reinterpret_cast<u8 const*>(m_decorator_texels.data());
        tex->upload(std::vector<u8>(bytes, bytes + m_decorator_texels.size() * sizeof(Vecf4)), Veci2{0, 0},
                    Veci2{static_cast<i32>(width), static_cast<i32>(rows)}, 0);
        m_scene.decorator_instances         = tex;
        m_scene.decorator_instances_sampler = tex->sampler();
        m_scene.decorator_instances_sampler->alloc();
        m_scene.decorator_instances_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
        m_decorator_texels = {};
    }

    /* Appends a collision BSP's surfaces as fanned triangles */
    static void append_collision(
        el::coll::bsp_view_t const&             bsp,
        Matf4 const&                            transform,
        CollisionMesh&                          out,
        Span<el::collision_material_t const>    materials,
        std::vector<bool> const&                skipped_materials = {})
    {
        auto skip = [&](u32 s) {
            if(stl_types::any_flag_of(bsp.surfaces[s].flags, el::coll::surface_flags_t::invalid))
                return true;
            auto const material = bsp.surfaces[s].material.value();
            return material >= 0 && static_cast<size_t>(material) < skipped_materials.size() &&
                   skipped_materials[static_cast<size_t>(material)];
        };
        auto material_of = [&](u32 s) {
            i16 const material = bsp.surfaces[s].material.value();
            i16 const global   = material >= 0 && static_cast<size_t>(material) < materials.size()
                                     ? materials[static_cast<size_t>(material)].global_material.value()
                                     : i16(-1);
            return global >= 0 ? static_cast<u16>(global) : u16(0xFFFF);
        };
        world::append_fanned<el::coll::traits>(
            out, transform, bsp.vertices, [](auto const& v) { return v.point.value(); }, bsp.surfaces, bsp.edges, skip,
            material_of);
    }

    /* One static body for the loaded structure BSP */
    void submit_collision(std::shared_ptr<CollisionMesh> mesh, u64 id)
    {
        m_scene.particles.add_surfaces(*mesh);
        world::submit_static_collision(m_container.subsystem_cast<PhysicsBus>(), std::move(mesh), id);
    }

    /* Scenery, bipeds, vehicles, crates, weapons and equipment placed in this BSP. Those whose physics
     * model moves become entities that physics carries; the rest are drawn
     * in place. */
    void load_objects(el::scenario_t const& scnr, u32 bsps)
    {
        u32        moving = 0, fixed = 0, hidden = 0, attached = 0;
        /* Named objects others are placed on, by name index: the skies first */
        m_named.clear();
        for(auto const& sky : scnr.skies.span(m_map->magic()))
            if(sky.name.value() >= 0)
                if(auto const model = drawn_model(sky.object))
                    m_named[sky.name.value()] = {Matf4(1.f), model.data};
        auto       place   = [&](auto const& placements, auto const& palette, bool item) {
            for(auto const& [placement, object_ref] :
                el::placements_at_load(*m_map, placements, palette, bsps))
            {
                auto const& object = placement.object;
                auto const  view   = object_ref ? el::object_view::of(*m_map, *object_ref) : el::object_view{};
                auto const  model  = view.object ? drawn_model(view) : el::tagged<el::render_model_t>{};
                if(!model)
                {
                    hidden++;
                    continue;
                }
                f32 const scale    = object.scale_or_one();
                Quatf     q        = object.orientation();
                Vecf3     position = object.position;
                /* Placed on another object's marker: relative to that frame */
                if(auto const frame = parent_frame(object))
                {
                    position = Vecf3(*frame * Vecf4(position, 1.f));
                    q        = glm::quat_cast(glm::mat3(*frame)) * q;
                    attached++;
                }
                Matf4 const placed_at =
                    glm::translate(Matf4(1.f), position) * glm::mat4_cast(q) * glm::scale(Matf4(1.f), Vecf3(scale));
                if(object.name.value() >= 0)
                    m_named[object.name.value()] = {placed_at, model.data};
                auto const  light    = m_scene.light_below(position);
                auto const* lit      = light ? &*light : nullptr;
                auto        physics  = physics_of(view, scale);
                /* A biped stands still in a body shots can find, head apart */
                bool const  unit     = !item && object_ref && object_ref->matches(blam::tag_class_t::bipd);
                if(unit)
                    physics = world::hull_body(unit_hulls(view, scale)).value_or(world::standing_body(scale));
                auto const lay = [&](u64 id) {
                    std::optional<world::GameItems::spot_t> spot;
                    if constexpr(requires { placement.spawn_time(); })
                    {
                        auto const mp    = view.object ? m_map->span(view.object->multiplayer) : Span<el::multiplayer_object_t const>();
                        f32 const  after = placement.spawn_time() > 0 ? placement.spawn_time()
                                           : !mp.empty()              ? mp[0].default_spawn_time.value()
                                                                      : i16(0);
                        spot = {.at = position, .rotation = q, .after = after > 0.f ? after : world::GameItems::default_time};
                    }
                    m_container.subsystem_cast<world::GameItems>().lay(
                        id, {.id = {MapGameEvent::halo3, object_ref->tag_id.value()}, .spot = spot});
                };
                /* An item is an entity even without a body, to be taken */
                if(!physics && item && object_ref)
                {
                    auto  ref    = m_container.create_entity(object_recipe);
                    auto& placed = *m_container.get<Model>(ref.id());
                    placed.position      = position;
                    placed.rotation      = q;
                    placed.tick_position = position;
                    placed.tick_rotation = q;
                    placed.update_matrix();
                    append_model(model, glm::scale(Matf4(1.f), Vecf3(scale)), lit, ref.id(), q);
                    lay(ref.id());
                    moving++;
                    continue;
                }
                if(!physics)
                {
                    auto const skin = stored_pose(*model, object);
                    append_model(model, placed_at, lit, 0, Quatf(1.f, 0.f, 0.f, 0.f), skin);
                    attach_lights(view, *model, placed_at, 0);
                    fixed++;
                    continue;
                }
                physics->item     = item;
                physics->sleeping = enum_helpers::feval(
                    object.placement_flags.value(), el::placement_flags_t::create_at_rest);
                std::shared_ptr<world::vehicle_seats_t const> seats;
                if(object_ref && object_ref->matches(blam::tag_class_t::vehi))
                    seats = outfit_vehicle(*object_ref, *model, *physics);
                u64 const id = place_moving(view, model, lit, position, q, scale, std::move(*physics), unit, object.variant);
                m_container.get<Model>(id)->seats = seats;
                if(object_ref && object_ref->matches(blam::tag_class_t::bloc))
                    m_container.get<Model>(id)->breakage = breakage_for(view, *object_ref);
                if(item && object_ref)
                    lay(id);
                moving++;
            }
        };
        place(scnr.scenery, scnr.scenery_palette, false);
        /* Bipeds stand in their bind pose; their ragdolls are not bodies */
        place(scnr.bipeds, scnr.biped_palette, false);
        /* Vehicles are drawn where they are parked; their bodies span nodes */
        place(scnr.vehicles, scnr.vehicle_palette, false);
        place(scnr.crates, scnr.crate_palette, false);
        place(scnr.weapons, scnr.weapon_palette, true);
        place(scnr.equipment, scnr.equipment_palette, true);
        cDebug("H3: {} items to pick up", m_container.subsystem_cast<world::GameItems>().items.size());
        cDebug(
            "H3: objects: {} moving, {} fixed in place, {} editor-only or modelless, {} on a parent; {} lights",
            moving,
            fixed,
            hidden,
            attached,
            m_scene.lights.size());
    }

    /* The first with hands is the Chief, in campaign and multiplayer */
    el::phys::player_representation_t const* player_representation() const
    {
        auto const globals = m_map->find<el::phys::globals_t>();
        if(globals)
            for(auto const& representation : m_map->span(globals->player_representations))
                if(m_map->get<el::render_model_t>(representation.first_person_hands))
                    return &representation;
        return nullptr;
    }

    /* How the player's unit moves: the third-person biped's capsule, camera,
     * jump and slope, the globals' ground speeds */
    std::optional<PlayerInfo::biped_shape_t> player_unit() const
    {
        auto const& map     = *m_map;
        auto const  globals = map.find<el::phys::globals_t>();
        if(!globals)
            return std::nullopt;
        auto const* player = player_representation();
        auto const biped = player ? map.get<el::biped_t>(player->third_person_unit) : el::tagged<el::biped_t>{};
        if(!biped)
            return std::nullopt;
        PlayerInfo::biped_shape_t shape;
        f32 const radius = biped->radius.value(), height = biped->height_standing.value();
        f32 const eye    = biped->standing_camera_height.value();
        if(radius > 0.f && height > 0.f && eye > 0.f)
        {
            shape.radius     = radius;
            shape.height     = height;
            shape.eye_height = eye;
        }
        shape.throw_speed = std::max(biped->grenade_velocity.value(), 0.f);
        if(f32 const crouch = biped->crouching_camera_height.value(); crouch > 0.f)
            shape.crouch_eye_height = crouch;
        if(f32 const time = biped->crouch_transition_time.value(); time > 0.f)
            shape.crouch_time = time;
        if(f32 const jump = biped->jump_velocity.value(); jump > 0.f)
            shape.jump_velocity = jump;
        if(f32 const slope = biped->maximum_slope_angle.value(); slope > 0.f)
            shape.max_slope = slope;
        if(auto info = map.span(globals->player_information); !info.empty())
        {
            if(f32 const run = info[0].run_forward.value(); run > 0.f)
                shape.run_speed = run;
            if(f32 const back = info[0].run_backward.value(); back > 0.f)
                shape.back_speed = back;
            if(f32 const side = info[0].run_sideways.value(); side > 0.f)
                shape.strafe_speed = side;
        }
        cDebug(
            "H3: player unit {}: radius {} height {} eye {} (crouched {}), run {}/{}/{}, jump {}, slope {} (cos {})",
            map.name_of(player->third_person_unit),
            shape.radius,
            shape.height,
            shape.eye_height,
            shape.crouch_eye_height,
            shape.run_speed,
            shape.back_speed,
            shape.strafe_speed,
            shape.jump_velocity,
            shape.max_slope,
            biped->cosine_maximum_slope_angle.value());
        return shape;
    }

    /* The player's first-person hands and the starting weapon's first-person
     * model, playing the weapon's idle */
    void load_first_person(el::scenario_t const& scnr, Vecf3 const& eye)
    {
        auto const& map = *m_map;
        auto&       fp  = m_first_person;
        fp              = {};
        auto const* player = player_representation();
        if(!player)
            return;
        if(auto const unit = map.get<el::object_t>(player->third_person_unit))
        {
            m_player_vitality = el::vitality(*unit, map);
            m_player_armor    = el::unit_armor(*unit.data, map, el::damage_table(map));
        }
        if(auto const unit = map.get<el::object_t>(player->third_person_unit))
        {
            m_scene.change_colors[first_person_entity] = change_colors_of(*unit, player->third_person_variant);
            m_footsteps = map.get<el::material_effects_t>(unit->material_effects).data;
        }
        auto const hands = map.get<el::render_model_t>(player->first_person_hands);
        auto const light = m_scene.light_below(eye);
        /* A view model for each weapon that can be held, the starting one first */
        m_views.clear();
        m_view_weapons.clear();
        for(auto const* ref : holdable_weapons(scnr))
        {
            auto const weapon = map.get<el::weapon_t>(*ref);
            if(!weapon || m_views.size() >= first_person_views ||
               std::ranges::find(m_view_weapons, ref->tag_id.value()) != m_view_weapons.end())
                continue;
            fp = {};
            load_view(map, hands, weapon, first_person_entity + m_views.size(), light ? &*light : nullptr);
            m_views.push_back(std::move(fp));
            m_view_weapons.push_back(ref->tag_id.value());
        }
        m_view_active = 0;
        fp            = {};
        if(!m_views.empty())
            std::swap(fp, m_views[0]);
        m_scene.first_person_active = first_person_entity;
        cDebug("H3: first person: '{}', {} view models, {}", map.name_of(player->first_person_hands), m_view_weapons.size(),
               fp.idle ? "idle" : "default pose");
    }

    /* One weapon's view model with the hands, and the clips its graph plays */
    void load_view(
        el::map_container const&             map,
        el::tagged<el::render_model_t> const& hands,
        el::tagged<el::weapon_t> const&       weapon,
        u64                                  entity,
        el::vertex_light_t const*            lit)
    {
        auto& fp    = m_first_person;
        auto const views = map.span(weapon->first_person);
        auto const held  = views.empty() ? el::tagged<el::render_model_t>{} : map.get<el::render_model_t>(views[0].model);
        fp.models.push_back(hands.data);
        if(held)
            fp.models.push_back(held.data);
        /* The weapon's graph animates hands and weapon as one skeleton,
         * nodes it leaves alone where the models put them */
        auto const graph =
            views.empty() ? el::tagged<el::animation_graph_t>{} : map.get<el::animation_graph_t>(views[0].animations);
        if(auto const* idle = graph ? graph->find(map, "first_person:idle") : nullptr)
        {
            fp.graph      = graph.data;
            auto const at = el::default_pose(map, *graph, fp.models);
            fp.idle       = el::decode_animation(map, *m_loader, *graph, *idle, at);
            auto clip     = [&](std::string_view name) -> std::optional<el::decoded_animation_t> {
                auto const* found = graph->find(map, name);
                return found ? el::decode_animation(map, *m_loader, *graph, *found, at) : std::nullopt;
            };
            fp.fire          = clip("first_person:fire_1:var1");
            fp.reload_full   = clip("first_person:reload_full");
            fp.reload_empty  = clip("first_person:reload_empty");
            fp.throw_grenade = clip("first_person:throw_grenade");
            for(auto const& node : map.span(graph->nodes))
                fp.names.push_back(node.name);
        }
        fp.entity = entity;
        for(size_t i = 0; i < fp.models.size(); i++)
        {
            fp.model = static_cast<i32>(i);
            append_model(
                i == 0 ? hands : held, Matf4(1.f), lit, entity, Quatf(1.f, 0.f, 0.f, 0.f), first_person_skin(0.f)[i]);
        }
        fp.model = -1;
    }

    /* Per first-person model: its skinning matrices `frame` frames into the
     * idle, between frames blended */
    std::vector<std::vector<Matf4>> first_person_skin(f32 frame) const
    {
        auto const& fp = m_first_person;
        if(!fp.idle)
            return std::vector<std::vector<Matf4>>(fp.models.size());
        return first_person_skin(*fp.idle, frame, true);
    }

    /* The same `frame` frames into a clip, looping or held on its last */
    std::vector<std::vector<Matf4>> first_person_skin(
        el::decoded_animation_t const& clip, f32 frame, bool loop) const
    {
        auto const&                     fp = m_first_person;
        std::vector<std::vector<Matf4>> out(fp.models.size());
        u32 const  frames      = clip.frames;
        auto const [f0, f1, t] = loop ? world::loop_frame(frame, frames) : world::once_frame(frame, frames);
        auto      a = clip.frame(f0), b = clip.frame(f1);
        std::vector<el::node_pose_t> pose(a.size());
        for(size_t i = 0; i < pose.size(); i++)
            pose[i] = {
                .rotation    = glm::slerp(a[i].rotation, b[i].rotation, t),
                .translation = glm::mix(a[i].translation, b[i].translation, t),
                .scale       = a[i].scale + (b[i].scale - a[i].scale) * t,
            };
        auto const nodes = fp.graph->node_matrices(*m_map, pose);
        for(size_t i = 0; i < fp.models.size(); i++)
            out[i] = el::skinning_matrices(*m_map, *fp.models[i], fp.names, nodes);
        return out;
    }

    void upload_object_lights()
    {
        auto const rows = static_cast<u32>(std::max<size_t>(m_object_lights.size(), 1));
        m_object_lights.resize(rows);
        auto tex = m_api->alloc_texture(gfx::textures::d2, typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA32F), 1);
        tex->alloc(size_3d<u32>{5, rows, 1});
        auto const* bytes = reinterpret_cast<u8 const*>(m_object_lights.data());
        tex->upload(std::vector<u8>(bytes, bytes + m_object_lights.size() * sizeof(m_object_lights[0])), Veci2{0, 0},
                    Veci2{5, static_cast<i32>(rows)}, 0);
        m_scene.object_lights         = tex;
        m_scene.object_lights_sampler = tex->sampler();
        m_scene.object_lights_sampler->alloc();
        m_scene.object_lights_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
        m_object_lights.clear();
    }

    /* The first person's vertices into their own buffer, its draws offset to
     * match, so posing them never touches the static one */
    void commit_first_person()
    {
        /* The views' vertices follow each other; the first one's is the base */
        std::vector<FirstPerson*> all_views{&m_first_person};
        for(auto& view : m_views)
            all_views.push_back(&view);
        u32 base = std::numeric_limits<u32>::max();
        for(auto const* view : all_views)
            for(auto const& mesh : view->meshes)
                base = std::min(base, mesh.first);
        if(base == std::numeric_limits<u32>::max())
            return;
        std::vector<Vertex> all;
        std::vector<std::pair<u32, FirstPersonMesh const*>> ordered;
        for(auto* view : all_views)
        {
            view->first = base;
            for(auto const& mesh : view->meshes)
                ordered.push_back({mesh.first, &mesh});
        }
        std::ranges::sort(ordered, {}, &std::pair<u32, FirstPersonMesh const*>::first);
        for(auto const& [first, mesh] : ordered)
        {
            all.resize(first - base);
            all.insert(all.end(), mesh->drawn.begin(), mesh->drawn.end());
        }
        m_scene.first_person_buf->commit(Span<const Vertex>(all.data(), all.size()));
        for(auto& mat : m_scene.materials)
            for(auto& object : mat.object_draws)
                if(is_first_person(object.entity))
                    for(auto& draw : object.draws)
                        draw.elements.vertex_offset -= base;
    }

    /* The held weapon's view model becomes the one posed and drawn */
    void follow_held_weapon()
    {
        for(auto e : m_container.select<PlayerInfo, BipedEquipment>())
        {
            if(!world::is_local_seat(e.get<PlayerInfo>()))
                continue;
            auto&       equip = e.get<BipedEquipment>();
            auto const* held  = equip.drawn(equip.load_generation);
            if(!held || held->id.game != MapGameEvent::halo3)
                return;
            auto const it = std::ranges::find(m_view_weapons, held->id.tag);
            if(it == m_view_weapons.end())
                return;
            auto const wanted = static_cast<size_t>(it - m_view_weapons.begin());
            if(wanted == m_view_active)
                return;
            /* Its reload lasts as long as its own view model's clip */
            auto const& view = wanted == m_view_active ? m_first_person : m_views[wanted];
            if(view.reload_full && equip.weapons[0].id.tag == held->id.tag)
                equip.weapons[0].reload_length = static_cast<f32>(view.reload_full->frames) / 30.f;
            std::swap(m_first_person, m_views[m_view_active]);
            std::swap(m_first_person, m_views[wanted]);
            m_view_active              = wanted;
            m_first_person.start       = {};
            m_first_person.action      = nullptr;
            m_scene.first_person_active = m_first_person.entity;
            return;
        }
    }

    /* A marker on the posed view models, in their space: its node's frame
     * is its skinning matrix with the bind pose put back */
    std::optional<Vecf3> first_person_marker(std::vector<std::vector<Matf4>> const& skins, std::string_view name) const
    {
        auto const& map = *m_map;
        auto const& fp  = m_first_person;
        for(size_t i = 0; i < fp.models.size() && i < skins.size(); i++)
        {
            auto const nodes = map.span(fp.models[i]->nodes);
            for(auto const& group : map.span(fp.models[i]->marker_groups))
            {
                if(map.string(group.name) != name)
                    continue;
                for(auto const& marker : map.span(group.markers))
                {
                    auto const n = static_cast<size_t>(marker.node);
                    if(marker.node < 0 || n >= nodes.size() || n >= skins[i].size())
                        continue;
                    Matf4 bind(1.f);
                    bind[0] = Vecf4(nodes[n].inverse_forward.value(), 0.f);
                    bind[1] = Vecf4(nodes[n].inverse_left.value(), 0.f);
                    bind[2] = Vecf4(nodes[n].inverse_up.value(), 0.f);
                    bind[3] = Vecf4(nodes[n].inverse_position.value(), 1.f);
                    return Vecf3(skins[i][n] * glm::inverse(bind) * Vecf4(marker.translation.value(), 1.f));
                }
            }
        }
        return std::nullopt;
    }

    /* The idle at 30 frames a second: the meshes posed and uploaded again */
    void animate_first_person(time_point const& now)
    {
        follow_held_weapon();
        auto& fp = m_first_person;
        if(!fp.idle || fp.meshes.empty())
            return;
        if(fp.start == time_point{})
            fp.start = now;
        /* What the weapon began doing plays once, then the idle again */
        for(auto e : m_container.select<PlayerInfo, BipedEquipment>())
        {
            if(!world::is_local_seat(e.get<PlayerInfo>()))
                continue;
            using kind_t      = world::view_actions_t::kind_t;
            auto const  kind  = fp.actions.observe(e.get<BipedEquipment>());
            auto const* begun = kind == kind_t::fire            ? &fp.fire
                                : kind == kind_t::reload_full   ? &fp.reload_full
                                : kind == kind_t::reload_empty  ? &fp.reload_empty
                                : kind == kind_t::throw_grenade ? &fp.throw_grenade
                                                                : nullptr;
            if(begun && *begun)
            {
                fp.action       = &**begun;
                fp.action_start = now;
            }
            break;
        }
        f32 const into = std::chrono::duration<f32>(now - fp.action_start).count() * 30.f;
        if(fp.action && into >= static_cast<f32>(fp.action->frames - 1))
            fp.action = nullptr;
        auto const skins = fp.action ? first_person_skin(*fp.action, into, false)
                                     : first_person_skin(std::chrono::duration<f32>(now - fp.start).count() * 30.f);
        m_scene.first_person_muzzle = first_person_marker(skins, "primary_trigger");
        for(auto& mesh : fp.meshes)
        {
            m_decoded = mesh.bind;
            pose_vertices(*mesh.mesh, skins[mesh.model], m_decoded);
            for(size_t i = 0; i < mesh.drawn.size() && i < m_decoded.size(); i++)
            {
                mesh.drawn[i].position = m_decoded[i].position;
                mesh.drawn[i].normal   = m_decoded[i].normal;
            }
            m_scene.first_person_buf->update(
                (mesh.first - fp.first) * sizeof(Vertex), Span<const Vertex>(mesh.drawn.data(), mesh.drawn.size()));
        }
    }

    /* The lights an object carries at its markers (ligh attachments), held
     * still: colour and intensity at their steady value. Falloff constants
     * put the light's edge at its maximum distance. */
    void attach_lights(el::object_view const& view, el::render_model_t const& model, Matf4 const& frame, u64 entity)
    {
        auto const& map = *m_map;
        if(!view.object)
            return;
        std::vector<Matf4> nodes;
        for(auto const& attachment : map.span(view.object->attachments))
        {
            auto const light = map.get<el::light_t>(attachment.type);
            if(!light)
                continue;
            if(nodes.empty())
                nodes = el::node_matrices(map, model, el::default_pose(map, model));
            Matf4 const at = frame * el::marker_frame(map, model, attachment.marker, nodes).value_or(Matf4(1.f));
            f32 const   radius = light->maximum_distance;
            if(radius <= 0.f)
                continue;
            f32 const diffusion = std::max(light->distance_diffusion.value(), .01f);
            f32 const size      = diffusion * diffusion;
            f32 const at_light  = 1.f / size, at_edge = 1.f / (size + radius * radius);
            f32 const scale     = 1.f / (at_light - at_edge);
            DynamicLight out{
                .entity    = entity,
                .position  = Vecf3(at[3]),
                .direction = glm::normalize(Vecf3(at[0])),
                .color     = el::function_color(light->color.function.span(map.magic())) *
                         el::function_scalar(light->intensity.function.span(map.magic())),
                .size      = size,
                .radius    = radius,
            };
            out.falloff = Vecf4(scale, 0.f, -at_edge * scale, 1.f);
            if(light->type.value() == el::light_type_t::frustum)
            {
                f32 const edge = std::cos(light->frustum_field_of_view * .5f);
                out.falloff.y  = 1.f / std::max(1.f - edge, 1e-3f);
                out.falloff.w  = -edge * out.falloff.y;
                out.sphere     = light->percent_spherical;
                out.smooth     = std::max(light->angular_smoothness.value(), 1.f);
            }
            m_scene.lights.push_back(out);
        }
    }

    /* Skinning matrices for a placement posed by stored node orientations
     * (corpses), none when it stands in the default pose */
    enum class unit_clip_t : u8
    {
        idle,
        death,
        move, /*!< The idle's stance, walking forward */
    };

    /* A unit's idle in its weapon's stance (else its first), its walk, or its
     * death, baked to skinning matrices per frame; shared by units of the same
     * graph and model. None without a graph that has one, or with more nodes
     * than a skinned draw takes */
    std::optional<u32> unit_clip(
        el::object_view const&       view,
        el::render_model_t const&    model,
        unit_clip_t                  kind,
        std::string_view             weapon_class = {},
        world::vehicle_seat_t const* seat         = nullptr)
    {
        auto const& map   = *m_map;
        auto const  graph = view.model ? map.get<el::animation_graph_t>(view.model->animation) : el::tagged<el::animation_graph_t>{};
        auto const  nodes = map.span(model.nodes);
        if(!graph || nodes.empty() || nodes.size() > world::max_skin_nodes)
            return std::nullopt;
        u64 const key = (static_cast<u64>(map.id_of(*graph.tag).raw) << 32 | map.id_of(*view.render_model.tag).raw) ^
                        (static_cast<u64>(kind) << 61) ^
                        std::hash<std::string>{}(seat ? seat->label + ':' + std::string(weapon_class) : std::string(weapon_class));
        if(auto it = m_unit_clips.find(key); it != m_unit_clips.end())
            return it->second;
        m_unit_clips.emplace(key, std::nullopt);
        el::animation_t const* chosen = nullptr;
        std::string             stance;
        if(seat)
        {
            for(auto const& name : world::seat_idles(*seat, weapon_class))
                for(auto const& a : map.span(graph->animations))
                    if(!chosen && map.string(a.name) == name)
                        chosen = &a;
            if(!chosen)
                return std::nullopt;
        }
        if(!chosen && kind != unit_clip_t::death && !weapon_class.empty())
            for(auto const& a : map.span(graph->animations))
                if(map.string(a.name) == fmt::format("combat:{}:idle", weapon_class))
                {
                    chosen = &a;
                    stance = fmt::format("combat:{}:", weapon_class);
                }
        for(auto const& a : map.span(graph->animations))
        {
            if(chosen)
                break;
            std::string_view const name = map.string(a.name);
            if(kind == unit_clip_t::death ? name.starts_with("combat:landing_dead")
                                          : name.starts_with("combat:") && name.ends_with(":idle") && std::ranges::count(name, ':') == 2)
            {
                chosen = &a;
                stance = std::string(name.substr(0, name.size() - 4));
                break;
            }
        }
        if(kind == unit_clip_t::move)
        {
            auto const* idle = chosen;
            chosen           = nullptr;
            for(auto const& a : map.span(graph->animations))
                if(idle && map.string(a.name) == stance + "move_front")
                    chosen = &a;
        }
        if(!chosen)
            return std::nullopt;
        el::render_model_t const* models[] = {&model};
        auto const                at       = el::default_pose(map, *graph, models);
        auto const                clip     = el::decode_animation(map, *m_loader, *graph, *chosen, at);
        if(!clip || clip->frames == 0)
            return std::nullopt;
        std::vector<el::string_id> names;
        for(auto const& node : map.span(graph->nodes))
            names.push_back(node.name);
        world::skin_clip_t out{.frames = clip->frames, .nodes = static_cast<u32>(nodes.size())};
        out.palette.reserve(static_cast<size_t>(out.frames) * out.nodes);
        for(u32 f = 0; f < clip->frames; f++)
        {
            auto const                   frame = clip->frame(f);
            std::vector<el::node_pose_t> pose(frame.begin(), frame.end());
            auto const skin = el::skinning_matrices(map, model, names, graph->node_matrices(map, pose));
            for(u32 n = 0; n < out.nodes; n++)
                out.palette.push_back(n < skin.size() ? skin[n] : Matf4(1.f));
        }
        auto const index = static_cast<u32>(m_scene.animations.size());
        m_scene.animations.push_back(std::move(out));
        m_unit_clips[key] = index;
        return index;
    }

    std::vector<Matf4> stored_pose(el::render_model_t const& model, el::object_placement_t const& object) const
    {
        auto const stored = m_map->span(object.node_orientations);
        if(stored.empty() ||
           !enum_helpers::feval(object.placement_flags.value(), el::placement_flags_t::store_orientations))
            return {};
        auto pose = el::default_pose(*m_map, model);
        el::apply_orientations(*m_map, stored[0], pose);
        return el::skinning_matrices(*m_map, model, pose);
    }

    /* An object's physics model as one body (el::phys::body_of), scaled; flat
     * hulls get their shell's thickness so they have something to rest on */
    /* Where a placement with a parent hangs: the parent's frame times its
     * marker's; none when it has no parent placed so far */
    std::optional<Matf4> parent_frame(el::object_placement_t const& object) const
    {
        auto const it = object.parent_name.value() >= 0 ? m_named.find(object.parent_name.value()) : m_named.end();
        if(it == m_named.end() || !it->second.model)
            return std::nullopt;
        auto const& [frame, model] = it->second;
        auto const nodes  = el::node_matrices(*m_map, *model, el::default_pose(*m_map, *model));
        auto const marker = el::marker_frame(*m_map, *model, object.parent_marker, nodes);
        return frame * marker.value_or(Matf4(1.f));
    }

    std::optional<ObjectPhysics> physics_of(el::object_view const& view, f32 scale) const
    {
        auto const& physics = view.physics_model;
        auto const body    = physics ? el::phys::body_of(*physics, m_map->magic()) : std::nullopt;
        if(!body)
            return std::nullopt;
        auto geometry = std::make_shared<CollisionGeometry>();
        for(auto const& hull : body->hulls)
        {
            auto& node = geometry->nodes.emplace_back();
            Vecf3 lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
            for(auto const& point : hull.points)
            {
                node.points.push_back(point * scale);
                lo = glm::min(lo, node.points.back());
                hi = glm::max(hi, node.points.back());
            }
            /* Rifles are quads */
            f32 const shell = std::max(hull.radius * scale, .01f);
            for(glm::length_t axis = 0; axis < 3; axis++)
            {
                if(hi[axis] - lo[axis] >= shell)
                    continue;
                size_t const count = node.points.size();
                for(size_t i = 0; i < count; i++)
                {
                    Vecf3 above = node.points[i], below = node.points[i];
                    above[axis] += shell;
                    below[axis] -= shell;
                    node.points[i] = below;
                    node.points.push_back(above);
                }
            }
        }
        return ObjectPhysics{
            .collision      = std::move(geometry),
            .center_of_mass = body->center_of_mass * scale,
            .mass           = body->mass,
            .friction       = body->friction,
            .restitution    = body->restitution,
        };
    }

    /* A render model's first permutation of every region, moved by
     * `transform`; geometry resources are loaded once per model */
    u32 append_model(
        el::tagged<el::render_model_t> const& model,
        Matf4 const&                          transform,
        el::vertex_light_t const*             light,
        u64                                   entity         = 0,
        Quatf const&                          light_rotation = Quatf(1.f, 0.f, 0.f, 0.f),
        Span<Matf4 const>                     skin           = {},
        bool                                  gpu_skinned    = false)
    {
        auto const& map = *m_map;
        if(!model)
            return 0;
        auto key = map.id_of(*model.tag);
        auto it  = m_model_views.find(key);
        if(it == m_model_views.end())
        {
            auto view = m_loader->load(model->geometry.resource);
            it        = m_model_views
                     .emplace(key, view.has_value() ? std::optional(view.value()) : std::nullopt)
                     .first;
        }
        if(!it->second)
            return 0;
        auto compression = map.span(model->geometry.compression);
        auto materials   = map.span(model->materials);
        u32  emitted     = 0;
        for(auto const* mesh : el::default_meshes(map, *model))
            emitted += append_mesh(
                *it->second,
                *mesh,
                compression.empty() ? nullptr : &compression[0],
                transform,
                materials,
                {},
                {},
                light,
                entity,
                light_rotation,
                skin,
                gpu_skinned);
        return emitted;
    }

    /* What a unit wears, against this map's damage table */
    std::shared_ptr<blam::breakage_t const> breakage_for(el::object_view const& view, el::tag_reference<> const& object)
    {
        auto [it, fresh] = m_breakages.try_emplace(object.tag_id.value());
        if(!m_damage_table)
            m_damage_table = el::damage_table(*m_map);
        if(fresh && view.object)
            it->second = breakage(*view.object.data, *m_map, m_damage_table, MapGameEvent::halo3);
        return it->second;
    }

    /* Each kind of vehicle has a block of its own. Those with gears have no
     * speeds: the engine's in top gear, by what Halo 2's tags have of both */
    VehicleDrive drive_of(el::vehicle_t const& tag) const
    {
        auto const&  map    = *m_map;
        Vecf2 const  engine = world::engine_times(map, tag);
        VehicleDrive out{.type = VehicleDrive::turret, .powerup = engine.x, .powerdown = engine.y};
        auto const   geared = [&](auto const& kind) {
            constexpr f32 speed_per_ratio = .82f;
            f32           top = 0.f, back = 0.f;
            for(auto const& gear : map.span(kind.gears))
            {
                top  = std::max(top, gear.ratio.value());
                back = std::max(back, -gear.ratio.value());
            }
            f32 const engine_speed = kind.engine_maximum_angular_velocity * speed_per_ratio;
            out.forward_speed      = engine_speed * top;
            out.reverse_speed      = engine_speed * back;
            out.acceleration       = 2.5f;
            out.deceleration       = 9.9f;
        };
        auto const turns = [&](auto const& kind) {
            out.max_turn  = world::vehicle_angle(kind.maximum_left_turn);
            out.turn_rate = world::vehicle_angle(kind.turn_rate);
        };
        auto const speeds = [&](el::vehicle_speeds_t const& s) {
            out.forward_speed      = s.maximum_forward_speed;
            out.reverse_speed      = s.maximum_reverse_speed;
            out.acceleration       = s.speed_acceleration;
            out.deceleration       = s.speed_deceleration;
            out.slide_speed        = std::max(s.maximum_left_slide.value(), s.maximum_right_slide.value());
            out.slide_acceleration = s.slide_acceleration;
        };
        if(auto const tank = map.span(tag.tank); !tank.empty())
        {
            out.type = VehicleDrive::human_tank;
            geared(tank[0]);
            out.wheel_circumference = tank[0].wheel_circumference;
        } else if(auto const jeep = map.span(tag.jeep); !jeep.empty())
        {
            out.type = VehicleDrive::human_jeep;
            geared(jeep[0]);
            turns(jeep[0]);
            out.wheel_circumference = jeep[0].wheel_circumference;
        } else if(auto const chopper = map.span(tag.chopper); !chopper.empty())
        {
            out.type = VehicleDrive::human_jeep;
            geared(chopper[0]);
            turns(chopper[0]);
        } else if(auto const scout = map.span(tag.scout); !scout.empty())
        {
            out.type = VehicleDrive::alien_scout;
            speeds(scout[0].speeds);
        } else if(auto const fighter = map.span(tag.fighter); !fighter.empty())
        {
            out.type = VehicleDrive::alien_fighter;
            speeds(fighter[0].speeds);
            turns(fighter[0]);
        } else if(auto const plane = map.span(tag.plane); !plane.empty())
        {
            out.type = VehicleDrive::human_plane;
            speeds(plane[0].speeds);
        } else if(auto const vtol = map.span(tag.vtol); !vtol.empty())
        {
            /* Flown like a banshee for now; its tag has lift and drag instead
             * of speeds, so these are my pick */
            out.type          = VehicleDrive::alien_fighter;
            out.forward_speed = 8.f;
            out.reverse_speed = 4.f;
            out.acceleration  = 5.f;
            out.deceleration  = 5.f;
        }
        return out;
    }

    /* Makes a vehicle's body one that is driven, and returns its seats */
    std::shared_ptr<world::vehicle_seats_t const> outfit_vehicle(
        el::tag_reference<> const& object, el::render_model_t const& model, ObjectPhysics& body) const
    {
        auto const tag = m_map->get<el::vehicle_t>(object);
        if(!tag)
            return nullptr;
        auto const nodes   = el::node_matrices(*m_map, model, el::default_pose(*m_map, model));
        auto const markers = [&](blam::basic_string_id<std::endian::big> name) {
            std::vector<bound_marker_t> out;
            for(auto const& [node, frame] : el::marker_frames(*m_map, model, name, nodes))
                out.push_back({frame, node});
            return out;
        };
        auto const named = [&](std::string_view name) {
            for(auto const& group : m_map->span(model.marker_groups))
                if(m_map->string(group.name) == name)
                    return markers(group.name);
            return std::vector<bound_marker_t>{};
        };
        body.mass_points = world::mass_points(*m_map, *tag, body, markers);
        body.drive       = drive_of(*tag);
        world::clear_wheels(body);
        auto const guns = m_map->span(tag->weapons);
        return world::vehicle_seats<el::camera_track_t>(
            *m_map, *tag, markers, {named("primary_trigger"), named("secondary_trigger")},
            guns.empty() ? GameTag<blam::tag_class_t::weap>{} : GameTag<blam::tag_class_t::weap>::of(MapGameEvent::halo3, guns[0].tag_id));
    }

    std::shared_ptr<blam::unit_armor_t const> armor_of(el::object_view const& view)
    {
        if(!m_damage_table)
            m_damage_table = el::damage_table(*m_map);
        return view.object ? el::unit_armor(*view.object.data, *m_map, m_damage_table) : nullptr;
    }

    /* A unit's hulls from its collision model: each coll node's pieces in the
     * bind pose, on the render node of the same name */
    std::shared_ptr<CollisionGeometry> unit_hulls(el::object_view const& view, f32 scale)
    {
        auto const& map = *m_map;
        if(!view.model || !view.render_model || std::abs(scale - 1.f) > 1e-3f)
            return nullptr;
        auto const coll = map.get<el::coll::model_t>(view.model->collision_model);
        if(!coll)
            return nullptr;
        auto const render_nodes = map.span(view.render_model->nodes);
        auto const bind         = el::node_matrices(map, *view.render_model, el::default_pose(map, *view.render_model));
        auto const coll_nodes   = map.span(coll->nodes);
        auto       hulls        = std::make_shared<CollisionGeometry>();
        for(auto const& region : map.span(coll->regions))
        {
            auto const permutations = map.span(region.permutations);
            if(permutations.empty())
                continue;
            for(auto const& piece : map.span(permutations[0].bsps))
            {
                i16 const node = piece.node.value();
                if(node < 0 || static_cast<size_t>(node) >= coll_nodes.size())
                    continue;
                /* The render node of the same name carries it */
                auto const name = coll_nodes[static_cast<size_t>(node)].name;
                i32        bone = -1;
                for(size_t i = 0; i < render_nodes.size() && i < bind.size(); i++)
                    if(render_nodes[i].name.raw.value() == name.raw.value())
                        bone = static_cast<i32>(i);
                if(bone < 0)
                    continue;
                CollisionGeometry::node_t hull;
                hull.bone = bone;
                hull.node = node;
                hull.head = map.string(name) == world::head_node;
                auto const bsp = el::coll::view_of(map, piece.bsp);
                std::vector<i16> materials;
                for(auto const& surface : bsp.surfaces)
                    materials.push_back(surface.material.value());
                hull.material = world::common_material(std::move(materials));
                for(auto const& v : bsp.vertices)
                    hull.points.push_back(Vecf3(bind[static_cast<size_t>(bone)] * Vecf4(v.point.value(), 1.f)));
                if(hull.points.size() >= 4)
                    hulls->nodes.push_back(std::move(hull));
            }
        }
        world::mark_heads(*hulls, armor_of(view).get());
        return hulls;
    }

    /* An object that moves, or a unit: its entity, body and geometry; units
     * also their vitality and the idle and fall they are skinned through */
    u64 place_moving(
        el::object_view const&                view,
        el::tagged<el::render_model_t> const& model,
        el::vertex_light_t const*             lit,
        Vecf3 const&                          position,
        Quatf const&                          q,
        f32                                   scale,
        ObjectPhysics                         physics,
        bool                                  unit,
        el::string_id                         variant)
    {
        auto  ref    = m_container.create_entity(unit ? unit_recipe : object_recipe);
        auto& placed = *m_container.get<Model>(ref.id());
        if(auto* status = unit ? m_container.get<BipedStatus>(ref.id()) : nullptr)
        {
            auto const armor = armor_of(view);
            world::arm_unit(*status, view.object ? el::vitality(*view.object, *m_map) : std::nullopt, armor);
        }
        if(auto* anim = unit ? m_container.get<AnimationPlayback>(ref.id()) : nullptr)
            anim->posed_elsewhere = true;
        placed.position      = position;
        placed.rotation      = q;
        placed.tick_position = position;
        placed.tick_rotation = q;
        placed.update_matrix();
        if(auto sweeteners = impact_sweeteners(view, m_map->find<el::phys::globals_t>()))
            m_impact_sounds[ref.id()] = {.sweeteners = *sweeteners, .mass = physics.mass};
        *m_container.get<ObjectPhysics>(ref.id()) = std::move(physics);
        if(view.object && !m_map->span(view.object->change_colors).empty())
            m_scene.change_colors[ref.id()] = change_colors_of(*view.object, variant);
        auto const idle = unit ? unit_clip(view, *model, unit_clip_t::idle) : std::nullopt;
        if(idle)
            m_scene.units[ref.id()] = {
                .idle  = *idle,
                .death = static_cast<i32>(unit_clip(view, *model, unit_clip_t::death).value_or(~0u)),
                .move  = static_cast<i32>(unit_clip(view, *model, unit_clip_t::move).value_or(~0u)),
            };
        append_model(model, glm::scale(Matf4(1.f), Vecf3(scale)), lit, ref.id(), q, {}, idle.has_value());
        attach_lights(view, *model, glm::scale(Matf4(1.f), Vecf3(scale)), ref.id());
        return ref.id();
    }

    /* Players' bodies take their unit's vitality, as Halo 1's take their collision model's */
    void arm_players()
    {
        for(auto e : m_container.select<PlayerInfo, BipedStatus>())
        {
            auto& status = e.get<BipedStatus>();
            /* Another's body is this game's unit too */
            if(auto& info = e.get<PlayerInfo>(); info.is_remote() && m_player_unit && status.max_body < 0.f)
                info.biped = *m_player_unit;
            if(status.max_body < 0.f && !status.coll)
                world::arm_unit(status, m_player_vitality, m_player_armor);
        }
        /* A respawn starts with the loadout again */
        world::arm_local_players(m_container, loadout());
    }

    /* The player's unit as others see it, and as it sits in each seat */
    void load_player_body()
    {
        m_player_look = {};
        m_seat_clips.clear();
        auto const* player = player_representation();
        auto const  view   = player ? el::object_view::of(*m_map, player->third_person_unit) : el::object_view{};
        auto const  model  = view.object ? drawn_model(view) : el::tagged<el::render_model_t>{};
        if(!model)
            return;
        auto const held   = m_view_weapons.empty() ? el::tagged<el::weapon_t>{} : m_map->get<el::weapon_t>(el::datum_index::of(m_view_weapons[0]));
        auto const stance = held ? m_map->string(held->weapon_class) : std::string_view{};
        auto const idle   = unit_clip(view, *model, unit_clip_t::idle, stance);
        if(!idle || append_model(model, Matf4(1.f), nullptr, player_body_entity, Quatf(1.f, 0.f, 0.f, 0.f), {}, true) == 0)
            return;
        m_player_look = H3Scene::unit_t{
            .idle  = *idle,
            .death = static_cast<i32>(unit_clip(view, *model, unit_clip_t::death).value_or(~0u)),
            .move  = static_cast<i32>(unit_clip(view, *model, unit_clip_t::move, stance).value_or(~0u)),
        };
        world::each_seat(m_container, [&](world::vehicle_seat_t const& seat) {
            if(auto const clip = unit_clip(view, *model, unit_clip_t::idle, stance, &seat))
                m_seat_clips[seat.label] = *clip;
        });
        cDebug("H3: player body {} sits in {} kinds of seat", m_map->name_of(player->third_person_unit), m_seat_clips.size());
    }

    /* Players' bodies follow them: on foot, seated or not to be seen */
    void show_players()
    {
        if(!m_player_look)
            return;
        for(auto e : m_container.select<PlayerInfo, Model>())
        {
            auto const& info  = e.get<PlayerInfo>();
            bool const  shown = world::shows_body(info);
            auto        unit  = m_scene.units.find(e.id());
            if(unit == m_scene.units.end())
            {
                if(!shown)
                    continue;
                unit = m_scene.units.emplace(e.id(), *m_player_look).first;
                clone_draws(player_body_entity, e.id(), e.get<Model>().position);
                if(auto const own = m_scene.change_colors.find(first_person_entity); own != m_scene.change_colors.end())
                    m_scene.change_colors[e.id()] = auto(own->second);
            }
            unit->second.hidden = !shown;
            unit->second.seated = world::seated_clip(m_container, info, m_seat_clips);
            if(shown)
                if(auto const light = m_scene.light_below(e.get<Model>().position))
                    m_scene.spawned_lights[e.id()] = h3::packed(*light);
        }
    }

    /* A squad's team, else its unit's own */
    i16 team_of(el::squad_t const& squad, el::tag_reference<> const& unit) const
    {
        if(squad.team.value() > 0)
            return squad.team.value();
        auto const biped = m_map->get<el::biped_t>(unit);
        return biped ? biped->default_team.value() : 0;
    }

    /* An actor's weapon: the palette's by index, else its character's own */
    el::tag_reference<> const* squad_weapon(el::scenario_t const& scnr, i16 index, el::tag_reference<> const& character) const
    {
        auto const palette = m_map->span(scnr.weapon_palette);
        if(index >= 0 && static_cast<size_t>(index) < palette.size() && palette[static_cast<size_t>(index)].object.valid())
            return &palette[static_cast<size_t>(index)].object;
        auto data = m_map->get<el::character_t>(character);
        for(int depth = 0; data && depth < 8; depth++)
        {
            for(auto const& weapons : m_map->span(data->weapons))
                if(weapons.weapon.valid())
                    return &weapons.weapon;
            data = m_map->get<el::character_t>(data->parent);
        }
        return nullptr;
    }

    /* A character's unit, its own or its parents' */
    el::tag_reference<> const* character_unit(el::tag_reference<> const& ref) const
    {
        auto character = m_map->get<el::character_t>(ref);
        for(int depth = 0; character && depth < 8; depth++)
        {
            if(character->unit.valid())
                return &character->unit;
            character = m_map->get<el::character_t>(character->parent);
        }
        return nullptr;
    }

    /* The level's squads, those of the loaded BSPs posted for its scripts to
     * place. Those starting in a vehicle wait for vehicles */
    void load_squads(el::scenario_t const& scnr, u32 bsps)
    {
        auto const& map        = *m_map;
        auto&       squads     = m_container.subsystem_cast<world::Squads>();
        auto const  characters = map.span(scnr.character_palette);
        u32         skipped    = 0;
        m_held_weapons.clear();
        m_actor_looks.clear();
        m_templates.clear();
        if(squads.squads.empty())
        {
            for(auto const& group : map.span(scnr.squad_groups))
                squads.group_parents.push_back(group.parent.value());
            for(auto const& squad : map.span(scnr.squads))
                squads.squads.push_back({.group = squad.parent_group.value(), .objective = squad.initial_objective.value()});
        }
        i16 index = 0;
        for(auto const& squad : map.span(scnr.squads))
        {
            i16 const at   = index++;
            i16       team = 0;
            for(auto const& fire_team : map.span(squad.fire_teams))
            {
                i16 const of       = team++;
                i16       location = 0;
                i16 const count    = fire_team.normal_count.value();
                for(auto const& start : map.span(fire_team.starting_locations))
                {
                    i16 const   here      = location++;
                    i16 const   bsp       = start.bsp.value();
                    i16 const   character = start.character.value() >= 0 ? start.character.value() : fire_team.character.value();
                    auto const* unit      = character >= 0 && static_cast<size_t>(character) < characters.size()
                                                ? character_unit(characters[static_cast<size_t>(character)])
                                                : nullptr;
                    if(!unit || start.vehicle.value() >= 0 || (bsp >= 0 && bsp < 32 && !(bsps & (1u << bsp))))
                    {
                        skipped++;
                        continue;
                    }
                    i16 const  weapon = start.weapon.value() >= 0 ? start.weapon.value() : fire_team.weapon.value();
                    auto const look   = actor_look(
                        *unit, squad_weapon(scnr, weapon, characters[static_cast<size_t>(character)]), static_cast<u16>(team_of(squad, *unit)));
                    if(!look)
                        continue;
                    squads.posts.push_back({
                        .squad    = at,
                        .team     = of,
                        .location = here,
                        .extra    = count > 0 && here >= count,
                        .look     = *look,
                        .position = start.position,
                        .rotation = glm::angleAxis(start.facing.value().x, Vecf3(0.f, 0.f, 1.f)),
                    });
                }
            }
        }
        cDebug("H3: {} squads: {} actors posted, {} kinds, {} not here or in a vehicle", squads.squads.size(),
               squads.posts.size(), m_actor_looks.size(), skipped);
    }

    static u64 actor_look_entity(size_t look)
    {
        return h3::actor_look_entity + look;
    }

    /* A unit holding a weapon, made the first time it is asked for */
    std::optional<u32> actor_look(el::tag_reference<> const& unit, el::tag_reference<> const* gun, u16 team)
    {
        for(size_t i = 0; i < m_actor_looks.size(); i++)
            if(auto const& look = m_actor_looks[i];
               look.unit->tag_id.value() == unit.tag_id.value() && look.team == team &&
               (look.gun ? look.gun->tag_id.value() : 0) == (gun ? gun->tag_id.value() : 0))
                return static_cast<u32>(i);
        auto const view  = el::object_view::of(*m_map, unit);
        auto const model = view.object ? drawn_model(view) : el::tagged<el::render_model_t>{};
        if(!model)
            return std::nullopt;
        /* Standing and walking as its weapon is held */
        auto const held   = gun ? m_map->get<el::weapon_t>(*gun) : el::tagged<el::weapon_t>{};
        auto const stance = held ? m_map->string(held->weapon_class) : std::string_view{};
        auto       clip   = [&](unit_clip_t which) {
            auto const armed = stance.empty() ? std::nullopt : unit_clip(view, *model, which, stance);
            return armed ? armed : unit_clip(view, *model, which);
        };
        auto const idle = clip(unit_clip_t::idle);
        u64 const  id   = actor_look_entity(m_actor_looks.size());
        if(!idle || append_model(model, Matf4(1.f), nullptr, id, Quatf(1.f, 0.f, 0.f, 0.f), {}, true) == 0)
            return std::nullopt;
        BipedStatus status;
        world::arm_unit(status, el::vitality(*view.object, *m_map), armor_of(view));
        m_actor_looks.push_back({
            .unit    = &unit,
            .gun     = gun,
            .model   = model,
            .clips   = {
                .idle  = *idle,
                .death = static_cast<i32>(unit_clip(view, *model, unit_clip_t::death).value_or(~0u)),
                .move  = static_cast<i32>(clip(unit_clip_t::move).value_or(~0u)),
            },
            .physics = world::hull_body(unit_hulls(view, 1.f)).value_or(world::standing_body(1.f)),
            .status  = std::move(status),
            .team    = team,
            .muzzle  = gun ? muzzle_of(*gun) : Vecf3{},
        });
        return static_cast<u32>(m_actor_looks.size() - 1);
    }

    /* Puts the actors the scripts ordered in the world */
    void place_squads()
    {
        auto& squads = m_container.subsystem_cast<world::Squads>();
        for(auto const& order : std::exchange(squads.orders, {}))
        {
            auto const* post = squads.post_of(order);
            if(!post)
                continue;
            auto const& look  = m_actor_looks[post->look];
            auto const  view  = el::object_view::of(*m_map, *look.unit);
            auto        ref   = m_container.create_entity(unit_recipe);
            u64 const   id    = ref.id();
            auto&       model = *m_container.get<Model>(id);
            model.position      = order.kept ? order.kept->position : post->position;
            model.rotation      = order.kept ? order.kept->rotation : post->rotation;
            model.tick_position = model.position;
            model.tick_rotation = model.rotation;
            model.update_matrix();
            Vecf3 const at                                         = model.position;
            *m_container.get<ObjectPhysics>(id)                    = look.physics;
            *m_container.get<BipedStatus>(id)                      = order.kept ? order.kept->status : look.status;
            m_container.get<AnimationPlayback>(id)->posed_elsewhere = true;
            if(!m_map->span(view.object->change_colors).empty())
                m_scene.change_colors[id] = change_colors_of(*view.object, {});
            if(auto sweeteners = impact_sweeteners(view, m_map->find<el::phys::globals_t>()))
                m_impact_sounds[id] = {.sweeteners = *sweeteners, .mass = look.physics.mass};
            m_scene.units[id] = look.clips;
            clone_draws(actor_look_entity(post->look), id, at);
            attach_lights(view, *look.model, Matf4(1.f), id);
            if(look.gun)
                hold_weapon(id, look.model, *look.gun, at);
            bool const holding = look.gun && !m_held_weapons.empty() && m_held_weapons.back().unit == id;
            squads.join(order, {
                .entity = id,
                .weapon = look.gun ? GameTag<blam::tag_class_t::weap>::of(MapGameEvent::halo3, look.gun->tag_id)
                                   : GameTag<blam::tag_class_t::weap>{},
                .team   = look.team,
                .held   = holding ? m_held_weapons.back().entity : 0,
                .muzzle = holding ? look.muzzle : Vecf3{},
            });
        }
    }

    /* The level's scripts, and what they refer to by number */
    void load_scripts(el::scenario_t const& scnr)
    {
        ScriptLevel level{
            .game    = MapGameEvent::halo3,
            .program = blam::hsc::link(blam::hsc::script_source(*m_map, scnr)),
            .zone    = m_zone_set,
        };
        for(auto const& volume : m_map->span(scnr.trigger_volumes))
            level.volumes.push_back({volume.forward, volume.up, volume.position, volume.extents});
        for(auto const& flag : m_map->span(scnr.cutscene_flags))
            level.flags.push_back({.position = flag.position, .yaw = flag.facing.value().x});
        for(auto const& objective : m_map->span(scnr.ai_objectives))
            level.objectives.push_back(m_map->string(objective.name));
        start_level_scripts(m_container, std::move(level));
    }

    /* Each holdable weapon's geometry under a template entity, unlit, for a
     * dropped one to draw with; the template itself is never drawn */
    void load_spawn_templates(el::scenario_t const& scnr)
    {
        auto const& map = *m_map;
        for(auto const* ref : holdable_weapons(scnr))
            spawn_template(*ref);
        for(auto const& grenade : grenades_of(map))
        {
            spawn_template(grenade.projectile);
            spawn_template(grenade.equipment);
        }
        m_flown.clear();
        cDebug("H3: {} weapons can be dropped", m_templates.size());
    }

    /* A weapon's template entity, built the first time it is asked for; 0 without one */
    u64 spawn_template(el::tag_reference<> const& ref)
    {
        if(auto it = m_templates.find(ref.tag_id.value()); it != m_templates.end())
            return it->second.entity;
        auto const view  = el::object_view::of(*m_map, ref);
        auto const model = view.object ? drawn_model(view) : el::tagged<el::render_model_t>{};
        u64 const  id    = spawn_template_entity + m_templates.size();
        if(!model || append_model(model, Matf4(1.f), nullptr, id) == 0)
            return 0;
        m_templates[ref.tag_id.value()] = {.entity = id, .physics = physics_of(view, 1.f)};
        return id;
    }

    /* A template's draws onto another entity, lit as it is where it stands */
    void clone_draws(u64 from, u64 to, Vecf3 const& at)
    {
        for(auto& mat : m_scene.materials)
            for(size_t i = 0, n = mat.object_draws.size(); i < n; i++)
                if(mat.object_draws[i].entity == from)
                {
                    auto copy   = mat.object_draws[i];
                    copy.entity = to;
                    mat.object_draws.push_back(std::move(copy));
                }
        if(auto const light = m_scene.light_below(at))
            m_scene.spawned_lights[to] = h3::packed(*light);
    }

    /* A marker by its group's name, framed by `nodes` (node_matrices) */
    /* A named marker's node, and its frame on that node */
    std::optional<std::pair<u32, Matf4>> marker_on_node(el::render_model_t const& model, std::string_view name) const
    {
        auto const& map = *m_map;
        for(auto const& group : map.span(model.marker_groups))
            if(map.string(group.name) == name)
                for(auto const& marker : map.span(group.markers))
                    if(marker.node >= 0)
                    {
                        Vecf4 const r = marker.rotation.value();
                        return std::pair{
                            static_cast<u32>(marker.node),
                            glm::translate(Matf4(1.f), marker.translation.value()) * glm::mat4_cast(Quatf(r.w, r.x, r.y, r.z))};
                    }
        return std::nullopt;
    }

    std::optional<Matf4> named_marker(el::render_model_t const& model, std::string_view name, Span<Matf4 const> nodes) const
    {
        auto const& map = *m_map;
        for(auto const& group : map.span(model.marker_groups))
            if(map.string(group.name) == name)
                for(auto const& marker : map.span(group.markers))
                    if(marker.node >= 0 && static_cast<size_t>(marker.node) < nodes.size())
                    {
                        Vecf4 const r = marker.rotation.value();
                        return nodes[static_cast<size_t>(marker.node)] *
                               glm::translate(Matf4(1.f), marker.translation.value()) *
                               glm::mat4_cast(Quatf(r.w, r.x, r.y, r.z));
                    }
        return std::nullopt;
    }

    /* A weapon's primary trigger in its default pose, weapon space */
    Vecf3 muzzle_of(el::tag_reference<> const& weapon) const
    {
        auto const view  = el::object_view::of(*m_map, weapon);
        auto const model = view.object ? drawn_model(view) : el::tagged<el::render_model_t>{};
        if(!model)
            return {};
        auto const nodes = el::node_matrices(*m_map, *model, el::default_pose(*m_map, *model));
        auto const at    = named_marker(*model, "primary_trigger", nodes);
        return at ? Vecf3((*at)[3]) : Vecf3{};
    }

    /* A unit's weapon in its right hand, posed as its idle starts */
    void hold_weapon(u64 unit, el::tagged<el::render_model_t> const& model, el::tag_reference<> const& weapon, Vecf3 const& at)
    {
        u64 const  tmpl  = spawn_template(weapon);
        auto const posed = m_scene.units.find(unit);
        if(!tmpl || posed == m_scene.units.end())
            return;
        auto const& clip  = m_scene.animations[posed->second.idle];
        auto const  nodes = el::node_matrices(*m_map, *model, el::default_pose(*m_map, *model));
        auto const  local = marker_on_node(*model, "right_hand");
        if(!local || local->first >= nodes.size())
            return;
        Matf4 const rest = nodes[local->first] * local->second;
        auto        ref  = m_container.create_entity(held_recipe);
        clone_draws(tmpl, ref.id(), at);
        m_held_weapons.push_back({
            .unit   = unit,
            .entity = ref.id(),
            .hand   = world::pose_node(clip, 0.f, true, local->first) * rest,
            .weapon = weapon.tag_id.value(),
            .node   = local->first,
            .rest   = rest,
        });
    }

    /* Held weapons follow their units' hands as they are posed; a unit that
     * dies lets go of its weapon */
    /* A unit's loop as it is drawn: walking while it moves */
    world::skin_clip_t const& playing(u64 entity, H3Scene::unit_t const& unit) const
    {
        auto const* physics = m_container.get<ObjectPhysics>(entity);
        bool const  walking = unit.move >= 0 && physics && glm::length(physics->walking) > .1f;
        return m_scene.animations[walking ? static_cast<size_t>(unit.move) : unit.idle];
    }

    /* Out of step as the renderer has them */
    static f32 unit_phase(u64 entity)
    {
        return static_cast<f32>(entity % 97) * .37f;
    }

    /* Units' collision takes the pose they are drawn in */
    void pose_units(time_point const& now)
    {
        f32 const seconds = world::pose_seconds(now);
        for(auto const& [entity, unit] : m_scene.units)
        {
            auto* anim    = m_container.get<AnimationPlayback>(entity);
            auto* physics = m_container.get<ObjectPhysics>(entity);
            if(!anim || !physics || !physics->collision || physics->collision->nodes.empty() ||
               physics->collision->nodes[0].bone < 0)
                continue;
            if(auto const* status = m_container.get<BipedStatus>(entity); status && status->dead && unit.death >= 0)
            {
                f32 const since = seconds - m_died.try_emplace(entity, seconds).first->second;
                world::pose_fallen(*anim, m_scene.animations[static_cast<size_t>(unit.death)], since);
                continue;
            }
            m_died.erase(entity);
            world::pose_body(*anim, playing(entity, unit), seconds + unit_phase(entity));
        }
    }

    void carry_weapons(time_point const& now)
    {
        f32 const seconds = world::pose_seconds(now);
        for(auto& held : m_held_weapons)
            if(auto unit = m_scene.units.find(held.unit); unit != m_scene.units.end())
                held.hand = world::pose_node(playing(held.unit, unit->second), seconds + unit_phase(held.unit), true, held.node) * held.rest;
        auto& items = m_container.subsystem_cast<world::GameItems>();
        std::erase_if(m_held_weapons, [&](held_t const& held) {
            auto const* unit   = m_container.get<Model>(held.unit);
            auto const* status = m_container.get<BipedStatus>(held.unit);
            auto*       model  = m_container.get<Model>(held.entity);
            if(!model)
                return true;
            if(!unit || (status && status->dead))
            {
                if(unit)
                    items.drops.push_back({
                        .id = {MapGameEvent::halo3, held.weapon},
                        .at = Vecf3(unit->transform * held.hand * Vecf4(0.f, 0.f, 0.f, 1.f)),
                    });
                u64 const gone = held.entity;
                m_container.remove_entity_if([gone](compo::Entity const& en) { return en.id == gone; });
                return true;
            }
            Matf4 const frame = unit->transform * held.hand;
            model->position   = Vecf3(frame[3]);
            model->rotation   = glm::quat_cast(glm::mat3(frame));
            model->update_matrix();
            return false;
        });
    }

    /* Grenades thrown fly as their projectiles, drawn with their template's
     * geometry; a spent one's draws go with it */
    void spawn_launches()
    {
        std::erase_if(m_flown, [&](u64 entity) {
            if(m_container.get<Model>(entity))
                return false;
            for(auto& mat : m_scene.materials)
                std::erase_if(mat.object_draws, [entity](auto const& draw) { return draw.entity == entity; });
            m_scene.spawned_lights.erase(entity);
            return true;
        });
        auto& items = m_container.subsystem_cast<world::GameItems>();
        std::erase_if(items.launches, [&](world::GameItems::launch_t const& launch) {
            if(launch.projectile.game != MapGameEvent::halo3)
                return false;
            auto ref = m_container.create_entity(flying_recipe);
            world::launch(*m_container.get<Model>(ref.id()), *m_container.get<Projectile>(ref.id()), launch);
            if(auto const it = m_templates.find(launch.projectile.tag); it != m_templates.end())
            {
                clone_draws(it->second.entity, ref.id(), launch.at);
                m_flown.push_back(ref.id());
            }
            return true;
        });
    }

    /* Weapons let go of become weapons lying where they fell, drawn with
     * their template's geometry and lit by the lightmap under them */
    void spawn_drops()
    {
        auto& items = m_container.subsystem_cast<world::GameItems>();
        std::erase_if(items.drops, [&](world::GameItems::drop_t const& drop) {
            if(drop.id.game != MapGameEvent::halo3)
                return false;
            auto const it = m_templates.find(drop.id.tag);
            if(it == m_templates.end())
                return true;
            auto  ref    = m_container.create_entity(object_recipe);
            auto& placed = *m_container.get<Model>(ref.id());
            placed.position      = drop.at;
            placed.rotation      = drop.rotation;
            placed.tick_position = drop.at;
            placed.tick_rotation = placed.rotation;
            placed.update_matrix();
            if(it->second.physics)
            {
                auto physics = *it->second.physics;
                physics.item = true;
                *m_container.get<ObjectPhysics>(ref.id()) = std::move(physics);
            }
            clone_draws(it->second.entity, ref.id(), drop.at);
            items.lay(ref.id(), drop);
            cDebug("H3: item {:#x} laid at {}", drop.id.tag, drop.at);
            return true;
        });
    }

    /* The skies active in this BSP: scenery modelled in world space around
     * the level, so placed at the origin */
    void load_sky(el::scenario_t const& scnr, u32 bsps)
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        u32         drawn = 0;
        for(auto const& sky : scnr.skies.span(magic))
        {
            u16 active = sky.active_bsps;
            if(active && !(active & bsps))
                continue;
            drawn += append_model(drawn_model(sky.object), Matf4(1.f), nullptr);
        }
        cDebug("H3: sky: {} meshes", drawn);
    }

    /* What draws an object in a game; nothing for editor-only ones */
    el::tagged<el::render_model_t> drawn_model(el::object_view const& view) const
    {
        return view.editor_only(*m_map) ? el::tagged<el::render_model_t>{} : view.render_model;
    }

    el::tagged<el::render_model_t> drawn_model(el::tag_reference<> const& object) const
    {
        return drawn_model(el::object_view::of(*m_map, object));
    }

    /* A mesh's triangles, one draw per part, vertices moved by `transform` */
    u32 append_mesh(
        el::resource_view const&              view,
        el::mesh_t const&                     mesh,
        el::compression_t const*              compression,
        Matf4 const&                          transform,
        Span<el::geometry_material_t const>   materials,
        std::vector<Vecf2> const&             lightmap_uvs = {},
        std::vector<el::vertex_light_t> const& vertex_lights = {},
        el::vertex_light_t const*              object_light  = nullptr,
        u64                                    entity        = 0,
        Quatf const&                           light_rotation = Quatf(1.f, 0.f, 0.f, 0.f),
        Span<Matf4 const>                      skin           = {},
        bool                                   gpu_skinned    = false)
    {
        auto magic   = m_map->magic();
        auto buffers = el::mesh_buffers::from(view, mesh);
        m_decoded.clear();
        if(!buffers.decode(compression, m_decoded) || m_decoded.empty() ||
           m_decoded.size() > std::numeric_limits<u16>::max())
            return 0;
        u32  vbase  = static_cast<u32>(m_vertices.size());
        auto normal = glm::mat3(glm::inverseTranspose(transform));
        bool const lit        = lightmap_uvs.size() == m_decoded.size();
        bool const vertex_lit = vertex_lights.size() == m_decoded.size() || object_light;
        /* The first person's meshes are posed again every frame */
        bool const first_person = is_first_person(entity) && m_first_person.model >= 0;
        if(first_person)
            m_first_person.meshes.push_back({
                .mesh  = &mesh,
                .model = static_cast<u32>(m_first_person.model),
                .first = vbase,
                .bind  = m_decoded,
            });
        if(!skin.empty())
            pose_vertices(mesh, skin, m_decoded);
        /* An object's light is shaded per pixel from its row of the table;
         * the first person's follows the camera instead */
        Vecf3 unlit(0.f, 0.f, -1.f);
        if(object_light && !first_person)
        {
            auto const row = h3::packed(*object_light);
            if(m_object_lights.empty() || m_object_lights.back() != row)
                m_object_lights.push_back(row);
            unlit = Vecf3(static_cast<f32>(m_object_lights.size() - 1), 0.f, -2.f);
        }
        for(size_t i = 0; i < m_decoded.size(); i++)
        {
            auto const& v = m_decoded[i];
            Vertex      out{
                     .position = Vecf3(transform * Vecf4(v.position, 1.f)),
                     .texcoord = v.texcoord,
                     .normal   = glm::normalize(normal * v.normal),
                     .lightmap = lit ? Vecf3(lightmap_uvs[i] * m_slot_uv, static_cast<f32>(m_slot)) : unlit,
            };
            /* Skinned on the GPU: a rigid mesh by its node, the rest by their weights */
            if(gpu_skinned)
            {
                bool const rigid = mesh.vertex_type == el::vertex_type_t::rigid ||
                                   mesh.vertex_type == el::vertex_type_t::flat_rigid;
                for(int k = 0; k < 4; k++)
                {
                    out.nodes[k]   = rigid ? (k == 0 ? static_cast<u8>(std::max<i32>(mesh.rigid_node, 0)) : 0) : v.nodes[k];
                    out.weights[k] = rigid ? (k == 0 && mesh.rigid_node >= 0 ? 255 : 0)
                                           : static_cast<u8>(std::clamp(v.weights[k], 0.f, 1.f) * 255.f + .5f);
                }
            }
            if(vertex_lit)
            {
                /* Square root of a quarter: 8 bits reach 4x the white point
                 * and keep shade from rounding to black */
                Vecf3 light = glm::sqrt(glm::clamp(
                                  h3::diffuse_radiance(
                                      object_light ? *object_light : vertex_lights[i],
                                      light_rotation * out.normal) *
                                      0.25f,
                                  Vecf3(0.f),
                                  Vecf3(1.f))) *
                              255.f + .5f;
                out.light[0] = static_cast<u8>(light.x);
                out.light[1] = static_cast<u8>(light.y);
                out.light[2] = static_cast<u8>(light.z);
                out.light[3] = 255;
            }
            m_vertices.push_back(out);
        }
        if(first_person)
            m_first_person.meshes.back().drawn.assign(m_vertices.begin() + vbase, m_vertices.end());

        auto parts = mesh.parts.span(magic);
        u32  emitted = 0;
        /* Lightmapped triangles, for lighting objects placed on them */
        auto keep_lit = [&](std::vector<std::array<u16, 3>> const& triangles) {
            if(!lit)
                return;
            for(auto const& t : triangles)
            {
                BakedLight::Triangle out;
                for(int c = 0; c < 3; c++)
                {
                    out.position[c] = m_vertices[vbase + t[c]].position;
                    out.uv[c]       = lightmap_uvs[t[c]];
                }
                m_scene.baked[m_slot].triangles.add(out, out.position);
            }
        };
        auto emit = [&](i16 material, u32 start, u32 count) {
            m_triangles.clear();
            buffers.triangles(mesh.index_type, start, count, m_triangles);
            if(m_triangles.empty())
                return;
            auto const* method = material >= 0 && static_cast<size_t>(material) < materials.size()
                                     ? &materials[material].render_method
                                     : nullptr;
            auto& mat   = m_scene.materials[material_for(method)];
            auto* draws = &mat.draws;
            if(mat.variant == Variant::water && !entity)
                for(auto const& t : m_triangles)
                    m_water.add({m_vertices[vbase + t[0]].position, m_vertices[vbase + t[1]].position,
                                 m_vertices[vbase + t[2]].position});
            if(entity)
            {
                if(mat.object_draws.empty() || mat.object_draws.back().entity != entity)
                    mat.object_draws.push_back({.entity = entity});
                auto& object = mat.object_draws.back();
                for(size_t v = vbase; v < m_vertices.size(); v++)
                    object.lo = glm::min(object.lo, m_vertices[v].position),
                    object.hi = glm::max(object.hi, m_vertices[v].position);
                draws = &object.draws;
            }
            draws->push_back({
                .elements =
                    {
                        .count         = static_cast<u32>(m_triangles.size() * 3),
                        .offset        = m_indices.size() * sizeof(u16),
                        .vertex_offset = vbase,
                        .type          = semantic::type_t::u16,
                    },
                .instances = {.count = 1, .offset = 0},
            });
            if(!entity)
            {
                Vecf3 lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
                for(auto const& t : m_triangles)
                    for(auto const i : t)
                        lo = glm::min(lo, m_vertices[vbase + i].position),
                        hi = glm::max(hi, m_vertices[vbase + i].position);
                mat.bounds.push_back(Vecf4((lo + hi) * .5f, m_structure ? glm::distance(lo, hi) * .5f : -1.f));
            }
            for(auto const& t : m_triangles)
                m_indices.insert(m_indices.end(), t.begin(), t.end());
            keep_lit(m_triangles);
            emitted++;
        };
        if(parts.empty())
            emit(-1, 0, buffers.index_count());
        for(auto const& part : parts)
            if(part.drawn())
                emit(part.material, part.index_start, part.index_count);
        return emitted;
    }

    /* Decoded vertices moved from the default pose by per-node matrices: a
     * rigid mesh by its node's, skinned vertices by their weighted sum */
    static void pose_vertices(el::mesh_t const& mesh, Span<Matf4 const> skin, std::vector<el::vertex_t>& vertices)
    {
        using el::vertex_type_t;
        auto const type  = mesh.vertex_type;
        bool const rigid = type == vertex_type_t::rigid || type == vertex_type_t::flat_rigid;
        bool const skinned = type == vertex_type_t::skinned || type == vertex_type_t::flat_skinned;
        if(rigid && (mesh.rigid_node < 0 || static_cast<size_t>(mesh.rigid_node) >= skin.size()))
            return;
        for(auto& v : vertices)
        {
            Matf4 m(1.f);
            if(rigid)
                m = skin[static_cast<size_t>(mesh.rigid_node)];
            else if(skinned)
            {
                m = Matf4(0.f);
                for(int k = 0; k < 4; k++)
                    if(v.weights[k] > 0.f && v.nodes[k] < skin.size())
                        m += skin[v.nodes[k]] * v.weights[k];
            } else
                continue;
            v.position = Vecf3(m * Vecf4(v.position, 1.f));
            v.normal   = glm::normalize(glm::mat3(m) * v.normal);
        }
    }

    /* Material slot for a render method, built on first use */
    size_t material_for(el::tag_reference<> const* method_ref)
    {
        auto const& map  = *m_map;
        auto const  view = method_ref ? el::render_method_view::of(map, *method_ref)
                                      : el::render_method_view{};
        if(!view)
            return 0;
        el::datum_index const key = method_ref->tag_id;
        if(auto it = m_material_index.find(key); it != m_material_index.end())
            return it->second;

        auto const* tag = view.method.tag;
        Material    mat{.name = std::string(map.name_of(*tag))};
        m_pending_environment_map = nullptr;
        struct Slot
        {
            Texture texture;
            Vecf2   scale;
            f32     curve;
        };
        std::unordered_map<std::string, Slot>  slots;
        std::unordered_map<std::string, Vecf4> constants;
        std::unordered_map<std::string, TextureTag> texture_tags;
        for(auto const& [name, value] : view.named_constants())
        {
            if(name == "albedo_color")
                mat.tint = value;
            constants.emplace(std::string(name), value.value());
        }
        /* Every named texture slot, with its uv scale from the float
         * constant its transform names */
        for(auto const& [name, texture] : view.named_textures())
        {
            auto const bitmap = map.get<el::bitmap_t>(texture.bitmap);
            if(!bitmap)
                continue;
            if(name == "environment_map")
                m_pending_environment_map = bitmap.tag;
            Vecf4 const transform = view.transform_of(texture);
            texture_tags.emplace(std::string(name), TextureTag{bitmap.tag, transform});
            if(auto tex = texture_for(*bitmap.tag))
                slots.emplace(std::string(name), Slot{*tex, Vecf2(transform), curve_of(*bitmap.tag)});
        }
        auto options = option_flags(view, mat);
        auto option  = [&](std::string const& category) -> std::string_view {
            auto it = options.find(category);
            return it == options.end() ? std::string_view() : std::string_view(it->second);
        };
        auto slot = [&](std::string const& name) -> Slot const* {
            auto it = slots.find(name);
            return it == slots.end() ? nullptr : &it->second;
        };

        if(map.is(*tag, blam::tag_class_t::rmw_))
        {
            load_water(mat, constants, texture_tags, option("foam"));
        } else if(map.is(*tag, blam::tag_class_t::rmtr))
        {
            /* Terrain: up to four layers weighted by the blend map */
            mat.variant = Variant::terrain;
            if(auto const* blend = slot("blend_map"))
            {
                mat.blend       = blend->texture;
                mat.blend_scale = blend->scale;
            }
            bool any = false;
            for(u32 k = 0; k < mat.layers.size(); k++)
            {
                auto& layer    = mat.layers[k];
                auto  material = option(fmt::format("material_{}", k));
                auto const* base   = slot(fmt::format("base_map_m_{}", k));
                auto const* detail = slot(fmt::format("detail_map_m_{}", k));
                layer.enabled = base && material != "off" && !material.empty();
                if(!layer.enabled)
                    continue;
                any              = true;
                layer.base       = base->texture;
                layer.base_curve = base->curve;
                layer.scale      = Vecf4(base->scale, 1.f, 1.f);
                /* "four_material_shaders_disable_detail_bump" drops the detail
                 * bump only; the detail albedo always applies */
                layer.detailed = detail != nullptr;
                if(detail)
                {
                    layer.detail       = detail->texture;
                    layer.detail_curve = detail->curve;
                    layer.scale        = Vecf4(base->scale, detail->scale);
                }
            }
            /* Without a blend map only the first layer shows */
            mat.visible = any && (mat.blend.sampler || mat.layers[0].enabled);
        } else
        {
            if(auto const* base = slot("base_map"))
            {
                mat.diffuse  = base->texture;
                mat.uv_scale = base->scale;
                mat.curves.x = base->curve;
            }
            auto const* detail  = slot("detail_map");
            auto const* detail2 = slot("detail_map2");
            auto        albedo  = option("albedo");
            if(detail)
            {
                mat.detail       = detail->texture;
                mat.detail_scale = detail->scale;
                mat.curves.y     = detail->curve;
                mat.variant      = Variant::detail;
            }
            mat.black_point = albedo == "two_detail_black_point";
            auto const* detail3 = slot(albedo == "two_detail_overlay" ? "detail_map_overlay" : "detail_map3");
            auto const* base    = slot("base_map");
            if(detail && detail2 && detail3 && base && base->scale.x != 0.f && base->scale.y != 0.f &&
               (albedo == "two_detail_overlay" || albedo == "three_detail_blend"))
            {
                mat.detail        = detail->texture;
                mat.detail_scale  = detail->scale;
                mat.curves.y      = detail->curve;
                mat.detail2       = detail2->texture;
                mat.detail2_scale = detail2->scale;
                mat.curves.z      = detail2->curve;
                mat.detail3       = detail3->texture;
                mat.detail3_ratio = detail3->scale / base->scale;
                mat.detail3_curve = detail3->curve;
                mat.variant = albedo == "two_detail_overlay" ? Variant::detail_overlay
                                                             : Variant::three_detail;
            } else if(detail && detail2 &&
               (albedo == "two_detail" || albedo == "detail_blend" || mat.black_point))
            {
                mat.detail2       = detail2->texture;
                mat.detail2_scale = detail2->scale;
                mat.curves.z      = detail2->curve;
                mat.variant = albedo == "detail_blend" ? Variant::detail_blend : Variant::two_detail;
            }
            if(auto const* mask = slot("change_color_map");
               mask && detail && albedo == "two_change_color")
            {
                mat.change_color  = true;
                mat.detail2       = mask->texture;
                mat.detail2_scale = mask->scale;
            }
            if(albedo == "constant_color")
                mat.variant = Variant::base;
            load_specular(mat, option("material_model"), option("specular_mask"), constants);
            /* Halograms hardcode material_model none */
            if(map.is(*tag, blam::tag_class_t::rmhg))
                mat.model = MaterialModel::none;
            load_environment(mat, option("environment_mapping"), constants);
            load_self_illum(mat, option("self_illumination"), slot("self_illum_map"),
                            slot("self_illum_detail_map"), constants);
            if(auto const* test = slot("alpha_test_map"); test && mat.alpha_test)
            {
                mat.alpha_test_map   = test->texture;
                mat.alpha_test_ratio = mat.uv_scale.x != 0.f && mat.uv_scale.y != 0.f
                                           ? test->scale / mat.uv_scale
                                           : test->scale;
            }
            if(auto const* mask = slot("specular_mask_texture"))
                mat.specular_mask_map = mask->texture;
            if(auto const* material_map = slot("material_texture"))
                mat.material_map = material_map->texture;
            auto bump = option("bump_mapping");
            if(auto const* map = slot("bump_map"); map && (bump == "standard" || bump == "detail"))
            {
                mat.bump       = map->texture;
                mat.bump_scale = map->scale;
                mat.bump_mode  = 1;
                auto const* detail_bump = slot("bump_detail_map");
                if(detail_bump && bump == "detail" && map->scale.x != 0.f && map->scale.y != 0.f)
                {
                    mat.bump_detail       = detail_bump->texture;
                    mat.bump_detail_ratio = detail_bump->scale / map->scale;
                    mat.bump_mode         = 2;
                }
            }
            /* Helpers like z_invis_lightquad carry only an alpha test map */
            mat.visible = mat.diffuse.sampler || mat.constant_color;
        }
        /* H3_HIDE=<name part> leaves matching materials out, for finding
         * which one draws what */
        if(auto hide = platform::env::var("H3_HIDE");
           hide.has_value() && !hide->empty() && mat.name.find(hide.value()) != std::string::npos)
            mat.visible = false;
        m_scene.materials.push_back(std::move(mat));
        size_t idx = m_scene.materials.size() - 1;
        m_material_index.emplace(key, idx);
        return idx;
    }

    /* A texture parameter's bitmap and its uv scale (xy) and offset (zw) */
    struct TextureTag
    {
        el::tag_t const* bitmap;
        Vecf4            xform;
    };

    /* shader_water: colour, static reflection cube, wave slopes, foam */
    void load_water(
        Material&                                          mat,
        std::unordered_map<std::string, Vecf4> const&      constants,
        std::unordered_map<std::string, TextureTag> const& textures,
        std::string_view                                   foam)
    {
        auto scalar = [&](char const* name, f32 fallback) {
            auto it = constants.find(name);
            return it == constants.end() ? fallback : it->second.x;
        };
        auto tag = [&](char const* name) -> TextureTag const* {
            auto it = textures.find(name);
            return it == textures.end() ? nullptr : &it->second;
        };
        auto& w     = mat.water;
        mat.variant = Variant::water;
        mat.visible = true;
        if(auto const* t = tag("watercolor_texture"))
            if(auto tex = texture_for(*t->bitmap))
                w.color = *tex, w.curves.x = curve_of(*t->bitmap);
        if(auto const* t = tag("environment_map"))
            if(auto cube = cube_texture_for(*t->bitmap))
                w.reflection = *cube, w.misc.w = 1.f, w.curves.y = cube->curve;
        if(auto const* t = tag("wave_slope_array"))
        {
            w.slope_xform = t->xform;
            if(auto const* bitmap = m_map->tag_data<el::bitmap_t>(*t->bitmap))
                if(auto volume = upload_wave_volume(*bitmap))
                    w.slopes = volume->texture, w.slopes_sampler = volume->sampler,
                    w.misc.z = static_cast<f32>(volume->depth);
        }
        if(auto const* t = tag("wave_displacement_array"))
        {
            w.shape_xform = t->xform;
            if(auto const* bitmap = m_map->tag_data<el::bitmap_t>(*t->bitmap))
                if(auto volume = upload_wave_volume(*bitmap))
                    w.displacement = volume->texture, w.displacement_sampler = volume->sampler,
                    w.foam_params.w = static_cast<f32>(volume->depth);
        }
        if(auto const* t = tag("foam_texture"))
        {
            w.foam_xform = t->xform;
            if(auto tex = texture_for(*t->bitmap))
                w.foam = *tex;
        }
        if(auto const* t = tag("foam_texture_detail"))
        {
            w.foam_detail_xform = t->xform;
            if(auto tex = texture_for(*t->bitmap))
                w.foam_detail = *tex;
        }
        if(auto const* t = tag("global_shape_texture"))
            if(auto tex = texture_for(*t->bitmap))
                w.shape = *tex;
        w.foam_params.x = scalar("foam_height", 0.5f);
        w.foam_params.y = scalar("foam_pow", 2.f);
        w.foam_params.z = foam == "auto" ? 1.f : foam == "paint" ? 2.f : foam == "both" ? 3.f : 0.f;
        w.displacement_range = {scalar("displacement_range_x", 0.3f), scalar("displacement_range_y", 0.2f),
                                scalar("displacement_range_z", 0.3f), 0.f};
        w.slope   = {scalar("slope_range_x", 0.5f), scalar("slope_range_y", 0.4f),
                     scalar("detail_slope_scale_x", 10.f), scalar("detail_slope_scale_y", 3.f)};
        w.heights = {scalar("wave_height", 0.5f), scalar("wave_height_aux", 0.6f),
                     scalar("detail_slope_steepness", 0.5f), scalar("minimal_wave_disturbance", 1.f)};
        w.shading = {scalar("watercolor_coefficient", 1.f), scalar("reflection_coefficient", 1.f),
                     scalar("fresnel_coefficient", 0.1f), scalar("water_murkiness", 3.f)};
        w.refraction = {scalar("refraction_texcoord_shift", 0.12f),
                        scalar("refraction_extinct_distance", 1000.f),
                        scalar("refraction_depth_dominant_ratio", 0.95f),
                        scalar("bankalpha_infuence_depth", 0.22f)};
        w.misc.x = scalar("sunspot_cut", 0.01f);
        w.misc.y = scalar("shadow_intensity_mark", 0.5f);
        if(auto it = constants.find("water_diffuse"); it != constants.end())
            w.diffuse = it->second;
    }

    /* A wave volume (wave_slope_array V8U8, wave_displacement_array
     * A8R8G8B8): its slices, one per step of the wave loop, as an array */
    struct WaveVolume
    {
        std::shared_ptr<gfx::compat::texture_2da_t> texture;
        std::shared_ptr<gfx::sampler_t>             sampler;
        u32                                         depth{0};
    };

    std::optional<WaveVolume> upload_wave_volume(el::bitmap_t const& bitmap)
    {
        using el::bitmap_format_t;
        auto magic    = m_map->magic();
        auto images   = bitmap.images.span(magic);
        auto hardware = bitmap.hardware_textures.span(magic);
        if(images.empty() || hardware.empty())
            return std::nullopt;
        auto const& image  = images[0];
        auto const  format = image.format.value();
        if(format != bitmap_format_t::v8u8 && format != bitmap_format_t::a8r8g8b8)
            return std::nullopt;
        auto view = m_loader->load(hardware[0].resource);
        if(!view.has_value())
            return std::nullopt;
        u32  width  = static_cast<u32>(image.width.value());
        u32  height = static_cast<u32>(image.height.value());
        u32  depth  = std::max<u32>(image.depth, 1);
        u32  stride = el::slice_stride(format, width, height);
        auto stored = el::top_level(view.value(), image);
        bool const slopes = format == bitmap_format_t::v8u8;
        auto tex = std::make_shared<gfx::compat::texture_2da_t>(
            m_api,
            slopes ? blam::bitm::to_pixdesc(blam::bitm::format_t::V8U8)
                   : typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA8),
            1);
        tex->alloc(size_3d<u32>{width, height, depth});
        for(u32 z = 0; z < depth; z++)
        {
            std::vector<u8> pixels;
            if(size_t(z) * stride >= stored.size() ||
               !el::linearize(stored.subspan(size_t(z) * stride), format, width, height, image.xbox_flags, pixels))
                return std::nullopt;
            if(slopes)
                for(auto& b : pixels)
                    b = static_cast<u8>(b + 0x80);
            else
                /* Little-endian A8R8G8B8 is B,G,R,A */
                for(size_t i = 0; i + 3 < pixels.size(); i += 4)
                    std::swap(pixels[i], pixels[i + 2]);
            tex->upload(std::move(pixels), Veci3{0, 0, static_cast<i32>(z)},
                        size_3d<i32>{static_cast<i32>(width), static_cast<i32>(height), 1});
        }
        auto sampler = tex->sampler();
        sampler->alloc();
        sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        return WaveVolume{tex, sampler, depth};
    }

    /* Environment mapping: the BSP's cubemaps (dynamic) or the shader's own
     * cube (per_pixel), tinted */
    void load_environment(
        Material&                                     mat,
        std::string_view                              option,
        std::unordered_map<std::string, Vecf4> const& constants)
    {
        auto value = [&](char const* name, Vecf4 fallback) {
            auto it = constants.find(name);
            return it == constants.end() ? fallback : it->second;
        };
        mat.env_tint = Vecf4(
            Vecf3(value("env_tint_color", Vecf4(1.f))),
            value("environment_map_specular_contribution", Vecf4(0.f)).x);
        if(option == "dynamic")
            mat.env_mode = 1;
        else if(option == "per_pixel" && m_pending_environment_map)
        {
            if(auto cube = cube_texture_for(*m_pending_environment_map))
            {
                mat.environment_map = *cube;
                mat.env_mode        = 2;
            }
        }
    }

    /* A cube bitmap's first image, uploaded once per tag */
    std::optional<CubeTexture> cube_texture_for(el::tag_t const& bitmap_tag)
    {
        auto key = m_map->id_of(bitmap_tag);
        if(auto it = m_cube_textures.find(key); it != m_cube_textures.end())
            return it->second;
        auto const* bitmap = m_map->tag_data<el::bitmap_t>(bitmap_tag);
        auto out = bitmap ? upload_cube(*bitmap, 0) : std::nullopt;
        m_cube_textures.emplace(key, out);
        return out;
    }

    /* One cube image of a bitmap: six faces stored like array slices, in
     * its own resource or interleaved with another image */
    std::optional<CubeTexture> upload_cube(el::bitmap_t const& bitmap, size_t index)
    {
        auto magic  = m_map->magic();
        auto images = bitmap.images.span(magic);
        if(index >= images.size())
            return std::nullopt;
        auto const& image = images[index];
        auto        h1    = h1_format(image.format.value());
        if(image.type.value() != el::bitmap_type_t::cube_map || !h1 ||
           (*h1 != blam::bitm::format_t::BC1 && *h1 != blam::bitm::format_t::BC2 &&
            *h1 != blam::bitm::format_t::BC3 && *h1 != blam::bitm::format_t::ARGB8))
            return std::nullopt;
        auto hardware = bitmap.hardware_textures.span(magic);
        auto interleaved = bitmap.interleaved_textures.span(magic);
        bool const in_pair = hardware.empty() && image.interleaved_interop >= 0 &&
                             static_cast<size_t>(image.interleaved_interop) < interleaved.size();
        if(!in_pair && index >= hardware.size())
            return std::nullopt;
        auto view = m_loader->load(
            in_pair ? interleaved[static_cast<size_t>(image.interleaved_interop)].resource
                    : hardware[index].resource);
        if(!view.has_value())
            return std::nullopt;
        u32 const width  = static_cast<u32>(image.width.value());
        u32 const height = static_cast<u32>(image.height.value());
        /* A face of a level; an interleaved pair keeps only its top level */
        auto face_of = [&](u32 level, u32 f, std::vector<u8>& pixels) {
            if(!in_pair)
                return el::linearize_cube_level(view.value(), image, level, f, pixels);
            auto const stored = el::top_level_interleaved(view.value(), image);
            u32 const  stride = el::slice_stride(image.format.value(), width, height);
            return size_t(f) * stride < stored.size() &&
                   el::linearize(
                       stored.subspan(size_t(f) * stride), image.format.value(), width, height, image.xbox_flags, pixels);
        };
        u32 const levels = in_pair ? 1 : el::level_count(view.value(), image);
        std::vector<std::array<std::vector<u8>, 6>> mips;
        for(u32 l = 0; l < levels; l++)
        {
            std::array<std::vector<u8>, 6> faces;
            bool                           ok = true;
            for(u32 f = 0; f < 6 && ok; f++)
                ok = face_of(l, f, faces[f]);
            if(!ok)
                break;
            /* Little-endian A8R8G8B8 is B,G,R,A */
            if(*h1 == blam::bitm::format_t::ARGB8)
                for(auto& face : faces)
                    for(size_t i = 0; i + 3 < face.size(); i += 4)
                        std::swap(face[i], face[i + 2]);
            mips.push_back(std::move(faces));
        }
        if(mips.empty())
            return std::nullopt;
        auto tex = m_api->alloc_texture(
            gfx::textures::cube, blam::bitm::to_pixdesc(*h1), static_cast<u32>(mips.size()));
        tex->alloc(size_3d<u32>{width, height, 1});
        for(u32 l = 0; l < mips.size(); l++)
        {
            std::array<semantic::Span<const u8>, 6> spans;
            for(u32 f = 0; f < 6; f++)
                spans[f] = semantic::Span<const u8>(mips[l][f].data(), mips[l][f].size());
            tex->upload(
                spans,
                Veci2{0, 0},
                Veci2{static_cast<i32>(std::max(width >> l, 1u)), static_cast<i32>(std::max(height >> l, 1u))},
                static_cast<i32>(l));
        }
        CubeTexture out{.texture = tex, .sampler = tex->sampler(), .curve = curve_of(image.curve)};
        out.sampler->alloc();
        out.sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear, typing::Filtering::Linear);
        return out;
    }

    /* The BSP's cubemaps and the points they were captured at */
    void load_cubemaps(el::scenario_t const& scnr, i16 bsp_index)
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        auto bsps = scnr.bsps.span(magic);
        if(static_cast<size_t>(bsp_index) >= bsps.size())
            return;
        auto const& entry  = bsps[static_cast<size_t>(bsp_index)];
        auto const  bitmap = map.get<el::bitmap_t>(entry.cubemaps);
        auto const  bsp    = map.get<el::structure_bsp_t>(entry.bsp);
        if(!bitmap || !bsp)
            return;
        auto images = bitmap->images.span(magic);
        std::vector<i32> uploaded(images.size(), -1);
        for(auto const& cluster : bsp->clusters.span(magic))
            for(auto const& point : cluster.cubemaps.span(magic))
            {
                i16 index = point.bitmap_index;
                if(index < 0 || static_cast<size_t>(index) >= images.size())
                    continue;
                if(uploaded[static_cast<size_t>(index)] < 0)
                {
                    auto cube = upload_cube(*bitmap, static_cast<size_t>(index));
                    if(!cube)
                        continue;
                    uploaded[static_cast<size_t>(index)] = static_cast<i32>(m_scene.cubemaps.size());
                    m_scene.cubemaps.push_back(*cube);
                }
                m_scene.cubemap_probes.push_back(
                    {point.position.value(), static_cast<u32>(uploaded[static_cast<size_t>(index)])});
            }
        cDebug(
            "H3: {} cubemaps at {} points", m_scene.cubemaps.size(), m_scene.cubemap_probes.size());
    }

    /* Self-illumination: simple, with a detail map, or three tinted
     * channels; other options with a map fall back to simple */
    template<typename Slot>
    static void load_self_illum(
        Material&                                     mat,
        std::string_view                              option,
        Slot const*                                   map,
        Slot const*                                   detail,
        std::unordered_map<std::string, Vecf4> const& constants)
    {
        if(!map || option.empty() || option == "off")
            return;
        auto value = [&](char const* name, Vecf4 fallback) {
            auto it = constants.find(name);
            return it == constants.end() ? fallback : it->second;
        };
        mat.illum       = map->texture;
        mat.illum_scale = map->scale;
        mat.illum_curve = map->curve;
        mat.self_illum  = 1;
        mat.illum_color = Vecf4(
            Vecf3(value("self_illum_color", Vecf4(1.f))), value("self_illum_intensity", Vecf4(1.f)).x);
        if(option == "illum_detail" && detail && map->scale.x != 0.f && map->scale.y != 0.f)
        {
            mat.self_illum         = 2;
            mat.illum_detail       = detail->texture;
            mat.illum_detail_ratio = detail->scale / map->scale;
        } else if(option.starts_with("multilayer"))
        {
            mat.self_illum   = 4;
            mat.illum_layers = Vecf4(
                value("layer_depth", Vecf4(0.f)).x,
                value("layer_contrast", Vecf4(1.f)).x,
                std::max(value("layers_of_4", Vecf4(1.f)).x, 1.f) * 4.f,
                value("depth_darken", Vecf4(1.f)).x);
            mat.illum_layer_xform =
                Vecf4(map->scale, value("texcoord_aspect_ratio", Vecf4(1.f)).x, 0.f);
        } else if(option == "3_channel_self_illum")
        {
            mat.self_illum     = 3;
            mat.illum_channels = {
                value("channel_a", Vecf4(1.f)),
                value("channel_b", Vecf4(1.f)),
                value("channel_c", Vecf4(1.f))};
        }
    }

    /* Material model parameters from the compiled float constants */
    static void load_specular(
        Material&                                     mat,
        std::string_view                              model,
        std::string_view                              mask,
        std::unordered_map<std::string, Vecf4> const& constants)
    {
        auto value = [&](char const* name, Vecf4 fallback) {
            auto it = constants.find(name);
            return it == constants.end() ? fallback : it->second;
        };
        auto scalar = [&](char const* name, f32 fallback) {
            return value(name, Vecf4(fallback)).x;
        };
        auto& s = mat.specular;
        s.coefficients = {
            scalar("specular_coefficient", 0.f),
            scalar("diffuse_coefficient", 1.f),
            scalar("analytical_specular_contribution", 0.5f),
            scalar("area_specular_contribution", 0.5f)};
        if(model == "two_lobe_phong")
        {
            mat.model = MaterialModel::two_lobe_phong;
            s.lobe    = {
                scalar("normal_specular_power", 10.f),
                scalar("glancing_specular_power", 10.f),
                scalar("fresnel_curve_steepness", 5.f),
                scalar("albedo_specular_tint_blend", 0.f)};
            s.tint0 = value("normal_specular_tint", Vecf4(1.f));
            s.tint1 = value("glancing_specular_tint", Vecf4(1.f));
        } else if(model == "cook_torrance")
        {
            mat.model = MaterialModel::cook_torrance;
            s.lobe    = {
                scalar("roughness", 0.1f),
                scalar("albedo_blend", 0.f),
                scalar("use_material_texture", 0.f),
                0.f};
            s.tint0 = value("fresnel_color", Vecf4(0.5f));
            s.tint1 = value("specular_tint", Vecf4(1.f));
        }
        if(mask == "specular_mask_from_diffuse")
            mat.specular_mask = 1;
        else if(mask == "specular_mask_from_texture" || mask == "specular_mask_from_color_texture")
            mat.specular_mask = 2;
    }

    /* The scenario's first atmosphere as compute_scattering's constants;
     * clusters naming none (the multiplayer maps) get it too */
    void load_atmosphere()
    {
        auto const& map = *m_map;
        m_scene.atmosphere = {Vecf4(0.f), Vecf4(0.f, 0.f, 0.f, -1.f)};
        auto const sky      = map.find<el::sky_atmosphere_t>();
        auto       settings = sky ? map.span(sky->settings) : Span<el::atmosphere_setting_t const>();
        if(settings.empty() ||
           !enum_helpers::feval(settings[0].flags.value(), el::atmosphere_flags_t::enable_atmosphere))
            return;
        auto const& s       = settings[0];
        f32 const   pitch   = glm::radians(s.sun_pitch.value());
        f32 const   heading = glm::radians(s.sun_heading.value());
        Vecf3 const sun_dir{
            std::cos(pitch) * std::cos(heading), std::cos(pitch) * std::sin(heading), std::sin(pitch)};
        /* The real sun lives elsewhere; its stand-in is the override */
        Vecf3 const sun = s.sun_color.value() * s.sun_intensity.value();
        Vecf3 const tr  = s.beta_m.value(), tm = s.beta_p.value();
        f32 const   g   = s.sun_phase_function, log2e = 1.4426950f;
        m_scene.atmosphere = {
            Vecf4(sun_dir, s.distance_bias),
            Vecf4(sun / glm::max(tr + tm, Vecf3(1e-9f)), s.max_fog_thickness),
            Vecf4(tr * log2e, 1.f + g * g),
            Vecf4(tm * log2e, s.sea_level),
            Vecf4(s.beta_m_theta_prefix.value(), s.mie_height_scale),
            Vecf4(s.beta_p_theta_prefix.value() * (1.f - g * g), s.rayleigh_height_scale),
            Vecf4(2.f * g, 0.f, 0.f, 0.f),
        };
        cDebug("H3: atmosphere {}", map.string(s.name));
    }

    /* Linear exposure for the camera FX of the cluster holding `eye`: the
     * middle of its auto exposure range, standing in for auto exposure */
    f32 exposure_at(el::scenario_t const& scnr, i16 bsp_index, Vecf3 const& eye)
    {
        auto const& map   = *m_map;
        auto        magic = map.magic();
        auto const bsp       = el::structure_bsp(map, scnr, bsp_index);
        int        camera_fx = -1;
        if(bsp)
            if(auto resources = m_loader->load(bsp->tag_resources); resources.has_value())
                if(auto const* cluster = el::cluster_at(map, *bsp, resources.value(), eye))
                    camera_fx = cluster->camera_fx;
        auto palette = scnr.camera_fx.span(magic);
        if(camera_fx < 0 || static_cast<size_t>(camera_fx) >= palette.size())
            camera_fx = palette.empty() ? -1 : 0;
        el::bounds_f range{};
        bool         found         = false;
        bool         forced_target = false;
        f32          target        = -4.5f;
        auto         settings      = map.get<el::camera_fx_settings_t>(scnr.camera_effects);
        m_scene.auto_exposure      = {};
        if(camera_fx >= 0)
        {
            auto const& entry = palette[static_cast<size_t>(camera_fx)];
            if(auto const own = map.get<el::camera_fx_settings_t>(entry.settings))
                settings = own;
            m_scene.bloom = bloom_of(settings ? settings.data : nullptr, &entry);
            if(enum_helpers::feval(entry.flags, el::camera_fx_flags_t::force_exposure))
                return std::exp2(entry.forced_exposure.value());
            if(enum_helpers::feval(entry.flags, el::camera_fx_flags_t::force_auto_exposure))
                /* Linear here, unlike the camera FX setting's stops */
                target = std::log2(std::max<f32>(entry.forced_auto_exposure_brightness, 1e-6f)),
                forced_target = true;
            if(enum_helpers::feval(entry.flags, el::camera_fx_flags_t::override_exposure_bounds))
                range = entry.exposure_range, found = true;
        } else
            m_scene.bloom = bloom_of(settings ? settings.data : nullptr, nullptr);
        if(settings && !found)
            range = settings->exposure_range, found = true;
        if(settings && !forced_target)
            target = settings->auto_exposure_brightness;
        if(!found)
            return 1.f;
        m_scene.auto_exposure = {
            .enabled = true, .target = target, .min = range.min, .max = range.max};
        auto light = m_scene.light_below(eye);
        f32  stops = light ? m_scene.auto_exposure.stops_for(glm::dot(
                                 h3::diffuse_radiance(*light, Vecf3(0.f, 0.f, 1.f)),
                                 Vecf3(0.2126f, 0.7152f, 0.0722f)))
                           : (range.min.value() + range.max.value()) * 0.5f;
        cDebug(
            "H3: camera fx {}, target {} stops, range [{}, {}], {} stops at the camera",
            camera_fx,
            target,
            range.min.value(),
            range.max.value(),
            stops);
        return std::exp2(stops);
    }

    /* An object's starting primary and secondary change colours for a model
     * variant, else its default; white where it has none */
    std::array<Vecf3, 2> change_colors_of(el::object_t const& object, el::string_id variant) const
    {
        auto const&          map    = *m_map;
        auto const           wanted = map.string(variant);
        std::array<Vecf3, 2> out{Vecf3(1.f), Vecf3(1.f)};
        auto                 colors = map.span(object.change_colors);
        for(size_t c = 0; c < std::min<size_t>(colors.size(), out.size()); c++)
        {
            el::change_color_permutation_t const* pick = nullptr;
            int                                   rank = -1;
            for(auto const& p : map.span(colors[c].initial_permutations))
            {
                auto const name = map.string(p.variant);
                int const  r    = name == wanted ? 2 : name == "default" || name.empty() ? 1 : 0;
                if(r > rank)
                    pick = &p, rank = r;
            }
            if(pick)
                out[c] = (Vecf3(pick->lower_bound) + Vecf3(pick->upper_bound)) * .5f;
        }
        return out;
    }

    /* Bloom of camera FX settings, values marked default from globals\default's */
    h3::Bloom bloom_of(el::camera_fx_settings_t const* settings, el::camera_fx_palette_t const* entry) const
    {
        auto const fallback = m_map->find<el::camera_fx_settings_t>("globals\\default");
        auto       pick     = [&](auto member) {
            if(settings && !(settings->*member).use_default())
                return (settings->*member).value.value();
            if(fallback)
                return (fallback.data->*member).value.value();
            return decltype((settings->*member).value.value()){};
        };
        h3::Bloom out{
            .point     = pick(&el::camera_fx_settings_t::bloom_point),
            .inherent  = pick(&el::camera_fx_settings_t::inherent_bloom),
            .intensity = pick(&el::camera_fx_settings_t::bloom_intensity),
            .colors    = {
                pick(&el::camera_fx_settings_t::bloom_large_color),
                pick(&el::camera_fx_settings_t::bloom_medium_color),
                pick(&el::camera_fx_settings_t::bloom_small_color)},
        };
        if(entry && enum_helpers::feval(entry->flags, el::camera_fx_flags_t::override_inherent_bloom))
            out.inherent = entry->inherent_bloom;
        if(entry && enum_helpers::feval(entry->flags, el::camera_fx_flags_t::override_bloom_intensity))
            out.intensity = entry->bloom_intensity;
        cDebug("H3: bloom point {}, inherent {}, intensity {}", out.point, out.inherent, out.intensity);
        return out;
    }

    /* A lightmap's size: its lightprobe texture's */
    Vecui2 lightprobe_extent(el::lightmap_bsp_t const& lit) const
    {
        auto const bitmap = m_map->get<el::bitmap_t>(lit.lightprobe_texture);
        auto       images = bitmap ? m_map->span(bitmap->images) : Span<el::bitmap_image_t const>();
        return images.empty() ? Vecui2(0)
                              : Vecui2(static_cast<u32>(images[0].width.value()), static_cast<u32>(images[0].height.value()));
    }

    /* A BSP's lightprobe texture and dominant light intensity, both arrays of
     * DXT5 slice pairs: ten layers for its slot of the lightprobe array, and
     * kept on the CPU for lighting objects from the lightmap under them */
    bool load_lightprobes(el::lightmap_bsp_t const& lit, u32 slot)
    {
        auto const& map = *m_map;
        if(m_scene.baked.size() <= slot)
            m_scene.baked.resize(slot + 1);
        if(m_probe_layers.size() <= slot)
            m_probe_layers.resize(slot + 1), m_probe_sizes.resize(slot + 1);
        std::vector<std::vector<u8>> layers;
        u32 width = 0, height = 0;
        for(auto const* ref : {&lit.lightprobe_texture, &lit.intensity_texture})
        {
            auto const bitmap   = map.get<el::bitmap_t>(*ref);
            auto       images   = bitmap ? map.span(bitmap->images) : Span<el::bitmap_image_t const>();
            auto       hardware = bitmap ? map.span(bitmap->hardware_textures)
                                         : Span<el::hardware_texture_t const>();
            if(images.empty() || hardware.empty() ||
               images[0].format.value() != el::bitmap_format_t::dxt5)
                return false;
            auto const& image = images[0];
            u32 w = static_cast<u32>(image.width.value());
            u32 h = static_cast<u32>(image.height.value());
            if((width && w != width) || (height && h != height))
                return false;
            width = w, height = h;
            auto view = m_loader->load(hardware[0].resource);
            if(!view.has_value())
                return false;
            auto stored = el::top_level(view.value(), image);
            u32  stride = el::slice_stride(image.format.value(), w, h);
            for(u32 z = 0; z < image.depth; z++)
            {
                if(size_t(z) * stride >= stored.size())
                    return false;
                layers.emplace_back();
                if(!el::linearize(
                       stored.subspan(size_t(z) * stride), image.format.value(), w, h, image.xbox_flags, layers.back()))
                    return false;
            }
        }
        if(layers.size() != 10 || !m_probe_extent.x || !m_probe_extent.y)
        {
            cWarning("H3: lightprobe textures have {} slices, expected 10", layers.size());
            return false;
        }
        auto&       baked = m_scene.baked[slot];
        auto const& c     = lit.compression;
        baked.layers          = layers;
        baked.size            = {width, height};
        baked.scale           = {c[0].value().x, c[2].value().x, c[4].value().x, c[6].value().x};
        baked.intensity_scale = c[8].value().x;
        m_scene.lightprobe_scales[slot]            = baked.scale;
        m_scene.intensity_scales[slot / 4][slot % 4] = baked.intensity_scale;
        m_probe_layers[slot] = std::move(layers);
        m_probe_sizes[slot]  = {width, height};
        /* Its texcoords reach only its corner of the array */
        m_slot_uv = Vecf2(Vecui2(width, height)) / Vecf2(m_probe_extent);
        return true;
    }

    /* The loaded BSPs' lightprobes as one array, ten layers a slot */
    void upload_lightprobes()
    {
        if(m_probe_layers.empty() || !m_probe_extent.x || !m_probe_extent.y)
            return;
        auto tex = std::make_shared<gfx::compat::texture_2da_t>(
            m_api, blam::bitm::to_pixdesc(blam::bitm::format_t::BC3), 1);
        tex->alloc(size_3d<u32>{m_probe_extent.x, m_probe_extent.y, static_cast<u32>(m_probe_layers.size() * 10)});
        for(size_t slot = 0; slot < m_probe_layers.size(); slot++)
        {
            auto const size = m_probe_sizes[slot];
            for(size_t z = 0; z < m_probe_layers[slot].size(); z++)
                tex->upload(
                    std::move(m_probe_layers[slot][z]),
                    Veci3{0, 0, static_cast<i32>(slot * 10 + z)},
                    size_3d<i32>{static_cast<i32>(size.x), static_cast<i32>(size.y), 1});
        }
        m_probe_layers.clear();
        m_scene.lightprobe         = tex;
        m_scene.lightprobe_sampler = tex->sampler();
        m_scene.lightprobe_sampler->alloc();
        m_scene.lightprobe_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
    }

    /* Alpha test and blending from the definition's options; every
     * category's choice, by name */
    std::unordered_map<std::string, std::string> option_flags(
        el::render_method_view const& view, Material& mat)
    {
        std::unordered_map<std::string, std::string> out;
        for(auto const& [category, option] : view.options())
        {
            if(option.empty())
                continue;
            out.emplace(std::string(category), std::string(option));
            if(category == "albedo")
                mat.constant_color = option == "constant_color";
            else if(category == "alpha_test")
                mat.alpha_test = option != "none";
            else if(category == "blend_mode")
            {
                mat.additive = option == "additive";
                mat.blended  = option == "alpha_blend" || option == "pre_multiplied_alpha";
            }
        }
        return out;
    }

    static f32 curve_of(u8 curve)
    {
        switch(curve)
        {
        case 3: /* linear */
        case 4: /* offset log */
            return 1.f;
        case 5: /* sRGB */
            return 2.2f;
        default: /* unknown, xRGB and gamma 2.0 */
            return 2.f;
        }
    }

    /* Exponent decoding a bitmap's texels to linear, by its curve */
    f32 curve_of(el::tag_t const& bitmap_tag) const
    {
        auto const* bitmap = m_map->tag_data<el::bitmap_t>(bitmap_tag);
        auto images = bitmap ? m_map->span(bitmap->images) : Span<el::bitmap_image_t const>();
        if(images.empty())
            return 2.f;
        switch(images[0].curve)
        {
        case 3: /* linear */
        case 4: /* offset log */
            return 1.f;
        case 5: /* sRGB */
            return 2.2f;
        default: /* unknown, xRGB and gamma 2.0 */
            return 2.f;
        }
    }

    /* Top level of a bitmap's first image, uploaded once per tag */
    std::optional<Texture> texture_for(el::tag_t const& bitmap_tag)
    {
        auto const& map = *m_map;
        auto        key = map.id_of(bitmap_tag);
        if(auto it = m_textures.find(key); it != m_textures.end())
            return it->second;
        auto out = upload_bitmap(bitmap_tag);
        m_textures.emplace(key, out);
        return out;
    }

    std::optional<Texture> upload_bitmap(el::tag_t const& bitmap_tag)
    {
        auto const& map    = *m_map;
        auto        magic  = map.magic();
        auto const* bitmap = map.tag_data<el::bitmap_t>(bitmap_tag);
        if(!bitmap)
            return std::nullopt;
        auto images = bitmap->images.span(magic);
        auto hardware = bitmap->hardware_textures.span(magic);
        if(images.empty() || hardware.empty())
            return std::nullopt;
        auto const& image  = images[0];
        auto        format = image.format.value();
        auto        h1     = h1_format(format);
        auto        rgtc   = rgtc_format(format);
        bool const  ctx1   = format == el::bitmap_format_t::ctx1;
        /* DXT3A decodes to one 8-bit channel, which goes up as AY8, Y8 or A8 */
        bool const dxt3a = format == el::bitmap_format_t::dxt3a ||
                           format == el::bitmap_format_t::dxt3a_mono ||
                           format == el::bitmap_format_t::dxt3a_alpha;
        if(dxt3a)
            h1 = format == el::bitmap_format_t::dxt3a_alpha  ? blam::bitm::format_t::A8
                 : format == el::bitmap_format_t::dxt3a_mono ? blam::bitm::format_t::Y8
                                                             : blam::bitm::format_t::AY8;
        if(image.type.value() != el::bitmap_type_t::texture_2d || (!h1 && !rgtc && !ctx1))
        {
            cDebug(
                "H3: bitmap {}: {} type {} not handled",
                map.name_of(bitmap_tag),
                el::to_string(format),
                static_cast<u16>(image.type.value()));
            return std::nullopt;
        }
        auto view = m_loader->load(hardware[0].resource);
        if(!view.has_value())
            return std::nullopt;
        u32 const width  = static_cast<u32>(image.width.value());
        u32 const height = static_cast<u32>(image.height.value());
        using blam::bitm::format_t;

        /* One- and two-channel formats and where their channels go */
        auto const swizzle = world::channel_swizzle(h1.value_or(format_t::ARGB8));
        /* Without texture swizzle (WebGL) they go up expanded to RGBA8 */
        bool const expand = !rgtc && !ctx1 && swizzle && !m_api->feature_info().texture.swizzle;

        /* A level's pixels as the texture takes them */
        auto prepare = [&](std::vector<u8>& pixels, u32 w, u32 h) {
            if(dxt3a)
            {
                std::vector<u8> texels;
                el::decode_dxt3a(pixels, w, h, texels);
                pixels = std::move(texels);
            }
            if(ctx1)
            {
                std::vector<u8> texels;
                el::decode_ctx1(pixels, w, h, texels);
                pixels = std::move(texels);
                return;
            }
            if(rgtc)
            {
                if(format == el::bitmap_format_t::dxn)
                    el::dxn_to_bc5(pixels);
                return;
            }
            world::fix_channels(*h1, pixels);
            if(expand)
                pixels = world::expand_rgba8(*h1, *swizzle, pixels, w, h);
        };

        /* Every level the texture keeps, so the far distance filters down */
        std::vector<std::vector<u8>> levels;
        for(u32 l = 0; l < el::level_count(view.value(), image); l++)
        {
            std::vector<u8> pixels;
            if(!el::linearize_level(view.value(), image, l, pixels))
                break;
            prepare(pixels, std::max(width >> l, 1u), std::max(height >> l, 1u));
            levels.push_back(std::move(pixels));
        }
        if(levels.empty())
            return std::nullopt;
        auto const desc = ctx1     ? blam::bitm::to_pixdesc(format_t::V8U8)
                          : rgtc   ? rgtc->desc
                          : expand ? typing::pixels::PixDesc(typing::pixels::pix_fmt::RGBA8)
                                   : blam::bitm::to_pixdesc(*h1);
        auto tex = m_api->alloc_texture(gfx::textures::d2, desc, static_cast<u32>(levels.size()));
        /* Before alloc: without texture swizzle (WebGL) RGTC is decoded in */
        if(rgtc)
            tex->set_swizzle(rgtc->swizzle[0], rgtc->swizzle[1], rgtc->swizzle[2], rgtc->swizzle[3]);
        tex->alloc(size_3d<u32>{width, height, 1});
        if(swizzle && !expand && !rgtc && !ctx1)
            world::set_swizzle(*tex, *swizzle);
        for(u32 l = 0; l < levels.size(); l++)
            tex->upload(
                std::move(levels[l]),
                Veci2{0, 0},
                Veci2{static_cast<i32>(std::max(width >> l, 1u)), static_cast<i32>(std::max(height >> l, 1u))},
                static_cast<i32>(l));
        return world::sampled(tex);
    }

    void place_camera(Vecf3 const& position, f32 yaw)
    {
        /* H3_CAMO=1 starts the player camouflaged */
        if(auto* info = world::ensure_local_player(m_container))
            info->camouflaged = platform::env::var("H3_CAMO").value_or("0") != "0";
        world::place_local_cameras(m_container, position, yaw, m_player_unit ? &*m_player_unit : nullptr);
        world::arm_local_players(m_container, loadout());
    }

    /* The scenario's first starting profile: what is in hand and slung */
    world::loadout_t loadout() const
    {
        auto const scnr = m_map->find<el::scenario_t>();
        if(!scnr)
            return {};
        auto const profiles = m_map->span(scnr->starting_profiles);
        if(profiles.empty())
            return {};
        auto const& profile = profiles[0];
        world::loadout_t out;
        out.weapons = {
            armed(profile.primary_weapon, profile.primary_rounds_loaded.value(), profile.primary_rounds_total.value()),
            armed(
                profile.secondary_weapon,
                profile.secondary_rounds_loaded.value(),
                profile.secondary_rounds_total.value()),
        };
        /* The view model is the primary's */
        if(auto const& reload = m_first_person.reload_full)
            out.weapons[0].reload_length = static_cast<f32>(reload->frames) / 30.f;
        std::array<u16, 4> counts{};
        for(size_t i = 0; i < counts.size(); i++)
            counts[i] = static_cast<u16>(profile.grenade_counts[i]);
        out.carry(MapGameEvent::halo3, grenade_kinds(*m_map), counts);
        return out;
    }

    /* A weapon as a player starts with it: the profile's rounds, else a full
     * magazine and its initial reserve */
    BipedEquipment::weapon_t armed(el::tag_reference<> const& ref, i16 loaded, i16 total) const
    {
        auto const weapon = m_map->get<el::weapon_t>(ref);
        if(!weapon)
            return {};
        BipedEquipment::weapon_t out{
            .id = GameTag<blam::tag_class_t::weap>::of(MapGameEvent::halo3, ref.tag_id),
        };
        if(loaded > 0 || total > 0)
        {
            out.rounds_loaded = static_cast<u16>(std::max<i16>(loaded, 0));
            out.rounds_total  = static_cast<u16>(std::max<i16>(total, 0));
            return out;
        }
        auto const modes = firing_modes(*weapon, *m_map);
        if(auto const* magazine =
               modes.empty() ? nullptr : el::at(m_map->span(weapon->magazines), modes[0].barrel->magazine.value()))
        {
            out.rounds_loaded = static_cast<u16>(std::max<i16>(magazine->rounds_loaded_maximum.value(), 0));
            out.rounds_total  = static_cast<u16>(std::max<i16>(magazine->rounds_total_initial.value(), 0));
        }
        return out;
    }

    compo::EntityContainer& m_container;
    H3Scene&                m_scene;
    H3Map&                  m_held;
    H3SoundBank&            m_bank;
    gfx::system*            m_api{nullptr};

    std::shared_ptr<comp_app::FileMapper::Resource>              m_file;
    std::shared_ptr<comp_app::FileMapper::FetchSet>              m_fetch; /*!< The files on their way in */
    std::shared_ptr<comp_app::FileMapper::FetchSet>              m_sides; /*!< The side caches in use */
    std::shared_ptr<comp_app::FileMapper::Resource>              m_fonts; /*!< The font package */
    std::optional<PlayerInfo::biped_shape_t>                     m_player_unit; /*!< None: the player flies */
    std::vector<std::shared_ptr<comp_app::FileMapper::Resource>> m_side_files;
    std::vector<std::unique_ptr<el::map_container>>              m_side_maps;
    std::unique_ptr<el::map_container>                           m_map;
    std::unique_ptr<el::resource_loader>                         m_loader;

    /* Zone sets: each one's structure BSPs, and the triggers committing them */
    struct ZoneSwitch
    {
        el::trigger_volume_t const* volume;
        i32                         zone_set;
        bool                        inside{false}; /*!< The camera, last frame */
    };
    std::vector<u32>        m_zone_masks;
    /* Loaded BSPs sealed at each seam */
    std::vector<u8>         m_seam_users;
    std::vector<ZoneSwitch> m_switches;

    /* Sounds handed to the SoundSystem, by key: true once registered */
    std::unordered_map<u64, bool> m_sound_keys;
    el::scenario_t const*         m_scenario{nullptr};
    u32                           m_sound_bsps{0};
    u64                           m_background{0};
    size_t                        m_sound_bytes{0};

    struct SceneryLoop
    {
        el::tag_reference<> const* sound{nullptr};
        Vecf3                      position{};
        u64                        entity{0};
        f32                        reach{0.f}; /*!< lsnd distance bounds */
        bool                       playing{false};
    };
    std::vector<SceneryLoop> m_scenery_loops;

    struct ImpactSounds
    {
        std::array<el::tag_reference<> const*, 3> sweeteners{}; /*!< Small, medium, large */
        f32                                       mass{0.f};
        time_point                                last_contact{};
    };
    std::unordered_map<u64, ImpactSounds> m_impact_sounds;
    std::vector<Physics::Impact>          m_impacts;

    el::material_effects_t const* m_footsteps{nullptr}; /*!< The player unit's */
    std::unordered_map<u32, i32> m_particle_models; /*!< pmdf tag to library_t::models */
    std::unordered_map<u32, u32>  m_particle_looks;     /*!< prt3 tag to look */
    WaterSurfaces                 m_water;
    std::optional<Vecf3>          m_step_from;
    time_point                    m_step_time{};
    bool                          m_running{false};
    /* World units per footstep, about three a second at a run */
    static constexpr f32 walk_stride = 0.45f;
    static constexpr f32 run_stride  = 0.72f;
    static constexpr f32 run_speed   = 1.2f; /*!< World units per second */
    time_point                    m_background_checked{};
    i32                     m_zone_set{-1};
    /* The BSP being loaded: its lightprobe slot and corner of the array */
    u32                     m_slot{0};
    bool                    m_structure{false}; /*!< Appending BSP geometry, which shades the sun */
    Vecf2                   m_slot_uv{1.f, 1.f};
    Vecui2                  m_probe_extent{0};
    std::vector<std::vector<std::vector<u8>>> m_probe_layers;
    std::vector<Vecui2>                       m_probe_sizes;

    std::vector<Vertex>                                m_vertices;
    std::vector<u16>                                   m_indices;
    std::vector<el::vertex_t>                          m_decoded;
    std::vector<std::array<Vecf4, 5>>                  m_object_lights; /*!< Rows of H3Scene::object_lights */
    std::vector<Vecf4>                                 m_decorator_texels; /*!< H3Scene::decorator_instances */
    /* The first person's idle, and its meshes as uploaded */
    struct FirstPersonMesh
    {
        el::mesh_t const*         mesh{nullptr};
        u32                       model{0}; /*!< Into FirstPerson::models */
        u32                       first{0}; /*!< Its first vertex in the buffer */
        std::vector<el::vertex_t> bind;
        std::vector<Vertex>       drawn;
    };
    struct FirstPerson
    {
        el::animation_graph_t const*           graph{nullptr};
        std::optional<el::decoded_animation_t> idle;
        std::optional<el::decoded_animation_t> fire, reload_full, reload_empty, throw_grenade;
        world::view_actions_t                  actions;
        el::decoded_animation_t const*         action{nullptr}; /*!< Playing over the idle */
        time_point                             action_start{};
        std::vector<el::string_id>             names; /*!< The graph's nodes */
        std::vector<el::render_model_t const*> models;
        std::vector<FirstPersonMesh>           meshes;
        i32                                    model{-1}; /*!< Being drawn, while loading */
        u32                                    first{0};  /*!< Its first vertex in the static buffer */
        time_point                             start{};
        u64                                    entity{first_person_entity}; /*!< Its draws' */
    } m_first_person;
    /* Every holdable weapon's view model; the held one is swapped into
     * m_first_person, its own slot left empty meanwhile */
    std::vector<FirstPerson> m_views;
    std::vector<u32>         m_view_weapons; /*!< Their weapons' tags */
    size_t                   m_view_active{0};
    std::vector<std::array<u16, 3>>                    m_triangles;


    std::unordered_map<el::datum_index, size_t>                 m_material_index;
    std::unordered_map<el::datum_index, std::optional<Texture>> m_textures;
    std::unordered_map<el::datum_index, std::optional<el::resource_view>>
        m_model_views;
    std::unordered_map<u64, std::optional<u32>> m_unit_clips; /*!< Graph, model, death: into H3Scene::animations */
    struct named_t
    {
        Matf4                     frame{1.f};
        el::render_model_t const* model{nullptr};
    };
    std::unordered_map<i16, named_t> m_named; /*!< Placed objects and skies by name index, for what hangs on them */
    struct spawn_template_t
    {
        u64                          entity{0};
        std::optional<ObjectPhysics> physics;
    };
    std::unordered_map<u32, spawn_template_t> m_templates; /*!< Weapon or projectile tag to its template */
    std::optional<H3Scene::unit_t>            m_player_look; /*!< A player's body, on foot */
    world::seat_clips_t                       m_seat_clips;
    std::vector<u64>                          m_flown;     /*!< Thrown grenades with draws of their own */
    struct held_t
    {
        u64   unit{0};
        u64   entity{0};
        Matf4 hand{1.f}; /*!< The right hand's frame in the unit's space, this frame */
        u32   weapon{0};
        u32   node{0};   /*!< The hand's node */
        Matf4 rest{1.f}; /*!< The hand marker's frame in the bind pose */
    };
    std::vector<held_t> m_held_weapons; /*!< Squads' weapons in hand */
    /* A unit as a squad's actors look and are made, armed; world::Squads'
     * posts name one */
    struct actor_look_t
    {
        el::tag_reference<> const*           unit{nullptr};
        el::tag_reference<> const*           gun{nullptr};
        el::tagged<el::render_model_t>       model;
        H3Scene::unit_t                      clips;
        ObjectPhysics                        physics;
        BipedStatus                          status;
        u16                                  team{0};
        Vecf3                                muzzle{};
    };
    std::vector<actor_look_t> m_actor_looks;
    std::optional<Vecf2> m_player_vitality; /*!< The player unit's body and shield */
    std::unordered_map<u64, f32> m_died;    /*!< When each unit fell, on pose_seconds' clock */
    std::shared_ptr<blam::unit_armor_t const>   m_player_armor;
    std::shared_ptr<blam::damage_table_t const> m_damage_table; /*!< The loaded map's */
    std::unordered_map<u32, std::shared_ptr<blam::breakage_t const>> m_breakages; /*!< By object tag */
    std::unordered_map<el::datum_index, std::optional<CubeTexture>>
        m_cube_textures;
    el::tag_t const*                                     m_pending_environment_map{nullptr};
};

void alloc_h3(compo::EntityContainer& e)
{
    auto& scene  = e.register_subsystem_inplace<H3Scene>();
    auto& bank   = e.register_subsystem_inplace<H3SoundBank>();
    auto& map    = e.register_subsystem_inplace<H3Map>();
    auto& loader = e.register_subsystem_inplace<H3MapLoader>(
        std::ref(e), std::ref(scene), std::ref(map), std::ref(bank));
    world::consume_map_loads(e, loader);
    e.subsystem_cast<PhysicsBus>().addEventFunction<Physics::Impact>(
        0, [&loader](Physics::Event&, Physics::Impact* impact) { loader.on_impact(*impact); });
    alloc_h3_renderer(e);
}

} // namespace h3
