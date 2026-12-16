/* Trimmed BlamGraphics alternative for the GameCube (gexxo): load an Xbox
 * Halo map (demand-paged), walk its BSP geometry, and draw it diffuse *
 * lightmap with the GX fixed-function pipeline, plus the placed objects lit by
 * a GX hardware light.
 *
 * Per BSP `lightmap` struct = one page (geometry sharing a lightmap bitmap).
 * Each material in a page = a submesh with its own diffuse texture (from the
 * shader's base map). Vertices carry both the diffuse UV and the lightmap UV.
 * Everything is byte-swapped to host (big-endian) order, and Xbox's compressed
 * vertices are expanded on the way, since GX can't read the map's layout.
 */

#include <coffee/components/components.h>
#include <coffee/core/CApplication>
#include <coffee/core/CDebug>
#include <coffee/core/CFiles>
#include <coffee/core/coffee.h>

#include <peripherals/semantic/chunk.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#include <blam/common/endian.h>
#include <blam/common/swizzle.h>
#include <blam/common/vertex_pack.h>
#include <blam/gx/quantize.h>
#include <blam/gx/tiling.h>
#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_antr_sample.h>
#include <blam/volta/blam_bitm.h>
#include <blam/volta/blam_bsp_structures.h>
#include <blam/volta/blam_collision.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_mod2.h>
#include <blam/volta/blam_scenario.h>
#include <blam/volta/blam_shaders.h>
#include <blam/volta/blam_stl.h>
#include <blam/volta/blam_ui.h>
#include <blam/volta/blam_unit.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#if defined(FEATURE_ENABLE_Gexxo)
#include <coffee/gexxo/gexxo_api.h>
#include <coffee/graphics/apis/CGexxo>
#include <coffee/graphics/apis/gexxo/rhi_resources.h>
#include <malloc.h>
#include <ogc/cache.h>
#include <ogc/gx.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/system.h>
#endif
#if defined(COFFEE_GEKKO)
#include <ogc/pad.h>
#include <platforms/gekko/dvd.h>

#include <dirent.h>
#include <platforms/gekko/paged_mmap.h>
#include <sys/stat.h>

#include "effects.h"
#include "hud.h"
#include "loading_screen.h"
#include "launch.h"
#include "net_client.h"
#include "netlog.h"
#include "reflection.h"
#include "skinning.h"
#include "text.h"
#include "sotr.h"
#endif

using namespace Coffee;
using blam::from_le;
using typing::vector_types::Matf4;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;
using typing::vector_types::Vecf4;

/* The server's map when it's on the disc, else this one */
static std::string g_map_name = "bloodgulch.map";

static gx_launch::options_t g_launch;
static bool                 g_in_menu = false; // ui.map, the start menu
static bool                 g_lobby = false; // ui.map too, in a server's lobby

using map_version = blam::xbox_version_t;

// One below the highest model LOD, as textures skip a mip
static constexpr auto kModelLod        = blam::mod2::lod_high;
static u32            g_models_lowered = 0;

// Player bipeds stood on the first spawn points, MP maps place none
static constexpr u32 kSpawnBipeds = 4;

// printf-style, through the logger so every sink sees it
#define LOG(...)                                                  \
    do                                                            \
    {                                                             \
        char log_line_[256];                                      \
        std::snprintf(log_line_, sizeof(log_line_), __VA_ARGS__); \
        Coffee::Logging::cBasicPrint("bsp: {}", log_line_);       \
    } while(0)

/* Interleaved GX vertex: position + diffuse UV + lightmap UV + detail UV
 * (diffuse UV pre-scaled by the shader's detail map scale). The lightmap UV
 * is S16 with 15 fraction bits, which keeps this as small as an Xbox BSP
 * vertex, so the transcoder can write it in place. */
struct gx_vertex
{
    f32 pos[3];
    f32 duv[2];
    i16 luv[2];
    f32 detuv[2];
};

static_assert(sizeof(gx_vertex) == 32);

/* How a map scrolls along u or v (animation_function, seconds, tiles) */
struct uv_anim_t
{
    u16 function{0};
    f32 period{0.f}, scale{1.f};
};

/* One map of a shader_transparent_chicago; its colour and alpha functions
 * combine the result so far with the next map */
struct chicago_layer
{
    blam::bitm::image_t const* image{nullptr};
    Vecf2                      scale{1.f}, offset{0.f};
    uv_anim_t                  u, v;
    u16                        color_function{0}, alpha_function{0};
};

/* How a part or material goes onto the framebuffer */
enum class blend_t
{
    opaque,
    alpha,
    add,
    multiply,
};

/* shader_water's look: the base map tints what's behind, the sky is added on
 * top, thrown about by the ripple layers; see draw_water() */
struct water_shader_t
{
    struct layer_t
    {
        f32   repeats{1.f};
        Vecf2 offset{0.f};
        Vecf2 flow{0.f}; // ripple tiles per second
    };

    blam::bitm::image_t const* ripple{nullptr};
    blam::bitm::image_t const* base{nullptr};
    blam::bitm::image_t const* reflection{nullptr};
    f32                        scale{1.f};
    Vecf2                      flow{0.f}; // the whole ripple map, per second
    std::vector<layer_t>       layers;    // up to four
    Vecf3                      steep{0.f}, grazing{0.f}; // looking down, along
    bool tints_background{false}; // base map rgb multiplies what's behind
    bool masks_reflection{false}; // base map alpha scales the reflection
};

/* A run of triangles in a page sharing one diffuse texture. */
struct submesh_t
{
    u32                        index_offset{0};
    u32                        index_count{0};
    Vecf3                      center{};  // world-space bounding sphere
    f32                        radius{0}; // for frustum culling
    blam::bitm::image_t const* diffuse_img{nullptr};
    blam::bitm::image_t const* detail_img{nullptr};

    /* shader_water: drawn after everything opaque */
    std::shared_ptr<water_shader_t const> water;
    /* Transparent shaders: drawn after the water, by their maps */
    blend_t                    blend{blend_t::opaque};
    std::vector<chicago_layer> chicago;
#if defined(FEATURE_ENABLE_Gexxo)
    std::shared_ptr<gexxo::texture_t> diffuse;
    std::shared_ptr<gexxo::texture_t> detail;
    std::shared_ptr<gexxo::texture_t> ripple;
    std::shared_ptr<gexxo::texture_t> water_base; // clamped
    std::shared_ptr<gexxo::texture_t> water_sky;  // see bake_hemisphere()
    std::shared_ptr<gexxo::program_t>     chicago_program; // see build_chicago()
    std::vector<gexxo::texture_binding_t> chicago_maps;
    std::vector<Matf4>                    chicago_uv;
#endif
};

/* One lightmap page: geometry + its lightmap bitmap + per-material submeshes.
 */
struct page_t
{
    std::vector<gx_vertex> verts;
    std::vector<u16>       indices;
    std::vector<submesh_t> submeshes;
    i16                    lm_idx{-1};

#if defined(FEATURE_ENABLE_Gexxo)
    std::shared_ptr<gexxo::vertex_array_t> vao;
    std::shared_ptr<gexxo::buffer_t>       vbo, ebo;
    std::shared_ptr<gexxo::texture_t>      lightmap;
#endif
};

/* Objects: placed mod2 model instances. Geometry is per unique model (deduped
 * by mod2 tag id); each instance just carries a world transform. Normals are
 * S8 with 6 fraction bits, which is what GX lighting reads natively. */
/* As MapTranscode writes them (mod2_gx_skinned_vertex) */
struct mdl_vertex
{
    f32 pos[3];
    i8  nrm[3];
    u8  node0; // the nodes it hangs off; node1 0xFF = none
    f32 uv[2];
    u8  node1;
    u8  weight; // node0's, of 255
    u8  pad[2];
};

static_assert(sizeof(mdl_vertex) == 28);

struct reflection_t;

/* shader_transparent_generic, for gx_sotr: its maps and how they scroll, its
 * combiner stages and their constants (RGBA) */
struct sotr_info
{
    using uv_anim_t = ::uv_anim_t;

    struct map_t
    {
        blam::bitm::image_t const* image{nullptr};
        Vecf2                      scale{1.f}, offset{0.f};
        uv_anim_t                  u, v;
    };

    struct constants_t
    {
        Vecf4 lower{0.f}, upper{0.f}, color1{0.f};
        u16   function{0};
        f32   period{0.f};
        bool  object_driven{false}; // by an object function we don't have
    };

    std::vector<map_t>                 maps;
    std::vector<gx_sotr::stage_desc_t> stages;
    std::vector<constants_t>           constants;
};

struct mdl_part
{
    std::vector<mdl_vertex>    verts;
    std::vector<u16>           indices; // triangle strip
    u32 vertex_count{0}, index_count{0}; // kept once the copies above go
    blam::bitm::image_t const* diffuse_img{nullptr};
    blend_t                    blend{blend_t::opaque};
    blam::bitm::image_t const* reflection_img{nullptr};
    blam::bitm::image_t const* multipurpose_img{nullptr};
    Vecf3                      reflection_tint{0.f};
    std::vector<chicago_layer> chicago;
    std::shared_ptr<sotr_info const> sotr;
    bool                             hidden{false}; // see shader_info::hidden
#if defined(FEATURE_ENABLE_Gexxo)
    std::shared_ptr<gexxo::vertex_array_t> vao;
    std::shared_ptr<gexxo::buffer_t>       vbo, ebo;
    std::shared_ptr<gexxo::texture_t>      diffuse;
    std::shared_ptr<reflection_t>          reflection;
    std::shared_ptr<gexxo::texture_t>      multipurpose;
    std::shared_ptr<gexxo::program_t>      chicago_program;
    std::vector<gexxo::texture_binding_t>  chicago_maps;
    std::vector<Matf4>                     chicago_uv;
    std::shared_ptr<gexxo::program_t>      sotr_program;
    std::vector<gexxo::texture_binding_t>  sotr_maps;
    std::vector<gx_sotr::konst_recipe_t>   sotr_konst;

    /* Posed: the part's triangles in batches of a palette each */
    struct batch_t
    {
        std::shared_ptr<gexxo::vertex_array_t> vao;
        std::shared_ptr<gexxo::buffer_t>       vbo, ebo;
        u32                                    index_count{0};
        std::vector<gx_skin::key_t>            keys;
    };

    std::vector<batch_t> batches;
#endif
};

struct model_t
{
    std::vector<mdl_part> parts;
    Vecf3                 center{}; // local-space bounding sphere (for culling)
    f32                   radius{0};
    gx_skin::skeleton_t   skeleton; // bipeds', for posing them
};

enum object_kind
{
    kind_scenery,
    kind_biped,
    kind_vehicle,
    kind_equipment,
    kind_weapon,
    kind_machine,
    kind_control,
    kind_light_fixture,
    kind_netgame_item,
    kind_count,
};

static char const* const g_kind_names[kind_count] = {
    "scenery",
    "bipeds",
    "vehicles",
    "equipment",
    "weapons",
    "machines",
    "controls",
    "light fixtures",
    "netgame items",
};

/* BlamGraphics' ScenarioGroup, per kind: servers address scenario
 * placements as group << 24 | index << 8 | sub */
static constexpr u32 g_kind_net_group[kind_count] = {1, 6, 5, 7, 8, 3, 4, 2, 9};

static constexpr u32 net_id_of(object_kind kind, u32 index, u32 sub = 0)
{
    return (g_kind_net_group[kind] << 24) | ((index & 0xFFFF) << 8) |
           (sub & 0xFF);
}

struct object_inst
{
    blam::tag_index<> model_id;
    Matf4 xform;
    Vecf3 center{}; // world-space bounding sphere
    f32   radius{0};
    u32   net_id{0};
    bool              hidden{false}; // despawned by the server
    bool              offline{false}; // only shown without a server
    blam::tag_index<> tag{blam::tag_index<>::none()}; // what the server spawned
};

static std::map<blam::tag_index<>, model_t> g_models; // by mod2 tag id
static std::vector<object_inst> g_objects; // placed instances
// Room for what the server adds, kept from load: growing the vector in play
// wants a second copy of it, which a big map has no memory left for
static constexpr size_t         kSpawnSlots   = 128;
static size_t                   g_map_objects = 0; // the map's own, below this
static std::vector<size_t>      g_free_slots; // despawned ones the server made
static u32                      g_kind_count[kind_count] = {};
// mod2 of the unit players spawn as
static blam::tag_index<> g_player_model = blam::tag_index<>::none();
static f32 g_throw_speed = 6.f; // wu/s, the player biped's grenade velocity

/* What the server can name at run time, prepared while the map is mapped:
 * paging tags in mid-game would stall */
struct catalog_entry
{
    blam::tag_index<> model{blam::tag_index<>::none()};
    blam::tag_index<> projectile{blam::tag_index<>::none()}; // weap: trigger 0
    f32               speed{0.f};                            // proj: wu/s
    f32               gravity{0.f}; // proj: air gravity scale
    std::string       label;        // weap: picks the holder's animations
    std::optional<u32> volume;       // proj: the glow it flies in, mgs2
    std::optional<u32> detonation;   // proj: effe where it ends
    std::vector<u32>   fire_sounds;  // weap: trigger 0's first firing effect
    std::optional<u32> fire_effect;  // weap: the same, its flash without smoke
    std::optional<std::pair<Matf4, i32>> muzzle; // weap: "primary trigger"
    Vecf2              fuse{0.f};    // proj: detonation timer range, s
    blam::scn::projectile::timer_starts_t fuse_starts{}; // proj: when it runs
    bool bounces{false};                                 // proj: off the ground
    f32  keep_along{1.f}, keep_across{1.f};  // proj: speed a bounce keeps
    std::vector<gx_hud::reticle_t> reticles; // weap: its aiming crosshairs
    std::optional<u32> pickup_icon; // weap: its icon in the hudg's message icons
};

static std::map<blam::tag_index<>, catalog_entry> g_catalog;
static gx_effects::library_t                      g_fx_lib;
static gx_audio::player_t                         g_audio{g_fx_lib.bank};
static gx_audio::paths_t                          g_sound_paths;
static Matf4 g_hand{1.f}; // the player biped's "right hand", model space
static i32   g_hand_node = -1; // the node it hangs off

static std::vector<page_t> g_pages;
static Vecf3               g_bb_min{1e9f, 1e9f, 1e9f};
static Vecf3               g_bb_max{-1e9f, -1e9f, -1e9f};
static int                 g_err = -1;

// First player spawn (Halo world space, Z up) for a first-person camera.
static bool  g_have_spawn = false;
static Vecf3 g_spawn_pos{};
static f32   g_spawn_rot = 0.f;
static i16   g_spawn_bsp = 0; // which structure BSP the spawn is in
static u32   g_bsp_count = 0;

struct page_bitmap
{
    blam::bitm::image_t const* image{nullptr};
    blam::map_ptr              pix_magic;
};

static std::vector<page_bitmap> g_page_bitmaps;
static blam::map_ptr            g_internal_magic;

#if defined(COFFEE_GEKKO)
static platform::file::gekko::vmem::mapping g_map_window;

/* A game file's path: on the disc when there is one, else in the app's folder
 * on the SD card, as asset URLs resolve */
static std::string game_path(char const* name)
{
    return *platform::url::constructors::MkUrl(name, RSCA::AssetFile);
}

static std::optional<u32> game_file_size(char const* name)
{
    struct stat st{};
    if(stat(game_path(name).c_str(), &st) == 0 && st.st_size >= 0)
        return static_cast<u32>(st.st_size);
    return std::nullopt;
}

static bool read_game_file(char const* name, void* dst, u32 len, u32 off = 0)
{
    FILE* file = fopen(game_path(name).c_str(), "rb");
    if(!file)
        return false;
    bool const ok = fseek(file, static_cast<long>(off), SEEK_SET) == 0 &&
                    fread(dst, 1, len, file) == len;
    fclose(file);
    return ok;
}
#endif

static semantic::BytesConst load_map_bytes()
{
#if defined(COFFEE_GEKKO)
    auto const url =
        platform::url::constructors::MkUrl(g_map_name.c_str(), RSCA::AssetFile);
    LOG("map at %s", (*url).c_str());
    g_map_window = platform::file::gekko::vmem::map(url);
    if(!g_map_window)
        return {};
    return semantic::BytesConst::ofBytes(g_map_window.base, g_map_window.size);
#else
    static Resource r(g_map_name.c_str(), RSCA::AssetFile);
    return C_OCAST<semantic::BytesConst>(r);
#endif
}

/* Promote a file range of the map to ARAM when the whole map didn't fit:
 * whatever the CPU keeps walking (tag data, the active BSP) shouldn't page
 * off the disc, bitmaps and sounds are read at most once. */
static void stage_hot_range(char const* what, u32 off, u32 size)
{
#if defined(COFFEE_GEKKO)
    namespace vmem = platform::file::gekko::vmem;
    bool const ok  = vmem::stage(g_map_window, off, size);
    LOG("stage %s: %u KiB at 0x%x -> %s (ARAM free %u KiB)",
        what,
        size / 1024,
        off,
        ok ? "ARAM" : "disc",
        vmem::aram_free() / 1024);
#else
    (void)what, (void)off, (void)size;
#endif
}

/* Logs the time since the previous phase ended */
static void load_phase(char const* name)
{
#if defined(COFFEE_GEKKO)
    static u64 last = gettime();
    u64 const  now  = gettime();
    LOG("phase %s: %u ms",
        name,
        static_cast<unsigned>(ticks_to_millisecs(now - last)));
    last = now;
#else
    (void)name;
#endif
}

#if defined(COFFEE_GEKKO)
static gx_loading::screen_t g_loading;

/* The loading still, made from loading.png by the resource build */
static void start_loading_screen(gexxo::api& gfx)
{
    auto const size = game_file_size("loading.tpl");
    if(!size)
        return;
    std::vector<u8> tpl(*size);
    if(!read_game_file("loading.tpl", tpl.data(), *size))
        return;
    g_loading.begin(gfx, tpl);
    platform::file::gekko::vmem::set_stage_progress(
        [](u32 done, u32 total) { g_loading.step(done, total); });
}
#endif

/* Share [from, to] of the load bar between `total` steps */
static void loading_phase(f32 from, f32 to)
{
#if defined(COFFEE_GEKKO)
    g_loading.phase(from, to);
#else
    (void)from, (void)to;
#endif
}

static void loading_step(u32 done, u32 total)
{
#if defined(COFFEE_GEKKO)
    g_loading.step(done, total);
#else
    (void)done, (void)total;
#endif
}

/* Little-endian scalar out of unaligned map bytes */
template<typename T>
static T rd(u8 const* p)
{
    T v;
    std::memcpy(&v, p, sizeof(T));
    return from_le(v);
}

/* --- tag/shader/bitmap resolution ----------------------------------------- */

static blam::bitm::header_t const* resolve_bitm(
    blam::map_container<map_version> const& c, blam::tagref_t const& ref)
{
    auto const* t = blam::tag_at(c, ref.tag_id);
    if(!t)
        return nullptr;
    auto hr = t->template data<blam::bitm::header_t>(c.magic);
    return hr.has_error() ? nullptr : hr.value();
}

static blam::bitm::image_t const* first_image(
    blam::map_container<map_version> const& c, blam::bitm::header_t const* bitm)
{
    if(!bitm)
        return nullptr;
    auto imgs = bitm->images.data(c.magic);
    if(imgs.has_error() || imgs.value().empty())
        return nullptr;
    return &imgs.value()[0];
}

struct shader_info
{
    blam::bitm::image_t const* diffuse{nullptr};
    blam::bitm::image_t const* detail{nullptr};
    f32                        detail_scale{1.f};
    blend_t                    blend{blend_t::opaque};

    /* shader_model: reflection cube, its mask (multipurpose map), tint */
    blam::bitm::image_t const* reflection{nullptr};
    blam::bitm::image_t const* multipurpose{nullptr};
    Vecf3                      reflection_tint{0.f};

    std::shared_ptr<water_shader_t const> water;

    std::vector<chicago_layer> chicago; // up to four

    std::shared_ptr<sotr_info const> sotr;

    /* Plasma, glass and meter shaders: transparent effects not drawn yet,
     * better left out than drawn as an opaque shape */
    bool hidden{false};
};

static uv_anim_t uv_anim(blam::shader::texture_property_anim const& a)
{
    return {
        static_cast<u16>(from_le(a.function)),
        from_le(a.period),
        from_le(a.scale)};
}

static blend_t framebuffer_blend(blam::shader::chicago::framebuffer_blending f)
{
    using fb = blam::shader::chicago::framebuffer_blending;
    switch(f)
    {
    case fb::add:
    case fb::component_max: // no max on GX; brightens like it
        return blend_t::add;
    case fb::multiply:
    case fb::double_multiply:
        return blend_t::multiply;
    default:
        return blend_t::alpha;
    }
}

/* Material shader -> base diffuse + (primary) detail map. shader_environment
 * (BSP) + shader_model (objects) are handled, chicago shaders (skies, glows)
 * by their first map and framebuffer blend; other classes are untextured. */
static shader_info resolve_shader(
    blam::map_container<map_version> const& c, blam::tagref_t const& shader_ref)
{
    shader_info out;
    auto const* st = blam::tag_at(c, shader_ref.tag_id);
    if(!st)
        return out;
    if(st->matches(blam::tag_class_t::shader_environment))
    {
        auto sh = st->template data<blam::shader::shader_env>(c.magic);
        if(sh.has_error())
            return out;
        out.diffuse = first_image(c, resolve_bitm(c, sh.value()->diffuse.base));
        out.detail =
            first_image(c, resolve_bitm(c, sh.value()->diffuse.primary.map));
        out.detail_scale = from_le(sh.value()->diffuse.primary.scale);
    } else if(st->matches(blam::tag_class_t::shader_model))
    {
        auto sh = st->template data<blam::shader::shader_model>(c.magic);
        if(sh.has_error())
            return out;
        out.diffuse = first_image(c, resolve_bitm(c, sh.value()->maps.base));
        out.detail =
            first_image(c, resolve_bitm(c, sh.value()->maps.detail.map));
        out.detail_scale = from_le(sh.value()->maps.detail.scale);
        auto const& r    = sh.value()->reflection;
        out.reflection   = first_image(c, resolve_bitm(c, r.reflection));
        out.multipurpose =
            first_image(c, resolve_bitm(c, sh.value()->maps.multipurpose));
        out.reflection_tint =
            Vecf3{
                from_le(r.perpendicular_tint.x),
                from_le(r.perpendicular_tint.y),
                from_le(r.perpendicular_tint.z)} *
            from_le(r.perpendicular_brightness);
    } else if(st->matches(blam::tag_class_t::swat))
    {
        auto sh = st->template data<blam::shader::shader_water>(c.magic);
        if(sh.has_error())
            return out;
        auto const& w    = *sh.value();
        auto        dir  = [](f32 angle, f32 speed) {
            return Vecf2{std::cos(angle), std::sin(angle)} * speed;
        };
        auto view = [](auto const& props) {
            auto const& t = props.tint_color;
            return Vecf3{from_le(t.x), from_le(t.y), from_le(t.z)} *
                   from_le(props.brightness);
        };
        using wf       = blam::shader::shader_water::water_flags;
        u16 const flags = from_le(static_cast<u16>(w.flags));
        auto      has   = [flags](wf f) { return (flags & u16(f)) != 0; };
        auto  water = std::make_shared<water_shader_t>(water_shader_t{
             .ripple     = first_image(c, resolve_bitm(c, w.ripple.map)),
             .base       = first_image(c, resolve_bitm(c, w.base)),
             .reflection = first_image(c, resolve_bitm(c, w.reflection_map)),
             .scale      = from_le(w.ripple.scale),
             .flow       = dir(
                from_le(w.ripple.anim_angle), from_le(w.ripple.anim_velocity)),
             // "parallel" to the surface normal, i.e. looking straight down
             .steep            = view(w.parallel),
             .grazing          = view(w.perpendicular),
             .tints_background = has(wf::base_map_color_modulates_background),
             .masks_reflection = has(wf::base_map_alpha_modulates_reflect),
        });
        if(water->scale == 0.f)
            water->scale = 1.f;
        if(auto layers = w.ripple.ripples.data(c.magic); !layers.has_error())
            for(auto const& l : layers.value())
                if(from_le(l.contribution) > 0.f && water->layers.size() < 4)
                    water->layers.push_back({
                        .repeats = std::max<f32>(from_le(l.map_repeats), 1.f),
                        .offset  = {from_le(l.map_offset.x), from_le(l.map_offset.y)},
                        .flow =
                            dir(from_le(l.anim_angle), from_le(l.anim_velocity)),
                    });
        if(water->layers.empty())
            water->layers.push_back({});
        out.water = std::move(water);
    } else if(st->matches(blam::tag_class_t::schi))
    {
        auto sh = st->template data<blam::shader::shader_chicago<map_version>>(
            c.magic);
        if(sh.has_error())
            return out;
        if(auto maps = sh.value()->maps.data(c.magic);
           !maps.has_error() && !maps.value().empty())
        {
            out.diffuse =
                first_image(c, resolve_bitm(c, maps.value()[0].map.map));
            for(auto const& m : maps.value())
            {
                if(out.chicago.size() == 4)
                    break;
                Vecf2 const scale{
                    from_le(m.map.uv_scale.x), from_le(m.map.uv_scale.y)};
                out.chicago.push_back({
                    .image = first_image(c, resolve_bitm(c, m.map.map)),
                    .scale =
                        {scale.x == 0.f ? 1.f : scale.x,
                         scale.y == 0.f ? 1.f : scale.y},
                    .offset =
                        {from_le(m.map.uv_offset.x),
                         from_le(m.map.uv_offset.y)},
                    .u = uv_anim(m.anim_2d.u),
                    .v = uv_anim(m.anim_2d.v),
                    .color_function = static_cast<u16>(from_le(m.color_func)),
                    .alpha_function = static_cast<u16>(from_le(m.alpha_func)),
                });
            }
        }
        out.blend =
            framebuffer_blend(from_le(sh.value()->transparent.blend_function));
    } else if(
        st->matches(blam::tag_class_t::spla) ||
        st->matches(blam::tag_class_t::sgla) ||
        st->matches(blam::tag_class_t::smet))
    {
        out.hidden = true;
    } else if(st->matches(blam::tag_class_t::sotr))
    {
        using sotr_t = blam::shader::shader_transparent;
        auto sh      = st->template data<sotr_t>(c.magic);
        if(sh.has_error())
            return out;
        auto info = std::make_shared<sotr_info>();
        if(auto maps = sh.value()->maps.data(c.magic); !maps.has_error())
            for(auto const& m : maps.value())
            {
                if(info->maps.size() == 4)
                    break;
                Vecf2 const scale{
                    from_le(m.map.uv_scale.x), from_le(m.map.uv_scale.y)};
                info->maps.push_back({
                    .image = first_image(c, resolve_bitm(c, m.map.map)),
                    .scale =
                        {scale.x == 0.f ? 1.f : scale.x,
                         scale.y == 0.f ? 1.f : scale.y},
                    .offset =
                        {from_le(m.map.uv_offset.x),
                         from_le(m.map.uv_offset.y)},
                    .u = uv_anim(m.animation.u),
                    .v = uv_anim(m.animation.v),
                });
            }
        // Tag colours are ARGB
        auto rgba = [](Vecf4 const& argb) {
            return Vecf4{
                from_le(argb.y),
                from_le(argb.z),
                from_le(argb.w),
                from_le(argb.x)};
        };
        if(auto stages = sh.value()->stages.data(c.magic); !stages.has_error())
            for(auto const& st_ : stages.value())
            {
                auto half = [](auto const& m,
                               auto        ab,
                               auto        cd,
                               auto        sum,
                               auto        map,
                               bool        mux) {
                    gx_sotr::half_t h;
                    h.input = {
                        static_cast<u16>(from_le(m.a_input)),
                        static_cast<u16>(from_le(m.b_input)),
                        static_cast<u16>(from_le(m.c_input)),
                        static_cast<u16>(from_le(m.d_input))};
                    h.mapping = {
                        static_cast<u16>(from_le(m.a_mapping)),
                        static_cast<u16>(from_le(m.b_mapping)),
                        static_cast<u16>(from_le(m.c_mapping)),
                        static_cast<u16>(from_le(m.d_mapping))};
                    h.ab             = static_cast<u16>(from_le(ab));
                    h.cd             = static_cast<u16>(from_le(cd));
                    h.sum            = static_cast<u16>(from_le(sum));
                    h.output_mapping = static_cast<u16>(from_le(map));
                    h.mux            = mux;
                    return h;
                };
                u16 const flags = static_cast<u16>(from_le(st_.flags));
                info->stages.push_back({
                    .color = half(
                        st_.color,
                        st_.color.ab_output,
                        st_.color.cd_output,
                        st_.color.ab_cd_mux_sum,
                        st_.color.output_map,
                        flags & 0x1),
                    .alpha = half(
                        st_.alpha,
                        st_.alpha.ab_output,
                        st_.alpha.cd_output,
                        st_.alpha.ab_cd_mux_sum,
                        st_.alpha.output_map,
                        flags & 0x2),
                });
                info->constants.push_back({
                    .lower    = rgba(st_.color0_lower),
                    .upper    = rgba(st_.color0_upper),
                    .color1   = rgba(st_.color1),
                    .function = static_cast<u16>(from_le(st_.color0_func)),
                    .period   = from_le(st_.color0_period),
                    .object_driven =
                        (flags & 0x4) || from_le(st_.color0_source) !=
                                             blam::shader::animation_src::none,
                });
            }
        if(!info->maps.empty())
            out.diffuse = info->maps[0].image; // without stages, or the TEV
        out.blend =
            framebuffer_blend(from_le(sh.value()->transparent.blend_function));
        out.sotr = std::move(info);
    }
    if(out.detail_scale == 0.f)
        out.detail_scale = 1.f;
    return out;
}

/* --- cluster lookup (RAM copy of the collision tree) ---------------------- */

// Per-object cluster_for_point thrashes the paged map (random collision-tree
// faults). Copy the small collision arrays into RAM once (sequential read =
// each page faulted once), then query against RAM with no further paging.
static std::vector<blam::collision::bsp_3d> g_coll_nodes;
static std::vector<blam::collision::plane>  g_coll_planes;
static std::vector<i16>                     g_leaf_cluster;
// Planes only invisible or sky surfaces lie on: never drawn, so they hide
// nothing (the level's sealed shell)
static std::vector<bool>                    g_unseen_plane;

/* The scenario's skies: drawn around the camera, with their fog and light.
 * Which one shows is the camera's cluster's choice. */
struct sky_t
{
    blam::tag_index<> model{blam::tag_index<>::none()};
    Vecf3             fog_color{};
    f32               fog_density{0.f};
    f32               fog_start{0.f}, fog_opaque{0.f};
    Vecf3             ambient{0.35f};
    Vecf3             sun_color{0.8f};
    Vecf3             sun_dir{-0.4f, -0.3f, -0.85f}; // the way the light goes
};

static std::vector<sky_t> g_skies;
static std::vector<i16>   g_cluster_sky; // of the loaded BSP's clusters

/* Lens flares: a tag's reflections, strung along the line from the flare
 * through the screen's centre */
struct flare_reflection_t
{
    u32   frame{0};     // in the effects library's frames
    f32   position{0};  // 0 on the flare, 1 mirrored through the centre
    f32   radius{0};    // screen fraction, or world units at the flare
    bool  fixed{false}; // not scaled by distance
    Vecf3 tint{1.f};
    f32   tint_mix{0.f};
    f32   brightness{1.f};
};

struct flare_def_t
{
    f32  near_fade{0}, far_fade{0};
    f32  cos_cutoff{-2.f}, cos_falloff{-2.f}; // -2: shines all ways
    f32  occlusion_radius{0};
    bool occludes{true};
    std::vector<flare_reflection_t> reflections;
};

struct flare_t
{
    u16   def{0};
    Vecf3 position{};  // or the direction to it, when infinite
    Vecf3 direction{}; // the way it shines, zero = all ways
    bool  infinite{false};
    Vecf3 color{1.f};
    f32   target{0.f}, seen{0.f};
};

static std::vector<flare_def_t>         g_flare_defs;
static std::map<u32, u16>               g_flare_def_of; // lens tag id
static std::vector<flare_t>             g_flares;       // the BSP's markers
static std::vector<std::vector<flare_t>> g_sky_flares;  // by sky

template<typename Ref>
static std::optional<u16> flare_def(
    blam::map_container<map_version> const& c, Ref const& ref);
static std::vector<i16>   g_cluster_background; // into g_backgrounds

/* The BSP's background sound palette, decoded once the catalogue is */
static std::vector<blam::tagref_typed_t<blam::tag_class_t::lsnd>>
                                                          g_background_refs;
static std::vector<std::optional<gx_audio::background_t>> g_backgrounds;

static void build_cluster_lookup(
    blam::bsp::header const& hdr, blam::bsp_ptr const& bm)
{
    auto coll = hdr.collision_header.data(bm, blam::single_value);
    if(coll.has_error())
        return;
    auto nodes  = coll.value()->nodes_3d.data(bm);
    auto planes = coll.value()->planes.data(bm);
    auto leaves = hdr.leaves.data(bm);
    if(nodes.has_error() || planes.has_error() || leaves.has_error())
        return;
    g_coll_nodes.assign(nodes.value().begin(), nodes.value().end());
    g_coll_planes.assign(planes.value().begin(), planes.value().end());
    if(auto surfaces = coll.value()->surfaces.data(bm); !surfaces.has_error())
    {
        std::vector<u8> drawn(g_coll_planes.size(), 0); // 1 unseen, 2 seen
        for(auto const& s : surfaces.value())
        {
            u32 const plane = static_cast<u32>(from_le(s.plane)) & 0x7FFFFFFFu;
            if(plane >= drawn.size())
                continue;
            bool const seen = !(s.flags & blam::collision::surface::invisible) &&
                              from_le(s.material) >= 0;
            drawn[plane]    = std::max<u8>(drawn[plane], seen ? 2 : 1);
        }
        g_unseen_plane.assign(drawn.size(), false);
        for(size_t i = 0; i < drawn.size(); i++)
            g_unseen_plane[i] = drawn[i] == 1;
    }
    for(auto const& l : leaves.value())
        g_leaf_cluster.push_back(from_le(l.cluster));
    if(auto portals = hdr.cluster_portals.data(bm); !portals.has_error())
        for(auto const& p : portals.value())
            g_sound_paths.add_portal(
                {from_le(p.front_cluster),
                 from_le(p.back_cluster),
                 {from_le(p.centroid.x),
                  from_le(p.centroid.y),
                  from_le(p.centroid.z)}});
}

// Cluster index containing point, or nullopt for solid/outside-the-BSP points.
static std::optional<u32> cluster_at(Vecf3 const& pt)
{
    auto const leaf = blam::collision_bsp::find_leaf<blam::collision::traits>(
        g_coll_nodes, g_coll_planes, pt, g_coll_nodes.size());
    if(!leaf || *leaf >= g_leaf_cluster.size())
        return std::nullopt;
    i16 const c = g_leaf_cluster[*leaf];
    return c < 0 ? std::nullopt : std::optional<u32>(c);
}

/* Is a placement in the loaded structure BSP. bsp_flags is a section mask
 * (filled for scenery + light fixtures only), else ask the collision tree. */
static bool in_active_section(Vecf3 const& pos, u16 bsp_flags)
{
    if(g_bsp_count <= 1)
        return true;
    if(bsp_flags)
        return (bsp_flags >> g_spawn_bsp) & 1;
    return cluster_at(pos).has_value();
}

/* --- objects (mod2 models) ------------------------------------------------ */

/* kModelLod, or the highest where a permutation has no such level, or where
 * it is a stand-in (powerups' lower levels are a pyramid or a cube) */
template<typename Magic>
static blam::mod2::mod2_lod model_lod(
    blam::mod2::header<map_version> const& hdr, Magic const& magic)
{
    auto regions = hdr.regions.data(magic);
    auto geoms   = hdr.geometries.data(magic);
    if(!regions.has_value() || !geoms.has_value())
        return blam::mod2::lod_high_ext;
    auto verts = [&](u16 geometry) {
        u32  n     = 0;
        auto parts = geoms.value()[geometry].meshes(magic);
        for(auto const& p : parts)
            n += from_le(p.data.vert_count);
        return n;
    };
    u32 lower = 0, highest = 0;
    for(auto const& reg : regions.value())
    {
        auto perms = reg.permutations.data(magic);
        if(!perms.has_value())
            return blam::mod2::lod_high_ext;
        // Indices run from the lowest level up
        for(auto const& per : perms.value())
        {
            u16 const want = from_le(per.meshindex_lod.at(4u - kModelLod));
            u16 const top  = from_le(per.meshindex_lod.at(4u));
            if(want >= geoms.value().size() || top >= geoms.value().size())
                return blam::mod2::lod_high_ext;
            lower += verts(want);
            highest += verts(top);
        }
    }
    if(lower == highest)
        return blam::mod2::lod_high_ext;
    if(lower * 5 < highest * 2)
        return blam::mod2::lod_high_ext;
    g_models_lowered++;
    return kModelLod;
}

static void load_model_cpu(
    blam::map_container<map_version> const& c, blam::tag_index<> mod2_id)
{
    using namespace blam;
    auto const* t = blam::tag_at(c, mod2_id);
    if(!t)
        return;
    auto hdr = t->template data<mod2::header<map_version>>(c.magic);
    if(hdr.has_error())
        return;
    std::optional<mod2::model_data_t> md;
    try
    {
        md = hdr.value()->model_at(model_lod(*hdr.value(), c.magic), c.magic);
    } catch(std::exception const&)
    {
    }
    if(!md)
        return;
    Vecf2 const uvscale{
        from_le(hdr.value()->uvscale.x), from_le(hdr.value()->uvscale.y)};
    auto shaders = hdr.value()->shaders.data(c.magic);
    auto vmag    = c.tags->vertex_magic(c.magic);

    model_t    model;
    Vecf3      mn{1e9f, 1e9f, 1e9f}, mx{-1e9f, -1e9f, -1e9f};
    for(mod2::part const* p : md->parts)
    {
        mdl_part part;
        try
        {
            auto const vref = p->vertex_segment(*c.tags, c.magic);
            auto       iseg = p->index_segment(*c.tags).data(vmag);
            if(iseg.has_error())
                continue;
            auto const vtype = from_le(p->vertex_type);
            if(vtype == vert::vertex_type_t::mod2_gx_skinned_vertex ||
               vtype == vert::vertex_type_t::mod2_gx_vertex)
            {
                // Transcoded offline: already GX arrays, big-endian. The
                // older ones lack the nodes, so they stay unposed
                bool const nodes =
                    vtype == vert::vertex_type_t::mod2_gx_skinned_vertex;
                u32 const stride = nodes ? sizeof(mdl_vertex) : 24;
                u32 const n      = from_le(vref.count);
                auto      raw    = *vref.template as<u8>();
                raw.count        = to_le<u32>(n * stride);
                auto bytes       = raw.data(vmag);
                if(bytes.has_error())
                    continue;
                part.verts.resize(n);
                for(u32 i = 0; i < n; i++)
                {
                    auto& v = part.verts[i];
                    std::memcpy(&v, bytes.value().data() + i * stride, stride);
                    if(!nodes)
                    {
                        v.node0  = 0;
                        v.node1  = 0xFF;
                        v.weight = 255;
                    }
                }
                for(auto const& v : part.verts)
                {
                    Vecf3 const p3{v.pos[0], v.pos[1], v.pos[2]};
                    mn = glm::min(mn, p3);
                    mx = glm::max(mx, p3);
                }
                part.indices.assign(iseg.value().begin(), iseg.value().end());
            } else if(auto vseg = vref.data(vmag); !vseg.has_error())
            {
                for(auto const& mv : vseg.value())
                {
                    u8 const*  raw = reinterpret_cast<u8 const*>(&mv);
                    mdl_vertex v;
                    Vecf3      n;
                    for(u32 k = 0; k < 3; k++)
                        v.pos[k] = rd<f32>(raw + k * 4);
                    // mod2_vertex<compressed>: normal u32 @12, uv i16 @24
                    n = blam::vertex_pack::unpack_11_11_10(rd<u32>(raw + 12));
                    v.uv[0] = rd<i16>(raw + 24) / 32767.f * uvscale.x;
                    v.uv[1] = rd<i16>(raw + 26) / 32767.f * uvscale.y;
                    for(u32 k = 0; k < 3; k++)
                        v.nrm[k] = blam::gx::to_s8_frac6(n[k]);
                    // Nodes stored times three, a matrix row each
                    u32 const node0 = raw[28] / 3u;
                    u32 const node1 = raw[29] / 3u;
                    f32 const weight =
                        std::clamp(rd<u16>(raw + 30) / 32767.f, 0.f, 1.f);
                    v.node0  = static_cast<u8>(std::min(node0, 0xFEu));
                    v.node1  = weight < 1.f
                                   ? static_cast<u8>(std::min(node1, 0xFEu))
                                   : u8(0xFF);
                    v.weight = static_cast<u8>(weight * 255.f + 0.5f);
                    v.pad[0] = v.pad[1] = 0;
                    part.verts.push_back(v);
                    Vecf3 const p3{v.pos[0], v.pos[1], v.pos[2]};
                    mn = glm::min(mn, p3);
                    mx = glm::max(mx, p3);
                }
                for(u16 idx : iseg.value())
                    part.indices.push_back(from_le(idx));
            }
        } catch(std::exception const&)
        {
            continue;
        }
        if(!shaders.has_error())
        {
            u16 const si = from_le(p->shader_idx);
            if(si < shaders.value().size())
            {
                auto const shader = resolve_shader(c, shaders.value()[si].ref);
                part.diffuse_img  = shader.diffuse;
                part.blend        = shader.blend;
                part.reflection_img   = shader.reflection;
                part.multipurpose_img = shader.multipurpose;
                part.reflection_tint  = shader.reflection_tint;
                part.chicago          = shader.chicago;
                part.sotr             = shader.sotr;
                part.hidden           = shader.hidden;
            }
        }
        if(!part.verts.empty() && part.indices.size() >= 3)
            model.parts.push_back(std::move(part));
    }
    if(mx.x >= mn.x)
    {
        model.center = (mn + mx) * 0.5f;
        model.radius = glm::length(mx - model.center);
    }
    g_models[mod2_id] = std::move(model);
}

static Matf4 spawn_transform(Vecf3 const& pos, Vecf3 const& rot)
{
    Matf4 m = glm::translate(Matf4{1.f}, pos);
    m       = glm::rotate(m, rot.x, Vecf3{0, 0, 1}); // yaw (Z up)
    m       = glm::rotate(m, rot.y, Vecf3{0, 1, 0}); // pitch
    m       = glm::rotate(m, rot.z, Vecf3{1, 0, 0}); // roll
    return m;
}

static void register_device(
    blam::map_container<map_version> const& c,
    blam::tag_index<>                       tag,
    blam::tag_index<>                       model,
    bool                                    control);

/* The menu's ring turns slowly about its axis (the model's Y) */
struct spinner_t
{
    size_t index; // g_objects
    Matf4  base;
};

static std::vector<spinner_t> g_spinners;
static constexpr f32          kRingSpin = .003f; // rad/s, a turn in ~35 min

/* Any object tag (obje and everything deriving from it) -> its model */
static bool place_object(
    blam::map_container<map_version> const& c,
    blam::tag_index<>                       object_tag_id,
    Matf4 const&                            xform,
    object_kind                             kind,
    u32                                     net_id = 0)
{
    auto const* t = blam::tag_at(c, object_tag_id);
    if(!t)
        return false;
    auto obj = t->template data<blam::scn::object>(c.magic);
    if(obj.has_error())
        return false;
    auto const mod2_id = obj.value()->model.tag_id;
    if(!blam::tag_at(c, mod2_id))
        return false;
    if(g_models.find(mod2_id) == g_models.end())
        load_model_cpu(c, mod2_id);
    auto const& mdl = g_models[mod2_id];
    if(mdl.parts.empty())
        return false;
    Vecf3 const wc = Vecf3(xform * Vecf4(mdl.center, 1.f));

    g_objects.push_back({mod2_id, xform, wc, mdl.radius, net_id});
    g_objects.back().tag = object_tag_id;
    if(t->to_name().to_string(c.magic) == "scenery\\halo\\halo")
        g_spinners.push_back({g_objects.size() - 1, xform});
    g_kind_count[kind]++;
    if(kind == kind_machine || kind == kind_control)
        register_device(c, object_tag_id, mod2_id, kind == kind_control);
    return true;
}

template<typename Spawn>
static void place_group(
    blam::map_container<map_version> const& c,
    blam::scn::reflex_group<Spawn> const&   group,
    object_kind                             kind)
{
    for(auto const& placed : blam::scn::placements(group, c.magic))
    {
        Spawn const& s = placed.placement;
        Vecf3 const  pos{from_le(s.pos.x), from_le(s.pos.y), from_le(s.pos.z)};
        if(!in_active_section(pos, static_cast<u16>(from_le(s.bsp_flags))))
            continue;
        if(!placed.object)
            continue;
        Vecf3 const rot{from_le(s.rot.x), from_le(s.rot.y), from_le(s.rot.z)};
        place_object(
            c,
            placed.object->tag_id,
            spawn_transform(pos, rot),
            kind,
            net_id_of(kind, static_cast<u32>(placed.index)));
    }
}

/* Netgame weapons/equipment hang off item collections, not object palettes;
 * place the collection's first item */
static void place_netgame_items(
    blam::map_container<map_version> const& c,
    blam::scn::scenario<map_version> const* scn)
{
    auto equipment = scn->netgame.equipment.data(c.magic);
    if(equipment.has_error())
        return;
    for(u32 e = 0; e < equipment.value().size(); e++)
    {
        auto const& entry    = equipment.value()[e];
        auto const* coll_tag = blam::tag_at(c, entry.item.tag_id);
        if(!coll_tag || !coll_tag->matches(blam::tag_class_t::itmc))
            continue;
        auto coll =
            coll_tag->template data<blam::scn::item_collection>(c.magic);
        if(coll.has_error())
            continue;
        auto items = coll.value()->items.data(c.magic);
        if(items.has_error() || items.value().empty())
            continue;
        Vecf3 const pos{
            from_le(entry.pos.x), from_le(entry.pos.y), from_le(entry.pos.z)};
        place_object(
            c,
            items.value()[0].item.tag_id,
            spawn_transform(pos, {from_le(entry.facing), 0.f, 0.f}),
            kind_netgame_item,
            net_id_of(kind_netgame_item, e));
    }
}

/* The unit players spawn as (globals: multiplayer, else singleplayer) */
static blam::tag_index<> player_biped_id(
    blam::map_container<map_version> const& c)
{
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        if(!tg[i].matches(blam::tag_class_t::matg))
            continue;
        auto g = tg[i].template data<blam::globals::globals>(c.magic);
        if(g.has_error())
            return blam::tag_index<>::none();
        if(auto mp = g.value()->multiplayer.data(c.magic);
           !mp.has_error() && !mp.value().empty())
            return mp.value()[0].unit.tag_id;
        if(auto sp = g.value()->player.data(c.magic);
           !sp.has_error() && !sp.value().empty())
            return sp.value()[0].unit.tag_id;
        return blam::tag_index<>::none();
    }
    return blam::tag_index<>::none();
}

/* The player unit's HUD: its frame, and the shield and health meters, in
 * Halo's 640x480 HUD space */
struct hud_meter_t
{
    gx_hud::reticle_t look;
    Vecf3             low{1.f}, high{1.f}; // lit colour at empty and full
    f32               mult{1.f}, bias{0.f}, scale{0.f}, minimum{0.f};
};

struct unit_hud_t
{
    std::vector<gx_hud::reticle_t> frame;
    std::optional<hud_meter_t>     shield, health;
    Vecf3                          medium{1.f};
    f32                            max_cutoff{1.f}, min_cutoff{0.f};
    bool                           bands{false}; // health in three colours
};

static unit_hud_t g_unit_hud;
static Vecf2      g_vitality{1.f, 1.f}; // our body, shield

/* Our shield between the server's word on it, as the server runs it: a
 * while stunned after a hit, then back to full over the coll's recharge */
struct shield_recharge_t
{
    f32 stun{1.f}, recharge{2.f}; // s, the player biped's coll
    f32 wait{0.f};                // s, stunned yet
    f32 decay{0.f};               // over shield lost per second
};

static shield_recharge_t g_shield;

static void recharge_shield(f32 dt)
{
    f32& shield = g_vitality.y;
    if(g_vitality.x <= 0.f)
        return;
    if(shield > 1.f)
        shield = std::max(shield - g_shield.decay * dt, 1.f);
    else if(shield < 1.f && (g_shield.wait -= dt) <= 0.f)
        shield = std::min(shield + dt / g_shield.recharge, 1.f);
}

static Vecf3 color_of(blam::argb8_t c)
{
    return Vecf3(c.r, c.g, c.b) / 255.f;
}

/* Where an element of `size` has its top left on the 640x480 canvas:
 * corners keep to the title-safe frame */
static Vecf2 hud_corner(
    blam::unit_hud_interface::anchor_t anchor,
    blam::vec2i16                      offset,
    Vecf2                              size)
{
    using anchor_t = blam::unit_hud_interface::anchor_t;
    Vecf2 const canvas{640.f, 480.f}, inset{48.f, 36.f};
    Vecf2 const o = Vecf2(from_le(offset.x), from_le(offset.y)) +
                    (anchor == anchor_t::center ? Vecf2() : inset);
    Vecf2 at;
    switch(anchor)
    {
    case anchor_t::top_right:
        at = {canvas.x - o.x - size.x, o.y};
        break;
    case anchor_t::bottom_left:
        at = {o.x, canvas.y - o.y - size.y};
        break;
    case anchor_t::bottom_right:
        at = canvas - o - size;
        break;
    case anchor_t::center:
        at = canvas * .5f + o - size * .5f;
        break;
    default:
        at = o;
    }
    return at;
}

/* The same, as the centre-relative offset of the element's middle */
static Vecf2 hud_place(
    blam::unit_hud_interface::anchor_t anchor,
    blam::vec2i16                      offset,
    Vecf2                              size)
{
    return hud_corner(anchor, offset, size) + size * .5f - Vecf2(320.f, 240.f);
}

/* One HUD bitmap, placed; nothing for a blank colour or a missing bitmap */
template<typename Base, typename Ref>
static std::optional<gx_hud::reticle_t> hud_piece(
    blam::map_container<map_version> const& c,
    blam::unit_hud_interface::anchor_t      anchor,
    Base const&                             base,
    Ref const&                              bitmap,
    i16                                     sequence,
    Vecf3                                   color)
{
    using flags_t = blam::unit_hud_interface::background_base_t::scaling_flags_t;
    auto const frames = g_fx_lib.sheet(c, bitmap, from_le(sequence), 1);
    if(!frames.count)
        return std::nullopt;
    u32 const   frame = frames.first;
    auto const& uv    = g_fx_lib.frames[frame].uv;
    auto const* img   = g_fx_lib.images[frame];
    auto const  flags = static_cast<flags_t>(from_le(static_cast<u16>(base.scaling_flags)));
    bool const  high_res = (flags & flags_t::use_high_res_scale) != flags_t::none &&
                          (flags & flags_t::dont_scale_size) == flags_t::none;
    f32 const ws = from_le(base.width_scale), hs = from_le(base.height_scale);
    Vecf2 const size = Vecf2(uv.z - uv.x, uv.w - uv.y) *
                       Vecf2(from_le(img->isize.x), from_le(img->isize.y)) *
                       Vecf2(ws > 0.f ? ws : 1.f, hs > 0.f ? hs : 1.f) *
                       (high_res ? .5f : 1.f);
    return gx_hud::reticle_t{
        .frame  = frame,
        .size   = size,
        .offset = hud_place(anchor, base.anchor_offset, size),
        .color  = color,
    };
}

static void load_unit_hud(
    blam::map_container<map_version> const& c, blam::tag_t const& unit_tag)
{
    using blam::unit_hud_interface;
    auto u = unit_tag.template data<blam::scn::unit>(c.magic);
    if(u.has_error())
        return;
    auto huds = u.value()->hud_interfaces.data(c.magic);
    if(huds.has_error() || huds.value().empty())
        return;
    auto const* t = blam::tag_at(c, huds.value()[0].hud.tag_id);
    if(!t || !t->matches(blam::tag_class_t::unhi))
        return;
    auto hud = t->template data<unit_hud_interface>(c.magic);
    if(hud.has_error())
        return;
    auto const& h      = *hud.value();
    auto const  anchor = static_cast<unit_hud_interface::anchor_t>(
        from_le(static_cast<u16>(h.anchor)));
    auto blank = [](blam::argb8_t c) { return !c.r && !c.g && !c.b && !c.a; };
    for(auto const* bg : {&h.unit_hud_background,
                          &h.shield_panel_background,
                          &h.health_panel_background})
        if(!blank(bg->colors.default_color))
            if(auto piece = hud_piece(
                   c,
                   anchor,
                   *bg,
                   bg->interface_bitmap,
                   bg->sequence_index,
                   color_of(bg->colors.default_color)))
                g_unit_hud.frame.push_back(*piece);
    auto meter = [&](unit_hud_interface::meter_base_t const& m) {
        std::optional<hud_meter_t> out;
        if(auto piece = hud_piece(
               c, anchor, m, m.meter_bitmap, m.sequence_index, Vecf3(1.f)))
            out = hud_meter_t{
                .look    = *piece,
                .low     = color_of(m.color_at_minimum),
                .high    = color_of(m.color_at_maximum),
                .mult    = std::max<f32>(m.alpha_multiplier, 1.f),
                .bias    = m.alpha_bias,
                .scale   = static_cast<f32>(from_le(m.value_scale)),
                .minimum = m.minimum_meter_value,
            };
        if(out)
            out->look.empty = color_of(m.empty_color);
        return out;
    };
    g_unit_hud.shield     = meter(h.shield_panel_meter);
    g_unit_hud.health     = meter(h.health_panel_meter);
    g_unit_hud.medium     = color_of(h.medium_health_left_color);
    g_unit_hud.max_cutoff = from_le(h.max_color_health_fraction_cutoff);
    g_unit_hud.min_cutoff = from_le(h.min_color_health_fraction_cutoff);
    using mflags_t        = unit_hud_interface::meter_base_t::meter_flags_t;
    g_unit_hud.bands = (h.health_panel_meter.flags &
                        mflags_t::use_min_max_for_state_changes) != mflags_t::none;
    LOG("hud: %u frame pieces, shield %d, health %d",
        static_cast<unsigned>(g_unit_hud.frame.size()),
        g_unit_hud.shield.has_value(),
        g_unit_hud.health.has_value());
}

/* A meter at `value` (0..1): the alpha its texels must stay under to light,
 * as BlamGraphics reads the tag's multiplier and bias */
static gx_hud::reticle_t meter_at(hud_meter_t const& m, f32 value, std::optional<Vecf3> color = {})
{
    f32 const t     = std::clamp(value, 0.f, 1.f);
    f32 const units = t * (m.scale > 0.f ? m.scale : (255.f - m.bias) / m.mult);
    f32 const alpha = std::max(m.minimum, units * m.mult + m.bias);
    auto      out   = m.look;
    out.fill        = std::min(alpha, 255.f) / 255.f;
    out.color       = color ? *color : glm::mix(m.low, m.high, t);
    return out;
}

/* The unit HUD's pieces for a body and shield, in drawing order */
static void unit_hud_pieces(f32 body, f32 shield, std::vector<gx_hud::reticle_t>& out)
{
    out.insert(out.end(), g_unit_hud.frame.begin(), g_unit_hud.frame.end());
    if(g_unit_hud.shield)
        out.push_back(meter_at(*g_unit_hud.shield, std::min(shield, 1.f)));
    if(g_unit_hud.health)
    {
        std::optional<Vecf3> band;
        if(g_unit_hud.bands)
            band = body > g_unit_hud.max_cutoff   ? g_unit_hud.health->high
                   : body > g_unit_hud.min_cutoff ? g_unit_hud.medium
                                                  : g_unit_hud.health->low;
        out.push_back(meter_at(*g_unit_hud.health, body, band));
    }
}

/* The HUD digits: a frame per digit, and how far apart they go */
struct hud_digits_t
{
    std::array<u32, 10> frames{};
    Vecf2               cell{0.f}; // a digit's size on its sheet
    f32                 step{0.f}; // between digits on screen
    Vecf2               nudge{0.f};
};

static std::optional<hud_digits_t> g_digits;

/* A number field: right-aligned digits, as BlamGraphics lays them out */
struct hud_number_t
{
    Vecf2 corner{0.f}; // the field's first digit, top left
    Vecf2 scale{1.f};
    u8    width{1};
    bool  leading_zeros{false}, zoomed_only{false}, per_clip{false};
    Vecf3 color{1.f};
};

template<typename Numbers>
static std::optional<hud_number_t> hud_number(
    blam::unit_hud_interface::anchor_t anchor, Numbers const& n)
{
    using flags_t = blam::grenade_hud_interface::numbers_t::flags_t;
    using scale_t = blam::unit_hud_interface::background_base_t::scaling_flags_t;
    auto const& col = n.colors.default_color;
    if(!g_digits || (!col.r && !col.g && !col.b && !col.a))
        return std::nullopt;
    auto const sflags = static_cast<scale_t>(from_le(static_cast<u16>(n.scaling_flags)));
    bool const high_res = (sflags & scale_t::use_high_res_scale) != scale_t::none &&
                          (sflags & scale_t::dont_scale_size) == scale_t::none;
    f32 const ws = from_le(n.width_scale), hs = from_le(n.height_scale);
    Vecf2 const scale = Vecf2(ws > 0.f ? ws : 1.f, hs > 0.f ? hs : 1.f) * (high_res ? .5f : 1.f);
    u8 const    width = std::max<u8>(n.maximum_number_digits, 1);
    f32 const   step  = g_digits->step * scale.x;
    Vecf2 const at    = hud_corner(anchor, n.anchor_offset, Vecf2(step, g_digits->cell.y * scale.y)) -
                     Vecf2(step * (width - 1), 0.f) + g_digits->nudge * scale;
    return hud_number_t{
        .corner        = at,
        .scale         = scale,
        .width         = width,
        .leading_zeros = (n.flags & flags_t::show_leading_zeros) != flags_t::none,
        .zoomed_only   = (n.flags & flags_t::only_show_when_zoomed) != flags_t::none,
        .color         = color_of(col),
    };
}

static void number_pieces(
    hud_number_t const& n, i32 value, std::vector<gx_hud::reticle_t>& out)
{
    if(!g_digits)
        return;
    std::string text = std::to_string(std::max(value, 0));
    if(text.size() > n.width)
        text = std::string(n.width, '9');
    if(n.leading_zeros)
        text.insert(0, n.width - text.size(), '0');
    f32 const   step = g_digits->step * n.scale.x;
    Vecf2 const size = g_digits->cell * n.scale;
    for(size_t i = 0; i < text.size(); i++)
    {
        Vecf2 const min = n.corner + Vecf2(step * (n.width - text.size() + i), 0.f);
        out.push_back({
            .frame  = g_digits->frames[text[i] - '0'],
            .size   = size,
            .offset = min + size * .5f - Vecf2(320.f, 240.f),
            .color  = n.color,
        });
    }
}

static void load_digits(blam::map_container<map_version> const& c)
{
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        if(!tg[i].matches(blam::tag_class_t::matg))
            continue;
        auto g = tg[i].template data<blam::globals::globals>(c.magic);
        if(g.has_error())
            return;
        auto bitmaps = g.value()->interface.data(c.magic);
        if(bitmaps.has_error() || bitmaps.value().empty())
            return;
        auto const* t = blam::tag_at(c, bitmaps.value()[0].hud_digits_definition.tag_id);
        if(!t || !t->matches(blam::tag_class_t::hud))
            return;
        auto d = t->template data<blam::hud_number>(c.magic);
        if(d.has_error())
            return;
        auto const& def    = *d.value();
        auto const  frames = g_fx_lib.sheet(c, def.digits_bitmap, 0, 1);
        if(!frames.count)
            return;
        hud_digits_t out;
        auto const& first = g_fx_lib.frames[frames.first];
        auto const* img   = g_fx_lib.images[frames.first];
        Vecf2 const whole = Vecf2(first.uv.z - first.uv.x, first.uv.w - first.uv.y) *
                            Vecf2(from_le(img->isize.x), from_le(img->isize.y));
        out.cell  = {static_cast<f32>(def.bitmap_digit_width), whole.y};
        out.step  = def.screen_digit_width;
        out.nudge = {static_cast<f32>(def.x_offset), static_cast<f32>(def.y_offset)};
        if(frames.count >= 10)
            for(u32 d = 0; d < 10; d++)
                out.frames[d] = frames.first + d;
        else
        {
            // One strip, digits side by side
            f32 const du = (first.uv.z - first.uv.x) * out.cell.x / std::max(whole.x, 1.f);
            for(u32 d = 0; d < 10; d++)
                out.frames[d] = g_fx_lib.add_frame(
                    img,
                    {first.uv.x + du * d, first.uv.y, first.uv.x + du * (d + 1), first.uv.w});
        }
        g_digits = out;
        return;
    }
}

/* HUD messages: the hudg's font, icons and message text, drawn from its
 * anchor as BlamGraphics lays them out */
struct hud_icon_t
{
    u32   frame{0};
    Vecf2 size{0.f}, offset{0.f}; // offset from the top of the line
    f32   advance{0.f};
    std::optional<Vecf3> color;   // its own, else the icon colour
};

struct hud_text_t
{
    blam::hud_message_text const* messages{nullptr};
    blam::map_ptr                 magic{};
    std::vector<hud_icon_t>       icons; // made at load, indexed below
    std::vector<i32>              buttons; // hudg button -> icons, -1 none
    Vecf2                         at{0.f}; // canvas
    Vecf3                         text_color{1.f}, icon_color{1.f};
    blam::tagref_typed_t<blam::tag_class_t::bitm> icon_bitmap{};
    std::vector<std::u16string>   icon_texts; // the hudg's alternate icon text
};

static hud_text_t                g_hud_text;
static gx_text::font_t           g_font;
static std::map<char16_t, u32>   g_glyph_frames; // in g_fx_lib.frames

/* A sprite of the hudg's message icons, placed and spaced as it says */
static std::optional<hud_icon_t> hud_icon(
    blam::map_container<map_version> const& c,
    i16                                     sequence,
    i16                                     width_offset,
    blam::vec2i16                           offset,
    blam::argb8_t                           color,
    u8                                      flags)
{
    using flags_t = blam::hud_globals::button_icon_t::flags_t;
    i16 const seq = from_le(sequence);
    if(seq < 0)
        return std::nullopt;
    auto const frames = g_fx_lib.sheet(c, g_hud_text.icon_bitmap, seq, 1);
    if(!frames.count)
        return std::nullopt;
    u32 const   frame = frames.first;
    auto const& uv    = g_fx_lib.frames[frame].uv;
    auto const* img   = g_fx_lib.images[frame];
    Vecf2 const size  = Vecf2(uv.z - uv.x, uv.w - uv.y) *
                       Vecf2(from_le(img->isize.x), from_le(img->isize.y));
    auto has = [flags](flags_t f) { return (flags & static_cast<u8>(f)) != 0; };
    f32 const width = from_le(width_offset);
    hud_icon_t out{
        .frame   = frame,
        .size    = size,
        .offset  = {from_le(offset.x), from_le(offset.y)},
        .advance = has(flags_t::width_offset_is_absolute_icon_width) ? width : size.x + width,
    };
    if(has(flags_t::override_default_color))
        out.color = color_of(color);
    return out;
}

static void load_hud_text(blam::map_container<map_version> const& c)
{
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        if(!tg[i].matches(blam::tag_class_t::matg))
            continue;
        auto g = tg[i].template data<blam::globals::globals>(c.magic);
        if(g.has_error())
            return;
        auto bitmaps = g.value()->interface.data(c.magic);
        if(bitmaps.has_error() || bitmaps.value().empty())
            return;
        auto const* t = blam::tag_at(c, bitmaps.value()[0].hud_globals.tag_id);
        if(!t || !t->matches(blam::tag_class_t::hudg))
            return;
        auto h = t->template data<blam::hud_globals>(c.magic);
        if(h.has_error())
            return;
        auto const& hudg = *h.value();
        bool const  mp   = from_le(c.map->map_type) == blam::maptype_t::multiplayer;
        if(!g_font.build(c, (mp ? hudg.multi_player_font : hudg.single_player_font).tag_id))
            return;
        auto const argb = [](Vecf4 const& v) {
            return Vecf3(from_le(v.y), from_le(v.z), from_le(v.w));
        };
        g_hud_text.text_color  = argb(hudg.text_color);
        g_hud_text.icon_color  = argb(hudg.icon_color);
        g_hud_text.icon_bitmap = hudg.icon_bitmap;
        g_hud_text.at          = hud_corner(
            static_cast<blam::unit_hud_interface::anchor_t>(from_le(static_cast<u16>(hudg.anchor))),
            hudg.placement.anchor_offset,
            Vecf2(0.f));
        if(auto const* m = blam::tag_at(c, hudg.hud_messages.tag_id);
           m && m->matches(blam::tag_class_t::hmt))
            if(auto hmt = m->template data<blam::hud_message_text>(c.magic); !hmt.has_error())
            {
                g_hud_text.messages = hmt.value();
                g_hud_text.magic    = c.magic;
            }
        if(auto const* s = blam::tag_at(c, hudg.alternate_icon_text.tag_id);
           s && s->matches(blam::tag_class_t::ustr))
            if(auto list = s->template data<blam::ui::unicode_string_list>(c.magic);
               !list.has_error())
                if(auto subs = list.value()->data.data(c.magic); !subs.has_error())
                    for(auto const& sub : subs.value())
                    {
                        auto& text = g_hud_text.icon_texts.emplace_back();
                        if(auto str = sub.str(c.magic); !str.has_error())
                            for(char16_t ch : str.value())
                                if(char16_t const native = from_le(ch); native)
                                    text.push_back(native);
                    }
        if(auto buttons = hudg.button_icons.data(c.magic); !buttons.has_error())
            for(auto const& b : buttons.value())
            {
                auto icon = hud_icon(
                    c, b.sequence_index, b.width_offset, b.offset, b.color, static_cast<u8>(b.flags));
                g_hud_text.buttons.push_back(icon ? static_cast<i32>(g_hud_text.icons.size()) : -1);
                if(icon)
                    g_hud_text.icons.push_back(*icon);
            }
        LOG("hud: font of %d px lines, %u button icons, messages %d",
            static_cast<int>(g_font.line),
            static_cast<unsigned>(g_hud_text.icons.size()),
            g_hud_text.messages != nullptr);
        return;
    }
}

/* Its glyphs into the effects library, once its texture is made */
static void register_glyphs()
{
    if(!g_font.texture)
        return;
    for(char16_t ch = 32; ch < 127; ch++)
        if(auto const* g = g_font.glyph(ch))
        {
            g_glyph_frames[ch] = static_cast<u32>(g_fx_lib.frames.size());
            g_fx_lib.frames.push_back({g_font.texture, g->uv});
        }
}

/* What fills a message's value icons: an icon, or text */
struct hud_value_t
{
    std::optional<hud_icon_t> icon;
    std::u16string            text;
};

/* A message of the hud's, as glyphs and icons from its anchor; values fill
 * the icons past the game actions */
static void message_pieces(
    std::string_view                  name,
    std::span<hud_value_t const>      values,
    std::vector<gx_hud::reticle_t>&   out)
{
    // Icons past the hudg's buttons are game actions, then given values
    constexpr i32 first_action = 18, first_value = 32;
    static constexpr std::array<i8, 14> action_buttons{
        2, 6, 7, 5, 0, 1, 3, -1, -1, 14, -1, -1, 16, 17};
    auto const* hmt = g_hud_text.messages;
    if(!hmt)
        return;
    auto const& magic    = g_hud_text.magic;
    auto        messages = hmt->messages.data(magic);
    auto        elements = hmt->elements.data(magic);
    auto        text     = hmt->text(magic);
    if(messages.has_error() || elements.has_error() || text.has_error())
        return;
    auto const message = std::find_if(
        messages.value().begin(), messages.value().end(),
        [name](auto const& m) { return m.name.str() == name; });
    if(message == messages.value().end())
        return;
    using type_t = blam::hud_message_text::element_t::type_t;
    Vecf2 pen = g_hud_text.at + Vecf2(0.f, g_font.ascend);
    auto  put = [&](u32 frame, Vecf2 min, Vecf2 size, Vecf3 color) {
        out.push_back({
            .frame  = frame,
            .size   = size,
            .offset = min + size * .5f - Vecf2(320.f, 240.f),
            .color  = color,
        });
    };
    auto glyphs = [&](char16_t ch) {
        if(auto const* g = g_font.glyph(ch))
        {
            if(auto f = g_glyph_frames.find(ch); f != g_glyph_frames.end() && g->size.x > 0)
                put(f->second, pen - g->origin, g->size, g_hud_text.text_color);
            pen.x += g->advance;
        }
    };
    size_t at = static_cast<size_t>(std::max<i16>(from_le(message->text_start), 0));
    for(i32 i = 0; i < message->element_count; i++)
    {
        size_t const e = static_cast<size_t>(from_le(message->element_start)) + i;
        if(e >= elements.value().size())
            break;
        auto const& element = elements.value()[e];
        if(element.type == type_t::text)
        {
            size_t const n = static_cast<size_t>(std::max<i8>(element.data, 0));
            for(size_t k = 0; k < n && at + k < text.value().size(); k++)
            {
                char16_t const ch = from_le(text.value()[at + k]);
                if(ch == u'\0')
                    break;
                glyphs(ch);
            }
            at += n;
            continue;
        }
        i32 const          icon = element.data;
        hud_icon_t const*  run  = nullptr;
        if(icon >= first_value)
        {
            if(static_cast<size_t>(icon - first_value) >= values.size())
                continue;
            auto const& value = values[icon - first_value];
            if(!value.icon)
            {
                for(char16_t ch : value.text)
                    glyphs(ch);
                continue;
            }
            run = &*value.icon;
        } else
        {
            i32 const button = icon >= first_action
                                   ? (static_cast<size_t>(icon - first_action) < action_buttons.size()
                                          ? action_buttons[icon - first_action]
                                          : -1)
                                   : icon;
            if(button >= 0 && static_cast<size_t>(button) < g_hud_text.buttons.size() &&
               g_hud_text.buttons[button] >= 0)
                run = &g_hud_text.icons[g_hud_text.buttons[button]];
        }
        if(!run)
            continue;
        put(run->frame,
            Vecf2(pen.x, pen.y - g_font.ascend) + run->offset,
            run->size,
            run->color.value_or(g_hud_text.icon_color));
        pen.x += run->advance;
    }
}

/* A weapon's HUD: what stays, meters and numbers of its rounds, down its
 * chain of HUDs */
struct weapon_hud_t
{
    using attached_t = blam::weapon_hud_interface::attached_to_t;
    std::vector<gx_hud::reticle_t> statics;
    std::vector<std::pair<hud_meter_t, attached_t>>  meters;
    std::vector<std::pair<hud_number_t, attached_t>> numbers;
    f32 loaded_max{1.f}, total_max{1.f};
};

static std::map<blam::tag_index<>, weapon_hud_t> g_weapon_huds; // by weap
// Frames whose textures wait for their weapon to be held: every weapon's HUD
// at once is more than a big map has room for
static std::map<u32, blam::bitm::image_t const*> g_lazy_frames;

static std::optional<hud_meter_t> hud_meter(
    blam::map_container<map_version> const&     c,
    blam::unit_hud_interface::anchor_t          anchor,
    blam::unit_hud_interface::meter_base_t const& m)
{
    std::optional<hud_meter_t> out;
    if(auto piece = hud_piece(c, anchor, m, m.meter_bitmap, m.sequence_index, Vecf3(1.f)))
        out = hud_meter_t{
            .look    = *piece,
            .low     = color_of(m.color_at_minimum),
            .high    = color_of(m.color_at_maximum),
            .mult    = std::max<f32>(m.alpha_multiplier, 1.f),
            .bias    = m.alpha_bias,
            .scale   = static_cast<f32>(from_le(m.value_scale)),
            .minimum = m.minimum_meter_value,
        };
    if(out)
        out->look.empty = color_of(m.empty_color);
    return out;
}

static weapon_hud_t weapon_hud_of(
    blam::map_container<map_version> const& c, blam::tag_index<> hud)
{
    using wphi_t = blam::weapon_hud_interface;
    using map_t  = wphi_t::use_on_map_type_t;
    bool const multiplayer =
        from_le(c.map->map_type) == blam::maptype_t::multiplayer;
    auto here = [multiplayer](map_t on) {
        on = from_le(on);
        return on == map_t::any || (on == map_t::multiplayer) == multiplayer;
    };
    weapon_hud_t out;
    for(u32 depth = 0; depth < 4; depth++)
    {
        auto const* t = blam::tag_at(c, hud);
        if(!t || !t->matches(blam::tag_class_t::wphi))
            break;
        auto w = t->template data<wphi_t>(c.magic);
        if(w.has_error())
            break;
        auto const& wphi   = *w.value();
        hud                = wphi.child_hud.tag_id;
        auto const  anchor = static_cast<blam::unit_hud_interface::anchor_t>(
            from_le(static_cast<u16>(wphi.screen_alignment.anchor)));
        if(auto statics = wphi.screen_alignment.static_elements.data(c.magic);
           !statics.has_error())
            for(auto const& el : statics.value())
            {
                auto const& bg  = el.background;
                auto const& col = bg.colors.default_color;
                if(!here(el.can_use_on_map_type) || (!col.r && !col.g && !col.b && !col.a))
                    continue;
                if(auto piece = hud_piece(
                       c, anchor, bg, bg.interface_bitmap, bg.sequence_index, color_of(col)))
                {
                    g_lazy_frames[piece->frame] = nullptr;
                    out.statics.push_back(*piece);
                }
            }
        if(auto meters = wphi.meter_elements.data(c.magic); !meters.has_error())
            for(auto const& el : meters.value())
                if(here(el.can_use_on_map_type))
                    if(auto m = hud_meter(c, anchor, el.meter))
                    {
                        g_lazy_frames[m->look.frame] = nullptr;
                        out.meters.push_back({*m, from_le(el.state_attached_to)});
                    }
        if(auto numbers = wphi.number_elements.data(c.magic); !numbers.has_error())
            for(auto const& el : numbers.value())
                if(here(el.can_use_on_map_type))
                    if(auto n = hud_number(anchor, el.number))
                    {
                        using wflags_t = decltype(el.number.weapon_flags);
                        n->per_clip = (static_cast<wflags_t>(from_le(static_cast<u16>(el.number.weapon_flags))) &
                                       wflags_t::divide_number_by_clip_size) != wflags_t::none;
                        out.numbers.push_back({*n, from_le(el.state_attached_to)});
                    }
    }
    return out;
}

/* A grenade kind's HUD: its panel and the count of them */
struct grenade_hud_t
{
    std::vector<gx_hud::reticle_t> statics;
    std::optional<hud_number_t>    count;
};

static std::vector<grenade_hud_t> g_grenade_huds; // by globals' grenade order

static void load_grenade_huds(blam::map_container<map_version> const& c)
{
    using grhi_t = blam::grenade_hud_interface;
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        if(!tg[i].matches(blam::tag_class_t::matg))
            continue;
        auto g = tg[i].template data<blam::globals::globals>(c.magic);
        if(g.has_error())
            return;
        auto grenades = g.value()->grenades.data(c.magic);
        if(grenades.has_error())
            return;
        for(auto const& gr : grenades.value())
        {
            auto& out = g_grenade_huds.emplace_back();
            auto const* t = blam::tag_at(c, gr.hud_interface.tag_id);
            if(!t || !t->matches(blam::tag_class_t::grhi))
                continue;
            auto h = t->template data<grhi_t>(c.magic);
            if(h.has_error())
                continue;
            auto const& hud    = *h.value();
            auto const  anchor = static_cast<blam::unit_hud_interface::anchor_t>(
                from_le(static_cast<u16>(hud.anchor)));
            for(auto const* bg : {&hud.grenade_hud_background, &hud.total_grenades_background})
            {
                auto const& col = bg->colors.default_color;
                if(col.r || col.g || col.b || col.a)
                    if(auto piece = hud_piece(
                           c, anchor, *bg, bg->interface_bitmap, bg->sequence_index, color_of(col)))
                        out.statics.push_back(*piece);
            }
            out.count = hud_number(anchor, hud.total_grenades_numbers);
        }
        return;
    }
}

/* What we carry, as the server last said */
static gx_net::equipment_t g_own_equipment{};

/* The held weapon's HUD and the chosen grenade's, for what we carry */
static void weapon_hud_pieces(std::vector<gx_hud::reticle_t>& out)
{
    using attached_t = weapon_hud_t::attached_t;
    auto const& e = g_own_equipment;
    if(auto hud = g_weapon_huds.find(e.held); hud != g_weapon_huds.end())
    {
        auto const& w = hud->second;
        auto value = [&](attached_t to, bool fraction) -> f32 {
            switch(to)
            {
            case attached_t::total_ammo:
                return fraction ? e.reserve[0] / w.total_max : e.reserve[0];
            case attached_t::loaded_ammo:
                return fraction ? e.loaded[0] / w.loaded_max : e.loaded[0];
            case attached_t::secondary_weapon_total_ammo:
                return e.reserve[1];
            case attached_t::secondary_weapon_loaded_ammo:
                return e.loaded[1];
            case attached_t::age:
                return fraction ? 1.f : 100.f; // not sent: a full battery
            default:
                return 0.f; // heat isn't sent
            }
        };
        auto counts = [](attached_t to) {
            return to == attached_t::total_ammo || to == attached_t::loaded_ammo ||
                   to == attached_t::secondary_weapon_total_ammo ||
                   to == attached_t::secondary_weapon_loaded_ammo;
        };
        out.insert(out.end(), w.statics.begin(), w.statics.end());
        for(auto const& [m, to] : w.meters)
        {
            // Rounds light one texel step each; the rest are fractions
            f32 const v = value(to, !counts(to));
            out.push_back(counts(to) ? meter_at(m, v / std::max(m.scale > 0.f ? m.scale : (255.f - m.bias) / m.mult, 1.f))
                                     : meter_at(m, v));
        }
        for(auto const& [n, to] : w.numbers)
        {
            if(n.zoomed_only)
                continue;
            f32 v = value(to, false);
            if(n.per_clip)
                v = std::ceil(v / std::max(w.loaded_max, 1.f));
            number_pieces(n, static_cast<i32>(v), out);
        }
    }
    if(e.grenade_type < g_grenade_huds.size())
    {
        auto const& g = g_grenade_huds[e.grenade_type];
        out.insert(out.end(), g.statics.begin(), g.statics.end());
        if(g.count)
            number_pieces(*g.count, e.grenades[e.grenade_type], out);
    }
}

static std::vector<gx_hud::reticle_t> reticles_of(
    blam::map_container<map_version> const& c, blam::tag_index<> hud);

static void load_menu_music(blam::map_container<map_version> const& c);

static std::optional<std::pair<Matf4, i32>> bind_marker(
    blam::map_container<map_version> const& c,
    blam::tag_index<>                       mod2_id,
    std::string_view                        marker);

static void build_catalog(blam::map_container<map_version> const& c)
{
    for(auto const& ref : g_background_refs)
        g_backgrounds.push_back(g_fx_lib.bank.background(c, ref));
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        auto const& t    = tg[i];
        bool const  weap = t.matches(blam::tag_class_t::weap);
        bool const  proj = t.matches(blam::tag_class_t::proj);
        // What a server may spawn; scenery stays the map's
        if(!weap && !proj && !t.matches(blam::tag_class_t::eqip) &&
           !t.matches(blam::tag_class_t::garb) &&
           !t.matches(blam::tag_class_t::vehi) &&
           !t.matches(blam::tag_class_t::bipd))
            continue;
        auto obj = t.template data<blam::scn::object>(c.magic);
        if(obj.has_error())
            continue;
        catalog_entry e;
        e.model = obj.value()->model.tag_id;
        if(blam::tag_at(c, e.model) && !g_models.contains(e.model))
            load_model_cpu(c, e.model);
        if(weap)
            if(auto w = t.template data<blam::scn::weapon>(c.magic);
               !w.has_error())
            {
                if(auto tr = w.value()->triggers.data(c.magic);
                   !tr.has_error() && !tr.value().empty())
                {
                    e.projectile = tr.value()[0].projectile.tag_id;
                    if(auto fe = tr.value()[0].firing_effects.data(c.magic);
                       !fe.has_error() && !fe.value().empty())
                    {
                        e.fire_sounds =
                            g_fx_lib.sounds_of(c, fe.value()[0].firing_effect);
                        e.fire_effect = g_fx_lib.without_blend(
                            g_fx_lib.effect(c, fe.value()[0].firing_effect),
                            gx_sprites::blend_t::alpha);
                    }
                }
                e.label    = std::string(w.value()->label.str());
                e.muzzle   = bind_marker(c, e.model, "primary trigger");
                e.reticles = reticles_of(c, w.value()->hud_interface.tag_id);
                if(auto const* ht = blam::tag_at(c, w.value()->hud_interface.tag_id);
                   ht && ht->matches(blam::tag_class_t::wphi))
                    if(auto wphi = ht->template data<blam::weapon_hud_interface>(c.magic);
                       !wphi.has_error())
                        if(auto const& mi = wphi.value()->messaging_information;
                           auto icon = hud_icon(
                               c,
                               mi.sequence_index,
                               mi.width_offset,
                               mi.offset_from_reference_corner,
                               mi.override_icon_color,
                               static_cast<u8>(mi.flags)))
                        {
                            e.pickup_icon = static_cast<u32>(g_hud_text.icons.size());
                            g_hud_text.icons.push_back(*icon);
                        }
                auto hud   = weapon_hud_of(c, w.value()->hud_interface.tag_id);
                if(auto tr = w.value()->triggers.data(c.magic);
                   !tr.has_error() && !tr.value().empty())
                    if(auto mags = w.value()->magazines.data(c.magic); !mags.has_error())
                        if(i16 const m = from_le(tr.value()[0].magazine);
                           m >= 0 && static_cast<size_t>(m) < mags.value().size())
                        {
                            hud.loaded_max = std::max<f32>(from_le(mags.value()[m].rounds_loaded_maximum), 1.f);
                            hud.total_max = std::max<f32>(from_le(mags.value()[m].rounds_reserved_maximum), 1.f);
                        }
                g_weapon_huds[t.tag_id] = std::move(hud);
            }
        if(proj)
            if(auto pr = t.template data<blam::scn::projectile>(c.magic);
               !pr.has_error())
            {
                auto const& p = *pr.value();
                e.speed       = from_le(p.initial_velocity) * 30.f;
                e.gravity     = from_le(p.air_gravity_scale);
                e.fuse        = {from_le(p.timer.x), from_le(p.timer.y)};
                e.fuse_starts = from_le(p.detonation_timer_starts);
                // Off the ground, as BlamGraphics: the dirt response stands
                // in, as the collision BSP isn't resolved to its materials
                if(auto rs = p.material_responses.data(c.magic);
                   !rs.has_error() && !rs.value().empty())
                {
                    auto const& r = rs.value()[0];
                    e.bounces     = from_le(r.default_response) ==
                                blam::scn::projectile::response_t::reflect;
                    e.keep_along  = 1.f - from_le(r.parallel_friction);
                    e.keep_across = 1.f - from_le(r.perpendicular_friction);
                }
                if(auto as = p.attachments.data(c.magic); !as.has_error())
                    for(auto const& a : as.value())
                        if(!e.volume)
                            e.volume = g_fx_lib.volume(c, a.type);
                if(auto ws = p.widgets.data(c.magic); !ws.has_error())
                    for(auto const& w : ws.value())
                        if(!e.volume)
                            e.volume = g_fx_lib.volume(c, w.widget);
                e.detonation = g_fx_lib.effect(c, p.detonation_effect);
                // Else what it does to the ground
                if(auto rs = p.material_responses.data(c.magic);
                   !e.detonation && !rs.has_error())
                    for(auto const& r : rs.value())
                        if(!e.detonation)
                            e.detonation = g_fx_lib.effect(c, r.default_effect);
                // Its smoke draws as a dark disc: sparks and flash only
                e.detonation = g_fx_lib.without_blend(
                    e.detonation, gx_sprites::blend_t::alpha);
            }
        g_catalog[t.tag_id] = e;
    }
    LOG("catalog: %u vehicles, bipeds, weapons, equipment and projectiles",
        static_cast<unsigned>(g_catalog.size()));
    LOG("hud: %u weapons have crosshairs",
        static_cast<unsigned>(std::count_if(
            g_catalog.begin(), g_catalog.end(), [](auto const& e) {
                return !e.second.reticles.empty();
            })));
    LOG("effects: %u effects, %u particles, %u light volumes, %u frames",
        static_cast<unsigned>(g_fx_lib.effects.size()),
        static_cast<unsigned>(g_fx_lib.particles.size()),
        static_cast<unsigned>(g_fx_lib.volumes.size()),
        static_cast<unsigned>(g_fx_lib.frames.size()));
}

/* A weapon's aiming crosshairs, unzoomed, from its HUD and the HUDs it
 * inherits; their frames go into the effects library */
static std::vector<gx_hud::reticle_t> reticles_of(
    blam::map_container<map_version> const& c, blam::tag_index<> hud)
{
    using wphi_t      = blam::weapon_hud_interface;
    using crosshair_t = wphi_t::crosshair_t;
    using overlay_t   = wphi_t::crosshair_overlay_t;
    using map_t       = wphi_t::use_on_map_type_t;
    using scale_t =
        blam::unit_hud_interface::background_base_t::scaling_flags_t;

    bool const multiplayer =
        from_le(c.map->map_type) == blam::maptype_t::multiplayer;
    std::vector<gx_hud::reticle_t> out;
    for(u32 depth = 0; depth < 4; depth++)
    {
        auto const* t = blam::tag_at(c, hud);
        if(!t || !t->matches(blam::tag_class_t::wphi))
            break;
        auto w = t->template data<wphi_t>(c.magic);
        if(w.has_error())
            break;
        auto const& wphi = *w.value();
        hud              = wphi.child_hud.tag_id;
        auto crosshairs  = wphi.crosshairs.data(c.magic);
        if(crosshairs.has_error())
            continue;
        for(auto const& ch : crosshairs.value())
        {
            auto const on = from_le(ch.can_use_on_map_type);
            if(from_le(ch.crosshair_type) !=
                   crosshair_t::crosshair_type_t::aim ||
               (on != map_t::any && (on == map_t::multiplayer) != multiplayer))
                continue;
            auto overlays = ch.crosshair_overlays.data(c.magic);
            if(overlays.has_error())
                continue;
            for(auto const& ov : overlays.value())
            {
                auto const& col = ov.colors.default_color;
                if((from_le(ov.flags) &
                    overlay_t::flags_t::show_only_when_zoomed) !=
                       overlay_t::flags_t::none ||
                   (col.r | col.g | col.b) == 0)
                    continue;
                auto const frames = g_fx_lib.sheet(
                    c, ch.crosshair_bitmap, from_le(ov.sequence_index), 1);
                if(!frames.count)
                    continue;
                auto const*     img = g_fx_lib.images[frames.first];
                glm::vec4 const uv  = g_fx_lib.frames[frames.first].uv;
                glm::vec2 const px{
                    from_le(img->isize.x), from_le(img->isize.y)};
                glm::vec2 scale{
                    from_le(ov.width_scale), from_le(ov.height_scale)};
                scale = glm::vec2{
                    scale.x > 0.f ? scale.x : 1.f,
                    scale.y > 0.f ? scale.y : 1.f};
                auto const flags = from_le(ov.scaling_flags);
                if((flags & scale_t::use_high_res_scale) != scale_t::none &&
                   (flags & scale_t::dont_scale_size) == scale_t::none)
                    scale *= .5f;
                out.push_back({
                    .frame = frames.first,
                    .size  = glm::vec2{uv.z - uv.x, uv.w - uv.y} * px * scale,
                    .offset =
                        {from_le(ov.anchor_offset.x),
                         from_le(ov.anchor_offset.y)},
                    .color = glm::vec3{col.r, col.g, col.b} / 255.f,
                });
            }
        }
    }
    return out;
}

/* Where a model's marker sits in its bind pose, model space: the marker in
 * its node, up the node's parents. Also the node it hangs off */
static std::optional<std::pair<Matf4, i32>> bind_marker(
    blam::map_container<map_version> const& c,
    blam::tag_index<>                       mod2_id,
    std::string_view                        marker)
{
    auto const* t = blam::tag_at(c, mod2_id);
    if(!t)
        return std::nullopt;
    auto hdr = t->template data<blam::mod2::header<map_version>>(c.magic);
    if(hdr.has_error())
        return std::nullopt;
    auto markers = hdr.value()->markers.data(c.magic);
    auto bones   = hdr.value()->bones.data(c.magic);
    if(markers.has_error() || bones.has_error())
        return std::nullopt;
    auto v3 = [](Vecf3 const& v) {
        return Vecf3{from_le(v.x), from_le(v.y), from_le(v.z)};
    };
    // mod2 rotations are stored conjugated
    auto rotation = [](f32 x, f32 y, f32 z, f32 w) {
        return glm::mat4_cast(
            glm::conjugate(
                Quatf(from_le(w), from_le(x), from_le(y), from_le(z))));
    };
    for(auto const& m : markers.value())
    {
        std::string_view const name(
            m.name.data.data(),
            strnlen(m.name.data.data(), m.name.data.size()));
        if(name != marker)
            continue;
        auto inst = m.instances.data(c.magic);
        if(inst.has_error() || inst.value().empty())
            return std::nullopt;
        auto const& in = inst.value()[0];
        Matf4       xf =
            glm::translate(Matf4{1.f}, v3(in.position)) *
            rotation(
                in.rotation.x, in.rotation.y, in.rotation.z, in.rotation.w);
        for(i32 node = in.node_idx;
            node >= 0 && static_cast<u32>(node) < bones.value().size();)
        {
            auto const& b = bones.value()[node];
            xf            = glm::translate(Matf4{1.f}, v3(b.translation)) *
                 rotation(
                     b.rotation.x, b.rotation.y, b.rotation.z, b.rotation.w) *
                 xf;
            u16 const parent = from_le(b.parent);
            node = parent == blam::mod2::bone::invalid_bone ? -1 : parent;
        }
        return std::pair{xf, static_cast<i32>(in.node_idx)};
    }
    return std::nullopt;
}

/* Where the player biped's "right hand" marker sits in its bind pose */
static void load_hand_marker(
    blam::map_container<map_version> const& c, blam::tag_index<> mod2_id)
{
    auto const hand = bind_marker(c, mod2_id, "right hand");
    if(!hand)
        return;
    std::tie(g_hand, g_hand_node) = *hand;
    LOG("hand marker at %d,%d,%d cm",
        int(g_hand[3].x * 100),
        int(g_hand[3].y * 100),
        int(g_hand[3].z * 100));
}

/* A vehicle's seats: the label picking the rider's animations, and where
 * the rider's body goes, vehicle space */
struct seat_place_t
{
    std::string          label;
    Matf4                at{1.f};
    Matf4                entry{1.f};  // where it's got into
    std::optional<Matf4> camera;      // the rider's eye, if the seat has one
    u32                  flags{0};    // blam::scn::unit::seat_t::seat_flags_t
    i16                  hud_text{-1}; // its role in the hudg's icon text
};

static std::map<blam::tag_index<>, std::vector<seat_place_t>> g_vehicle_seats;
static std::map<blam::tag_index<>, i16> g_vehicle_names; // in the icon text
static std::set<std::string> g_seat_labels;

static void load_seats(blam::map_container<map_version> const& c)
{
    for(auto const& [id, entry] : g_catalog)
    {
        auto const* t = blam::tag_at(c, id);
        if(!t || !t->matches(blam::tag_class_t::vehi) ||
           g_vehicle_seats.contains(entry.model))
            continue;
        auto u = t->template data<blam::scn::unit>(c.magic);
        if(u.has_error())
            continue;
        auto seats = u.value()[0].seats.data(c.magic);
        if(seats.has_error())
            continue;
        auto& out = g_vehicle_seats[entry.model];
        g_vehicle_names[entry.model] = from_le(u.value()[0].export_.hud_msg.index);
        for(auto const& s : seats.value())
        {
            seat_place_t place{std::string(s.label.str())};
            std::string const marker(s.marker_name.str());
            if(auto at = bind_marker(c, entry.model, marker))
                place.at = at->first;
            place.entry = place.at;
            if(auto in = bind_marker(c, entry.model, marker + " enter"))
                place.entry = in->first;
            if(auto eye = bind_marker(c, entry.model, s.camera_marker_name.str()))
                place.camera = eye->first;
            place.flags    = from_le(static_cast<u32>(s.flags));
            place.hud_text = from_le(s.hud_text_message_index);
            g_seat_labels.insert(place.label);
            out.push_back(std::move(place));
        }
    }
    LOG("vehicles: %u with seats, %u seat kinds",
        static_cast<unsigned>(g_vehicle_seats.size()),
        static_cast<unsigned>(g_seat_labels.size()));
}

/* The seat the server put us in */
struct own_ride_t
{
    size_t vehicle; // g_objects
    u32    vehicle_net;
    i16    seat;
};
static std::optional<own_ride_t> g_ride;
static bool  g_use_pressed = false; // A pressed: board the offered seat, or leave
static Vecf2 g_drive{0.f};          // throttle, steer

/* A seat use would board, as the server offers it: free, entry point
 * within reach of the feet */
struct seat_offer_t
{
    size_t vehicle;
    u32    vehicle_net;
    i16    seat;
    Vecf3  entry;
};
static std::optional<seat_offer_t> g_seat_offer; // the last drawn frame's

static seat_place_t const* seat_of(size_t vehicle, i16 seat)
{
    if(vehicle >= g_objects.size())
        return nullptr;
    auto seats = g_vehicle_seats.find(g_objects[vehicle].model_id);
    if(seats == g_vehicle_seats.end() || seat < 0 ||
       static_cast<size_t>(seat) >= seats->second.size())
        return nullptr;
    return &seats->second[seat];
}

using seat_flag_t = blam::scn::unit::seat_t::seat_flags_t;
static bool seat_has(seat_place_t const& s, seat_flag_t f)
{
    return (s.flags & static_cast<u32>(f)) != 0;
}

/* A model's nodes in their bind pose, for posing it */
static void load_skeleton(
    blam::map_container<map_version> const& c, blam::tag_index<> mod2_id)
{
    auto const* t  = blam::tag_at(c, mod2_id);
    auto        it = g_models.find(mod2_id);
    if(!t || it == g_models.end())
        return;
    auto hdr = t->template data<blam::mod2::header<map_version>>(c.magic);
    if(hdr.has_error())
        return;
    auto bones = hdr.value()->bones.data(c.magic);
    if(bones.has_error())
        return;
    auto& skeleton = it->second.skeleton;
    for(auto const& b : bones.value())
    {
        u16 const parent = from_le(b.parent);
        skeleton.bones.push_back({
            .parent = parent == blam::mod2::bone::invalid_bone
                          ? i16(-1)
                          : static_cast<i16>(parent),
            .translation =
                {from_le(b.translation.x),
                 from_le(b.translation.y),
                 from_le(b.translation.z)},
            // mod2 rotations are stored conjugated
            .rotation = glm::conjugate(Quatf(
                from_le(b.rotation.w),
                from_le(b.rotation.x),
                from_le(b.rotation.y),
                from_le(b.rotation.z))),
        });
    }
    gx_skin::bind(skeleton);
}

/* The player biped's clips, copied out while the map is still here */
struct clip_t
{
    blam::antr::animation header; // as stored, little-endian
    std::vector<u8>       defaults, frames;
};

/* A stance's clips by unit_weapon::animation_idx_t slot, -1 = none */
struct stance_t
{
    i32 idle{-1}, front{-1}, back{-1}, left{-1}, right{-1}, airborne{-1};
};

static std::vector<clip_t>             g_clips;
static std::map<std::string, stance_t> g_stances; // by weapon label

static constexpr char const* kUnarmed = "unarmed";
static i32                   g_death_clip = -1; // the player biped falling dead

/* A clip's bytes into g_clips, to play without paging the map */
template<typename Magic>
static i32 copy_clip_at(Magic const& magic, blam::antr::animation const& a)
{
    clip_t out{.header = a};
    if(auto d = a.default_data.data(magic); d.has_value())
        out.defaults.assign(d.value().begin(), d.value().end());
    if(auto f = a.frame_data.data(magic); f.has_value())
        out.frames.assign(f.value().begin(), f.value().end());
    g_clips.push_back(std::move(out));
    return static_cast<i32>(g_clips.size() - 1);
}

static i32 copy_clip(
    blam::map_container<map_version> const& c, blam::antr::animation const& a)
{
    return copy_clip_at(c.magic, a);
}

/* Standing, with each weapon the catalogue has: like BlamGraphics, a weapon
 * picks its unit_weapon by name or by one of its types' labels */
static void load_biped_clips(
    blam::map_container<map_version> const& c, blam::tag_index<> biped)
{
    using blam::antr::unit_weapon;
    auto const* t = blam::tag_at(c, biped);
    if(!t)
        return;
    auto obj = t->template data<blam::scn::object>(c.magic);
    if(obj.has_error())
        return;
    auto const* gt = blam::tag_at(c, obj.value()->anim_graph.tag_id);
    if(!gt)
        return;
    auto graph = gt->template data<blam::antr::header>(c.magic);
    if(graph.has_error())
        return;
    auto units = graph.value()->units.data(c.magic);
    auto anims = graph.value()->animations.data(c.magic);
    if(!units.has_value() || !anims.has_value())
        return;
    blam::antr::unit const* stand = nullptr;
    for(auto const& u : units.value())
        if(u.label.str() == "stand")
            stand = &u;
    if(!stand)
        return;
    auto weapons = stand->weapons.data(c.magic);
    if(!weapons.has_value() || weapons.value().empty())
        return;

    std::map<i16, i32> copied; // animation index -> g_clips
    auto               clip = [&](i16 index) -> i32 {
        if(index < 0 || static_cast<size_t>(index) >= anims.value().size())
            return -1;
        if(auto it = copied.find(index); it != copied.end())
            return it->second;
        return copied[index] = copy_clip(c, anims.value()[index]);
    };

    if(auto death = stand->animations.data(c.magic);
       death.has_value() &&
       blam::antr::unit::landing_dead < death.value().size())
        g_death_clip = clip(
            from_le(death.value()[blam::antr::unit::landing_dead].animation));

    std::set<std::string> labels{kUnarmed};
    for(auto const& [_, entry] : g_catalog)
        if(!entry.label.empty())
            labels.insert(entry.label);
    for(auto const& label : labels)
    {
        unit_weapon const* held = &weapons.value()[0];
        for(auto const& w : weapons.value())
        {
            if(w.name.str() == label)
                held = &w;
            if(auto types = w.weapon_types.data(c.magic); types.has_value())
                for(auto const& type : types.value())
                    if(type.label.str() == label)
                        held = &w;
        }
        auto refs = held->animations.data(c.magic);
        if(!refs.has_value())
            continue;
        auto slot = [&](unit_weapon::animation_idx_t i) {
            return i < refs.value().size()
                       ? clip(from_le(refs.value()[i].animation))
                       : -1;
        };
        g_stances[label] = {
            .idle     = slot(unit_weapon::idle),
            .front    = slot(unit_weapon::move_front),
            .back     = slot(unit_weapon::move_back),
            .left     = slot(unit_weapon::move_left),
            .right    = slot(unit_weapon::move_right),
            .airborne = slot(unit_weapon::airborne),
        };
    }
    size_t bytes = 0;
    for(auto const& cl : g_clips)
        bytes += cl.defaults.size() + cl.frames.size();
    LOG("biped: %u stances, %u clips, %u KiB",
        static_cast<unsigned>(g_stances.size()),
        static_cast<unsigned>(g_clips.size()),
        static_cast<unsigned>(bytes / 1024));
}

/* Other bipeds, by their model: a pose standing and one lying dead, sampled
 * at load, as a big map has no memory left for their clips */
struct npc_poses_t
{
    std::vector<Matf4> idle, dead;
    std::map<std::string, std::vector<Matf4>> seated; // by seat label
};

static std::map<blam::tag_index<>, npc_poses_t> g_npc_poses;
static std::set<size_t> g_dead_npcs; // by g_objects index

/* Shields flare where hit: a rim glow, fading out */
constexpr f32 kShieldGlow = .6f; // s
static std::map<size_t, f32> g_shield_left;  // by g_objects index: last shield
static std::map<size_t, f32> g_shield_glow;  // seconds of glow still to go

static void shield_seen(size_t index, f32 shield)
{
    auto [last, fresh] = g_shield_left.try_emplace(index, shield);
    if(!fresh && shield < last->second - 1e-3f)
        g_shield_glow[index] = kShieldGlow;
    last->second = shield;
}

static void load_npc_poses(blam::map_container<map_version> const& c)
{
    using blam::antr::unit;
    using blam::antr::unit_weapon;
    std::vector<Quatf> rot;
    std::vector<Vecf3> trans;
    for(auto const& [id, entry] : g_catalog)
    {
        auto const* t = blam::tag_at(c, id);
        if(!t || !t->matches(blam::tag_class_t::bipd) ||
           g_npc_poses.contains(entry.model) || !g_models.contains(entry.model))
            continue;
        // Players are posed from their clips, but sit like the others
        bool const player = entry.model == g_player_model;
        auto obj = t->template data<blam::scn::object>(c.magic);
        if(obj.has_error())
            continue;
        auto const* gt = blam::tag_at(c, obj.value()->anim_graph.tag_id);
        if(!gt)
            continue;
        auto graph = gt->template data<blam::antr::header>(c.magic);
        if(graph.has_error())
            continue;
        auto units = graph.value()->units.data(c.magic);
        auto anims = graph.value()->animations.data(c.magic);
        if(!units.has_value() || !anims.has_value())
            continue;
        unit const* stand = nullptr;
        for(auto const& u : units.value())
            if(u.label.str() == "stand")
                stand = &u;
        if(!stand && g_seat_labels.empty())
            continue;
        if(g_models[entry.model].skeleton.bones.empty())
            load_skeleton(c, entry.model);
        auto const& skeleton = g_models[entry.model].skeleton;
        if(skeleton.bones.empty())
            continue;
        // One frame of a slot's clip, sampled in the map: copies would
        // leave holes the textures loaded after can't use
        auto pose = [&](auto const& refs, size_t slot, bool last) {
            std::vector<Matf4> out;
            if(slot >= refs.size())
                return out;
            i16 const i = from_le(refs[slot].animation);
            if(i < 0 || static_cast<size_t>(i) >= anims.value().size())
                return out;
            auto const& a      = anims.value()[i];
            auto        frames = a.frame_data.data(c.magic);
            auto        defs   = a.default_data.data(c.magic);
            if(!frames.has_value())
                return out;
            semantic::Span<const u8> const bytes(
                frames.value().data(), frames.value().size());
            semantic::Span<const u8> const defaults =
                defs.has_value() ? semantic::Span<const u8>(
                                       defs.value().data(), defs.value().size())
                                 : semantic::Span<const u8>{};
            i32 const  count = from_le(a.frame_count);
            u32 const  frame = last && count > 0 ? count - 1 : 0;
            u32 const  nodes = static_cast<u32>(from_le(a.node_count));
            bool const ok =
                a.is_compressed()
                    ? blam::antr::sample_compressed(
                          a, bytes, frame, nodes, rot, trans)
                    : blam::antr::sample_uncompressed(
                          a, defaults, bytes, frame, nodes, rot, trans);
            if(ok)
                out = gx_skin::skin(skeleton, rot, trans);
            return out;
        };
        auto idle_of = [&](unit const& u) {
            auto weapons = u.weapons.data(c.magic);
            if(!weapons.has_value() || weapons.value().empty())
                return std::vector<Matf4>{};
            auto refs = weapons.value()[0].animations.data(c.magic);
            return refs.has_value() ? pose(refs.value(), unit_weapon::idle, false)
                                    : std::vector<Matf4>{};
        };
        npc_poses_t out;
        if(stand)
        {
            if(!player)
                out.idle = idle_of(*stand);
            // Players lie dead like the others between death and respawn
            if(auto refs = stand->animations.data(c.magic); refs.has_value())
                out.dead = pose(refs.value(), unit::landing_dead, true);
        }
        for(auto const& u : units.value())
            if(g_seat_labels.contains(std::string(u.label.str())))
                if(auto sat = idle_of(u); !sat.empty())
                    out.seated[std::string(u.label.str())] = std::move(sat);
        if(!out.idle.empty() || !out.dead.empty() || !out.seated.empty())
            g_npc_poses[entry.model] = std::move(out);
    }
    LOG("npcs: %u bipeds posed", static_cast<unsigned>(g_npc_poses.size()));
}

/* Devices: a machine or control posed along its graph's position clip as
 * the server moves it, and what a control's prompt names */
struct device_info_t
{
    blam::antr::animation const* clip{nullptr};
    i16                          hud_msg{-1};
    bool                         control{false};
};

static std::map<blam::tag_index<>, device_info_t> g_devices;      // by object tag
static std::map<size_t, std::vector<Matf4>>       g_device_poses; // by g_objects index
static std::vector<size_t>                        g_controls;     // g_objects indices
static blam::map_ptr                              g_map_magic{};

static void register_device(
    blam::map_container<map_version> const& c,
    blam::tag_index<>                       tag,
    blam::tag_index<>                       model,
    bool                                    control)
{
    g_map_magic = c.magic;
    if(control)
        g_controls.push_back(g_objects.size() - 1);
    if(g_devices.contains(tag))
        return;
    auto&       out = g_devices[tag];
    auto const* t   = blam::tag_at(c, tag);
    out.control     = control;
    auto obj        = t ? std::optional(t->template data<blam::scn::object>(c.magic)) : std::nullopt;
    if(!obj || obj->has_error())
        return;
    out.hud_msg     = from_le(obj->value()->export_.hud_msg.index);
    auto const* gt  = blam::tag_at(c, obj->value()->anim_graph.tag_id);
    auto graph = gt ? std::optional(gt->template data<blam::antr::header>(c.magic)) : std::nullopt;
    if(!graph || graph->has_error())
        return;
    auto devices = graph->value()->devices.data(c.magic);
    auto anims   = graph->value()->animations.data(c.magic);
    if(devices.has_error() || devices.value().empty() || anims.has_error())
        return;
    auto refs = devices.value()[0].animations.data(c.magic);
    if(refs.has_error() || refs.value().size() <= blam::antr::device::position)
        return;
    i16 const clip = from_le(refs.value()[blam::antr::device::position].animation);
    if(clip < 0 || static_cast<size_t>(clip) >= anims.value().size())
        return;
    out.clip = &anims.value()[clip];
    if(g_models[model].skeleton.bones.empty())
        load_skeleton(c, model);
}

/* A device's pose at a position along its clip */
static void pose_device(size_t index, f32 position)
{
    if(index >= g_objects.size())
        return;
    auto info = g_devices.find(g_objects[index].tag);
    auto mdl  = g_models.find(g_objects[index].model_id);
    if(info == g_devices.end() || !info->second.clip || mdl == g_models.end() ||
       mdl->second.skeleton.bones.empty())
        return;
    auto const& a      = *info->second.clip;
    auto        frames = a.frame_data.data(g_map_magic);
    auto        defs   = a.default_data.data(g_map_magic);
    if(!frames.has_value())
        return;
    i32 const count = from_le(a.frame_count);
    u32 const frame = static_cast<u32>(
        std::round(std::clamp(position, 0.f, 1.f) * std::max(count - 1, 0)));
    static std::vector<Quatf> rot;
    static std::vector<Vecf3> trans;
    semantic::Span<const u8> const bytes(frames.value().data(), frames.value().size());
    semantic::Span<const u8> const defaults =
        defs.has_value() ? semantic::Span<const u8>(defs.value().data(), defs.value().size())
                         : semantic::Span<const u8>{};
    u32 const  nodes = static_cast<u32>(from_le(a.node_count));
    bool const ok    = a.is_compressed()
                           ? blam::antr::sample_compressed(a, bytes, frame, nodes, rot, trans)
                           : blam::antr::sample_uncompressed(a, defaults, bytes, frame, nodes, rot, trans);
    if(ok)
        g_device_poses[index] = gx_skin::skin(mdl->second.skeleton, rot, trans);
}

/* First person: the hands, and each weapon's view model, both posed by the
 * weapon's first-person graph, whose nodes they name */
struct first_person_t
{
    blam::tag_index<>            model{blam::tag_index<>::none()};
    std::vector<gx_skin::bone_t> nodes;         // the graph's, for parents
    std::vector<i16>             hands, weapon; // model bone -> graph node
    i32                          idle{-1}, fire{-1};
    std::optional<std::pair<Matf4, i32>>
        muzzle; // the model's "primary trigger"

    /* Clips played now and then, copied out of the map once first played */
    struct lazy_clip_t
    {
        blam::antr::animation const* source{nullptr};
        i32                          clip{-1};
    };

    lazy_clip_t melee, reload_empty, reload_full, throw_grenade;
};

/* A lazy clip's index in g_clips, copying it on first use; -1 for none */
static i32 clip_of(first_person_t::lazy_clip_t& lazy)
{
    if(lazy.clip < 0 && lazy.source)
        lazy.clip = copy_clip_at(g_map_magic, *lazy.source);
    return lazy.clip;
}

static blam::tag_index<> g_hands = blam::tag_index<>::none();
static std::map<blam::tag_index<>, first_person_t> g_first_person; // by weap

static void load_first_person(blam::map_container<map_version> const& c)
{
    g_map_magic     = c.magic; // for the clips copied on first use
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt && !g_hands.valid(); i++)
        if(tg[i].matches(blam::tag_class_t::matg))
            if(auto g = tg[i].template data<blam::globals::globals>(c.magic);
               !g.has_error())
                if(auto fp = g.value()->first_person.data(c.magic);
                   !fp.has_error() && !fp.value().empty())
                    g_hands = fp.value()[0].hands.tag_id;
    auto const* hands_tag = blam::tag_at(c, g_hands);
    if(!hands_tag)
        return;
    auto load = [&c](blam::tag_index<> id) {
        if(!g_models.contains(id) && blam::tag_at(c, id))
        {
            load_model_cpu(c, id);
            load_skeleton(c, id);
        }
    };
    load(g_hands);

    // Each of a model's bones as one of the graph's nodes, by name
    auto map_bones =
        [&c](blam::tag_index<> id, std::vector<std::string> const& names) {
            std::vector<i16> out;
            auto const*      t = blam::tag_at(c, id);
            if(!t)
                return out;
            auto hdr =
                t->template data<blam::mod2::header<map_version>>(c.magic);
            if(hdr.has_error())
                return out;
            auto bones = hdr.value()->bones.data(c.magic);
            if(bones.has_error())
                return out;
            for(auto const& b : bones.value())
            {
                auto it = std::find(names.begin(), names.end(), b.name.str());
                if(it == names.end())
                    return std::vector<i16>{};
                out.push_back(static_cast<i16>(it - names.begin()));
            }
            return out;
        };

    using blam::antr::first_person_weapon;
    for(auto const& [id, entry] : g_catalog)
    {
        auto const* t = blam::tag_at(c, id);
        if(!t || !t->matches(blam::tag_class_t::weap))
            continue;
        auto w = t->template data<blam::scn::weapon>(c.magic);
        if(w.has_error())
            continue;
        auto const* gt =
            blam::tag_at(c, w.value()->first_person_animations.tag_id);
        if(!gt)
            continue;
        auto graph = gt->template data<blam::antr::header>(c.magic);
        if(graph.has_error())
            continue;
        auto nodes = graph.value()->nodes.data(c.magic);
        auto anims = graph.value()->animations.data(c.magic);
        auto fpw   = graph.value()->first_person_weapons.data(c.magic);
        if(!nodes.has_value() || !anims.has_value() || !fpw.has_value() ||
           fpw.value().empty())
            continue;
        auto refs = fpw.value()[0].animations.data(c.magic);
        if(!refs.has_value())
            continue;
        auto slot = [&](first_person_weapon::animation_idx_t s) -> i32 {
            if(s >= refs.value().size())
                return -1;
            i16 const a = from_le(refs.value()[s].animation);
            return a >= 0 && static_cast<size_t>(a) < anims.value().size() ? a
                                                                           : -1;
        };
        i32 const idle = slot(first_person_weapon::idle);
        if(idle < 0)
            continue;

        first_person_t           fp;
        std::vector<std::string> names;
        for(auto const& n : nodes.value())
        {
            names.emplace_back(n.name.str());
            fp.nodes.push_back({.parent = from_le(n.parent)});
        }
        fp.hands = map_bones(g_hands, names);
        if(fp.hands.empty())
            continue;
        fp.model  = w.value()->first_person_model.tag_id;
        fp.weapon = map_bones(fp.model, names);
        fp.muzzle = bind_marker(c, fp.model, "primary trigger");
        if(!fp.weapon.empty())
            load(fp.model);
        fp.idle = copy_clip(c, anims.value()[idle]);
        if(i32 const fire = slot(first_person_weapon::fire_1); fire >= 0)
            fp.fire = copy_clip(c, anims.value()[fire]);
        for(auto [lazy, s] : {
                std::pair{&fp.melee, first_person_weapon::melee},
                std::pair{&fp.reload_empty, first_person_weapon::reload_empty},
                std::pair{&fp.reload_full, first_person_weapon::reload_full},
                std::pair{
                    &fp.throw_grenade, first_person_weapon::throw_grenade},
            })
            if(i32 const a = slot(s); a >= 0)
                lazy->source = &anims.value()[a];
        g_first_person[id] = std::move(fp);
    }
    LOG("first person: %u weapons",
        static_cast<unsigned>(g_first_person.size()));
}

static void build_objects(
    blam::map_container<map_version> const& c,
    blam::scn::scenario<map_version> const* scn)
{
    auto const& o = scn->objects;
    place_group(c, o.scenery, kind_scenery);
    place_group(c, o.bipeds, kind_biped);
    place_group(c, o.vehicles, kind_vehicle);
    place_group(c, o.equips, kind_equipment);
    place_group(c, o.weapon_spawns, kind_weapon);
    place_group(c, o.machines, kind_machine);
    place_group(c, o.controls, kind_control);
    place_group(c, o.light_fixtures, kind_light_fixture);
    place_netgame_items(c, scn);

    if(auto const biped = player_biped_id(c); biped.valid())
        if(auto locs = scn->player_start.locations.data(c.magic);
           !locs.has_error())
        {
            u32 n = 0;
            for(auto const& l : locs.value())
            {
                if(n == kSpawnBipeds)
                    break;
                if(from_le(l.bsp_index) != static_cast<u16>(g_spawn_bsp))
                    continue;
                Vecf3 const pos{
                    from_le(l.pos.x), from_le(l.pos.y), from_le(l.pos.z)};
                Matf4 const m =
                    spawn_transform(pos, {from_le(l.rot), 0.f, 0.f});
                if(place_object(c, biped, m, kind_biped))
                {
                    g_objects.back().offline = true;
                    n++;
                }
            }
        }
    if(auto const  biped = player_biped_id(c);
       auto const* t     = blam::tag_at(c, biped))
        if(auto unit = t->template data<blam::scn::object>(c.magic);
           !unit.has_error())
        {
            g_player_model = unit.value()->model.tag_id;
            if(auto const* ct = blam::tag_at(c, unit.value()->collider.tag_id))
                if(auto coll = ct->template data<blam::coll::header>(c.magic);
                   !coll.has_error())
                {
                    if(f32 const s = from_le(coll.value()->stun_time); s > 0.f)
                        g_shield.stun = s;
                    if(f32 const r = from_le(coll.value()->recharge_time);
                       r > 0.f)
                        g_shield.recharge = r;
                }
            load_unit_hud(c, *t);
            if(auto u = t->template data<blam::scn::unit>(c.magic);
               !u.has_error() && from_le(u.value()->grenade_velocity) > 0.f)
                g_throw_speed = from_le(u.value()->grenade_velocity);
            if(g_models.find(g_player_model) == g_models.end() &&
               blam::tag_at(c, g_player_model))
                load_model_cpu(c, g_player_model);
            load_hand_marker(c, g_player_model);
            load_skeleton(c, g_player_model);
        }
    load_digits(c);
    load_grenade_huds(c);
    load_hud_text(c);
    build_catalog(c);
    if(g_in_menu)
        load_menu_music(c);
    load_biped_clips(c, player_biped_id(c));
    load_seats(c);
    load_npc_poses(c);
    {
        u32 animated = 0;
        for(auto const& [tag, info] : g_devices)
            animated += info.clip != nullptr;
        LOG("devices: %u kinds, %u animated, %u controls",
            static_cast<unsigned>(g_devices.size()),
            animated,
            static_cast<unsigned>(g_controls.size()));
    }
    load_first_person(c);

    u32 verts = 0;
    for(auto const& [id, m] : g_models)
        for(auto const& p : m.parts)
            verts += static_cast<u32>(p.verts.size());
    for(u32 k = 0; k < kind_count; k++)
        if(g_kind_count[k])
            LOG("objects: %u %s", g_kind_count[k], g_kind_names[k]);
    LOG("objects: %u placed, %u models (%u a LOD down), %u verts (%u KiB as "
        "GX vertices)",
        static_cast<unsigned>(g_objects.size()),
        static_cast<unsigned>(g_models.size()),
        g_models_lowered,
        verts,
        static_cast<unsigned>(verts * sizeof(mdl_vertex) / 1024));
}

/* --- geometry ------------------------------------------------------------- */

static void set_shading(submesh_t& sm, shader_info const& si)
{
    sm.water  = si.water;
    sm.blend  = si.blend;
    if(si.blend != blend_t::opaque)
        sm.chicago = si.chicago;
}

/* Transcoded offline: the material's vertices are GX arrays already and its
 * indices big-endian */
static void append_gx_material(
    page_t&                    page,
    blam::bsp::material const& mat,
    blam::bsp::header const&   hdr,
    blam::bsp_ptr const&       bm,
    shader_info const&         si)
{
    u32 const count = from_le(mat.pc.count);
    auto      ref   = mat.vertices();
    ref.count       = blam::to_le<u32>(count * sizeof(gx_vertex));
    ref.offset      = mat.pc.compressed_vertices.offset;
    auto verts      = ref.data(bm);
    auto faces      = mat.indices(hdr).data(bm);
    if(!count || verts.has_error() || faces.has_error())
        return;
    u16 const vert_base = static_cast<u16>(page.verts.size());
    page.verts.resize(vert_base + count);
    std::memcpy(
        page.verts.data() + vert_base,
        verts.value().data(),
        count * sizeof(gx_vertex));
    Vecf3 mn{1e9f, 1e9f, 1e9f}, mx{-1e9f, -1e9f, -1e9f};
    for(u32 i = vert_base; i < page.verts.size(); i++)
    {
        auto const& v = page.verts[i];
        Vecf3 const p{v.pos[0], v.pos[1], v.pos[2]};
        mn = glm::min(mn, p);
        mx = glm::max(mx, p);
    }
    g_bb_min            = glm::min(g_bb_min, mn);
    g_bb_max            = glm::max(g_bb_max, mx);
    u32 const idx_start = static_cast<u32>(page.indices.size());
    for(auto const& f : faces.value())
    {
        page.indices.push_back(vert_base + f.x);
        page.indices.push_back(vert_base + f.y);
        page.indices.push_back(vert_base + f.z);
    }
    Vecf3 const center = (mn + mx) * 0.5f;
    page.submeshes.push_back(
        {idx_start,
         static_cast<u32>(page.indices.size()) - idx_start,
         center,
         glm::length(mx - center),
         si.diffuse,
         si.detail});
    set_shading(page.submeshes.back(), si);
}

static void append_material(
    blam::map_container<map_version> const& c,
    page_t&                                 page,
    blam::bsp::material const&              mat,
    blam::bsp::header const&                hdr,
    blam::bsp_ptr const&                    bm)
{
    namespace vert = blam::vert;
    if(from_le(mat.pc.type) == vert::vertex_type_t::sbsp_gx_vertex)
        return append_gx_material(
            page, mat, hdr, bm, resolve_shader(c, mat.shader));
    auto verts  = mat.vertices().data(bm);
    auto lverts = mat.light_verts().data(bm);
    if(verts.has_error() || lverts.has_error())
        return;
    u32 const vsz = sizeof(vert::vertex<vert::compressed>);
    u32 const lsz = sizeof(vert::light_vertex<vert::compressed>);
    // Diffuse UV follows position + 3 packed normals
    u32 const uv_off = 24;

    auto      vspan  = verts.value();
    auto      lspan  = lverts.value();
    u32 const nverts = static_cast<u32>(vspan.size_bytes() / vsz);
    u32 const nlight = static_cast<u32>(lspan.size_bytes() / lsz);
    if(nverts == 0 || nlight < nverts)
        return;

    shader_info const si = resolve_shader(c, mat.shader);

    Vecf3     mn{1e9f, 1e9f, 1e9f}, mx{-1e9f, -1e9f, -1e9f};
    u16 const vert_base = static_cast<u16>(page.verts.size());
    for(u32 i = 0; i < nverts; i++)
    {
        u8 const*   pv = vspan.data() + i * vsz;
        u8 const*   lv = lspan.data() + i * lsz;
        Vecf3 const p{rd<f32>(pv), rd<f32>(pv + 4), rd<f32>(pv + 8)};
        f32 const   du = rd<f32>(pv + uv_off);
        f32 const   dv = rd<f32>(pv + uv_off + 4);
        gx_vertex   gv;
        gv.pos[0] = p.x;
        gv.pos[1] = p.y;
        gv.pos[2] = p.z;
        gv.duv[0] = du;
        gv.duv[1] = dv;
        // Packed normal, then the lightmap UV as normalized i16x2
        gv.luv[0]   = rd<i16>(lv + 4);
        gv.luv[1]   = rd<i16>(lv + 6);
        gv.detuv[0] = du * si.detail_scale; // detail tiles at a higher rate
        gv.detuv[1] = dv * si.detail_scale;
        page.verts.push_back(gv);
        g_bb_min = glm::min(g_bb_min, p);
        g_bb_max = glm::max(g_bb_max, p);
        mn       = glm::min(mn, p);
        mx       = glm::max(mx, p);
    }

    auto faces = mat.indices(hdr).data(bm);
    if(faces.has_error())
        return;
    u32 const idx_start = static_cast<u32>(page.indices.size());
    for(auto const& f : faces.value())
    {
        page.indices.push_back(vert_base + from_le(f.x));
        page.indices.push_back(vert_base + from_le(f.y));
        page.indices.push_back(vert_base + from_le(f.z));
    }
    u32 const idx_count = static_cast<u32>(page.indices.size()) - idx_start;
    if(idx_count)
    {
        Vecf3 const center = (mn + mx) * 0.5f;
        f32 const   radius = glm::length(mx - center);
        page.submeshes.push_back(
            {idx_start, idx_count, center, radius, si.diffuse, si.detail});
        set_shading(page.submeshes.back(), si);
    }
}

static void load_skies(
    blam::map_container<map_version> const& c,
    blam::scn::scenario<map_version> const* scn)
{
    auto skies = scn->info.skyboxes.data(c.magic);
    if(skies.has_error())
        return;
    auto v3 = [](Vecf3 const& v) {
        return Vecf3{from_le(v.x), from_le(v.y), from_le(v.z)};
    };
    for(auto const& ref : skies.value())
    {
        sky_t       sky;
        auto const* t = blam::tag_at(c, ref.tag_id);
        auto        sb =
            t ? std::optional(t->template data<blam::scn::skybox>(c.magic))
                     : std::nullopt;
        if(sb && !sb->has_error())
        {
            auto const& s   = *sb->value();
            sky.model       = s.model.tag_id;
            sky.fog_color   = v3(s.outdoor_fog.color);
            sky.fog_density = from_le(s.outdoor_fog.density);
            sky.fog_start   = from_le(s.outdoor_fog.start_distance);
            sky.fog_opaque  = from_le(s.outdoor_fog.opaque_distance);
            sky.ambient =
                v3(s.outdoor_ambient.color) * from_le(s.outdoor_ambient.power);
            if(auto lights = s.lights.data(c.magic);
               !lights.has_error() && !lights.value().empty())
            {
                auto const& r     = lights.value()[0].radiosity;
                f32 const   yaw   = from_le(r.direction.x);
                f32 const   pitch = from_le(r.direction.y);
                sky.sun_color     = v3(r.color) * from_le(r.power);
                sky.sun_dir       = -Vecf3{
                    std::cos(pitch) * std::cos(yaw),
                    std::cos(pitch) * std::sin(yaw),
                    std::sin(pitch)};
            }
            if(blam::tag_at(c, sky.model) &&
               g_models.find(sky.model) == g_models.end())
                load_model_cpu(c, sky.model);
        }
        g_skies.push_back(sky);
        // Its lights' flares, the sun among them
        auto& flares = g_sky_flares.emplace_back();
        if(sb && !sb->has_error())
            if(auto lights = sb->value()->lights.data(c.magic);
               !lights.has_error())
                for(auto const& l : lights.value())
                    if(auto def = flare_def(c, l.lens_flare))
                    {
                        f32 const yaw   = from_le(l.radiosity.direction.x);
                        f32 const pitch = from_le(l.radiosity.direction.y);
                        flares.push_back({
                            .def      = *def,
                            .position = {std::cos(pitch) * std::cos(yaw),
                                         std::cos(pitch) * std::sin(yaw),
                                         std::sin(pitch)},
                            .infinite = true,
                            .color    = v3(l.radiosity.color),
                        });
                    }
    }
    size_t sky_flares = 0;
    for(auto const& f : g_sky_flares)
        sky_flares += f.size();
    LOG("skies: %u, with %u flares",
        static_cast<unsigned>(g_skies.size()),
        static_cast<unsigned>(sky_flares));
}

template<typename Ref>
static std::optional<u16> flare_def(
    blam::map_container<map_version> const& c, Ref const& ref)
{
    if(auto it = g_flare_def_of.find(ref.tag_id.value());
       it != g_flare_def_of.end())
        return it->second;
    auto const* t = blam::tag_at(c, ref.tag_id);
    if(!t || !t->matches(blam::tag_class_t::lens))
        return std::nullopt;
    auto lens = t->template data<blam::scn::lens_flare>(c.magic);
    if(lens.has_error())
        return std::nullopt;
    using lens_flags = blam::scn::lens_flare::flags_t;
    using refl_flags = blam::scn::lens_flare::reflection_t::flags_t;
    auto const& l = *lens.value();
    flare_def_t def{
        .near_fade        = from_le(l.near_fade_distance),
        .far_fade         = from_le(l.far_fade_distance),
        .occlusion_radius = from_le(l.occlusion_radius),
        .occludes =
            (static_cast<lens_flags>(from_le(static_cast<u16>(l.flags))) &
             lens_flags::no_occlusion_test) == lens_flags::none,
    };
    if(f32 const cutoff = from_le(l.cutoff_angle); cutoff > 0.f)
    {
        def.cos_cutoff  = std::cos(cutoff);
        def.cos_falloff = std::cos(from_le(l.falloff_angle));
    }
    if(auto refl = l.reflections.data(c.magic); !refl.has_error())
        for(auto const& r : refl.value())
        {
            auto const frame =
                g_fx_lib.image(c, l.bitmap, from_le(r.bitmap_index));
            if(!frame)
                continue;
            auto const flags =
                static_cast<refl_flags>(from_le(static_cast<u16>(r.flags)));
            def.reflections.push_back({
                .frame    = *frame,
                .position = from_le(r.position),
                .radius   = std::max(from_le(r.radius.x), from_le(r.radius.y)),
                .fixed    = (flags & refl_flags::radius_not_scaled_by_distance) !=
                         refl_flags::none,
                .tint     = {from_le(r.tint_color.y),
                             from_le(r.tint_color.z),
                             from_le(r.tint_color.w)},
                .tint_mix = from_le(r.tint_color.x),
                .brightness =
                    std::max(from_le(r.brightness.x), from_le(r.brightness.y)),
            });
        }
    if(def.reflections.empty())
        return std::nullopt;
    g_flare_defs.push_back(std::move(def));
    u16 const index = static_cast<u16>(g_flare_defs.size() - 1);
    g_flare_def_of[ref.tag_id.value()] = index;
    return index;
}

/* The BSP's flare markers: lamps and the like */
static void load_bsp_flares(
    blam::map_container<map_version> const& c,
    blam::bsp::header const&                hdr,
    blam::bsp_ptr const&                    bm)
{
    auto palette = hdr.lens_flares.data(bm);
    auto markers = hdr.lens_flare_markers.data(bm);
    if(palette.has_error() || markers.has_error())
        return;
    std::vector<std::optional<u16>> defs;
    for(auto const& ref : palette.value())
        defs.push_back(flare_def(c, ref));
    for(auto const& m : markers.value())
    {
        if(m.lens_flare < 0 || static_cast<size_t>(m.lens_flare) >= defs.size() ||
           !defs[m.lens_flare])
            continue;
        g_flares.push_back({
            .def       = *defs[m.lens_flare],
            .position  = {from_le(m.position.x),
                          from_le(m.position.y),
                          from_le(m.position.z)},
            .direction = Vecf3(m.direction[0], m.direction[1], m.direction[2]) /
                         127.f,
        });
    }
    LOG("flares: %u markers, %u kinds",
        static_cast<unsigned>(g_flares.size()),
        static_cast<unsigned>(g_flare_defs.size()));
}

/* BlamGraphics' MapFingerprint: FNV-1a 64 over every tag's classes, id and
 * name as stored, which a server checks before trusting our tag ids */
struct map_fingerprint
{
    u32 tag_hash[2]{};
    u32 tag_count{0};
    u32 base_tag{0};
};

static map_fingerprint g_fingerprint;

static map_fingerprint fingerprint_of(blam::map_container<map_version> const& c)
{
    u64  hash   = 0xcbf29ce484222325;
    auto update = [&hash](void const* data, size_t size) {
        auto const* bytes = static_cast<u8 const*>(data);
        for(size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001b3;
    };
    map_fingerprint out;
    u32 const       cnt = from_le(c.tags->tag_count);
    auto const*     tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
    {
        update(tg[i].tagclass_e.data(), sizeof(tg[i].tagclass_e));
        update(&tg[i].tag_id, sizeof(tg[i].tag_id));
        u32 const              name = from_le(tg[i].name.offset);
        std::string_view const str =
            name ? std::string_view(
                       reinterpret_cast<char const*>(
                           c.magic.base + name - c.magic.virtual_base))
                 : std::string_view("[empty string]");
        update(str.data(), str.size());
        ++out.tag_count;
    }
    out.tag_hash[0] = static_cast<u32>(hash);
    out.tag_hash[1] = static_cast<u32>(hash >> 32);
    out.base_tag    = from_le(c.tags->base_tag);
    return out;
}

static int extract_map(semantic::BytesConst const& bytes)
{
    auto const* fh = reinterpret_cast<blam::file_header_t const*>(bytes.data);
    stage_hot_range(
        "tag data",
        from_le(fh->tag_index_offset),
        static_cast<u32>(bytes.size) - from_le(fh->tag_index_offset));
    load_phase("map + stage tags");

    auto map = blam::map_container<map_version>::from_bytes(
        bytes, map_version{}, [](std::string_view, libc_types::i16) {});
    if(map.has_error())
    {
        g_err = static_cast<int>(map.error());
        LOG("map parse failed, error=%d", g_err);
        return 2;
    }
    auto const& container = map.value();
    g_internal_magic      = container.magic.ptr_only();
    load_phase("parse");
    g_fingerprint = fingerprint_of(container);
    load_phase("fingerprint");
    LOG("fingerprint %08x%08x/%u/%08x",
        g_fingerprint.tag_hash[1],
        g_fingerprint.tag_hash[0],
        g_fingerprint.tag_count,
        g_fingerprint.base_tag);

    auto scn = container.tags->scenario(container.map, container.magic);
    if(!scn)
        return 3;

    // Grab the first player spawn for the camera.
    if(auto locs = (*scn)->player_start.locations.data(container.magic);
       !locs.has_error() && !locs.value().empty())
    {
        auto const& l = locs.value()[0];
        g_spawn_pos   = {from_le(l.pos.x), from_le(l.pos.y), from_le(l.pos.z)};
        g_spawn_rot   = from_le(l.rot);
        g_spawn_bsp   = from_le(l.bsp_index);
        g_have_spawn  = true;
        LOG("spawn at %d,%d,%d rot=%d",
            (int)g_spawn_pos.x,
            (int)g_spawn_pos.y,
            (int)g_spawn_pos.z,
            (int)(g_spawn_rot * 57.3f));
    }

    auto bsps = (*scn)->bsp_info.data(container.magic);
    if(bsps.has_error())
        return 4;
    g_bsp_count = static_cast<u32>(bsps.value().size());
    LOG("bsp_info count=%u spawn_bsp=%d", g_bsp_count, (int)g_spawn_bsp);

    // Only the spawn's structure BSP -- campaign maps have several BSPs that
    // overlap in world space (Halo loads one at a time), and rendering them all
    // would also blow the 24MB budget.
    u32 bsp_idx = 0;
    for(auto const& bi : bsps.value())
    {
        if(bsp_idx++ != static_cast<u32>(g_spawn_bsp))
            continue;
        loading_phase(0.3f, 0.4f);
        stage_hot_range("bsp", from_le(bi.offset), from_le(bi.size));
        auto const bm = bi.bsp_magic(container.magic);
        auto hdr_r    = bi.to_bsp(bm).to_header().data(bm, blam::single_value);
        if(hdr_r.has_error())
            continue;
        auto const* hdr = hdr_r.value();
        build_cluster_lookup(*hdr, bm);
        if(auto cls = hdr->clusters.data(bm); !cls.has_error())
            for(auto const& cl : cls.value())
            {
                g_cluster_sky.push_back(from_le(cl.sky));
                g_cluster_background.push_back(from_le(cl.background_sound));
            }
        if(auto bg = hdr->background_sound.data(bm); !bg.has_error())
            for(auto const& entry : bg.value())
                g_background_refs.push_back(entry.bg_sound);
        LOG("cluster lookup: %u nodes, %u leaves",
            static_cast<unsigned>(g_coll_nodes.size()),
            static_cast<unsigned>(g_leaf_cluster.size()));
        auto const* bitm = resolve_bitm(container, hdr->lightmap_);

        load_bsp_flares(container, *hdr, bm);
        auto lms = hdr->lightmaps.data(bm);
        if(lms.has_error())
            continue;
        loading_phase(0.4f, 0.6f);
        for(auto const& lm : lms.value())
        {
            loading_step(
                static_cast<u32>(&lm - lms.value().data()),
                static_cast<u32>(lms.value().size()));
            auto mats = lm.materials.data(bm);
            if(mats.has_error())
                continue;

            g_pages.emplace_back();
            g_page_bitmaps.emplace_back();
            auto& page  = g_pages.back();
            page.lm_idx = from_le(lm.lightmap_idx);

            for(auto const& mat : mats.value())
                append_material(container, page, mat, *hdr, bm);

            if(bitm && page.lm_idx >= 0)
            {
                auto imgs = bitm->images.data(container.magic);
                if(!imgs.has_error() &&
                   static_cast<u32>(page.lm_idx) < imgs.value().size())
                {
                    g_page_bitmaps.back().image = &imgs.value()[page.lm_idx];
                    g_page_bitmaps.back().pix_magic = g_internal_magic;
                }
            }
        }
    }

    LOG("pages=%u", static_cast<unsigned>(g_pages.size()));
    load_phase("bsp");

    loading_phase(0.6f, 0.7f);
    load_skies(container, *scn);
    build_objects(container, *scn);
    g_map_objects = g_objects.size();
    g_objects.reserve(g_map_objects + kSpawnSlots);
    g_free_slots.reserve(kSpawnSlots);
    load_phase("objects");

    return g_pages.empty() ? 5 : 0;
}

static int extract_bsp()
{
    LOG("loading map bytes...");
    load_phase("start");
    loading_phase(0.f, 0.3f);
    auto bytes = load_map_bytes();
    LOG("map bytes = %u", static_cast<unsigned>(bytes.size));
    if(bytes.size < sizeof(blam::file_header_t))
        return 1;

    auto const* fh = reinterpret_cast<blam::file_header_t const*>(bytes.data);
    if(from_le(fh->version) != blam::version_t::xbox)
    {
        LOG("not an Xbox map");
        return 2;
    }
    // Compressed maps would need inflating into RAM; the transcoder writes
    // them out inflated
    if(from_le(fh->decomp_len) != bytes.size)
    {
        LOG("map is compressed, run it through MapTranscode");
        return 2;
    }
    return extract_map(bytes);
}

#if defined(FEATURE_ENABLE_Gexxo)
/* --- texture decode (kept-alive tiled buffers + diffuse dedup) -------------
 */

u32                       g_lm_bytes  = 0;
u32                       g_dxt_bytes = 0;
static std::vector<void*> g_tiled_bufs;

// Cap total texture memory so a big map (e.g. b30) degrades to fewer textures
// instead of OOMing; the rest fall back to lightmap/untextured.
static u32 constexpr kTexBudget = 9u * 1024 * 1024;
static u32 g_tex_used           = 0;

// Drop the top N mip levels of offline-transcoded (native) textures at upload:
// GX then samples from a lower-resolution base, saving texture memory (the base
// level is ~3/4 of a mip chain). 0 = full res.
static u32 constexpr g_mip_skip = 1;

// GX tiled byte size of one mip level at w x h for a GX_TF_* format (mirrors
// the transcoder's mtx::tiled_size, keyed on the GX format constant).
static u32 gx_level_bytes(u8 gxfmt, u16 w, u16 h)
{
    auto up = [](u16 v, u16 a) -> u16 {
        return static_cast<u16>((v + (a - 1)) & ~(a - 1));
    };
    switch(gxfmt)
    {
    case GX_TF_CMPR:
        return static_cast<u32>(up(w, 8)) * up(h, 8) / 2;
    case GX_TF_RGB565:
    case GX_TF_RGB5A3:
    case GX_TF_IA8:
        return static_cast<u32>(up(w, 4)) * up(h, 4) * 2;
    case GX_TF_I8:
        return static_cast<u32>(up(w, 8)) * up(h, 4);
    }
    return 0;
}

static std::map<blam::bitm::image_t const*, std::shared_ptr<gexxo::texture_t>>
    g_diffuse_cache;

static bool read_bitmap_pixels(
    blam::bitm::image_t const&   img,
    blam::map_ptr const&         internal_magic,
    std::vector<libc_types::u8>& out)
{
    out.resize(from_le(img.size));
    auto pix =
        blam::reference<libc_types::u8>{img.size, img.offset}
            .data(internal_magic);
    if(pix.has_error())
        return false;
    std::copy(pix.value().begin(), pix.value().end(), out.begin());
    return true;
}

static bool is_gx_native(blam::bitm::format_t fmt)
{
    return (static_cast<u16>(fmt) &
            static_cast<u16>(blam::bitm::format_t::PLATFORM_SPECIFIC_MASK)) !=
           0;
}

/* Linear RGB565 (little-endian) out of an uncompressed source: deswizzles
 * Xbox images and narrows 32-bit ones (stored B,G,R,A). */
static bool to_linear_rgb565(
    blam::bitm::image_t const&   img,
    std::vector<libc_types::u8>& px,
    u16                          w,
    u16                          h)
{
    using fmt_t    = blam::bitm::format_t;
    auto const fmt = from_le(img.format);
    u32 const  bpp =
        fmt == fmt_t::R5G6B5 || fmt == fmt_t::A1RGB5 || fmt == fmt_t::ARGB4 ? 2
                                                                             : 4;
    u32 const  n   = static_cast<u32>(w) * h;
    if(px.size() < n * bpp)
        return false;
    if(static_cast<u16>(from_le(img.flags)) &
       static_cast<u16>(blam::bitm::flags_t::swizzled))
    {
        std::vector<libc_types::u8> lin(n * bpp);
        if(!blam::swizzle::deswizzle_bytes(
               semantic::Span<const u8>(px.data(), n * bpp),
               semantic::Span<u8>(lin.data(), lin.size()),
               w,
               h,
               bpp))
            return false;
        px = std::move(lin);
    }
    if(bpp == 4)
    {
        for(u32 i = 0; i < n; i++)
        {
            u8 const* s = px.data() + i * 4;
            u16 const c = static_cast<u16>(
                ((s[2] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[0] >> 3));
            px[i * 2]     = c & 0xFF; // keep it little-endian like R5G6B5
            px[i * 2 + 1] = c >> 8;
        }
        px.resize(n * 2);
    }
    // 16-bit with alpha: the colour alone, as an additive sheet wants it
    else if(fmt == fmt_t::A1RGB5 || fmt == fmt_t::ARGB4)
        for(u32 i = 0; i < n; i++)
        {
            u16 const s = static_cast<u16>(px[i * 2] | (px[i * 2 + 1] << 8));
            u32       r, g, b;
            if(fmt == fmt_t::A1RGB5)
                r = (s >> 10) & 0x1F, g = (s >> 5) & 0x1F, b = s & 0x1F;
            else
                r = ((s >> 8) & 0xF) * 31 / 15, g = ((s >> 4) & 0xF) * 31 / 15,
                b = (s & 0xF) * 31 / 15;
            u16 const c =
                static_cast<u16>((r << 11) | (((g << 1) | (g >> 4)) << 5) | b);
            px[i * 2]     = c & 0xFF;
            px[i * 2 + 1] = c >> 8;
        }
    return true;
}

/* Decode a bitmap image (RGB565 or DXT1) into a GX texture. wrap = GX_CLAMP for
 * [0,1] lightmaps, GX_REPEAT for tiling diffuse maps. */
static std::shared_ptr<gexxo::texture_t> load_texture(
    blam::bitm::image_t const& img,
    blam::map_ptr const&       magic,
    u8                         wrap = GX_CLAMP)
{
    auto const fmt = from_le(img.format);
    i16 const  w   = from_le(img.isize.x);
    i16 const  h   = from_le(img.isize.y);
    if(w <= 0 || h <= 0)
        return nullptr;

    // Offline-transcoded (map-transcode tool): pixel data is already in a GX
    // tiled layout -> upload directly, no decode/re-tile.
    if(is_gx_native(fmt))
    {
        u8 gxfmt;
        switch(fmt)
        {
        case blam::bitm::format_t::BC1_GX_TILED:
            gxfmt = GX_TF_CMPR;
            break;
        case blam::bitm::format_t::RGB565_GX_TILED:
            gxfmt = GX_TF_RGB565;
            break;
        case blam::bitm::format_t::I8_GX_TILED:
            gxfmt = GX_TF_I8;
            break;
        case blam::bitm::format_t::IA8_GX_TILED:
            gxfmt = GX_TF_IA8;
            break;
        case blam::bitm::format_t::RGB5A3_GX_TILED:
            gxfmt = GX_TF_RGB5A3;
            break;
        default:
            return nullptr;
        }
        u32 const total = from_le(img.size);
        if(!total)
            return nullptr;
        // img.mipmaps = GX maxlod; pixel data holds levels 0..maxlod packed
        // consecutively. Skip the top g_mip_skip levels (keep >= 1) so GX's
        // base is a lower-res mip: advance past their tiled bytes + halve the
        // dims.
        u32 const maxlod = from_le(img.mipmaps);
        u32 const skip   = std::min<u32>(g_mip_skip, maxlod);
        // RGB5A3 is stored from half the image's size down
        bool const half = gxfmt == GX_TF_RGB5A3;
        u16 bw = static_cast<u16>(half ? std::max(w / 2, 1) : w);
        u16 bh = static_cast<u16>(half ? std::max(h / 2, 1) : h);
        u32 off = 0;
        for(u32 k = 0; k < skip; k++)
        {
            off += gx_level_bytes(gxfmt, bw, bh);
            bw = static_cast<u16>(bw > 1 ? bw >> 1 : 1);
            bh = static_cast<u16>(bh > 1 ? bh >> 1 : 1);
        }
        u32 const tbytes = (off <= total) ? (total - off) : 0;
        if(!tbytes || g_tex_used + tbytes > kTexBudget)
            return nullptr;
        std::vector<libc_types::u8> pixels;
        if(!read_bitmap_pixels(img, magic, pixels) || pixels.size() < total)
            return nullptr;
        void* tiled = memalign(32, (tbytes + 31) & ~31u);
        if(!tiled)
            return nullptr;
        g_tex_used += tbytes;
        (gxfmt == GX_TF_RGB565 ? g_lm_bytes : g_dxt_bytes) += tbytes;
        std::memcpy(tiled, pixels.data() + off, tbytes);
        DCFlushRange(tiled, tbytes);
        g_tiled_bufs.push_back(tiled);
        auto tex = std::make_shared<gexxo::texture_t>(
            gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
        // Transcoded Xbox levels under one 8x8 CMPR tile come out wrong
        u32 lod = maxlod - skip;
        while(lod && std::min(bw >> lod, bh >> lod) < 8)
            lod--;
        tex->init_raw(tiled, bw, bh, gxfmt, wrap, wrap, static_cast<u8>(lod));
        return tex;
    }

    using fmt_t = blam::bitm::format_t;
    bool const is_bcn =
        fmt == fmt_t::BC1 || fmt == fmt_t::BC2 || fmt == fmt_t::BC3;
    bool const is_565 = fmt == fmt_t::R5G6B5 || fmt == fmt_t::A1RGB5 ||
                        fmt == fmt_t::ARGB4 || fmt == fmt_t::XRGB8 ||
                        fmt == fmt_t::ARGB8;
    if(!is_565 && !is_bcn)
        return nullptr; // palettised/intensity need the transcoder

    std::vector<libc_types::u8> pixels;
    if(!read_bitmap_pixels(img, magic, pixels))
        return nullptr;
    if(is_565 && !to_linear_rgb565(img, pixels, w, h))
        return nullptr;

    // Lightmaps (RGB565 source) tile 4x4 -> GX_TF_RGB565 (2 B/px);
    // diffuse/detail (DXT source) re-tile -> GX_TF_CMPR (0.5 B/px, 4x smaller
    // than expanding).
    u16 const tw     = is_565 ? ((w + 3) & ~3) : ((w + 7) & ~7);
    u16 const th     = is_565 ? ((h + 3) & ~3) : ((h + 7) & ~7);
    u32 const tbytes = is_565 ? (static_cast<u32>(tw) * th * 2)
                              : (static_cast<u32>(tw) * th / 2);
    u8 const  gxfmt  = is_565 ? GX_TF_RGB565 : GX_TF_CMPR;

    if(g_tex_used + tbytes > kTexBudget)
        return nullptr;
    void* tiled = memalign(32, (tbytes + 31) & ~31u);
    if(!tiled)
        return nullptr;
    g_tex_used += tbytes;
    (is_565 ? g_lm_bytes : g_dxt_bytes) += tbytes;

    if(is_565)
    {
        // Map RGB565 is little-endian -> swap to big-endian for GX.
        blam::gx::tile_rgb565(
            reinterpret_cast<u16 const*>(pixels.data()),
            reinterpret_cast<u16*>(tiled),
            w,
            h,
            true);
    } else // BC1/BC2/BC3 -> GX_TF_CMPR (re-tile the DXT1 colour block)
    {
        bool const bc1 = fmt == fmt_t::BC1;
        blam::gx::dxt_to_cmpr(
            pixels.data(),
            reinterpret_cast<u8*>(tiled),
            w,
            h,
            bc1 ? 8 : 16,
            bc1 ? 0 : 8);
    }
    DCFlushRange(tiled, tbytes);
    g_tiled_bufs.push_back(tiled);

    auto tex = std::make_shared<gexxo::texture_t>(
        gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
    tex->init_raw(tiled, w, h, gxfmt, wrap, wrap);
    return tex;
}

static std::shared_ptr<gexxo::texture_t> load_diffuse(
    blam::bitm::image_t const* img)
{
    if(!img)
        return nullptr;
    auto it = g_diffuse_cache.find(img);
    if(it != g_diffuse_cache.end())
        return it->second;
    auto tex             = load_texture(*img, g_internal_magic, GX_REPEAT);
    g_diffuse_cache[img] = tex;
    return tex;
}

/* A reflection cube's sphere map, baked again every frame */
struct reflection_t
{
    gx_reflection::cube_t             cube;
    u16*                              texels{nullptr};
    std::shared_ptr<gexxo::texture_t> sphere;
};

static constexpr u32 kSphereSize = 32;
static std::map<blam::bitm::image_t const*, std::shared_ptr<reflection_t>>
    g_reflections;

/* A cube bitmap's faces, shrunk to sample on the CPU */
static std::optional<gx_reflection::cube_t> load_cube(
    blam::bitm::image_t const* img)
{
    using fmt_t = blam::bitm::format_t;
    using sf    = gx_reflection::source_format;
    if(!img || from_le(img->type) != blam::bitm::type_t::tex_cube)
        return std::nullopt;
    u32 const w     = static_cast<u32>(from_le(img->isize.x));
    sf        fmt   = sf::bc1;
    u32       block = 0, bpp = 0;
    switch(from_le(img->format))
    {
    case fmt_t::BC1:
        block = 8;
        break;
    case fmt_t::BC2:
    case fmt_t::BC3:
        fmt   = sf::bc2_bc3;
        block = 16;
        break;
    case fmt_t::R5G6B5:
        fmt = sf::rgb565;
        bpp = 2;
        break;
    case fmt_t::ARGB8:
    case fmt_t::XRGB8:
        fmt = sf::bgra8;
        bpp = 4;
        break;
    default:
        return std::nullopt;
    }
    auto level_bytes = [&](u32 lw) {
        lw = std::max(lw, 1u);
        return block ? ((lw + 3) / 4) * ((lw + 3) / 4) * block : lw * lw * bpp;
    };
    std::vector<libc_types::u8> px;
    if(!w || !read_bitmap_pixels(*img, g_internal_magic, px))
        return std::nullopt;
    u32 const levels = std::max<u32>(from_le(img->mipmaps), 1);
    // Faces follow blam's bitm::image_t::cube_face_offset(): whole mip
    // chains, 128-byte aligned
    auto face_offset = [&](u32 face) -> u32 {
        u32 chain = 0;
        for(u32 i = 0; i < levels; i++)
            chain += level_bytes(w >> i);
        return face * ((chain + 127) & ~127u);
    };
    bool const swizzled =
        !block && (static_cast<u16>(from_le(img->flags)) &
                   static_cast<u16>(blam::bitm::flags_t::swizzled));

    gx_reflection::cube_t cube;
    cube.size = std::min(w, 16u);
    for(u32 f = 0; f < 6; f++)
    {
        u32 const off = face_offset(f), n = level_bytes(w);
        if(off + n > px.size())
            return std::nullopt;
        u8 const*                   src = px.data() + off;
        std::vector<libc_types::u8> linear;
        if(swizzled)
        {
            linear.resize(n);
            blam::swizzle::deswizzle_bytes(
                semantic::Span<const u8>(src, n),
                semantic::Span<u8>(linear.data(), n),
                w,
                w,
                bpp);
            src = linear.data();
        }
        cube.faces[f] = gx_reflection::decode_face(src, fmt, w, cube.size);
    }
    return cube;
}

static std::shared_ptr<reflection_t> load_reflection(
    blam::bitm::image_t const* img)
{
    if(!img)
        return nullptr;
    if(auto it = g_reflections.find(img); it != g_reflections.end())
        return it->second;
    auto& slot = g_reflections[img];
    auto  cube = load_cube(img);
    if(!cube)
        return nullptr;
    auto r    = std::make_shared<reflection_t>();
    r->cube   = std::move(*cube);
    r->texels = static_cast<u16*>(memalign(32, kSphereSize * kSphereSize * 2));
    if(!r->texels)
        return nullptr;
    r->sphere = std::make_shared<gexxo::texture_t>(
        gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1);
    r->sphere->init_raw(
        r->texels, kSphereSize, kSphereSize, GX_TF_RGB565, GX_CLAMP, GX_CLAMP);
    slot = r;
    return r;
}

/* Water's sky, see gx_reflection::bake_hemisphere(); one per water shader */
static constexpr u32 kWaterSkySize = 64;
static constexpr f32 kWaterSkyExtent =
    4.f; // tan of 76 degrees from straight up

static std::shared_ptr<gexxo::texture_t> load_water_sky(water_shader_t const& w)
{
    static std::map<
        std::tuple<blam::bitm::image_t const*, f32, f32>,
        std::shared_ptr<gexxo::texture_t>>
          skies;
    auto& slot = skies[{
        w.reflection, glm::length(w.steep), glm::length(w.grazing)}];
    if(slot)
        return slot;
    auto cube = load_cube(w.reflection);
    if(!cube)
        return nullptr;
    auto tex = std::make_shared<gexxo::texture_t>(
        gexxo::textures::type::d2,
        typing::pixels::PixDesc{typing::pixels::pix_fmt::RGB565},
        1);
    tex->alloc({kWaterSkySize, kWaterSkySize, 1});
    if(!tex->m_storage)
        return nullptr;
    gx_reflection::bake_hemisphere(
        *cube,
        kWaterSkySize,
        kWaterSkyExtent,
        w.steep,
        w.grazing,
        static_cast<u16*>(tex->m_storage));
    DCFlushRange(tex->m_storage, kWaterSkySize * kWaterSkySize * 2);
    slot = tex;
    return tex;
}

/* Water base maps clamp rather than tile */
static std::shared_ptr<gexxo::texture_t> load_water_base(
    blam::bitm::image_t const* img)
{
    static std::map<
        blam::bitm::image_t const*,
        std::shared_ptr<gexxo::texture_t>>
        bases;
    if(!img)
        return nullptr;
    auto& slot = bases[img];
    if(!slot)
        slot = load_texture(*img, g_internal_magic, GX_CLAMP);
    return slot;
}

/* A few sphere maps per frame, in turn, for this frame's camera: at this
 * size a few frames of lag don't show */
static void bake_reflections(Matf4 const& view)
{
    static auto const dirs      = gx_reflection::eye_directions(kSphereSize);
    static u32        cursor    = 0;
    constexpr u32     per_frame = 1;
    if(g_reflections.empty())
        return;
    u32 const count = static_cast<u32>(g_reflections.size());
    auto      it    = g_reflections.begin();
    std::advance(it, cursor % count);
    for(u32 n = 0; n < std::min(per_frame, count); n++)
    {
        if(auto& r = it->second)
        {
            gx_reflection::bake(r->cube, glm::mat3(view), dirs, r->texels);
            DCFlushRange(r->texels, kSphereSize * kSphereSize * 2);
        }
        if(++it == g_reflections.end())
            it = g_reflections.begin();
    }
    cursor += per_frame;
    GX_InvalidateTexAll();
}

/* A chicago colour or alpha function as a TEV combiner, which works out
 * d op ((1 - c) * a + c * b): "current" is the result so far, "next map"
 * this stage's texture */
static gexxo::program_t::stage_t::combiner_t chicago_combiner(
    u16 function, bool alpha)
{
    using fn            = blam::shader::chicago::color_function;
    u8 const cur        = alpha ? GX_CA_APREV : GX_CC_CPREV;
    u8 const next       = alpha ? GX_CA_TEXA : GX_CC_TEXC;
    u8 const zero       = alpha ? GX_CA_ZERO : GX_CC_ZERO;
    u8 const cur_alpha  = alpha ? GX_CA_APREV : GX_CC_APREV;
    u8 const next_alpha = alpha ? GX_CA_TEXA : GX_CC_TEXA;
    gexxo::program_t::stage_t::combiner_t c{zero, zero, zero, cur};
    switch(static_cast<fn>(function))
    {
    case fn::current:
        break;
    case fn::next_map:
        c.d = next;
        break;
    case fn::double_multiply:
        c.scale = GX_CS_SCALE_2;
        [[fallthrough]];
    case fn::multiply:
        c.b = cur;
        c.c = next;
        c.d = zero;
        break;
    case fn::add_signed_current:
    case fn::add_signed_next_map:
        c.bias = GX_TB_SUBHALF;
        [[fallthrough]];
    case fn::add:
        c.a = next;
        break;
    case fn::subtract_current:
        c.a  = next;
        c.op = GX_TEV_SUB;
        break;
    case fn::subtract_next_map:
        c.a  = cur;
        c.d  = next;
        c.op = GX_TEV_SUB;
        break;
    case fn::blend_current_alpha:
        c = {next, cur, cur_alpha, zero};
        break;
    case fn::blend_current_alpha_inverse:
        c = {cur, next, cur_alpha, zero};
        break;
    case fn::blend_next_map_alpha:
        c = {cur, next, next_alpha, zero};
        break;
    case fn::blend_next_map_alpha_inverse:
        c = {next, cur, next_alpha, zero};
        break;
    }
    return c;
}

/* A stage per map: the first is taken as is, the rest combined into it; for
 * model parts and structure submeshes */
template<typename Part>
static void build_chicago(gexxo::api& gfx, Part& part)
{
    using stage_t   = gexxo::program_t::stage_t;
    using channel_t = gexxo::program_t::channel_t;
    using bind_t    = gexxo::texture_binding_t;
    auto prog       = gfx.alloc_program();
    prog->channels  = {channel_t{.channel = channel_t::color0a0}};
    for(u32 i = 0; i < part.chicago.size(); i++)
    {
        auto const& layer = part.chicago[i];
        auto        tex   = load_diffuse(layer.image);
        if(!tex)
            return;
        auto const tc =
            static_cast<stage_t::texcoord_t>(stage_t::texcoord0 + i);
        auto const tm = static_cast<stage_t::texmap_t>(stage_t::texmap0 + i);
        part.chicago_maps.push_back(
            bind_t{
                .texture  = tex,
                .texmap   = tm,
                .texcoord = tc,
                .gen_mtx  = static_cast<u32>(GX_TEXMTX0 + i * 3)});
        part.chicago_uv.push_back(
            glm::scale(
                glm::translate(Matf4{1.f}, Vecf3{layer.offset, 0.f}),
                Vecf3{layer.scale, 1.f}));
        stage_t stage{
            .stage    = static_cast<stage_t::id_t>(stage_t::stage0 + i),
            .op       = stage_t::custom,
            .texcoord = tc,
            .texmap   = tm,
            .color    = channel_t::color_null};
        if(i == 0)
        {
            stage.color_combiner = {
                GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC};
            stage.alpha_combiner = {
                GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA};
        } else
        {
            // A map's functions say how it combines with the map after it
            auto const& prev     = part.chicago[i - 1];
            stage.color_combiner = chicago_combiner(prev.color_function, false);
            stage.alpha_combiner = chicago_combiner(prev.alpha_function, true);
        }
        prog->stages.push_back(stage);
    }
    part.chicago_program = std::move(prog);
}

/* sotr parts compiled for the TEV; the rest keep their first map */
static u32 g_sotr_built = 0, g_sotr_failed = 0;

static void build_sotr(gexxo::api& gfx, mdl_part& part)
{
    using stage_t    = gexxo::program_t::stage_t;
    using bind_t     = gexxo::texture_binding_t;
    auto const& info = *part.sotr;
    if(info.stages.empty())
        return;
    auto compiled = gx_sotr::compile(info.stages);
    for(auto const& st : compiled.stages)
        if(st.texmap != stage_t::texmap_null &&
           st.texmap - stage_t::texmap0 >= static_cast<i32>(info.maps.size()))
            compiled.ok = false;
    if(!compiled.ok)
    {
        g_sotr_failed++;
        return;
    }
    std::vector<bind_t> maps;
    for(u32 i = 0; i < info.maps.size(); i++)
    {
        auto tex = load_diffuse(info.maps[i].image);
        if(!tex)
        {
            g_sotr_failed++;
            return;
        }
        maps.push_back(
            bind_t{
                .texture = tex,
                .texmap  = static_cast<stage_t::texmap_t>(stage_t::texmap0 + i),
                .texcoord =
                    static_cast<stage_t::texcoord_t>(stage_t::texcoord0 + i),
                .gen_mtx = static_cast<u32>(GX_TEXMTX0 + i * 3)});
    }
    auto prog         = gfx.alloc_program();
    prog->channels    = {gexxo::program_t::channel_t{}};
    prog->stages      = std::move(compiled.stages);
    part.sotr_program = std::move(prog);
    part.sotr_maps    = std::move(maps);
    part.sotr_konst   = std::move(compiled.konst);
    g_sotr_built++;
}

/* A posable part's batches, see gx_skin::split() */
static u32 g_batches = 0;

static void build_batches(gexxo::api& gfx, mdl_part& part)
{
    using vertex_t   = gx_skin::batch_vertex<mdl_vertex>;
    using attr_t     = gexxo::vertex_attribute;
    constexpr u64 at = offsetof(vertex_t, v);
    for(auto& b : gx_skin::split(part.verts, part.indices))
    {
        mdl_part::batch_t out;
        out.vao = gfx.alloc_vertex_array();
        out.vbo = gfx.alloc_buffer(gexxo::buffers::vertex, RSCA::ReadOnly);
        out.ebo = gfx.alloc_buffer(gexxo::buffers::element, RSCA::ReadOnly);
        out.index_count = static_cast<u32>(b.triangles.size());
        out.keys        = std::move(b.keys);
        out.vbo->commit(
            gsl::span<vertex_t const>(b.verts.data(), b.verts.size()));
        out.ebo->commit(
            gsl::span<u16 const>(b.triangles.data(), b.triangles.size()));
        // GX order: matrix index, POS, NRM, TEX0
        out.vao->add({
            .index = 0,
            .role  = attr_t::matrix_index,
            .value =
                {.offset = 0,
                 .stride = sizeof(vertex_t),
                 .count  = 1,
                 .type   = semantic::type_t::u8},
        });
        out.vao->add({
            .index = 1,
            .role  = attr_t::position,
            .value = {.offset = at, .stride = sizeof(vertex_t), .count = 3},
        });
        out.vao->add({
            .index = 2,
            .role  = attr_t::normal,
            .value =
                {.offset = at + offsetof(mdl_vertex, nrm),
                 .stride = sizeof(vertex_t),
                 .count  = 3,
                 .type   = semantic::type_t::i8,
                 .frac   = 6},
        });
        out.vao->add({
            .index = 3,
            .role  = attr_t::texcoord0,
            .value =
                {.offset = at + offsetof(mdl_vertex, uv),
                 .stride = sizeof(vertex_t),
                 .count  = 2},
        });
        out.vao->set_buffer(gexxo::buffers::vertex, out.vbo, 0);
        out.vao->set_buffer(gexxo::buffers::element, out.ebo);
        part.batches.push_back(std::move(out));
        g_batches++;
    }
}

/* An animation function over its period, 0..1 */
static f32 sotr_wave(u16 function, f32 period, f32 t)
{
    using fn = blam::shader::animation_function;
    switch(static_cast<fn>(function))
    {
    case fn::one:
        return 1.f;
    case fn::zero:
        return 0.f;
    default:
        break;
    }
    if(period == 0.f)
        return 0.5f;
    f32 const phase = glm::fract(t / period);
    switch(static_cast<fn>(function))
    {
    case fn::slide:
    case fn::slide_variable:
        return 1.f - std::abs(2.f * phase - 1.f);
    case fn::cosine:
    case fn::cosine_variable:
        return std::cos(phase * glm::two_pi<f32>()) * 0.5f + 0.5f;
    default:
        return 0.5f;
    }
}

/* Constant 0's colour is stage 0's, its alpha each stage's own; unset
 * constants are white, so they multiply to nothing */
static Vecf4 sotr_konst(
    sotr_info const& info, gx_sotr::konst_recipe_t const& r, f32 t)
{
    auto unset = [](Vecf4 const& a, Vecf4 const& b) {
        return a == Vecf4{0.f} && b == Vecf4{0.f};
    };
    auto const& own = info.constants[r.stage];
    if(r.which == 1)
        return unset(own.color1, own.color1) ? Vecf4{1.f} : own.color1;
    auto value = [&](sotr_info::constants_t const& k) {
        if(unset(k.lower, k.upper))
            return Vecf4{1.f};
        f32 const f =
            k.object_driven ? 0.f : sotr_wave(k.function, k.period, t);
        return glm::mix(k.lower, k.upper, f);
    };
    auto const& s0  = info.constants[0];
    Vecf3       rgb = Vecf3(value(s0));
    if(s0.object_driven && !unset(s0.lower, s0.upper))
        rgb = glm::mix(rgb, Vecf3{1.f}, 0.35f); // pale, not fully saturated
    return Vecf4(rgb, value(own).a);
}

/* A map's texture matrix at t seconds: its scale and offset, scrolled */
template<typename Map>
static Matf4 map_uv(Map const& m, f32 t)
{
    using fn    = blam::shader::animation_function;
    auto offset = [t](uv_anim_t const& a) {
        if(a.period == 0.f)
            return 0.f;
        f32 const phase = glm::fract(t / a.period);
        switch(static_cast<fn>(a.function))
        {
        case fn::slide:
        case fn::slide_variable:
            return phase * a.scale;
        case fn::cosine:
        case fn::cosine_variable:
            return std::cos(phase * glm::two_pi<f32>()) * a.scale;
        default:
            return 0.f;
        }
    };
    Vecf2 const scroll{offset(m.u), offset(m.v)};
    return glm::scale(
        glm::translate(Matf4{1.f}, Vecf3{m.offset + scroll, 0.f}),
        Vecf3{m.scale, 1.f});
}

// Fly-cam state (Halo world space, Z up), driven by the GameCube pad.
static bool  g_cam_ready = false;
static f32   g_secs      = 0.f; // since the first frame, for animated shaders
static Vecf3 g_cam_pos{};
static Matf4 g_view{1.f};       // this frame's world -> eye
static f32   g_cam_yaw   = 0.f; // around +Z
static f32   g_cam_pitch = 0.f; // up/down

/* Our own body while we're dead: it falls where we stood, and the view
 * leaves first person to circle it until the server brings us back */
struct own_death_t
{
    size_t slot; // g_objects
    Vecf3  feet;
    f32    facing; // yaw
    f32    frame{0.f};
    f32    since{0.f}; // s
};

static std::optional<own_death_t> g_own_death;

/* Walking: the server moves the camera with its biped, from our controls */
static bool  g_walking     = false;
static bool  g_walk_toggle = false;
static Vecf2 g_walk_move{}; // forward, right
static u32   g_walk_intents = 0; // InputIntent

/* View-frustum culling: 6 planes from the view-projection matrix (normalized),
 * sphere-vs-frustum test. Matches the gexxo-fixed 90deg/4:3/0.1-100 projection.
 */
struct frustum_t
{
    Vecf4 planes[6];
};

static frustum_t make_frustum(Matf4 const& m)
{
    auto row = [&](int i) { return Vecf4(m[0][i], m[1][i], m[2][i], m[3][i]); };
    frustum_t f;
    f.planes[0] = row(3) + row(0); // left
    f.planes[1] = row(3) - row(0); // right
    f.planes[2] = row(3) + row(1); // bottom
    f.planes[3] = row(3) - row(1); // top
    f.planes[4] = row(3) + row(2); // near
    f.planes[5] = row(3) - row(2); // far
    for(auto& p : f.planes)
        p /= glm::length(Vecf3(p));
    return f;
}

static bool sphere_visible(frustum_t const& f, Vecf3 const& c, f32 r)
{
    for(auto const& p : f.planes)
        if(p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r)
            return false;
    return true;
}

static Matf4 const g_proj =
    glm::perspective(glm::radians(90.f), 4.f / 3.f, 0.1f, 100.f);

static Vecf3 cam_forward()
{
    f32 const cp = std::cos(g_cam_pitch);
    return Vecf3{
        std::cos(g_cam_yaw) * cp,
        std::sin(g_cam_yaw) * cp,
        std::sin(g_cam_pitch)};
}

/* --- Start menu: ui.map behind it, connect or a map on its own ----------- */

static std::optional<std::pair<std::string, std::string>> gateway_config();

struct menu_t
{
    std::vector<std::string> maps; // on the disc or SD, for freecam
    u32                      sel{0};
    bool                     picking_map{false};
    std::string              note; // why the last pick didn't go
    f32                      last_stick{0.f};
};

static menu_t                                g_menu;
static std::optional<gx_audio::background_t> g_menu_music;

/* The game files whose names end so, sorted */
static std::vector<std::string> game_files_ending(std::string_view suffix)
{
    std::vector<std::string> out;
    auto keep = [&out, suffix](std::string name) {
        if(name.size() > suffix.size() && name.ends_with(suffix))
            out.push_back(std::move(name));
    };
#if defined(COFFEE_GEKKO)
    namespace dvd = platform::file::gekko::dvd;
    if(dvd::mounted())
        for(auto const& f : dvd::detail::g_files)
            keep(f.name);
    else
    {
        std::string dir = game_path("x");
        dir.pop_back();
        if(DIR* d = opendir(dir.c_str()))
        {
            while(dirent* e = readdir(d))
                keep(e->d_name);
            closedir(d);
        }
    }
#endif
    std::sort(out.begin(), out.end());
    return out;
}

static std::vector<std::string> maps_on_disc()
{
    static constexpr std::array<std::string_view, 4> not_levels{
        "ui.map", "bitmaps.map", "sounds.map", "loc.map"};
    auto out = game_files_ending(".map");
    std::erase_if(out, [](auto const& name) {
        return std::find(not_levels.begin(), not_levels.end(), name) !=
               not_levels.end();
    });
    return out;
}

/* The title music, sound\music\title1\title1 */
static void load_menu_music(blam::map_container<map_version> const& c)
{
    u32 const   cnt = from_le(c.tags->tag_count);
    auto const* tg  = c.tags->tags(c.map);
    for(u32 i = 0; i < cnt; i++)
        if(tg[i].matches(blam::tag_class_t::lsnd) &&
           blam::name_of(c, tg[i]) == "sound\\music\\title1\\title1")
        {
            struct
            {
                blam::tag_index<> tag_id;
            } const ref{tg[i].tag_id};
            g_menu_music = g_fx_lib.bank.background(c, ref);
            return;
        }
}

/* BlamGX run again from the start with options. Returns only if it can't,
 * and says why */
static std::string relaunch(gx_launch::options_t const& opts)
{
#if defined(COFFEE_GEKKO)
    LOG("relaunching");
    std::string const why =
        gx_launch::relaunch(opts.args(), [] { AUDIO_StopDMA(); });
    LOG("relaunch failed: %s", why.c_str());
    return "Can't start it: " + why;
#else
    return "Not on a GameCube";
#endif
}

#if defined(COFFEE_GEKKO)
/* libogc's hook at the start of SYS_Init: nothing has run yet */
extern "C" void __SYS_PreInit()
{
    gx_launch::take_snapshot();
}
#endif

static void leave_server();

/* Start in play: back to the menu, when there is one */
static void back_to_menu()
{
    if(game_file_size("ui.map"))
        leave_server();
    if(game_file_size("ui.map"))
        relaunch(
            {.mode   = gx_launch::mode_t::menu,
             .server = g_launch.server,
             .fps    = g_launch.fps});
}

/* The pad in the menu: up/down picks, A goes, B backs out */
static void menu_input(u16 down, f32 stick)
{
    if(down & PAD_BUTTON_LEFT)
        g_launch.fps = !g_launch.fps;
    if(g_lobby)
    {
        if(down & PAD_BUTTON_B)
            back_to_menu();
        return;
    }
    u32 const           count =
        g_menu.picking_map ? static_cast<u32>(g_menu.maps.size()) : 2u;
    bool const          up_edge = stick > .5f && g_menu.last_stick <= .5f;
    bool const          dn_edge = stick < -.5f && g_menu.last_stick >= -.5f;
    g_menu.last_stick           = stick;
    if(count && ((down & PAD_BUTTON_UP) || up_edge))
        g_menu.sel = (g_menu.sel + count - 1) % count;
    if(count && ((down & PAD_BUTTON_DOWN) || dn_edge))
        g_menu.sel = (g_menu.sel + 1) % count;
    if((down & PAD_BUTTON_B) && g_menu.picking_map)
    {
        g_menu.picking_map = false;
        g_menu.sel         = 1;
    }
    if(!(down & PAD_BUTTON_A))
        return;
    gx_launch::options_t next{.server = g_launch.server, .fps = g_launch.fps};
    if(g_menu.picking_map)
    {
        if(g_menu.maps.empty())
            return;
        next.mode = gx_launch::mode_t::freecam;
        next.map  = g_menu.maps[g_menu.sel];
    } else if(g_menu.sel == 0)
    {
        // Read when asked for: from an SD card it takes a frame's time
        if(!gateway_config())
        {
            g_menu.note = "No gateway.txt to connect with";
            return;
        }
        next.mode = gx_launch::mode_t::connect;
    } else
    {
        g_menu.maps        = maps_on_disc();
        g_menu.picking_map = true;
        g_menu.sel         = 0;
        g_menu.note        = g_menu.maps.empty() ? "No maps found" : "";
        return;
    }
    g_menu.note = relaunch(next);
}

/* A line of text from its top left, canvas pixels */
static f32 g_fps = 0.f; // frames drawn in the last second

static void text_pieces(
    std::string_view                text,
    Vecf2                           at,
    Vecf3                           color,
    std::vector<gx_hud::reticle_t>& out,
    f32                             scale = 1.f);

/* The frame rate, top right, when asked for */
static void fps_pieces(std::vector<gx_hud::reticle_t>& out)
{
    if(!g_launch.fps)
        return;
    i32 const tenths = static_cast<i32>(g_fps * 10.f + .5f);
    // In the very corner, above the shield meter
    text_pieces(
        std::to_string(tenths / 10) + "." + std::to_string(tenths % 10),
        Vecf2(598.f, 2.f),
        Vecf3(1.f, .9f, .2f),
        out);
}

static void text_pieces(
    std::string_view                text,
    Vecf2                           at,
    Vecf3                           color,
    std::vector<gx_hud::reticle_t>& out,
    f32                             scale)
{
    Vecf2 pen = at + Vecf2(0.f, g_font.ascend * scale);
    for(char const ch : text)
        if(auto const* g = g_font.glyph(static_cast<char16_t>(ch)))
        {
            if(auto f = g_glyph_frames.find(ch);
               f != g_glyph_frames.end() && g->size.x > 0)
                out.push_back({
                    .frame  = f->second,
                    .size   = g->size * scale,
                    .offset = pen + (g->size * .5f - g->origin) * scale -
                              Vecf2(320.f, 240.f),
                    .color = color,
                });
            pen.x += g->advance * scale;
        }
}

static void lobby_pieces(std::vector<gx_hud::reticle_t>& out);

static void menu_pieces(std::vector<gx_hud::reticle_t>& out)
{
    if(g_lobby)
        return lobby_pieces(out);
    Vecf3 const   picked{1.f, .85f, .35f}, other{.7f, .75f, .8f};
    f32 const     line = g_font.line;
    Vecf2         at{72.f, 300.f};
    constexpr u32 shown = 6;
    if(!g_menu.picking_map)
    {
        text_pieces("Connect", at, g_menu.sel == 0 ? picked : other, out);
        text_pieces("Freecam", at + Vecf2(0.f, line), g_menu.sel == 1 ? picked : other, out);
    } else
    {
        u32 const first = g_menu.sel >= shown ? g_menu.sel - shown + 1 : 0;
        for(u32 i = first; i < g_menu.maps.size() && i < first + shown; i++)
        {
            auto const& name = g_menu.maps[i];
            text_pieces(
                std::string_view(name).substr(0, name.size() - 4),
                at + Vecf2(0.f, line * static_cast<f32>(i - first)),
                i == g_menu.sel ? picked : other,
                out);
        }
    }
    if(!g_menu.note.empty())
        text_pieces(g_menu.note, {72.f, 300.f + line * (shown + 1)}, {1.f, .4f, .3f}, out);
}

/* D-pad up held: draw the scores */
static bool g_show_scores = false;

/* Update the fly-cam from the controller: left stick = move/strafe, C-stick =
 * look, A/B = up/down, R = speed boost, Z = walk/fly when joined. Walking:
 * X jumps, B strikes, A uses and reloads, Y swaps weapons, D-pad left the
 * grenade type, D-pad right the flashlight, D-pad down toggles crouch, D-pad
 * up shows the scores. dt in seconds. No-op without a pad (headless), so the camera just
 * sits at the spawn. */
static void update_camera(f32 dt)
{
    if(!g_cam_ready)
    {
        // Behind and above the first spawn, so its biped is in view
        g_cam_yaw   = g_spawn_rot;
        g_cam_pitch = -0.25f;
        g_cam_pos   = g_spawn_pos - cam_forward() * 1.5f + Vecf3{0, 0, 0.9f};
        g_cam_ready = true;
    }
#if defined(COFFEE_GEKKO)
    PAD_ScanPads();
    auto dz = [](s8 v) { // -127..127 -> -1..1 with a deadzone
        return std::abs(static_cast<int>(v)) < 15 ? 0.f : v / 127.f;
    };
    f32 const lx = dz(PAD_StickX(0)), ly = dz(PAD_StickY(0));
    f32 const cx = dz(PAD_SubStickX(0)), cy = dz(PAD_SubStickY(0));

    if(!g_in_menu) // the menu's view stays put
    {
        g_cam_yaw -= cx * 2.5f * dt; // look
        g_cam_pitch -= cy * 2.0f * dt;
        g_cam_pitch = std::clamp(g_cam_pitch, -1.45f, 1.45f);
    }

    u16 const btn  = PAD_ButtonsHeld(0);
    g_show_scores  = !g_in_menu && (btn & PAD_BUTTON_UP);
    u16 const down = PAD_ButtonsDown(0);
    if(g_in_menu)
    {
        menu_input(down, ly);
        return;
    }
    if(down & PAD_BUTTON_START)
        back_to_menu();
    if(down & PAD_TRIGGER_Z)
        g_walk_toggle = true;
    // Walking, D-pad left switches grenades instead
    if(!g_walking && (down & PAD_BUTTON_LEFT))
        g_launch.fps = !g_launch.fps;
    static bool crouched = false; // D-pad down toggles it
    if(down & PAD_BUTTON_DOWN)
        crouched = !crouched;
    if(g_walking)
    {
        g_walk_move = {ly, lx};
        g_drive     = {ly, lx};
        if(down & PAD_BUTTON_A)
            g_use_pressed = true;
        // A reloads and picks up alike
        // Triggers by how far they're pulled, before the click
        g_walk_intents =
            (PAD_TriggerR(0) > 100 ? std::to_underlying(InputIntent::fire)
                                   : 0u) |
            (PAD_TriggerL(0) > 100 ? std::to_underlying(InputIntent::grenade)
                                   : 0u);
        for(auto [button, intent] : {
                std::pair{PAD_BUTTON_X, InputIntent::jump},
                std::pair{PAD_BUTTON_B, InputIntent::melee},
                std::pair{PAD_BUTTON_A, InputIntent::use | InputIntent::reload},
                std::pair{PAD_BUTTON_Y, InputIntent::swap},
                std::pair{PAD_BUTTON_LEFT, InputIntent::grenade_switch},
                std::pair{PAD_BUTTON_RIGHT, InputIntent::flashlight},
            })
            if(btn & button)
                g_walk_intents |= std::to_underlying(intent);
        if(crouched)
            g_walk_intents |= std::to_underlying(InputIntent::crouch);
        return;
    }
    f32 const boost = 1.f + (PAD_TriggerR(0) / 255.f) * 4.f;
    f32 const speed = 8.f * dt * boost; // world units/sec

    Vecf3 const fwd   = cam_forward();
    Vecf3 const right = glm::normalize(glm::cross(fwd, Vecf3{0.f, 0.f, 1.f}));
    g_cam_pos += fwd * (ly * speed) + right * (lx * speed);
    if(btn & PAD_BUTTON_A)
        g_cam_pos.z += speed;
    if(btn & PAD_BUTTON_B)
        g_cam_pos.z -= speed;
#else
    (void)dt;
#endif
}

static Matf4 make_modelview(f32 spin)
{
    // First-person fly-cam from the player spawn (Halo world space is Z-up;
    // world units feed the fixed 90deg/0.1-100 GX projection directly).
    if(g_own_death)
    {
        // Behind and above the body, circling it slowly (wu, rad/s)
        constexpr f32 back = 1.2f, up = .6f, spin_rate = .25f;
        f32 const     a = g_own_death->facing + glm::pi<f32>() +
                      g_own_death->since * spin_rate;
        Vecf3 const at = g_own_death->feet + Vecf3{0.f, 0.f, .15f};
        Vecf3 const from =
            at + Vecf3{std::cos(a) * back, std::sin(a) * back, up};
        return glm::lookAt(from, at, Vecf3{0.f, 0.f, 1.f});
    }
    if(g_have_spawn || g_cam_ready)
    {
        Vecf3 const fwd = cam_forward();
        return glm::lookAt(g_cam_pos, g_cam_pos + fwd, Vecf3{0.f, 0.f, 1.f});
    }
    (void)spin;

    // Fallback: orbit the whole BSP scaled to fit.
    Vecf3 const center = (g_bb_min + g_bb_max) * 0.5f;
    Vecf3 const ext    = g_bb_max - g_bb_min;
    f32 const   radius = std::max({ext.x, ext.y, ext.z, 1.f}) * 0.5f;
    f32 const   scale  = 18.f / radius;
    Matf4       m{1.f};
    m = glm::translate(m, Vecf3{0.f, 0.f, -45.f});
    m = glm::rotate(m, glm::radians(-55.f), Vecf3{1.f, 0.f, 0.f});
    m = glm::rotate(m, spin, Vecf3{0.f, 0.f, 1.f});
    m = glm::scale(m, Vecf3{scale});
    m = glm::translate(m, -center);
    return m;
}

static GXColor to_gx(Vecf3 const& c, f32 scale = 255.f)
{
    auto ch = [scale](f32 v) {
        return static_cast<u8>(std::clamp(v * scale, 0.f, 255.f));
    };
    return {ch(c.r), ch(c.g), ch(c.b), 0xFF};
}

/* The sky's sun for the objects, in eye space (GX lights are) */
static void load_sun(Matf4 const& view, sky_t const& sky)
{
    Vecf3 const eye = glm::mat3(view) * glm::normalize(sky.sun_dir);
    GXLightObj  sun;
    // A far point light is how GX does a directional one
    GX_InitLightPos(&sun, -eye.x * 1e5f, -eye.y * 1e5f, -eye.z * 1e5f);
    GX_InitLightColor(&sun, to_gx(sky.sun_color));
    GX_LoadLightObj(&sun, GX_LIGHT0);
    GX_SetChanAmbColor(GX_COLOR0A0, to_gx(sky.ambient));
}

/* The sky of the camera's cluster; indoors (no sky) gets none */
static sky_t const* active_sky()
{
    static sky_t const fallback{};
    if(g_skies.empty())
        return &fallback;
    auto const cluster = cluster_at(g_cam_pos);
    if(!cluster)
        return &g_skies[0]; // outside the BSP: keep it simple
    if(*cluster >= g_cluster_sky.size())
        return &g_skies[0];
    i16 const idx = g_cluster_sky[*cluster];
    return idx >= 0 && static_cast<u32>(idx) < g_skies.size() ? &g_skies[idx]
                                                              : nullptr;
}

/* Halo fog thickens to `density` at the opaque distance; GX fog is linear
 * to full colour at its end, so the end moves out for thin fog. The clip
 * plane is at 100 units, which the fog hides */
static void set_fog(sky_t const* sky)
{
    if(!sky || sky->fog_density <= 0.f || sky->fog_opaque <= sky->fog_start)
    {
        GX_SetFog(GX_FOG_NONE, 0, 1, 0.1f, 100.f, GXColor{0, 0, 0, 0xFF});
        return;
    }
    f32 const density = std::min(sky->fog_density, 1.f);
    f32 const end =
        sky->fog_start + (sky->fog_opaque - sky->fog_start) / density;
    GX_SetFog(
        GX_FOG_LIN,
        sky->fog_start,
        std::min(end, 100.f),
        0.1f,
        100.f,
        to_gx(sky->fog_color));
}
#endif

#if defined(COFFEE_GEKKO)
/* --- network play through BlamGCGateway ----------------------------------- */

static gx_net::client_t      g_net;
static std::map<u32, size_t> g_net_objects;    // net id -> g_objects
static std::map<u32, size_t> g_remote_players; // player idx -> g_objects

/* The score table drawn while D-pad up is held, best first, ours lit */
static void score_pieces(std::vector<gx_hud::reticle_t>& out)
{
    auto rows = g_net.scores();
    if(rows.empty())
        return;
    std::ranges::sort(
        rows, [](auto const& a, auto const& b) { return a.score > b.score; });
    Vecf3 const head{.7f, .75f, .8f}, own{1.f, .85f, .35f}, other{1.f};
    Vecf2       at{96.f, 96.f};
    auto        row = [&](std::string_view name,
                   std::string const& kills,
                   std::string const& deaths,
                   std::string const& score,
                   Vecf3 const&       color) {
        text_pieces(name.substr(0, 20), at, color, out);
        text_pieces(kills, at + Vecf2(290.f, 0.f), color, out);
        text_pieces(deaths, at + Vecf2(350.f, 0.f), color, out);
        text_pieces(score, at + Vecf2(410.f, 0.f), color, out);
        at.y += g_font.line;
    };
    row("Player", "Kills", "Deaths", "Score", head);
    for(auto const& r : rows)
        row(g_net.player_name(r.player_idx),
            std::to_string(r.kills),
            std::to_string(r.deaths),
            std::to_string(r.score),
            r.player_idx == g_net.player_idx() ? own : other);
}

/* Riders, by their g_objects index: which object they sit in, which seat */
struct rider_t
{
    size_t vehicle;
    i16    seat;
};
static std::map<size_t, rider_t> g_riders;

/* A rider's place this frame, off its vehicle as that stands here */
static std::optional<Matf4> seat_place(rider_t const& rider)
{
    if(rider.vehicle >= g_objects.size() || g_objects[rider.vehicle].hidden)
        return std::nullopt;
    auto const& vehicle = g_objects[rider.vehicle];
    auto        seats   = g_vehicle_seats.find(vehicle.model_id);
    if(seats == g_vehicle_seats.end() || rider.seat < 0 ||
       static_cast<size_t>(rider.seat) >= seats->second.size())
        return std::nullopt;
    return vehicle.xform * seats->second[rider.seat].at;
}

/* The sitting pose of a rider, if its graph has one for the seat */
static std::vector<Matf4> const* seated_pose(size_t index)
{
    auto rider = g_riders.find(index);
    if(rider == g_riders.end() || rider->second.vehicle >= g_objects.size())
        return nullptr;
    auto seats = g_vehicle_seats.find(g_objects[rider->second.vehicle].model_id);
    auto poses = g_npc_poses.find(g_objects[index].model_id);
    if(seats == g_vehicle_seats.end() || poses == g_npc_poses.end() ||
       rider->second.seat < 0 ||
       static_cast<size_t>(rider->second.seat) >= seats->second.size())
        return nullptr;
    auto sat = poses->second.seated.find(
        seats->second[rider->second.seat].label);
    return sat == poses->second.seated.end() ? nullptr : &sat->second;
}

static void seat_rider(size_t index, gx_net::seat_t const& seat)
{
    auto vehicle = g_net_objects.find(seat.vehicle);
    if(seat.vehicle == 0 || vehicle == g_net_objects.end())
    {
        if(g_riders.erase(index))
            LOG("net: object %u got out", static_cast<unsigned>(index));
        return;
    }
    g_riders[index] = {vehicle->second, seat.seat};
    LOG("net: object %u sits in %08x seat %d%s",
        static_cast<unsigned>(index),
        seat.vehicle,
        seat.seat,
        seated_pose(index) ? "" : ", no pose for it");
}

static void place_instance(object_inst& inst, Matf4 const& xform);

/* Riders sit where their seats are: the vehicle may have moved since */
static void place_riders()
{
    for(auto it = g_riders.begin(); it != g_riders.end();)
        if(auto const at = seat_place(it->second))
        {
            place_instance(g_objects[it->first], *at);
            ++it;
        } else
            it = g_riders.erase(it);
}

/* A camera on a deck comes in the deck's frame; nothing if that's unknown */
static std::optional<gx_net::camera_sync_t> off_deck(gx_net::camera_sync_t c)
{
    if(!c.deck)
        return c;
    auto it = g_net_objects.find(c.deck);
    if(it == g_net_objects.end())
        return std::nullopt;
    c.position = Vecf3(g_objects[it->second].xform * Vecf4(c.position, 1.f));
    return c;
}

/* What a remote player's biped is doing, from where the server puts it */
struct posed_t
{
    Vecf3              last{0.f}; // feet
    f32                last_time{-1.f};
    Vecf3              velocity{0.f};
    Vecf3              facing{1.f, 0.f, 0.f};
    i32                clip{-1};
    f32                frame{0.f};
    std::vector<Matf4> skin;
    i32                skinned_clip{-1}; // what `skin` is a pose of
    u32                skinned_frame{0};
};

static std::map<size_t, posed_t> g_posed; // by g_objects index

/* Weapons in players' hands, and shots in flight, as the server reports */
static std::map<u32, blam::tag_index<>> g_held; // player idx -> weap
static std::map<u32, Vecf3>             g_aim;  // player idx -> look direction

struct projectile_t
{
    Vecf3             pos, vel;
    Vecf3             origin; // where it was fired from
    f32               gravity{0.f};
    blam::tag_index<> tag, model;
    u32               shooter{0};
    f32               age{0.f};
    f32               timer{-1.f};    // to detonation, once running
    bool              resting{false}; // stopped by the structure
    bool              spent{false};   // ended: its last streak drawn once more
};

static std::vector<projectile_t> g_projectiles;
static constexpr size_t          kMaxProjectiles = 96;
// As BlamGraphics flies them
static constexpr f32 kGravity        = 9.81f / 3.048f; // wu/s^2
static constexpr f32 kProjectileLife = 3.f;  // s, a shot that hits nothing
static constexpr f32 kGrenadeLife    = 30.f; // s, a fuse that never starts
static constexpr f32 kRestSpeed      = .3f;  // wu/s: slower settles
static constexpr f32 kSurfaceGap     = .01f; // off a surface after a bounce
static constexpr f32 kTick           = 1.f / 30.f; // its longest step
static gx_effects::system_t      g_fx{g_fx_lib, g_audio};
static gx_sprites::batcher_t     g_sprites;
// Our own shots' flashes, drawn with the first-person gun
static gx_effects::system_t      g_fx_fp{g_fx_lib, g_audio};
static gx_sprites::batcher_t     g_fp_sprites;
static gx_hud::hud_t             g_hud;
static gx_hud::hud_t             g_flare_hud;
static constexpr u16             kFlareQuads = 48;
static constexpr f32         kEyeHeight = 0.62f;
/* From the bind pose's hanging hand up to where an aiming one is */
static Vecf4 const kAimingHand{0.1f, 0.f, 0.15f, 0.f};

/* gateway.txt on the disc: "gateway-ip[:port] [server-ip:port]", no file =
 * no networking */
static std::optional<std::pair<std::string, std::string>> gateway_config()
{
    auto const size = game_file_size("gateway.txt");
    if(!size || !*size || *size > 256)
        return std::nullopt;
    std::string cfg(*size, '\0');
    if(!read_game_file("gateway.txt", cfg.data(), *size))
        return std::nullopt;
    while(!cfg.empty() && std::isspace(static_cast<u8>(cfg.back())))
        cfg.pop_back();
    auto const space = cfg.find(' ');
    return std::make_pair(
        cfg.substr(0, space),
        !g_launch.server.empty()   ? g_launch.server
        : space == std::string::npos ? std::string()
                                     : cfg.substr(space + 1));
}

static std::string g_net_note; // why we aren't playing with the server
static std::string g_orders;   // the map it wants us on, acted on after a poll

static void leave_server()
{
#if defined(COFFEE_GEKKO)
    g_net.leave();
    usleep(50 * 1000); // for it to get out of the adapter
#endif
}

/* The server went to another map, or to its lobby: there isn't room to load
 * one over another, so we start again on it */
static void take_orders()
{
    if(g_orders.empty())
        return;
    auto const name  = std::exchange(g_orders, {});
    bool const lobby = name == "ui";
    LOG("net: the server wants %s", name.c_str());
    if(!lobby && !game_file_size((name + ".map").c_str()))
    {
        leave_server(); // it would wait for us to load it
        g_net_note = "The server plays " + name + ", which isn't here";
        return;
    }
#if defined(COFFEE_GEKKO)
    g_net.hold_seat();
    usleep(50 * 1000);
#endif
    g_net_note = relaunch(
        {.mode   = gx_launch::mode_t::connect,
         .map    = name + ".map",
         .server = g_launch.server,
         .fps    = g_launch.fps});
    leave_server(); // still here: nobody is coming back for that place
}

/* A variant as the server numbers the built-in ones, or -1 - a game type */
static std::string_view game_name(s32 game)
{
    static constexpr std::string_view variants[] = {
        "Slayer",      "Slayer Pro", "Elimination", "Phantoms",    "Endurance",
        "Rockets",     "Snipers",    "Oddball",     "Reverse Tag", "Accumulate",
        "Juggernaut",  "Stalker",    "King",        "King Pro",    "Crazy King",
        "Race",        "Rally",      "CTF",         "Invasion",    "Iron CTF",
        "CTF Pro",     "Team Race",  "Team Rally",  "Team Ball",   "Team King",
        "Team Slayer", "Infection"};
    static constexpr std::string_view types[] = {
        "CTF", "King", "Slayer", "Oddball", "Race", "Infection"};
    if(game >= 0)
        return static_cast<u32>(game) < std::size(variants) ? variants[game]
                                                            : "";
    u32 const type = static_cast<u32>(-1 - game);
    return type < std::size(types) ? types[type] : "";
}

static f32 text_width(std::string_view text)
{
    f32 width = 0.f;
    for(char const ch : text)
        if(auto const* g = g_font.glyph(static_cast<char16_t>(ch)))
            width += g->advance;
    return width;
}

/* Who waits in the server's lobby, and for what: laid out as Halo's own
 * setup screens are */
static void lobby_pieces(std::vector<gx_hud::reticle_t>& out)
{
    constexpr Vecf3 blue{.2f, .58f, 1.f}, picked{.85f, .85f, .85f};
    constexpr Vecf4 edge{.2f, .58f, 1.f, .9f};
    constexpr f32   head = 70.f, foot = 411.f, end = 446.f;
    constexpr f32   left = 64.f, middle = 372.f, right = 576.f, pad = 12.f;
    constexpr f32   top = head + 10.f, bottom = foot - 10.f;
    f32 const       line = g_font.line;
    auto const      panel =
        [&](Vecf2 lo, Vecf2 hi, Vecf4 const& from, Vecf4 const& to) {
            out.push_back({
                .size   = hi - lo,
                .offset = (lo + hi) * .5f - Vecf2(320.f, 240.f),
                .color  = Vecf3(from),
                .panel  = from.a,
                .bottom = to,
            });
        };
    auto const box = [&](Vecf2 lo, Vecf2 hi) {
        constexpr f32 w = 2.f;
        panel(lo, hi, {.01f, .1f, .28f, .8f}, {0.f, .02f, .1f, .8f});
        panel(lo, {hi.x, lo.y + w}, edge, edge);
        panel({lo.x, hi.y - w}, hi, edge, edge);
        panel({lo.x, lo.y + w}, {lo.x + w, hi.y - w}, edge, edge);
        panel({hi.x - w, lo.y + w}, {hi.x, hi.y - w}, edge, edge);
    };
    auto const put =
        [&](std::string_view text, f32 x, f32 y, Vecf3 const& color) {
            text_pieces(text, {x, y}, color, out);
        };
    // Across the whole screen, past its edges where it's wider than 4:3
    constexpr f32 from = -120.f, to = 760.f;
    panel({from, 0.f}, {to, head}, {0.f, 0.f, 0.f, .2f}, {0.f, 0.f, 0.f, .9f});
    panel(
        {from, head},
        {to, foot},
        {.03f, .16f, .38f, .6f},
        {0.f, .03f, .1f, .6f});
    panel(
        {from, foot}, {to, end}, {0.f, 0.f, 0.f, .85f}, {0.f, 0.f, 0.f, .85f});
    panel({from, head - 1.f}, {to, head + 1.f}, edge, edge);
    panel({from, foot - 1.f}, {to, foot + 1.f}, edge, edge);
    box({left, top}, {middle, bottom});
    box({middle + 10.f, top}, {right, bottom});

    constexpr f32 title = 1.6f;
    text_pieces("LOBBY", {left, head - line * title - 2.f}, blue, out, title);

    auto const& players = g_net.players();
    f32         y       = top + 8.f;
    put("PLAYERS: " + std::to_string(players.size()), left + pad, y, blue);
    y += line * 1.4f;
    u32 const room = static_cast<u32>((bottom - 4.f - y) / line);
    u32       n    = 0;
    for(auto const& [index, name] : players)
    {
        // The last row says how many more there are
        if(n + 1 == room && players.size() > room)
        {
            put("and " + std::to_string(players.size() - n) + " more",
                left + pad,
                y,
                blue);
            break;
        }
        put(std::string_view(name).substr(0, 20),
            left + pad,
            y,
            index == g_net.player_idx() ? picked : blue);
        y += line;
        n++;
    }

    auto const&       lobby = g_net.lobby();
    std::string const game(game_name(lobby.game));
    y = top + 8.f;
    for(auto const& [label, value] :
        {std::pair<std::string_view, std::string const&>{"MAP", lobby.map},
         {"GAME", game}})
    {
        f32 const column = middle + 10.f + pad;
        put(label, column, y, blue);
        put(value.empty() ? "Not picked yet" : value, column, y + line, picked);
        y += line * 2.5f;
    }

    f32 const                  hint = foot + (end - foot - line) * .5f;
    constexpr std::string_view key = "B", leave = "=LEAVE";
    f32 const hint_x = right - text_width(leave) - text_width(key);
    put(key, hint_x, hint, {1.f, .2f, .2f});
    put(leave, hint_x + text_width(key), hint, blue);
    if(!g_net_note.empty())
        put(g_net_note, left, hint, {1.f, .4f, .3f});
    else
        put(g_net.state() == gx_net::client_t::state_t::joined
                ? "Waiting for the host to start"
                : "Connecting...",
            left,
            hint,
            blue);
}

/* Before loading: ask the server which map it runs, and load that one if the
 * disc has it */
static void follow_server_map()
{
#if defined(COFFEE_GEKKO)
    auto const cfg = gateway_config();
    if(!cfg || !g_net.start(cfg->first, cfg->second))
        return;
    constexpr u32 tries = 10 * 50; // 10 s
    for(u32 frame = 0; frame < tries && g_net.server_map().empty(); frame++)
    {
        g_net.poll({}, {}, frame);
        usleep(20 * 1000);
    }
    std::string name = g_net.server_map();
    leave_server(); // while we load, it would wait for us
    if(name.empty())
    {
        LOG("no word from the server, loading %s", g_map_name.c_str());
        return;
    }
    if(name == "ui")
        g_lobby = true;
    name += ".map";
    if(!game_file_size(name.c_str()))
    {
        LOG("server runs %s, not on the disc", name.c_str());
        return;
    }
    g_map_name = name;
    LOG("following the server to %s", name.c_str());
#endif
}

static void start_network()
{
    auto const cfg = gateway_config();
    if(!cfg)
        return;
    for(size_t i = 0; i < g_objects.size(); i++)
        if(g_objects[i].net_id)
            g_net_objects[g_objects[i].net_id] = i;
    g_net.loaded_map(
        g_lobby ? "ui" : g_map_name.substr(0, g_map_name.rfind('.')),
        !g_launch.map.empty());
    if(!g_net.start(cfg->first, cfg->second))
        LOG("network play unavailable");
}

static void place_instance(object_inst& inst, Matf4 const& xform)
{
    inst.xform  = xform;
    auto it     = g_models.find(inst.model_id);
    inst.center = Vecf3(
        xform * Vecf4(it != g_models.end() ? it->second.center : Vecf3{}, 1.f));
}

/* Bullets without a model: a streak over the last frame's flight, as a quad
 * facing the eye. Built in eye space and cut at the near plane, as muzzles
 * sit by the camera */
static void draw_tracers(Matf4 const& mv)
{
    constexpr f32 near = 0.2f, half_width = 0.006f;
    // A streak trails this long a flight, back to the muzzle at most
    constexpr f32 trail = 0.1f;
    // Never thinner than about 3 px across, however far
    constexpr f32 min_width_per_depth = 0.0045f;

    struct streak_t
    {
        Vecf3 head, tail;
    };

    std::vector<streak_t> streaks;
    for(auto const& p : g_projectiles)
    {
        auto const entry = g_catalog.find(p.tag);
        if(g_models.contains(p.model) || (p.resting && !p.spent) ||
           (entry != g_catalog.end() && entry->second.volume))
            continue;
        f32 const   flown = glm::distance(p.pos, p.origin);
        Vecf3 const back =
            glm::length(p.vel) > 1e-3f ? glm::normalize(p.vel) : Vecf3{};
        Vecf3 const from =
            p.pos - back * std::min(flown, glm::length(p.vel) * trail);
        Vecf3 head = Vecf3(mv * Vecf4(p.pos, 1.f));
        Vecf3 tail = Vecf3(mv * Vecf4(from, 1.f));
        if(head.z > -near && tail.z > -near)
            continue;
        if(head.z > -near)
            head = glm::mix(tail, head, (-near - tail.z) / (head.z - tail.z));
        else if(tail.z > -near)
            tail = glm::mix(head, tail, (-near - head.z) / (tail.z - head.z));
        streaks.push_back({head, tail});
    }
    if(streaks.empty())
        return;
    Mtx id;
    guMtxIdentity(id);
    GX_LoadPosMtxImm(id, GX_PNMTX0);
    GX_SetCurrentMtx(GX_PNMTX0);
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(
        GX_COLOR0A0,
        GX_DISABLE,
        GX_SRC_VTX,
        GX_SRC_VTX,
        0,
        GX_DF_NONE,
        GX_AF_NONE);
    GX_SetNumTexGens(0);
    GX_SetNumTevStages(1);
    GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_CLEAR);
    GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
    GX_SetCullMode(GX_CULL_NONE);
    GX_Begin(GX_QUADS, GX_VTXFMT0, static_cast<u16>(streaks.size() * 4));
    for(auto const& s : streaks)
    {
        // Widen across the streak, as seen from the eye
        Vecf3 side = glm::cross(s.head - s.tail, s.head);
        side = glm::length(side) > 1e-6f ? glm::normalize(side)
                                         : Vecf3{1, 0, 0};
        Vecf3 const head_side =
            side * std::max(half_width, -s.head.z * min_width_per_depth);
        Vecf3 const tail_side =
            side * std::max(half_width, -s.tail.z * min_width_per_depth);
        Vecf3 const v[4] = {
            s.head - head_side, s.head + head_side, s.tail + tail_side, s.tail - tail_side};
        for(u32 i = 0; i < 4; i++)
        {
            GX_Position3f32(v[i].x, v[i].y, v[i].z);
            if(i < 2)
                GX_Color4u8(0xFF, 0xE8, 0x90, 0xFF);
            else
                GX_Color4u8(0xFF, 0xA0, 0x40, 0x00);
        }
    }
    GX_End();
    GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
    GX_SetCullMode(GX_CULL_BACK);
}

/* Where a step meets the structure, and the surface's normal */
static std::optional<std::pair<Vecf3, Vecf3>> structure_ray(
    Vecf3 const& a, Vecf3 const& b)
{
    auto const hit = blam::collision_bsp::raycast<blam::collision::traits>(
        g_coll_nodes, g_coll_planes, a, b);
    if(!hit)
        return std::nullopt;
    return std::pair{glm::mix(a, b, hit->t), hit->normal};
}

/* How much of a flare there should be: its fades, then nothing in the way */
static f32 flare_target(flare_t const& f, flare_def_t const& def, Vecf3 const& eye)
{
    constexpr f32 kSunDistance = 1000.f; // wu: past any level
    f32           out          = 1.f;
    Vecf3         to;
    if(f.infinite)
        to = eye + f.position * kSunDistance;
    else
    {
        Vecf3 to_eye   = eye - f.position;
        f32   distance = glm::length(to_eye);
        if(distance < 1e-3f)
            return 0.f;
        to_eye /= distance;
        if(def.far_fade > def.near_fade)
            out *= 1.f - std::clamp(
                             (distance - def.near_fade) /
                                 (def.far_fade - def.near_fade),
                             0.f,
                             1.f);
        if(def.cos_cutoff > -1.5f && glm::length(f.direction) > 0.f)
            out *= glm::smoothstep(
                def.cos_cutoff,
                def.cos_falloff,
                glm::dot(glm::normalize(f.direction), to_eye));
        to = f.position + to_eye * std::min(def.occlusion_radius, distance * .5f);
    }
    if(out <= 0.f || !def.occludes)
        return out;
    // Through what is never drawn, as far as a few surfaces
    Vecf3 from = eye;
    for(u32 pass = 0; pass < 4; pass++)
    {
        auto const hit = blam::collision_bsp::raycast<blam::collision::traits>(
            g_coll_nodes, g_coll_planes, from, to);
        if(!hit)
            return out;
        bool const unseen = hit->plane >= 0 &&
                            static_cast<size_t>(hit->plane) < g_unseen_plane.size() &&
                            g_unseen_plane[hit->plane];
        if(!unseen)
            return 0.f;
        from = glm::mix(from, to, hit->t) + glm::normalize(to - from) * .05f;
    }
    return out;
}

/* Fade each flare towards what it should be, a few rays a frame, and
 * string its reflections across the screen */
static void draw_flares(Matf4 const& mv, f32 dt, u32 frame)
{
    constexpr u32 kRayInterval = 4; // frames between a flare's looks
    std::vector<flare_t*> flares;
    for(auto& f : g_flares)
        flares.push_back(&f);
    if(auto const cluster = cluster_at(g_cam_pos);
       cluster && *cluster < g_cluster_sky.size())
        if(i16 const sky = g_cluster_sky[*cluster];
           sky >= 0 && static_cast<size_t>(sky) < g_sky_flares.size())
            for(auto& f : g_sky_flares[sky])
                flares.push_back(&f);

    Matf4 const   vp   = g_proj * mv;
    f32 const     step = std::min(1.f, dt * 8.f);
    auto const    fb   = gexxo::framebufferSize();
    f32 const     w = static_cast<f32>(fb.w), h = static_cast<f32>(fb.h);
    f32 const     hud_px = h / 480.f;
    std::vector<gx_hud::reticle_t> quads;
    for(size_t i = 0; i < flares.size(); i++)
    {
        auto&       f   = *flares[i];
        auto const& def = g_flare_defs[f.def];
        Vecf4 const clip =
            vp * (f.infinite ? Vecf4(f.position, 0.f) : Vecf4(f.position, 1.f));
        bool const on_screen = clip.w > 1e-4f &&
                               std::abs(clip.x) < clip.w * 1.2f &&
                               std::abs(clip.y) < clip.w * 1.2f;
        if(!on_screen)
            f.target = 0.f;
        else if((i + frame) % kRayInterval == 0)
            f.target = flare_target(f, def, g_cam_pos);
        f.seen += (f.target - f.seen) * step;
        if(!on_screen || f.seen <= .002f)
            continue;
        Vecf2 const at = Vecf2(clip) / clip.w;
        for(auto const& r : def.reflections)
        {
            f32 const half = r.fixed || f.infinite ? r.radius
                                                   : r.radius * g_proj[1][1] / clip.w;
            Vecf2 const centre = at * (1.f - 2.f * r.position);
            Vecf3 const rgb =
                glm::mix(f.color, r.tint, r.tint_mix) * r.brightness * f.seen;
            quads.push_back({
                .frame  = r.frame,
                .size   = Vecf2(half * h / hud_px),
                .offset = Vecf2(centre.x * w, -centre.y * h) * .5f / hud_px,
                .color  = rgb,
            });
        }
    }
    g_flare_hud.draw(quads, g_fx_lib.frames, w, h);
}

static void start_fuse(projectile_t& p, catalog_entry const& e)
{
    // BlamGraphics draws it from the range; the middle is the best guess
    if(p.timer < 0.f && e.fuse.y > 0.f)
        p.timer = (std::min(e.fuse.x, e.fuse.y) + e.fuse.y) * .5f;
}

/* One step of flight; false once it goes off */
static bool fly(projectile_t& p, catalog_entry const* e, f32 dt)
{
    using starts_t = blam::scn::projectile::timer_starts_t;
    p.age += dt;
    if(p.timer >= 0.f && (p.timer -= dt) <= 0.f)
        return false;
    if(p.resting)
        return true;
    p.vel.z -= kGravity * p.gravity * dt;
    Vecf3 const next = p.pos + p.vel * dt;
    auto const  hit  = structure_ray(p.pos, next);
    if(!hit)
    {
        p.pos = next;
        return true;
    }
    auto const [at, n] = *hit;
    if(!e || !e->bounces)
    {
        // Ends here: at once, or when its fuse runs out
        p.pos     = at;
        p.resting = true;
        if(!e || e->fuse.y <= 0.f)
            return false;
        start_fuse(p, *e);
        return true;
    }
    f32 const   into  = -glm::dot(p.vel, n);
    Vecf3 const along = p.vel + n * into;
    p.pos             = at + n * kSurfaceGap;
    if(into < kRestSpeed)
        p.vel = along * e->keep_along; // sliding
    else
    {
        p.vel = along * e->keep_along + n * (into * e->keep_across);
        if(e->fuse_starts == starts_t::after_first_bounce)
            start_fuse(p, *e);
    }
    if(glm::length(p.vel) < kRestSpeed)
    {
        p.vel     = {};
        p.resting = into < kRestSpeed;
        start_fuse(p, *e);
    }
    return true;
}

/* Shots in flight, and where they end */
static void step_combat(f32 dt)
{
    u32 const steps = std::max(1u, static_cast<u32>(std::ceil(dt / kTick)));
    std::erase_if(g_projectiles, [&](projectile_t& p) {
        auto const           entry = g_catalog.find(p.tag);
        catalog_entry const* e =
            entry != g_catalog.end() ? &entry->second : nullptr;
        if(p.spent)
            return true;
        bool live = true;
        for(u32 i = 0; i < steps && live; i++)
            live = fly(p, e, dt / steps);
        if(live)
        {
            bool const fused = e && (e->bounces || e->fuse.y > 0.f);
            return p.age > (fused ? kGrenadeLife : kProjectileLife);
        }
        if(e && e->detonation)
            g_fx.spawn(
                *e->detonation,
                p.pos,
                glm::length(p.vel) > 1e-3f ? -p.vel : Vecf3{0, 0, 1});
        p.spent = true;
        return false;
    });
    g_fx.step(dt);
    g_fx_fp.step(dt);
    recharge_shield(dt);
}

/* Where a remote player's weapon sits, world space: in the posed hand, else
 * at the hand along their aim */
static std::optional<Matf4> held_weapon_xf(u32 player)
{
    auto biped = g_remote_players.find(player);
    if(biped == g_remote_players.end())
        return std::nullopt;
    Matf4 const& body = g_objects[biped->second].xform;
    if(auto pose = g_posed.find(biped->second);
       pose != g_posed.end() && g_hand_node >= 0 &&
       static_cast<size_t>(g_hand_node) < pose->second.skin.size())
        return body * pose->second.skin[g_hand_node] * g_hand;
    auto const  aim  = g_aim.find(player);
    Vecf3 const x    = aim != g_aim.end() ? aim->second : Vecf3(body[0]);
    Vecf3 const y    = glm::normalize(glm::cross(Vecf3{0, 0, 1}, x));
    Vecf3 const hand = Vecf3(body * (g_hand[3] + kAimingHand));
    return Matf4{
        Vecf4(x, 0), Vecf4(y, 0), Vecf4(glm::cross(x, y), 0), Vecf4(hand, 1)};
}

/* Held weapons on remote bipeds, then shots in flight */
template<typename DrawModel>
static void draw_combat(Matf4 const& mv, DrawModel&& draw_model)
{
    for(auto const& [player, weapon] : g_held)
    {
        auto entry = g_catalog.find(weapon);
        if(entry == g_catalog.end() || !g_models.contains(entry->second.model))
            continue;
        if(auto const xf = held_weapon_xf(player))
            draw_model(g_models[entry->second.model], mv * *xf, true);
    }

    g_fx.draw(g_sprites);
    for(auto const& p : g_projectiles)
    {
        if(p.spent)
            continue;
        auto const entry = g_catalog.find(p.tag);
        if(entry != g_catalog.end() && entry->second.volume && !p.resting &&
           glm::length(p.vel) > 1e-3f)
            g_fx.volume(
                g_sprites, *entry->second.volume, p.pos, glm::normalize(p.vel));
        if(!g_models.contains(p.model))
            continue;
        // Models face +X; point that along the flight
        Vecf3 const x = glm::normalize(p.vel);
        Vecf3 const up =
            std::abs(x.z) > 0.99f ? Vecf3{1, 0, 0} : Vecf3{0, 0, 1};
        Vecf3 const y = glm::normalize(glm::cross(up, x));
        Matf4       m{
            Vecf4(x, 0.f),
            Vecf4(y, 0.f),
            Vecf4(glm::cross(x, y), 0.f),
            Vecf4(p.pos, 1.f)};
        draw_model(g_models[p.model], mv * m, true);
    }
    draw_tracers(mv);
}

static bool sample_clip(
    clip_t const&       cl,
    u32                 frame,
    std::vector<Quatf>& rot,
    std::vector<Vecf3>& trans)
{
    auto const& h     = cl.header;
    u32 const   nodes = static_cast<u32>(from_le(h.node_count));
    semantic::Span<const u8> const bytes(cl.frames.data(), cl.frames.size());
    semantic::Span<const u8> const defaults(
        cl.defaults.data(), cl.defaults.size());
    return h.is_compressed()
               ? blam::antr::sample_compressed(
                     h, bytes, frame, nodes, rot, trans)
               : blam::antr::sample_uncompressed(
                     h, defaults, bytes, frame, nodes, rot, trans);
}

/* Advance a clip's playhead; false once a clip that doesn't loop is over */
static bool advance_clip(clip_t const& cl, f32& frame, f32 dt, bool loop)
{
    auto const& h      = cl.header;
    i32 const   frames = from_le(h.frame_count);
    if(frames <= 0)
        return false;
    frame += dt * h.frame_rate();
    if(frame < frames)
        return true;
    if(!loop)
    {
        frame = static_cast<f32>(frames - 1);
        return false;
    }
    f32 const looped =
        std::max(static_cast<f32>(frames - h.loop_start_frame()), 1.f);
    while(frame >= frames)
        frame -= looped;
    return true;
}

/* Remote bipeds walk the way they move, holding what they hold */
static void update_poses(f32 dt, frustum_t const& view_frustum)
{
    auto model = g_models.find(g_player_model);
    if(model == g_models.end() || model->second.skeleton.bones.empty() ||
       g_stances.empty())
        return;
    auto const&               skeleton = model->second.skeleton;
    static std::vector<Quatf> rot;
    static std::vector<Vecf3> trans;
    // Players by their object, and the bipeds placed on the spawns
    constexpr u32 placed = ~0u;
    // Bipeds on the same frame of a clip share its pose
    std::map<std::pair<i32, u32>, std::vector<Matf4> const*> shared;
    std::map<size_t, u32>                                    bipeds;
    for(size_t i = 0; i < g_objects.size(); i++)
        if(g_objects[i].model_id == g_player_model)
            bipeds[i] = placed;
    for(auto const& [player, index] : g_remote_players)
        bipeds[index] = player;
    for(auto const& [index, player] : bipeds)
    {
        auto& pose = g_posed[index];
        // The server only says when it moves
        if(g_secs - pose.last_time > 0.25f)
            pose.velocity = Vecf3{0.f};
        std::string label = kUnarmed;
        if(auto held = g_held.find(player); held != g_held.end())
            if(auto e = g_catalog.find(held->second);
               e != g_catalog.end() && !e->second.label.empty())
                label = e->second.label;
        auto st = g_stances.find(label);
        if(st == g_stances.end())
            st = g_stances.find(kUnarmed);
        if(st == g_stances.end())
            st = g_stances.begin();
        stance_t const& s = st->second;

        // Its move in its own frame: facing +X, right -Y
        Vecf2 const v{pose.velocity.x, pose.velocity.y};
        Vecf2 const f{pose.facing.x, pose.facing.y};
        Vecf2 const r{f.y, -f.x};
        f32 const   along = glm::dot(v, f), across = glm::dot(v, r);
        i32         clip = s.idle;
        if(glm::length(v) > 0.4f)
        {
            if(std::abs(along) >= std::abs(across))
                clip = along > 0.f ? s.front : s.back;
            else
                clip = across > 0.f ? s.right : s.left;
        }
        if(clip < 0)
            clip = s.idle;
        if(clip < 0)
            continue;
        if(clip != pose.clip)
        {
            pose.clip  = clip;
            pose.frame = 0.f;
        }
        if(!advance_clip(g_clips[clip], pose.frame, dt, true))
            continue;
        u32 const frame = static_cast<u32>(pose.frame);
        // Clips run at 30 Hz: most frames, the pose is still the last one
        if(pose.skinned_clip == clip && pose.skinned_frame == frame &&
           !pose.skin.empty())
            continue;
        // Out of view, it can catch up when it's back
        auto const& obj = g_objects[index];
        if(!sphere_visible(view_frustum, obj.center, obj.radius))
            continue;
        pose.skinned_clip  = clip;
        pose.skinned_frame = frame;
        if(auto same = shared.find({clip, frame}); same != shared.end())
        {
            pose.skin = *same->second;
            continue;
        }
        if(sample_clip(g_clips[clip], frame, rot, trans))
        {
            pose.skin             = gx_skin::skin(skeleton, rot, trans);
            shared[{clip, frame}] = &pose.skin;
        }
    }
}

/* Our own arms and weapon, while walking */
struct first_person_pose_t
{
    blam::tag_index<> weapon{blam::tag_index<>::none()};
    i32               clip{-1};
    f32               frame{0.f};
    bool              fired{false}; // a shot of ours since the last frame
    // Our strike, reload or throw begun since the last frame
    bool                struck{false}, threw{false};
    std::optional<bool> reloaded;    // the magazine was empty
    std::vector<Matf4>  hands, held; // skin matrices
};

static first_person_pose_t g_fp_pose;

/* First-person models are eye space with +X ahead, +Y left, +Z up */
static Matf4 const kViewFromFirstPerson{
    Vecf4{0.f, 0.f, -1.f, 0.f},
    Vecf4{-1.f, 0.f, 0.f, 0.f},
    Vecf4{0.f, 1.f, 0.f, 0.f},
    Vecf4{0.f, 0.f, 0.f, 1.f}};

using lens_t = gexxo::draw_command::perspective_t;

/* Halo's 70 degrees across, and a near plane the hands are behind */
static lens_t const kFirstPersonLens{
    .fov_y = 55.f, .aspect = 4.f / 3.f, .z_near = 0.01f, .z_far = 10.f};

static first_person_t* update_first_person(f32 dt)
{
    auto held  = g_held.find(g_net.player_idx());
    auto fp    = held != g_held.end() ? g_first_person.find(held->second)
                                      : g_first_person.end();
    auto hands = g_models.find(g_hands);
    if(fp == g_first_person.end() || hands == g_models.end())
        return nullptr;
    auto& pose = g_fp_pose;
    if(pose.weapon != fp->first)
        pose = {.weapon = fp->first, .clip = fp->second.idle};
    auto const play = [&pose](i32 clip) {
        if(clip < 0)
            return;
        pose.clip  = clip;
        pose.frame = 0.f;
    };
    if(std::exchange(pose.fired, false))
        play(fp->second.fire);
    if(std::exchange(pose.struck, false))
        play(clip_of(fp->second.melee));
    if(auto const empty = std::exchange(pose.reloaded, std::nullopt))
        play(
            clip_of(*empty ? fp->second.reload_empty : fp->second.reload_full));
    if(std::exchange(pose.threw, false))
        play(clip_of(fp->second.throw_grenade));
    bool const idle = pose.clip == fp->second.idle;
    if(!advance_clip(g_clips[pose.clip], pose.frame, dt, idle) && !idle)
    {
        pose.clip  = fp->second.idle;
        pose.frame = 0.f;
    }
    static std::vector<Quatf> rot;
    static std::vector<Vecf3> trans;
    if(!sample_clip(
           g_clips[pose.clip], static_cast<u32>(pose.frame), rot, trans))
        return nullptr;
    auto const world = gx_skin::model_space(fp->second.nodes, &rot, &trans);
    auto       skin  = [&world](
                    gx_skin::skeleton_t const& s,
                    std::vector<i16> const&    nodes,
                    std::vector<Matf4>&        out) {
        out.resize(nodes.size());
        for(size_t b = 0; b < nodes.size() && b < s.bind_inverse.size(); b++)
            out[b] = static_cast<size_t>(nodes[b]) < world.size()
                         ? world[nodes[b]] * s.bind_inverse[b]
                         : Matf4{1.f};
    };
    skin(hands->second.skeleton, fp->second.hands, pose.hands);
    if(auto m = g_models.find(fp->second.model); m != g_models.end())
        skin(m->second.skeleton, fp->second.weapon, pose.held);
    return &fp->second;
}

/* World to the first-person gun's eye space: where its own lens shows a
 * point where the world's lens does */
static Matf4 world_to_first_person()
{
    f32 const k = std::tan(glm::radians(kFirstPersonLens.fov_y * .5f)) /
                  std::tan(glm::radians(lens_t{}.fov_y * .5f));
    return glm::scale(Matf4{1.f}, Vecf3{k, k, 1.f}) * g_view;
}

/* Our first-person gun's muzzle in the world, as the world's lens shows it */
static std::optional<Vecf3> fp_muzzle()
{
    auto const fp = g_first_person.find(g_fp_pose.weapon);
    if(!g_walking || g_ride || fp == g_first_person.end() || !fp->second.muzzle)
        return std::nullopt;
    auto const& [marker, node] = *fp->second.muzzle;
    if(node < 0 || static_cast<size_t>(node) >= g_fp_pose.held.size())
        return std::nullopt;
    Vecf4 const eye = kViewFromFirstPerson * g_fp_pose.held[node] * marker[3];
    return Vecf3(glm::inverse(world_to_first_person()) * eye);
}

/* An object the server adds: a slot a despawned one left, else the room kept
 * at load; none when that's used up */
static std::optional<size_t> add_object(object_inst const& obj)
{
    if(!g_free_slots.empty())
    {
        size_t const slot = g_free_slots.back();
        g_free_slots.pop_back();
        g_objects[slot] = obj;
        g_posed.erase(slot);
        g_dead_npcs.erase(slot);
        g_riders.erase(slot);
        std::erase_if(
            g_riders, [slot](auto const& r) { return r.second.vehicle == slot; });
        return slot;
    }
    if(g_objects.size() == g_objects.capacity())
    {
        static bool said = false;
        if(!std::exchange(said, true))
            LOG("net: no room for more objects");
        return std::nullopt;
    }
    g_objects.push_back(obj);
    return g_objects.size() - 1;
}

/* We died: our body, where we stood, falls; the view leaves us */
static void start_own_death()
{
    auto const model = g_models.find(g_player_model);
    if(g_own_death || model == g_models.end())
        return;
    Vecf3 const feet = g_cam_pos - Vecf3{0.f, 0.f, kEyeHeight};
    auto const  slot =
        add_object({g_player_model, Matf4{1.f}, {}, model->second.radius});
    if(!slot)
        return;
    place_instance(
        g_objects[*slot],
        glm::rotate(
            glm::translate(Matf4{1.f}, feet), g_cam_yaw, Vecf3{0.f, 0.f, 1.f}));
    g_own_death = own_death_t{.slot = *slot, .feet = feet, .facing = g_cam_yaw};
}

/* Brought back: the body goes */
static void end_own_death()
{
    if(!g_own_death)
        return;
    g_objects[g_own_death->slot].hidden = true;
    g_posed.erase(g_own_death->slot);
    g_free_slots.push_back(g_own_death->slot);
    g_own_death.reset();
}

/* The fall, played once, its last frame held */
static void step_own_death(f32 dt)
{
    if(!g_own_death)
        return;
    auto& death = *g_own_death;
    death.since += dt;
    auto const model = g_models.find(g_player_model);
    if(g_death_clip < 0 || model == g_models.end())
        return;
    advance_clip(g_clips[g_death_clip], death.frame, dt, false);
    static std::vector<Quatf> rot;
    static std::vector<Vecf3> trans;
    if(sample_clip(
           g_clips[g_death_clip], static_cast<u32>(death.frame), rot, trans))
        g_posed[death.slot].skin =
            gx_skin::skin(model->second.skeleton, rot, trans);
}

/* In a seat the eye is the seat's: its camera marker, or chasing the
 * vehicle along the view for a driver's or third person seat */
static void ride_camera()
{
    constexpr f32 kChaseHeight = 1.2f, kChaseDistance = 3.5f; // wu
    if(!g_ride || g_ride->vehicle >= g_objects.size())
        return;
    auto const* s       = seat_of(g_ride->vehicle, g_ride->seat);
    auto const& vehicle = g_objects[g_ride->vehicle];
    Vecf3 const origin  = Vecf3(vehicle.xform[3]);
    if(s && s->camera && !seat_has(*s, seat_flag_t::third_person_camera))
        g_cam_pos = Vecf3(vehicle.xform * (*s->camera)[3]);
    else
        g_cam_pos = origin + Vecf3{0.f, 0.f, kChaseHeight} - cam_forward() * kChaseDistance;
}

/* The control looked at within reach, as the server picks the one a use
 * press works */
static std::optional<size_t> aimed_control()
{
    constexpr f32 kUseReach = 1.5f, kUseCone = .5f; // wu, cos 60 deg
    Vecf3 const   look  = cam_forward();
    f32           aimed = kUseCone;
    std::optional<size_t> out;
    for(size_t index : g_controls)
    {
        auto const& obj = g_objects[index];
        Vecf3 const to  = Vecf3(obj.xform[3]) - g_cam_pos;
        f32 const   d   = glm::length(to);
        if(obj.hidden || d > kUseReach || d <= 0.f)
            continue;
        if(f32 const a = glm::dot(to / d, look); a > aimed)
        {
            aimed = a;
            out   = index;
        }
    }
    return out;
}

/* "Press X to <word>" for a control whose object names one, else touch */
static void device_prompt(size_t control, std::vector<gx_hud::reticle_t>& out)
{
    auto info = g_devices.find(g_objects[control].tag);
    if(info != g_devices.end() && info->second.hud_msg > 0 &&
       static_cast<size_t>(info->second.hud_msg) < g_hud_text.icon_texts.size())
    {
        hud_value_t const word{.text = g_hud_text.icon_texts[info->second.hud_msg]};
        message_pieces("custom_device", std::span(&word, 1), out);
        return;
    }
    message_pieces("touch_device", {}, out);
}

/* The free seat whose entry point is nearest the feet, within reach */
static std::optional<seat_offer_t> offered_seat()
{
    constexpr f32 kVehicleReach = 6.f, kSeatReach = .9f, kSeatRise = 1.2f; // wu
    if(g_ride)
        return std::nullopt;
    Vecf3 const feet    = g_cam_pos - Vecf3{0.f, 0.f, kEyeHeight};
    f32         closest = kSeatReach;
    std::optional<seat_offer_t> out;
    for(auto const& [net_id, index] : g_net_objects)
    {
        auto const& obj   = g_objects[index];
        auto        seats = g_vehicle_seats.find(obj.model_id);
        if(obj.hidden || seats == g_vehicle_seats.end() ||
           glm::distance(Vecf3(obj.xform[3]), feet) > kVehicleReach)
            continue;
        std::set<i16> taken;
        for(auto const& [rider, ride] : g_riders)
            if(ride.vehicle == index)
                taken.insert(ride.seat);
        bool driven = false;
        for(i16 i = 0; i < static_cast<i16>(seats->second.size()); i++)
            driven |= taken.contains(i) && seat_has(seats->second[i], seat_flag_t::driver);
        for(i16 i = 0; i < static_cast<i16>(seats->second.size()); i++)
        {
            auto const& s = seats->second[i];
            if(taken.contains(i) || (!driven && seat_has(s, seat_flag_t::not_valid_without_driver)))
                continue;
            Vecf3 const entry = Vecf3(obj.xform * s.entry[3]);
            if(std::abs(entry.z - feet.z) > kSeatRise)
                continue;
            if(f32 const d = glm::distance(Vecf2(entry), Vecf2(feet)); d < closest)
            {
                closest = d;
                out     = seat_offer_t{index, net_id, i, entry};
            }
        }
    }
    return out;
}

/* The prompt for a seat: its role and the vehicle's name */
static void seat_prompt(seat_offer_t const& offer, std::vector<gx_hud::reticle_t>& out)
{
    auto const* s     = seat_of(offer.vehicle, offer.seat);
    auto        name  = g_vehicle_names.find(g_objects[offer.vehicle].model_id);
    auto        text  = [](i16 i) {
        return i >= 0 && static_cast<size_t>(i) < g_hud_text.icon_texts.size()
                   ? g_hud_text.icon_texts[i]
                   : std::u16string();
    };
    if(!s || name == g_vehicle_names.end())
        return;
    std::array<hud_value_t, 2> const values{
        hud_value_t{.text = text(s->hud_text)},
        hud_value_t{.text = text(name->second)}};
    message_pieces("enter_vehicle", values, out);
}

/* The weapon a press of use would swap the one in hand for, as the server
 * picks it: within arm's reach of the body, looked at most squarely, a kind
 * not carried, once both hands are full. Its icon, for the prompt */
static std::optional<std::pair<hud_icon_t, f32>> offered_weapon()
{
    constexpr f32 kReach = .8f, kHeight = 1.f; // wu
    auto const&   own    = g_own_equipment;
    if(!own.slung.valid())
        return std::nullopt; // a free hand picks it up by walking over it
    Vecf3 const body = g_cam_pos - Vecf3{0.f, 0.f, kEyeHeight * .5f};
    Vecf3 const view = cam_forward();
    std::optional<std::pair<hud_icon_t, f32>> best;
    f32                                       best_facing = -2.f;
    for(auto const& [net_id, index] : g_net_objects)
    {
        auto const& obj = g_objects[index];
        if(obj.hidden || !obj.tag.valid() || obj.tag == own.held || obj.tag == own.slung)
            continue;
        auto entry = g_catalog.find(obj.tag);
        if(entry == g_catalog.end() || !entry->second.pickup_icon)
            continue;
        Vecf3 const at = Vecf3(obj.xform[3]);
        Vecf3 const to = at - body;
        if(glm::length(Vecf2(to)) > kReach || std::abs(to.z) > kHeight)
            continue;
        Vecf3 const eye_to = at - g_cam_pos;
        f32 const   facing = glm::dot(eye_to, eye_to) > 1e-6f
                                 ? glm::dot(view, glm::normalize(eye_to))
                                 : 1.f;
        if(facing > best_facing)
        {
            best_facing = facing;
            best        = std::pair{g_hud_text.icons[*entry->second.pickup_icon], facing};
        }
    }
    return best;
}

// A strike's swing to its blow, at most (the server's melee_time)
static constexpr f32 kStrikeTime = .8f;

/* A shot or throw as the server tells it: its sound and muzzle flash, and the
 * projectile flown here until the server says where it ends */
static void show_shot(gx_net::shot_t const& s)
{
    // A strike fires nothing; ours swings, from its windup or else its blow
    if(s.melee || s.windup)
    {
        static f32 swung = -1.f;
        if(s.player_idx == g_net.player_idx() &&
           (s.windup || g_secs - swung > kStrikeTime))
        {
            g_fp_pose.struck = true;
            swung            = g_secs;
        }
        return;
    }
    auto weapon = g_catalog.find(s.weapon);
    if(weapon == g_catalog.end())
        return;
    // A throw names its projectile, a shot its weapon
    blam::tag_index<> const proj =
        s.thrown ? s.weapon : weapon->second.projectile;
    if(s.player_idx == g_net.player_idx() && !s.thrown)
        g_fp_pose.fired = true;
    // A shot leaves the gun's muzzle toward what the shooter aimed at
    Vecf3 from = s.position, dir = glm::normalize(s.direction);
    if(!s.thrown)
    {
        std::optional<Vecf3> muzzle;
        bool const           ours = s.player_idx == g_net.player_idx();
        if(ours)
            muzzle = fp_muzzle();
        else if(weapon->second.muzzle)
            if(auto const xf = held_weapon_xf(s.player_idx))
                muzzle = Vecf3(*xf * weapon->second.muzzle->first[3]);
        if(muzzle)
        {
            constexpr f32 aim_reach = 100.f;
            dir  = glm::normalize(s.position + dir * aim_reach - *muzzle);
            from = *muzzle;
        }
        for(u32 sound : weapon->second.fire_sounds)
            g_audio.play(sound, from);
        if(weapon->second.fire_effect)
            (ours && muzzle ? g_fx_fp : g_fx)
                .spawn(*weapon->second.fire_effect, from, dir);
    }
    auto p = g_catalog.find(proj);
    if(p == g_catalog.end() || g_projectiles.size() >= kMaxProjectiles)
        return;
    // Thrown at the thrower's grenade velocity, as the server does
    f32 const speed =
        s.thrown ? g_throw_speed : std::max(p->second.speed, 1.f);
    bool const now =
        p->second.fuse_starts ==
            blam::scn::projectile::timer_starts_t::immediately &&
        p->second.fuse.y > 0.f;
    g_projectiles.push_back({
        .pos     = from,
        .vel     = dir * speed,
        .origin  = from,
        .gravity = p->second.gravity,
        .tag     = proj,
        .model   = p->second.model,
        .shooter = s.player_idx,
        .timer   = now ? p->second.fuse.y : -1.f,
    });
}

static void poll_network(u32 frame)
{
    gx_net::fingerprint_t const fp{
        {g_fingerprint.tag_hash[0], g_fingerprint.tag_hash[1]},
        g_fingerprint.tag_count,
        g_fingerprint.base_tag};
    gx_net::handlers_t on;
    on.change_map = [](std::string const& map) { g_orders = map; };
    on.dismissed  = [](std::string const& why) {
        g_net_note = "The server says: " + why;
    };
    /* Joined, the server places what is networked; scenery, lights and
     * devices stay as the map has them. Its spawns show them again */
    on.game_join = [] {
        u32 hidden = 0;
        for(auto& obj : g_objects)
        {
            u32 const group = obj.net_id >> 24;
            if(obj.offline || (group >= g_kind_net_group[kind_vehicle] &&
                               group <= g_kind_net_group[kind_netgame_item]))
            {
                obj.hidden = true;
                hidden++;
            }
        }
        LOG("net: %u objects wait for the server", hidden);
    };
    on.object = [](gx_net::object_sync_t const& o) {
        static std::set<u32> unknown_ids;
        auto                 it = g_net_objects.find(o.net_id);
        if(it == g_net_objects.end())
        {
            if(unknown_ids.insert(o.net_id).second)
                LOG("net: no object %08x to move", o.net_id);
            return;
        }
        place_instance(
            g_objects[it->second],
            glm::translate(Matf4{1.f}, o.position) *
                glm::mat4_cast(o.rotation));
    };
    on.rider_seat = [](u32 net_id, gx_net::seat_t const& seat) {
        if(auto it = g_net_objects.find(net_id); it != g_net_objects.end())
            seat_rider(it->second, seat);
    };
    on.player_seat = [](u32 player, gx_net::seat_t const& seat) {
        if(player == g_net.player_idx())
        {
            auto vehicle = g_net_objects.find(seat.vehicle);
            if(seat.vehicle == 0 || vehicle == g_net_objects.end())
            {
                if(std::exchange(g_ride, std::nullopt))
                    LOG("net: out of the vehicle");
            } else
            {
                g_ride = own_ride_t{vehicle->second, seat.vehicle, seat.seat};
                LOG("net: in %08x seat %d", seat.vehicle, seat.seat);
            }
            return;
        }
        if(auto it = g_remote_players.find(player); it != g_remote_players.end())
            seat_rider(it->second, seat);
    };
    on.device = [](u32 net_id, f32 position) {
        if(auto it = g_net_objects.find(net_id); it != g_net_objects.end())
            pose_device(it->second, position);
    };
    on.player_vitality = [](gx_net::player_vitality_t const& v) {
        if(v.player_idx != g_net.player_idx())
        {
            if(auto it = g_remote_players.find(v.player_idx); it != g_remote_players.end())
            {
                shield_seen(it->second, v.shield);
                if(v.dead && !v.respawned)
                    g_dead_npcs.insert(it->second);
                else
                    g_dead_npcs.erase(it->second);
            }
            return;
        }
        if(v.dead && !v.respawned)
            start_own_death();
        else
            end_own_death();
        g_vitality     = {v.body, v.shield};
        g_shield.decay = v.overcharge_decay;
        if(v.shield < 1.f)
            g_shield.wait = g_shield.stun;
        // Brought back elsewhere: our body is ours to move, while the
        // server still lets a respawn jump
        if(v.respawned && g_walking)
        {
            g_cam_pos   = Vecf3(v.respawn) + Vecf3{0.f, 0.f, kEyeHeight};
            g_cam_yaw   = v.respawn.w;
            g_cam_pitch = 0.f;
            g_ride.reset();
            LOG("net: respawned at %d,%d,%d",
                static_cast<int>(g_cam_pos.x),
                static_cast<int>(g_cam_pos.y),
                static_cast<int>(g_cam_pos.z));
            g_net.send_warp();
            g_net.send_camera(g_cam_pos, cam_forward(), true, false);
        }
    };
    on.vitality = [](u32 net_id, bool dead, f32 shield) {
        auto it = g_net_objects.find(net_id);
        if(it == g_net_objects.end())
            return;
        shield_seen(it->second, shield);
        if(dead)
            g_dead_npcs.insert(it->second);
        else
            g_dead_npcs.erase(it->second);
    };
    on.spawn = [](gx_net::entity_spawn_t const& e) {
        auto it = g_net_objects.find(e.net_id);
        if(it == g_net_objects.end())
        {
            // Only what the catalogue has: tags stay out of the frame loop
            auto entry = g_catalog.find(e.tag_id);
            if(entry == g_catalog.end() ||
               !g_models.contains(entry->second.model))
            {
                LOG("net: no model for spawned object %08x (tag %08x)",
                    e.net_id,
                    e.tag_id.value());
                return;
            }
            auto const slot = add_object(
                {entry->second.model,
                 Matf4{1.f},
                 {},
                 g_models[entry->second.model].radius,
                 e.net_id});
            if(!slot)
                return;
            it = g_net_objects.emplace(e.net_id, *slot).first;
            g_objects[*slot].tag = e.tag_id;
        }
        g_objects[it->second].hidden = false;
        place_instance(
            g_objects[it->second],
            glm::translate(Matf4{1.f}, e.position) *
                glm::mat4_cast(e.rotation));
    };
    // What the server names that the catalogue lacks, said once each
    static std::set<u32> unknown;
    auto                 known = [](blam::tag_index<> tag, char const* what) {
        auto it = g_catalog.find(tag);
        if(it != g_catalog.end() && g_models.contains(it->second.model))
            return true;
        if(unknown.insert(tag.value()).second)
            LOG("net: no model for %s %08x", what, tag.value());
        return it != g_catalog.end();
    };
    on.equipment = [known](gx_net::equipment_t const& e) {
        if(e.player_idx == g_net.player_idx())
        {
            // A reload or throw begun: its first-person clip
            if(e.reloading && !g_own_equipment.reloading)
                g_fp_pose.reloaded = e.loaded[0] == 0;
            if(e.throwing && !g_own_equipment.throwing)
                g_fp_pose.threw = true;
            g_own_equipment = e;
        }
        if(g_held[e.player_idx] != e.held && e.held.valid())
        {
            LOG("net: player %u holds %08x", e.player_idx, e.held.value());
            known(e.held, "held weapon");
        }
        g_held[e.player_idx] = e.held;
    };
    on.shot = [known](gx_net::shot_t const& s) {
        if(known(s.weapon, s.thrown ? "thrown projectile" : "fired weapon"))
            show_shot(s);
    };
    on.hit = [](gx_net::hit_t const& h) {
        auto it = std::find_if(
            g_projectiles.begin(), g_projectiles.end(), [&](auto const& p) {
                return !p.spent && p.shooter == h.shooter_player &&
                       p.tag == h.projectile;
            });
        if(it == g_projectiles.end())
            return;
        if(auto e = g_catalog.find(it->tag);
           e != g_catalog.end() && e->second.detonation)
            g_fx.spawn(*e->second.detonation, h.point, -it->vel);
        it->pos   = h.point;
        it->spent = true;
    };
    on.despawn = [](u32 net_id) {
        auto it = g_net_objects.find(net_id);
        if(it == g_net_objects.end())
            return;
        g_objects[it->second].hidden = true;
        // The map's own come back under their ids; what the server made
        // comes back as new ones, so its slot goes to the next
        if(it->second >= g_map_objects)
        {
            g_free_slots.push_back(it->second);
            g_net_objects.erase(it);
        }
    };
    on.camera = [](gx_net::camera_sync_t const& sent) {
        auto const on_deck = off_deck(sent);
        if(!on_deck || g_models.find(g_player_model) == g_models.end())
            return;
        auto const& c = *on_deck;
        auto it = g_remote_players.find(c.player_idx);
        if(it == g_remote_players.end())
        {
            LOG("net: player %u is in the game", c.player_idx);
            auto const slot = add_object(
                {g_player_model,
                 Matf4{1.f},
                 {},
                 g_models[g_player_model].radius});
            if(!slot)
                return;
            it = g_remote_players.emplace(c.player_idx, *slot).first;
        }
        f32 const yaw = std::atan2(c.forward.y, c.forward.x);
        if(glm::length(c.forward) > 0.f)
            g_aim[c.player_idx] = glm::normalize(c.forward);
        // A rider's body is the seat's; its camera is elsewhere
        if(g_riders.contains(it->second))
            return;
        // Its speed, from successive positions
        auto&       pose = g_posed[it->second];
        Vecf3 const feet = c.position - Vecf3{0.f, 0.f, kEyeHeight};
        f32 const   gap  = g_secs - pose.last_time;
        if(pose.last_time < 0.f || gap > 0.5f)
        {
            pose.last      = feet;
            pose.last_time = g_secs;
        } else if(gap > 0.03f)
        {
            pose.velocity =
                glm::mix(pose.velocity, (feet - pose.last) / gap, 0.5f);
            pose.last      = feet;
            pose.last_time = g_secs;
        }
        pose.facing = {std::cos(yaw), std::sin(yaw), 0.f};
        place_instance(
            g_objects[it->second],
            glm::rotate(
                glm::translate(
                    Matf4{1.f}, c.position - Vecf3{0.f, 0.f, kEyeHeight}),
                yaw,
                Vecf3{0.f, 0.f, 1.f}));
    };
    on.teleport = [](gx_net::camera_sync_t const& sent) {
        auto const on_deck = off_deck(sent);
        if(!on_deck)
            return;
        auto const& c = *on_deck;
        if(g_ride)
            return; // the seat places the eye, not the body left behind
        if(g_walking)
        {
            g_cam_pos = c.position; // where our body took us; the look is ours
            return;
        }
        LOG("net: server put us at %d,%d,%d",
            (int)c.position.x,
            (int)c.position.y,
            (int)c.position.z);
        g_cam_pos   = c.position;
        g_cam_yaw   = std::atan2(c.forward.y, c.forward.x);
        g_cam_pitch = std::asin(std::clamp(c.forward.z, -1.f, 1.f));
    };
    on.player_spawn = [](Vecf3 const& pos, f32 facing) {
        LOG("net: spawned at %d,%d,%d", (int)pos.x, (int)pos.y, (int)pos.z);
        g_cam_pos   = pos + Vecf3{0.f, 0.f, kEyeHeight};
        g_cam_yaw   = facing;
        g_cam_pitch = 0.f;
    };
    bool const joined = g_net.state() == gx_net::client_t::state_t::joined;
    if(std::exchange(g_walk_toggle, false) && joined)
    {
        g_walking = !g_walking;
        LOG("net: %s", g_walking ? "walking" : "flying");
        g_net.send_camera(g_cam_pos, cam_forward(), g_walking);
    }
    g_walking &= joined;
    g_net.poll(fp, on, frame);
    take_orders();
    if(g_lobby)
        return; // nobody to move there
    // Again now and then: a late flying one would put us back in free flight
    if(g_walking && frame % 25 == 0)
        g_net.send_camera(g_cam_pos, cam_forward(), true);
    if(g_walking && std::exchange(g_use_pressed, false))
    {
        if(g_ride)
            g_net.send_seat(0, -1);
        else if(g_seat_offer)
            g_net.send_seat(g_seat_offer->vehicle_net, g_seat_offer->seat);
    }
    if(!g_walking)
        g_ride.reset();
    if(g_ride)
        if(auto const* s = seat_of(g_ride->vehicle, g_ride->seat);
           s && seat_has(*s, seat_flag_t::driver))
            g_net.send_drive(g_ride->vehicle_net, g_drive.x, g_drive.y, cam_forward());
    if(g_walking)
        g_net.send_input(
            g_ride ? Vecf2(0.f) : g_walk_move,
            cam_forward(),
            static_cast<InputIntent>(g_walk_intents));
    else if(frame % 2 == 0)
        g_net.send_camera(g_cam_pos, cam_forward());
}
#endif

/* The game as compo runs it: each frame is a list of stages in priority
 * order, so that work can be slotted in between them. */
#if defined(FEATURE_ENABLE_Gexxo)
struct game_t
{
    using stage_t    = gexxo::program_t::stage_t;
    using channel_t  = gexxo::program_t::channel_t;
    using combiner_t = stage_t::combiner_t;
    using bind_t     = gexxo::texture_binding_t;

    game_t(gexxo::api& gfx_, std::shared_ptr<gexxo::rendertarget_t> rt_)
        : gfx(gfx_)
        , rt(std::move(rt_))
    {
        // diffuse * lightmap: stage0 = diffuse (tex0@tc0), stage1 = *lightmap
        // (tex1@tc1)
        prog_diff_lm           = gfx.alloc_program();
        prog_diff_lm->channels = {channel_t{.channel = channel_t::color0a0}};
        prog_diff_lm->stages   = {
            stage_t{
                  .stage    = stage_t::stage0,
                  .op       = stage_t::replace,
                  .texcoord = stage_t::texcoord0,
                  .texmap   = stage_t::texmap0},
            stage_t{
                  .stage    = stage_t::stage1,
                  .op       = stage_t::modulate_prev,
                  .texcoord = stage_t::texcoord1,
                  .texmap   = stage_t::texmap1},
        };
        // diffuse * detail(2x) * lightmap (senv with a detail map)
        prog_diff_det_lm           = gfx.alloc_program();
        prog_diff_det_lm->channels = {
            channel_t{.channel = channel_t::color0a0}};
        prog_diff_det_lm->stages = {
            stage_t{
                .stage    = stage_t::stage0,
                .op       = stage_t::replace,
                .texcoord = stage_t::texcoord0,
                .texmap   = stage_t::texmap0},
            stage_t{
                .stage    = stage_t::stage1,
                .op       = stage_t::modulate_prev_2x,
                .texcoord = stage_t::texcoord2,
                .texmap   = stage_t::texmap2},
            stage_t{
                .stage    = stage_t::stage2,
                .op       = stage_t::modulate_prev,
                .texcoord = stage_t::texcoord1,
                .texmap   = stage_t::texmap1},
        };
        // diffuse only (page has no lightmap)
        prog_diff           = gfx.alloc_program();
        prog_diff->channels = {channel_t{.channel = channel_t::color0a0}};
        prog_diff->stages   = {stage_t{
              .stage    = stage_t::stage0,
              .op       = stage_t::replace,
              .texcoord = stage_t::texcoord0,
              .texmap   = stage_t::texmap0}};
        // lightmap only (material has no diffuse): with one tex-gen only
        // texcoord0 is generated, so output the lightmap UV (vertex TEX1) into
        // texcoord0.
        prog_lm           = gfx.alloc_program();
        prog_lm->channels = {channel_t{.channel = channel_t::color0a0}};
        prog_lm->stages   = {stage_t{
              .stage    = stage_t::stage0,
              .op       = stage_t::replace,
              .texcoord = stage_t::texcoord0,
              .texmap   = stage_t::texmap0}};
        // Objects: diffuse * (ambient + sun), or just the lit material colour
        channel_t const lit{
            .channel          = channel_t::color0a0,
            .lighting         = true,
            .ambient_src      = channel_t::src_reg,
            .diffuse_src      = channel_t::src_reg,
            .light_mask       = GX_LIGHT0,
            .diffuse_function = channel_t::diffuse_clamp,
        };
        prog_obj                = gfx.alloc_program();
        prog_obj->channels      = {lit};
        prog_obj->stages        = {stage_t{
                   .stage    = stage_t::stage0,
                   .op       = stage_t::modulate,
                   .texcoord = stage_t::texcoord0,
                   .texmap   = stage_t::texmap0}};
        // Shield glow: the rim of the model, by a light at the eye on its own
        // channel, (1 - N.V) * konst 0, alpha the strength
        prog_shield           = gfx.alloc_program();
        prog_shield->channels = {
            lit,
            channel_t{
                .channel          = channel_t::color1a1,
                .lighting         = true,
                .ambient_src      = channel_t::src_reg,
                .diffuse_src      = channel_t::src_reg,
                .light_mask       = GX_LIGHT1,
                .diffuse_function = channel_t::diffuse_clamp,
            }};
        stage_t rim{.stage = stage_t::stage0, .op = stage_t::custom};
        rim.color          = channel_t::color1a1;
        rim.color_combiner = {GX_CC_KONST, GX_CC_ZERO, GX_CC_RASC, GX_CC_ZERO};
        rim.alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST};
        rim.konst_color    = GX_TEV_KCSEL_K0;
        rim.konst_alpha    = GX_TEV_KASEL_K0_A;
        prog_shield->stages = {rim};
        prog_obj_flat           = gfx.alloc_program();
        prog_obj_flat->channels = {lit};
        prog_obj_flat->stages   = {
            stage_t{.stage = stage_t::stage0, .op = stage_t::pass}};

        /* Reflective models: base * light + sphere * tint * mask. The mask is
         * the multipurpose map's red */
        GX_SetTevSwapModeTable(
            GX_TEV_SWAP1, GX_CH_RED, GX_CH_RED, GX_CH_RED, GX_CH_ALPHA);
        gx_sotr::load_swap_table();
        stage_t const reflect_base{
            .stage    = stage_t::stage0,
            .op       = stage_t::modulate,
            .texcoord = stage_t::texcoord0,
            .texmap   = stage_t::texmap0};
        stage_t const reflect_sphere{
            .stage    = stage_t::stage1,
            .op       = stage_t::custom,
            .texcoord = stage_t::texcoord1,
            .texmap   = stage_t::texmap2,
            .color    = channel_t::color_null,
            .color_combiner =
                combiner_t{
                    .a   = GX_CC_ZERO,
                    .b   = GX_CC_TEXC,
                    .c   = GX_CC_KONST,
                    .d   = GX_CC_ZERO,
                    .out = GX_TEVREG0},
            .konst_color = GX_TEV_KCSEL_K0};
        prog_reflect           = gfx.alloc_program();
        prog_reflect->channels = {lit};
        prog_reflect->stages   = {
            reflect_base,
            reflect_sphere,
            stage_t{
                  .stage    = stage_t::stage2,
                  .op       = stage_t::custom,
                  .texcoord = stage_t::texcoord0,
                  .texmap   = stage_t::texmap1,
                  .color    = channel_t::color_null,
                  .color_combiner =
                    combiner_t{
                          .a = GX_CC_ZERO,
                          .b = GX_CC_C0,
                          .c = GX_CC_TEXC,
                          .d = GX_CC_CPREV},
                  .tex_swap = GX_TEV_SWAP1}};
        prog_reflect_unmasked           = gfx.alloc_program();
        prog_reflect_unmasked->channels = {lit};
        prog_reflect_unmasked->stages   = {
            reflect_base,
            reflect_sphere,
            stage_t{
                  .stage          = stage_t::stage2,
                  .op             = stage_t::custom,
                  .color          = channel_t::color_null,
                  .color_combiner = combiner_t{
                      .a = GX_CC_ZERO,
                      .b = GX_CC_C0,
                      .c = GX_CC_ONE,
                      .d = GX_CC_CPREV}}};

        /* Water's first pass: the base map, multiplied into what's behind */
        prog_water_tint           = gfx.alloc_program();
        prog_water_tint->channels = {channel_t{.channel = channel_t::color0a0}};
        prog_water_tint->stages   = {stage_t{
              .stage          = stage_t::stage0,
              .op             = stage_t::custom,
              .texcoord       = stage_t::texcoord0,
              .texmap         = stage_t::texmap0,
              .color_combiner = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC},
              .alpha_combiner = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA}}};
        water_epoch = gettime();

        GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
        g_sprites.begin(gfx);
        g_fp_sprites.begin(gfx, 64);
        g_hud.begin(gfx, 384);
        g_flare_hud.begin(gfx, kFlareQuads);
    }

    /* A model's parts at a modelview; lit models take the sun, chicago
     * parts their own blend */
    /* shield: drawn again as its glow instead, in that colour and strength */
    void draw_model(
        model_t&                  model,
        Matf4 const&              smv,
        bool                      lit,
        std::vector<Matf4> const* skin   = nullptr,
        lens_t const*             lens   = nullptr,
        std::optional<Vecf4>      shield = std::nullopt)
    {
        Matf4 const smvs[1] = {smv};
        for(auto& part : model.parts)
        {
            if(!part.vao || !part.vao->m_element_buffer || part.hidden)
                continue;
            if(!lit && !part.diffuse)
                continue;
            gexxo::draw_command cmd{
                .call =
                    {.indexed   = true,
                     .instanced = true,
                     .mode      = gexxo::drawing::primitive::triangle_strip},
                .data =
                    {
                        .elements =
                            {.count = part.index_count,
                             .type  = semantic::type_t::u16},
                        .arrays    = {.count = part.vertex_count},
                        .instances = {.count = 1},
                    },
                .program             = !lit           ? prog_diff
                                       : part.diffuse ? prog_obj
                                                      : prog_obj_flat,
                .vertices            = part.vao,
                .instance_transforms = gsl::span<Matf4 const>(smvs, 1),
                .material_color      = Vecf4{1.f},
            };
            if(lens)
                cmd.perspective = *lens;
            if(part.diffuse)
                cmd.textures = {bind_t{.texture = part.diffuse}};
            if(part.chicago_program)
            {
                cmd.program            = part.chicago_program;
                cmd.textures           = part.chicago_maps;
                for(u32 i = 0; i < part.chicago_uv.size(); i++)
                    part.chicago_uv[i] = map_uv(part.chicago[i], g_secs);
                cmd.texture_transforms = part.chicago_uv;
            }
            Matf4 sotr_uvs[4];
            if(part.sotr_program)
            {
                auto const& info   = *part.sotr;
                cmd.program        = part.sotr_program;
                cmd.textures       = part.sotr_maps;
                cmd.material_color = gx_sotr::material_color();
                for(u32 i = 0; i < info.maps.size(); i++)
                    sotr_uvs[i] = map_uv(info.maps[i], g_secs);
                cmd.texture_transforms =
                    gsl::span<Matf4 const>(sotr_uvs, info.maps.size());
                for(u32 k = 0; k < part.sotr_konst.size(); k++)
                    cmd.konst_colors[k] =
                        sotr_konst(info, part.sotr_konst[k], g_secs);
            }
            Matf4 const reflect_mtx[1] = {gx_reflection::texgen(smv)};
            if(lit && part.diffuse && part.reflection)
            {
                bool const masked = part.multipurpose != nullptr;
                cmd.program = masked ? prog_reflect : prog_reflect_unmasked;
                cmd.textures.push_back(
                    bind_t{
                        .texture  = part.reflection->sphere,
                        .texmap   = stage_t::texmap2,
                        .texcoord = stage_t::texcoord1,
                        .gen_src  = bind_t::src_normal,
                        .gen_mtx  = GX_TEXMTX0});
                if(masked)
                    cmd.textures.push_back(
                        bind_t{
                            .texture  = part.multipurpose,
                            .texmap   = stage_t::texmap1,
                            .texcoord = stage_t::texcoord0});
                cmd.texture_transforms = gsl::span<Matf4 const>(reflect_mtx, 1);
                cmd.konst_colors[0]    = Vecf4(part.reflection_tint, 1.f);
            }
            if(shield)
            {
                cmd.program            = prog_shield;
                cmd.textures           = {};
                cmd.texture_transforms = {};
                cmd.konst_colors       = {};
                cmd.konst_colors[0]    = *shield;
            }
            gexxo::cull_state const cull{.front_face = false};
            auto                    submit = [&](gexxo::draw_command const& c) {
                if(shield)
                {
                    gfx.submit(c, cull, gexxo::blend_state{.additive = true});
                    return;
                }
                switch(part.blend)
                {
                case blend_t::opaque:
                    // Model base map alpha is a mask (change colour,
                    // specular), not coverage
                    gfx.submit(c, cull, gexxo::blend_state{.opaque = true});
                    break;
                case blend_t::add:
                    gfx.submit(c, cull, gexxo::blend_state{.additive = true});
                    break;
                case blend_t::multiply:
                    gfx.submit(c, cull, gexxo::blend_state{.multiply = true});
                    break;
                case blend_t::alpha:
                    gfx.submit(c, cull, gexxo::blend_state{});
                    break;
                }
            };
            if(!skin || part.batches.empty())
            {
                submit(cmd);
                continue;
            }
            // Posed: each batch through its palette, in one submit
            static std::vector<Matf4>                        palettes;
            static std::vector<gexxo::draw_command::batch_t> batches;
            palettes.resize(part.batches.size() * gx_skin::palette_size);
            batches.clear();
            for(u32 i = 0; i < part.batches.size(); i++)
            {
                auto const& b       = part.batches[i];
                Matf4*      palette = &palettes[i * gx_skin::palette_size];
                for(u32 k = 0; k < b.keys.size(); k++)
                    palette[k] = smv * gx_skin::matrix(b.keys[k], *skin);
                batches.push_back(
                    {b.vao.get(),
                     b.index_count,
                     gsl::span<Matf4 const>(palette, b.keys.size())});
            }
            cmd.call.mode          = gexxo::drawing::primitive::triangle;
            cmd.data.elements.type = semantic::type_t::u16;
            cmd.batches            = batches;
            submit(cmd);
        }
    }

    void controls()
    {
        u64 const now_t = gettime();
        dt              = ticks_to_microsecs(now_t - last_t) / 1e6f;
        g_secs += std::clamp(dt, 0.f, 0.2f);
        last_t = now_t;
        if(dt <= 0.f || dt > 0.2f)
            dt = 1.f / 50.f; // clamp first/stalled frames
        update_camera(dt);
        if(g_in_menu)
            for(auto const& s : g_spinners)
                place_instance(
                    g_objects[s.index],
                    glm::rotate(
                        s.base, g_secs * kRingSpin, Vecf3{0.f, 1.f, 0.f}));
        ride_camera();
    }

    void network()
    {
#if defined(COFFEE_GEKKO)
        poll_network(frame);
#endif
    }

    void view()
    {
        sky = active_sky();
        rt->clear(
            sky ? Vecf4(sky->fog_color, 1.f) : Vecf4{0.06f, 0.06f, 0.09f, 1.f},
            1.f,
            0);
        mv     = make_modelview(0.f);
        g_view = mv;
        mvs[0] = mv;
        fr     = make_frustum(g_proj * mv);
        drawn = culled = 0;
        water.clear();
        see_through.clear();
    }

    void combat()
    {
#if defined(COFFEE_GEKKO)
        step_combat(dt);
#endif
    }

    void poses()
    {
#if defined(COFFEE_GEKKO)
        place_riders();
        update_poses(dt, fr);
        step_own_death(dt);
        held_view = g_walking && !g_ride && !g_own_death
                        ? update_first_person(dt)
                        : nullptr;
#endif
    }

    void listen()
    {
        if(g_in_menu && g_menu_music)
            g_audio.set_background(&*g_menu_music);
        else
            listen_background();
        g_audio.listen(
            g_cam_pos,
            glm::normalize(glm::cross(cam_forward(), Vecf3{0.f, 0.f, 1.f})),
            dt);
    }

    /* The background of the cluster the ear is in */
    void listen_background()
    {
        auto const cluster = cluster_at(g_cam_pos);
        if(!cluster || *cluster >= g_cluster_background.size())
            return;
        i16 const index = g_cluster_background[*cluster];
        if(index >= 0 && static_cast<size_t>(index) < g_backgrounds.size() &&
           g_backgrounds[index])
            g_audio.set_background(&*g_backgrounds[index]);
    }

    void draw_sky()
    {
        /* The sky: around the camera, behind everything, out of the fog */
        set_fog(nullptr);
        if(sky && g_models.contains(sky->model))
        {
            auto& model = g_models[sky->model];
            Matf4 view  = mv;
            view[3]     = Vecf4{0.f, 0.f, 0.f, 1.f};
            f32 const extent =
                glm::length(model.center) + std::max(model.radius, 1.f);
            GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
            draw_model(model, glm::scale(view, Vecf3{50.f / extent}), false);
            GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
        }
        set_fog(sky);
    }

    void draw_structure()
    {
        for(auto& page : g_pages)
        {
            if(!page.vao || !page.vao->m_element_buffer)
                continue; // skip incomplete (e.g. OOM-interrupted) builds
            for(auto& sm : page.submeshes)
            {
                if(!sphere_visible(fr, sm.center, sm.radius))
                {
                    culled++;
                    continue;
                }
                drawn++;
                if(sm.water)
                {
                    water.push_back({&page, &sm});
                    continue;
                }
                if(sm.blend != blend_t::opaque)
                {
                    see_through.push_back({&page, &sm});
                    continue;
                }
                gexxo::draw_command cmd{
                    .call =
                        {.indexed   = true,
                         .instanced = true,
                         .mode      = gexxo::drawing::primitive::triangle},
                    .data =
                        {
                            .elements =
                                {.count  = sm.index_count,
                                 .offset = sm.index_offset,
                                 .type   = semantic::type_t::u16},
                            .arrays =
                                {.count = static_cast<u32>(page.verts.size())},
                            .instances = {.count = 1},
                        },
                    .vertices            = page.vao,
                    .instance_transforms = gsl::span<Matf4 const>(mvs, 1),
                };
                if(sm.diffuse && sm.detail && page.lightmap)
                {
                    cmd.program  = prog_diff_det_lm;
                    cmd.textures = {
                        bind_t{
                            .texture  = sm.diffuse,
                            .texmap   = stage_t::texmap0,
                            .texcoord = stage_t::texcoord0,
                            .gen_src  = bind_t::src_tex0},
                        bind_t{
                            .texture  = sm.detail,
                            .texmap   = stage_t::texmap2,
                            .texcoord = stage_t::texcoord2,
                            .gen_src  = bind_t::src_tex2},
                        bind_t{
                            .texture  = page.lightmap,
                            .texmap   = stage_t::texmap1,
                            .texcoord = stage_t::texcoord1,
                            .gen_src  = bind_t::src_tex1},
                    };
                } else if(sm.diffuse && page.lightmap)
                {
                    cmd.program  = prog_diff_lm;
                    cmd.textures = {
                        bind_t{
                            .texture  = sm.diffuse,
                            .texmap   = stage_t::texmap0,
                            .texcoord = stage_t::texcoord0,
                            .gen_src  = bind_t::src_tex0},
                        bind_t{
                            .texture  = page.lightmap,
                            .texmap   = stage_t::texmap1,
                            .texcoord = stage_t::texcoord1,
                            .gen_src  = bind_t::src_tex1},
                    };
                } else if(sm.diffuse)
                {
                    cmd.program  = prog_diff;
                    cmd.textures = {bind_t{.texture = sm.diffuse}};
                } else if(page.lightmap)
                {
                    cmd.program  = prog_lm;
                    cmd.textures = {bind_t{
                        .texture  = page.lightmap,
                        .texmap   = stage_t::texmap0,
                        .texcoord = stage_t::texcoord0,
                        .gen_src  = bind_t::src_tex1}};
                } else
                    continue;
                // Base map alpha is a mask here, not coverage
                gfx.submit(
                    cmd,
                    gexxo::cull_state{.front_face = false},
                    gexxo::blend_state{.opaque = true});
            }
        }
    }

    void draw_objects()
    {
#if defined(COFFEE_GEKKO)
        // The shield glow's light sits at the eye; its channel has no ambient
        GXLightObj rim;
        GX_InitLightPos(&rim, 0.f, 0.f, 1e5f);
        GX_InitLightColor(&rim, GXColor{255, 255, 255, 255});
        GX_LoadLightObj(&rim, GX_LIGHT1);
        GX_SetChanAmbColor(GX_COLOR1A1, GXColor{0, 0, 0, 0});
        GX_SetChanMatColor(GX_COLOR1A1, GXColor{255, 255, 255, 255});
        for(auto it = g_shield_glow.begin(); it != g_shield_glow.end();)
            it = (it->second -= dt) <= 0.f ? g_shield_glow.erase(it) : std::next(it);
#endif
        // Objects: each instance's model parts at camera * model transform.
        load_sun(mv, sky ? *sky : sky_t{});
        bake_reflections(mv);
        for(auto const& inst : g_objects)
        {
            if(inst.hidden)
                continue;
            if(!sphere_visible(fr, inst.center, inst.radius))
            {
                culled++;
                continue;
            }
            auto it = g_models.find(inst.model_id);
            if(it == g_models.end())
                continue;
            drawn++;
            std::vector<Matf4> const* skin = nullptr;
#if defined(COFFEE_GEKKO)
            size_t const index = &inst - g_objects.data();
            auto const   npc   = g_npc_poses.find(inst.model_id);
            if(auto device = g_device_poses.find(index); device != g_device_poses.end())
                skin = &device->second;
            else if(g_dead_npcs.contains(index) && npc != g_npc_poses.end() &&
                    !npc->second.dead.empty())
                skin = &npc->second.dead;
            else if(auto const* sat = seated_pose(&inst - g_objects.data()))
                skin = sat;
            else if(auto pose = g_posed.find(&inst - g_objects.data());
                    pose != g_posed.end() && !pose->second.skin.empty())
                skin = &pose->second.skin;
            else if(auto npc = g_npc_poses.find(inst.model_id);
                    npc != g_npc_poses.end())
            {
                bool const dead =
                    g_dead_npcs.contains(&inst - g_objects.data()) &&
                    !npc->second.dead.empty();
                skin = dead ? &npc->second.dead : &npc->second.idle;
                if(skin->empty())
                    skin = nullptr;
            }
#endif
            draw_model(it->second, mv * inst.xform, true, skin);
            if(auto glow = g_shield_glow.find(&inst - g_objects.data());
               glow != g_shield_glow.end())
                draw_model(
                    it->second,
                    mv * inst.xform,
                    true,
                    skin,
                    nullptr,
                    Vecf4(.45f, .7f, 1.f, glow->second / kShieldGlow));
        }
    }

    void draw_shots()
    {
#if defined(COFFEE_GEKKO)
        draw_combat(mv, [this](auto&&... args) {
            draw_model(std::forward<decltype(args)>(args)...);
        });
#endif
    }

    /* Water: what's behind it multiplied by the base map, then the sky added
     * on top through the ripples, over it without writing depth */
    void draw_water()
    {
        using stage_t = gexxo::program_t::stage_t;
        using bind_t  = gexxo::texture_binding_t;
        // Each layer's normal (green, blue) pushes the sky lookup this far
        constexpr f32 warp = 1.f;
        f32 const secs = ticks_to_microsecs(gettime() - water_epoch) / 1e6f;
        for(auto [page, sm] : water)
        {
            auto const&         w = *sm->water;
            gexxo::draw_command cmd{
                .call =
                    {.indexed   = true,
                     .instanced = true,
                     .mode      = gexxo::drawing::primitive::triangle},
                .data =
                    {
                        .elements =
                            {.count  = sm->index_count,
                             .offset = sm->index_offset,
                             .type   = semantic::type_t::u16},
                        .arrays =
                            {.count = static_cast<u32>(page->verts.size())},
                        .instances = {.count = 1},
                    },
                .vertices            = page->vao,
                .instance_transforms = gsl::span<Matf4 const>(mvs, 1),
                .material_color      = Vecf4{1.f},
            };
            gexxo::cull_state const  cull{.front_face = false};
            gexxo::depth_state const depth{.write = false};
            if(w.tints_background && sm->water_base)
            {
                cmd.program  = prog_water_tint;
                cmd.textures = {bind_t{
                    .texture  = sm->water_base,
                    .texmap   = stage_t::texmap0,
                    .texcoord = stage_t::texcoord0}};
                gfx.submit(cmd, cull, gexxo::blend_state{.multiply = true}, depth);
            }
            if(!sm->water_sky || !sm->ripple)
                continue;

            u32 const layers = static_cast<u32>(w.layers.size());
            bool const mask  = w.masks_reflection && sm->water_base;
            std::array<Matf4, 5> mtx;
            mtx[0] = gx_reflection::hemisphere_texgen(g_cam_pos, kWaterSkyExtent);
            cmd.textures = {bind_t{
                .texture  = sm->water_sky,
                .texmap   = stage_t::texmap1,
                .texcoord = stage_t::texcoord0,
                .gen_type = bind_t::mtx3x4,
                .gen_src  = bind_t::src_position,
                .gen_mtx  = GX_TEXMTX0}};
            for(u32 i = 0; i < layers; i++)
            {
                auto const& l     = w.layers[i];
                f32 const   scale = w.scale * l.repeats;
                Vecf2 const at    = glm::fract(
                    w.flow * secs * l.repeats + l.offset + l.flow * secs);
                mtx[i + 1] = glm::scale(
                    glm::translate(Matf4{1.f}, Vecf3{at, 0.f}),
                    Vecf3{scale, scale, 1.f});
                cmd.textures.push_back(bind_t{
                    .texture  = sm->ripple,
                    .texmap   = stage_t::texmap0,
                    .texcoord = stage_t::texcoord_t(stage_t::texcoord1 + i),
                    .gen_mtx  = u32(GX_TEXMTX0 + 3 * (i + 1))});
            }
            if(mask)
                cmd.textures.push_back(bind_t{
                    .texture  = sm->water_base,
                    .texmap   = stage_t::texmap2,
                    .texcoord = stage_t::texcoord_t(stage_t::texcoord1 + layers)});
            cmd.program            = water_program(layers, mask);
            cmd.texture_transforms = gsl::span<Matf4 const>(mtx.data(), layers + 1);
            cmd.indirect_matrix    = gexxo::draw_command::indirect_matrix_t{
                   .rows  = {{{0.f, 0.f, warp}, {0.f, warp, 0.f}}},
                   .scale = -5};
            gfx.submit(cmd, cull, gexxo::blend_state{.additive = true}, depth);
        }
    }

    /* The structure's transparent shaders, over the water, by their maps and
     * framebuffer blend, without writing depth */
    void draw_see_through()
    {
        using bind_t = gexxo::texture_binding_t;
        for(auto [page, sm] : see_through)
        {
            if(!sm->diffuse)
                continue;
            gexxo::draw_command cmd{
                .call =
                    {.indexed   = true,
                     .instanced = true,
                     .mode      = gexxo::drawing::primitive::triangle},
                .data =
                    {
                        .elements =
                            {.count  = sm->index_count,
                             .offset = sm->index_offset,
                             .type   = semantic::type_t::u16},
                        .arrays =
                            {.count = static_cast<u32>(page->verts.size())},
                        .instances = {.count = 1},
                    },
                .program             = prog_diff,
                .vertices            = page->vao,
                .textures            = {bind_t{.texture = sm->diffuse}},
                .instance_transforms = gsl::span<Matf4 const>(mvs, 1),
                .material_color      = Vecf4{1.f},
            };
            if(sm->chicago_program)
            {
                cmd.program            = sm->chicago_program;
                cmd.textures           = sm->chicago_maps;
                for(u32 i = 0; i < sm->chicago_uv.size(); i++)
                    sm->chicago_uv[i] = map_uv(sm->chicago[i], g_secs);
                cmd.texture_transforms = sm->chicago_uv;
            }
            gfx.submit(
                cmd,
                gexxo::cull_state{.front_face = false},
                gexxo::blend_state{
                    .additive = sm->blend == blend_t::add,
                    .multiply = sm->blend == blend_t::multiply},
                gexxo::depth_state{.write = false});
        }
    }

    void draw_flares()
    {
#if defined(COFFEE_GEKKO)
        ::draw_flares(mv, dt, frame);
#endif
    }

    void draw_sprites()
    {
        g_sprites.flush(mv);
    }

    void draw_first_person()
    {
#if defined(COFFEE_GEKKO)
        if(auto const* fp = held_view)
        {
            // Over everything, in the nearest sliver of depth
            set_fog(nullptr);
            gexxo::detail::depth_range(0.f, 0.05f);
            draw_model(
                g_models[g_hands],
                kViewFromFirstPerson,
                true,
                &g_fp_pose.hands,
                &kFirstPersonLens);
            if(auto m = g_models.find(fp->model);
               m != g_models.end() && !fp->weapon.empty())
                draw_model(
                    m->second,
                    kViewFromFirstPerson,
                    true,
                    &g_fp_pose.held,
                    &kFirstPersonLens);
            // Its own flashes, behind what of the gun is nearer
            g_fx_fp.draw(g_fp_sprites);
            g_fp_sprites.flush(world_to_first_person(), &kFirstPersonLens);
            gexxo::detail::depth_range(0.f, 1.f);
        }
#endif
    }

    /* The held weapon's crosshair, while walking */
    void draw_hud()
    {
#if defined(COFFEE_GEKKO)
        std::vector<gx_hud::reticle_t> pieces;
        auto const                     fb = gexxo::framebufferSize();
        fps_pieces(pieces);
        if(g_in_menu)
        {
            menu_pieces(pieces);
            g_hud.draw(
                pieces, g_fx_lib.frames, static_cast<f32>(fb.w), static_cast<f32>(fb.h));
            return;
        }
        if(g_show_scores)
            score_pieces(pieces);
        if(!g_net_note.empty())
            text_pieces(g_net_note, {72.f, 400.f}, {1.f, .4f, .3f}, pieces);
        // Dead, the view is on our body, not our gun
        if(!g_walking || g_own_death)
        {
            g_hud.draw(
                pieces, g_fx_lib.frames, static_cast<f32>(fb.w), static_cast<f32>(fb.h));
            return;
        }
        unit_hud_pieces(g_vitality.x, g_vitality.y, pieces);
        weapon_hud_pieces(pieces);
        // As the server picks: whichever is nearer the centre of the view
        g_seat_offer      = offered_seat();
        auto const weapon = g_ride ? std::nullopt : offered_weapon();
        f32 const  seat_facing =
            g_seat_offer
                ? glm::dot(cam_forward(), glm::normalize(g_seat_offer->entry - g_cam_pos + Vecf3(1e-4f)))
                : -2.f;
        if(weapon && weapon->second > seat_facing)
        {
            g_seat_offer = std::nullopt;
            hud_value_t const icon{.icon = weapon->first};
            message_pieces("swap_weapon", std::span(&icon, 1), pieces);
        } else if(g_seat_offer)
            seat_prompt(*g_seat_offer, pieces);
        else if(auto const control = g_ride ? std::nullopt : aimed_control())
            device_prompt(*control, pieces);
        if(auto held = g_held.find(g_net.player_idx()); held != g_held.end())
            if(auto e = g_catalog.find(held->second); e != g_catalog.end())
                pieces.insert(
                    pieces.end(), e->second.reticles.begin(), e->second.reticles.end());
        for(auto const& piece : pieces)
            if(auto lazy = g_lazy_frames.find(piece.frame); lazy != g_lazy_frames.end())
            {
                try
                {
                    if(lazy->second)
                        g_fx_lib.frames[piece.frame].texture = load_diffuse(lazy->second);
                } catch(std::bad_alloc const&)
                {
                    LOG("hud: no room for a weapon's HUD");
                }
                g_lazy_frames.erase(lazy);
            }
        g_hud.draw(
            pieces, g_fx_lib.frames, static_cast<f32>(fb.w), static_cast<f32>(fb.h));
#endif
    }

    void present()
    {
        gexxo::swapBuffers();

        // Shown on screen: frames over the last second or so
        fps_frames++;
        if(u64 const now = gettime();
           ticks_to_millisecs(now - fps_start) >= 1000)
        {
            g_fps = fps_frames * 1e6f /
                    static_cast<f32>(ticks_to_microsecs(now - fps_start));
            fps_start  = now;
            fps_frames = 0;
        }

        if((frame % 60) == 59)
        {
            u64 const now  = gettime();
            f32 const secs = ticks_to_microsecs(now - window_start) / 1e6f;
            LOG("fps=%d.%02d  drawn=%u culled=%u",
                static_cast<int>(60.f / secs),
                static_cast<int>(6000.f / secs) % 100,
                drawn,
                culled);
            window_start = now;
        }
        frame++;
    }

    /* In the order the frame runs them */
    void add_stages(compo::EntityContainer& frames);

  private:
    gexxo::api&                            gfx;
    std::shared_ptr<gexxo::rendertarget_t> rt;

    std::shared_ptr<gexxo::program_t> prog_diff, prog_diff_det_lm, prog_diff_lm,
        prog_lm, prog_obj, prog_obj_flat, prog_shield, prog_reflect, prog_reflect_unmasked,
        prog_water_tint;
    std::array<std::shared_ptr<gexxo::program_t>, 8> prog_water_sky; // see water_program()
    u64 water_epoch{0};

    /* Water's second pass: the sky (texmap1, texcoord0), looked up once per
     * ripple layer (texmap0, texcoords 1..), each adding its normal's offset
     * to the last; with mask, times the base map's alpha (texmap2) */
    std::shared_ptr<gexxo::program_t> water_program(u32 layers, bool mask)
    {
        using stage_t = gexxo::program_t::stage_t;
        using channel_t = gexxo::program_t::channel_t;
        auto& slot = prog_water_sky[(layers - 1) + (mask ? 4 : 0)];
        if(slot)
            return slot;
        slot           = gfx.alloc_program();
        slot->channels = {channel_t{.channel = channel_t::color0a0}};
        for(u32 i = 0; i < layers; i++)
        {
            slot->indirect.push_back(
                {.texcoord = stage_t::texcoord_t(stage_t::texcoord1 + i),
                 .texmap   = stage_t::texmap0});
            slot->stages.push_back(stage_t{
                .stage    = stage_t::id_t(stage_t::stage0 + i),
                .op       = stage_t::custom,
                .texcoord = stage_t::texcoord0,
                .texmap   = stage_t::texmap1,
                .color = i == 0 ? channel_t::color0a0 : channel_t::color_null,
                .color_combiner = {GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC},
                .alpha_combiner =
                    {GX_CA_ZERO,
                     GX_CA_ZERO,
                     GX_CA_ZERO,
                     i == 0 ? u8(GX_CA_RASA) : u8(GX_CA_APREV)},
                .warp_by        = u8(i),
                .warp_adds_prev = i > 0});
        }
        if(mask)
            slot->stages.push_back(stage_t{
                .stage    = stage_t::id_t(stage_t::stage0 + layers),
                .op       = stage_t::custom,
                .texcoord = stage_t::texcoord_t(stage_t::texcoord1 + layers),
                .texmap   = stage_t::texmap2,
                .color    = channel_t::color_null,
                .color_combiner = {GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXA, GX_CC_ZERO}});
        return slot;
    }

    f32                                         dt{0.f};
    u32                                         frame{0};
    u64                                         last_t{gettime()};
    u64                                         window_start{gettime()};
    u64                                         fps_start{gettime()};
    u32                                         fps_frames{0};
    sky_t const*                                sky{nullptr};
    Matf4                                       mv{1.f};
    Matf4                                       mvs[1];
    frustum_t                                   fr{};
    u32                                         drawn{0}, culled{0};
    std::vector<std::pair<page_t*, submesh_t*>> water, see_through;
    first_person_t const*                       held_view{nullptr};
};

/* One stage of a frame */
template<auto Work>
struct frame_stage : compo::SubsystemBase
{
    using type = frame_stage;

    frame_stage(game_t* game_, u32 stage)
        : game(game_)
    {
        priority = stage;
    }

    void start_frame(ContainerProxy&, time_point const&) final
    {
        (game->*Work)();
    }

    game_t* game;
};

inline void game_t::add_stages(compo::EntityContainer& frames)
{
    u32  next = 0;
    auto add  = [&]<auto Work>() {
        frames.register_subsystem_inplace<frame_stage<Work>>(this, next += 100);
    };
    add.template operator()<&game_t::controls>();
    add.template operator()<&game_t::network>();
    add.template operator()<&game_t::view>();
    add.template operator()<&game_t::combat>();
    add.template operator()<&game_t::poses>();
    add.template operator()<&game_t::listen>();
    add.template operator()<&game_t::draw_sky>();
    add.template operator()<&game_t::draw_structure>();
    add.template operator()<&game_t::draw_objects>();
    add.template operator()<&game_t::draw_shots>();
    add.template operator()<&game_t::draw_water>();
    add.template operator()<&game_t::draw_see_through>();
    add.template operator()<&game_t::draw_sprites>();
    add.template operator()<&game_t::draw_flares>();
    add.template operator()<&game_t::draw_first_person>();
    add.template operator()<&game_t::draw_hud>();
    add.template operator()<&game_t::present>();
}
#endif

i32 coffee_main(i32 argc, cstring_w* argv)
{
#if defined(COFFEE_GEKKO)
    gx_launch::reserve();
#endif
    g_launch = gx_launch::parse(argc, argv);
    if(!g_launch.mode)
        g_launch.mode = game_file_size("ui.map") ? gx_launch::mode_t::menu
                                                 : gx_launch::mode_t::connect;
    g_in_menu = *g_launch.mode == gx_launch::mode_t::menu;
    if(g_in_menu)
        g_map_name = "ui.map";
    else if(!g_launch.map.empty())
        g_map_name = g_launch.map;
    // Without the default map, the first there is
    if(!game_file_size(g_map_name.c_str()))
        if(auto const maps = maps_on_disc(); !maps.empty())
            g_map_name = maps.front();
#if defined(FEATURE_ENABLE_Gexxo)
    gexxo::api gfx;
    gfx.load({});
    netlog::begin();
    auto rt       = gfx.default_rendertarget();
    auto free_mem = [] {
        return static_cast<u32>(
            reinterpret_cast<uintptr_t>(SYS_GetArena1Hi()) -
            reinterpret_cast<uintptr_t>(SYS_GetArena1Lo()));
    };
    LOG("mem free at start: %u KiB", free_mem() / 1024);
#endif

    LOG("start");
#if defined(FEATURE_ENABLE_Gexxo)
    u64 const load_start = gettime();
#endif
#if defined(COFFEE_GEKKO)
    start_loading_screen(gfx);
#endif
    if(*g_launch.mode == gx_launch::mode_t::connect)
    {
        // Sent to a map by the server, there's no need to ask for it
        if(g_launch.map.empty())
            follow_server_map();
        else
            g_lobby = g_launch.map == "ui.map";
        // The lobby is the menu with the server behind it
        g_in_menu |= g_lobby;
    }
    int stage = 6;
    try
    {
        stage = extract_bsp();
    } catch(std::exception const& e)
    {
        LOG("exception: %s", e.what());
        stage = 6;
    }
    LOG("done stage=%d err=%d", stage, g_err);
#if defined(COFFEE_GEKKO)
    LOG("map pages faulted: %u", platform::file::gekko::vmem::fault_count());
#endif

#if defined(FEATURE_ENABLE_Gexxo)
    static Vecf4 const fail_colors[] = {
        {0.f, 0.7f, 0.f, 1.f},
        {0.7f, 0.f, 0.7f, 1.f},
        {0.7f, 0.f, 0.f, 1.f},
        {0.9f, 0.5f, 0.f, 1.f},
        {0.8f, 0.8f, 0.f, 1.f},
        {0.f, 0.f, 0.8f, 1.f},
        {1.f, 1.f, 1.f, 1.f},
    };
    if(stage != 0)
    {
#if defined(GEXXO_SCREEN_LOG)
        // Leave the log up long enough to read off the capture
        LOG("load failed at stage %d", stage);
        for(int i = 0; i < 60 * 60; i++)
            VIDEO_WaitVSync();
        return 1;
#endif
        for(int i = 0; i < 180; i++)
        {
            rt->clear(fail_colors[stage], 1.f, 0);
            gexxo::swapBuffers();
        }
        return 1;
    }

    // Build GPU resources: per-page buffers + lightmap, per-submesh diffuse.
    // TODO: Geometry stays resident twice, in page/part vectors and in the
    // buffers' copies (~1-2MB on b30). Drop the vectors after commit, keep
    // only the counts the draws need; reserve() them to skip growth slack.
    u32 diffuse_count = 0;
    u32 mdl_parts     = 0;
    try
    {
        loading_phase(0.7f, 1.f);
        u32 const gpu_steps =
            static_cast<u32>(g_pages.size() + g_models.size());
        u32 gpu_step = 0;
        for(u32 pi = 0; pi < g_pages.size(); pi++)
        {
            loading_step(gpu_step++, gpu_steps);
            auto& page = g_pages[pi];
            if(page.verts.empty() || page.indices.empty())
                continue;
            page.vao = gfx.alloc_vertex_array();
            page.vbo = gfx.alloc_buffer(gexxo::buffers::vertex, RSCA::ReadOnly);
            page.ebo =
                gfx.alloc_buffer(gexxo::buffers::element, RSCA::ReadOnly);
            page.vao->alloc();
            page.vbo->alloc();
            page.ebo->alloc();
            page.vbo->commit(
                gsl::span<gx_vertex const>(
                    page.verts.data(), page.verts.size()));
            page.ebo->commit(
                gsl::span<u16 const>(page.indices.data(), page.indices.size()));
            page.vao->add({
                .index = 0,
                .role  = gexxo::vertex_attribute::position,
                .value = {.offset = 0, .stride = sizeof(gx_vertex), .count = 3},
            });
            page.vao->add({
                .index = 1,
                .role  = gexxo::vertex_attribute::texcoord0, // diffuse UV
                .value =
                    {.offset = offsetof(gx_vertex, duv),
                     .stride = sizeof(gx_vertex),
                     .count  = 2},
            });
            page.vao->add({
                .index = 2,
                .role  = static_cast<gexxo::vertex_attribute::role_t>(
                    gexxo::vertex_attribute::texcoord0 + 1), // lightmap UV
                .value =
                    {.offset = offsetof(gx_vertex, luv),
                     .stride = sizeof(gx_vertex),
                     .count  = 2,
                     .type   = semantic::type_t::i16,
                     .frac   = 15},
            });
            page.vao->add({
                .index = 3,
                .role  = static_cast<gexxo::vertex_attribute::role_t>(
                    gexxo::vertex_attribute::texcoord0 + 2), // detail UV
                .value =
                    {.offset = offsetof(gx_vertex, detuv),
                     .stride = sizeof(gx_vertex),
                     .count  = 2},
            });
            page.vao->set_buffer(gexxo::buffers::vertex, page.vbo, 0);
            page.vao->set_buffer(gexxo::buffers::element, page.ebo);

            page.lightmap = g_page_bitmaps[pi].image
                                ? load_texture(
                                      *g_page_bitmaps[pi].image,
                                      g_page_bitmaps[pi].pix_magic)
                                : nullptr;
            for(auto& sm : page.submeshes)
            {
                sm.diffuse = load_diffuse(sm.diffuse_img);
                sm.detail  = load_diffuse(sm.detail_img);
                if(sm.water)
                {
                    sm.ripple     = load_diffuse(sm.water->ripple);
                    sm.water_base = load_water_base(sm.water->base);
                    sm.water_sky  = load_water_sky(*sm.water);
                }
                if(sm.chicago.size() > 1)
                    build_chicago(gfx, sm);
                if(sm.diffuse)
                    diffuse_count++;
            }
        }
        LOG("gpu: %u submeshes with diffuse, %u unique diffuse tex",
            diffuse_count,
            static_cast<unsigned>(g_diffuse_cache.size()));

        // Model parts -> GPU (position + normal + diffuse UV; strip indices).
        for(auto& [id, model] : g_models)
        {
            loading_step(gpu_step++, gpu_steps);
            for(auto& part : model.parts)
            {
                if(part.verts.empty() || part.indices.size() < 3)
                    continue;
                part.vao = gfx.alloc_vertex_array();
                part.vbo =
                    gfx.alloc_buffer(gexxo::buffers::vertex, RSCA::ReadOnly);
                part.ebo =
                    gfx.alloc_buffer(gexxo::buffers::element, RSCA::ReadOnly);
                part.vao->alloc();
                part.vbo->alloc();
                part.ebo->alloc();
                part.vbo->commit(
                    gsl::span<mdl_vertex const>(
                        part.verts.data(), part.verts.size()));
                part.ebo->commit(
                    gsl::span<u16 const>(
                        part.indices.data(), part.indices.size()));
                // Canonical GX order: POS, NRM, TEX0
                part.vao->add({
                    .index = 0,
                    .role  = gexxo::vertex_attribute::position,
                    .value =
                        {.offset = 0, .stride = sizeof(mdl_vertex), .count = 3},
                });
                part.vao->add({
                    .index = 1,
                    .role  = gexxo::vertex_attribute::normal,
                    .value =
                        {.offset = offsetof(mdl_vertex, nrm),
                         .stride = sizeof(mdl_vertex),
                         .count  = 3,
                         .type   = semantic::type_t::i8,
                         .frac   = 6},
                });
                part.vao->add({
                    .index = 2,
                    .role  = gexxo::vertex_attribute::texcoord0,
                    .value =
                        {.offset = offsetof(mdl_vertex, uv),
                         .stride = sizeof(mdl_vertex),
                         .count  = 2},
                });
                part.vao->set_buffer(gexxo::buffers::vertex, part.vbo, 0);
                part.vao->set_buffer(gexxo::buffers::element, part.ebo);
                part.diffuse    = load_diffuse(part.diffuse_img);
                part.reflection = load_reflection(part.reflection_img);
                if(part.reflection)
                    part.multipurpose = load_diffuse(part.multipurpose_img);
                if(part.chicago.size() > 1)
                    build_chicago(gfx, part);
                if(part.sotr)
                    build_sotr(gfx, part);
                if(!model.skeleton.bones.empty())
                    build_batches(gfx, part);
                // The buffers hold copies: these would only take up room
                part.vertex_count = static_cast<u32>(part.verts.size());
                part.index_count  = static_cast<u32>(part.indices.size());
                std::vector<mdl_vertex>().swap(part.verts);
                std::vector<u16>().swap(part.indices);
                mdl_parts++;
            }
        }
        // Lazy ones load in play, when the disc may be streaming sound: a
        // fault there must find its page in ARAM, else it loads now
        std::set<blam::bitm::image_t const*> staged;
        auto const in_aram = [&staged](blam::bitm::image_t const* img) {
#if defined(COFFEE_GEKKO)
            return img && (staged.contains(img) ||
                           (platform::file::gekko::vmem::stage(
                                g_map_window, from_le(img->offset), from_le(img->size)) &&
                            staged.insert(img).second));
#else
            return img != nullptr;
#endif
        };
        for(u32 i = 0; i < g_fx_lib.images.size(); i++)
            if(auto lazy = g_lazy_frames.find(i);
               lazy != g_lazy_frames.end() && in_aram(g_fx_lib.images[i]))
                lazy->second = g_fx_lib.images[i];
            else
                g_fx_lib.frames[i].texture = g_fx_lib.images[i]
                                                 ? load_diffuse(g_fx_lib.images[i])
                                                 : g_sprites.glow();
        g_fx_lib.images.clear();
        register_glyphs();
    } catch(std::bad_alloc const&)
    {
        // Out of MEM1: render whatever resources were built (the rest stay
        // null and are simply skipped). Big maps don't fully fit in 24MB.
        LOG("gpu: out of memory, rendering partial scene");
    }
    load_phase("gpu");
#if defined(COFFEE_GEKKO)
    LOG("sounds: %u of them, %u permutations",
        static_cast<unsigned>(g_fx_lib.bank.sounds.size()),
        static_cast<unsigned>(g_fx_lib.bank.permutations.size()));
    g_loading.finish();
    platform::file::gekko::vmem::set_stage_progress(nullptr);
#endif
    LOG("reflections: %u cubes", static_cast<unsigned>(g_reflections.size()));
    LOG("posable: %u batches", g_batches);
    LOG("sotr: %u compiled for the TEV, %u kept their first map",
        g_sotr_built,
        g_sotr_failed);
    LOG("gpu: %u object instances, %u model parts",
        static_cast<unsigned>(g_objects.size()),
        mdl_parts);
    LOG("tex mem: lightmap(RGB565)=%u KiB, diffuse/detail(CMPR)=%u KiB",
        g_lm_bytes / 1024,
        g_dxt_bytes / 1024);
    LOG("mem free after load: %u KiB", free_mem() / 1024);

    LOG("load took %u ms",
        static_cast<unsigned>(ticks_to_millisecs(gettime() - load_start)));

    // What joining takes: the server's objects, and messages to catch up on
    gfx.reserve_memory(256 * 1024);
    game_t game(gfx, rt);
#if defined(COFFEE_GEKKO)
    PAD_Init();
    if(*g_launch.mode == gx_launch::mode_t::connect)
        start_network();
    g_sound_paths.set(g_coll_nodes, g_coll_planes, cluster_at);
    g_audio.begin(g_map_window, g_sound_paths);
    g_projectiles.reserve(kMaxProjectiles);
#endif

    compo::EntityContainer frames;
    game.add_stages(frames);
    gexxo::showConsole(false);
    for(;;)
        frames.exec();
#endif
    return stage == 0 ? 0 : 1;
}

COFFEE_APPLICATION_MAIN(coffee_main)
