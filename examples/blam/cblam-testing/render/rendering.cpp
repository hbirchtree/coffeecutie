#include "render/rendering.h"
#include "render/caster_grid.h"
#include "render/effect_drawing.h"
#ifndef DISABLE_GAMEPLAY_RENDERERS
#include "render/gravity_storm.h"
#include "render/monitors.h"
#endif

#include "caching/caching.h"
#include "caching/caching_item.h"
#include "scripting/cinematic.h"
#include "components.h"
#include "crunched/loading_screen.h"
#include "data.h"
#include "loading_screen.h"
#include "render/map_marker.h"
#include "render/materials.h"
#include "render/cascaded_shadows.h"
#include "render/ssao.h"
#include "render/ssr.h"
#include "render/detail_objects.h"
#include "render/grass.h"
#include "render/legacy_materials.h"
#include "selected_version.h"
#include "caching/resource_creation.h"
#include "caching/shader_compiler.h"

#include <blam/volta/blam_bitm.h>
#include <blam/volta/blam_shaders.h>
#include <blam/volta/blam_tag_classes.h>
#include <blam/volta/blam_tag_index.h>
#include <coffee/core/CProfiling>
#include <coffee/graphics/apis/gleam/rhi_compat.h>
#include <coffee/graphics/apis/gleam/rhi_debug.h>
#include <coffee/graphics/apis/gleam/rhi_draw_command.h>
#include <coffee/graphics/apis/gleam/rhi_program.h>
#include <coffee/graphics/apis/gleam/rhi_query.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>
#include <coffee/graphics/apis/gleam/rhi_system.h>
#include <coffee/graphics/apis/gleam/rhi_texture.h>
#include <coffee/graphics/apis/gleam/rhi_urls.h>
#include <coffee/image/ktx_load.h>
#include <glm/gtc/matrix_access.hpp>
#include <magic_enum/magic_enum.hpp>
#include <peripherals/concepts/graphics_api.h>
#include <peripherals/constants.h>
#include <peripherals/stl/iterator_slice.h>
#include <peripherals/stl/tuple_hash.h>
#include <peripherals/typing/enum/graphics/shader_stage.h>

#include <bit>
#include <unordered_set>

using namespace libc_types::size_literals;
using namespace std::string_view_literals;
using namespace Coffee::resource_literals;

using semantic::RSCA;
using typing::pixels::CompFmt;
using typing::pixels::PixDesc;

namespace detail {

inline std::tuple<pix_fmt, comp_flags> get_bitm_hash(BitmapItem const& bitm)
{
    return std::make_tuple(bitm.image.fmt.pixfmt, bitm.image.fmt.cmpflg);
}

template<typename MapType>
inline void assign_map(MapType& map, BitmapItem const* bitm)
{
    map.atlas_scale  = {0};
    map.atlas_offset = {0};
    map.layer        = -1;

    if(!bitm)
        return;

    map.atlas_scale  = bitm->image.scale;
    map.atlas_offset = bitm->image.offset;
    map.layer        = bitm->image.layer;
}

} // namespace detail

struct alignas(16) PerInstanceData
{
    Matf4 transform;
    i32   bone_base{-1};
    /* The lightmap under the object, -1 = sky lighting: format << 24 | layer,
     * atlas uv as unorm16 pair, incident direction snorm8 xyz + unorm8 how
     * directional it is */
    i32 light_layer{-1};
    u32 light_uv{0};
    u32 light_dir{0};
    /* Bones whose vertices are clipped away: a player's own body shows its
     * legs below the first-person view */
    u32 cut_bones[2]{};
    /* Pushed out along the normals, wu: a shield's shell */
    f32 inflate{0.f};
    /* A plant's sway, see wind.glsl */
    u32 wind{0};
    /* The object's own change colours A..D, see Model::change_colors */
    std::array<u32, 4> change_colors{};
    /* Height map of a tessellated model: layer or -1, or -2 for a plant's
     * leaves, plus half of how much it rounds; wu to its peaks, uv scale */
    Vecf4 relief{-1.f, 0.f, 1.f, 1.f};
};

static_assert(sizeof(PerInstanceData) == 128);

using draw_data_t = gfx::draw_command::data_t;

/* Which material families a pass ended up holding. sotr's combiner register
 * file sets the register budget for every material sharing its binary, so a
 * pass that turns out to hold only one family is submitted with a program
 * built for just that family. A mixed pass falls back to the combined one, so
 * draw order is never disturbed. */
/* Matches `mat4 bones[256]` in fragments/scenery_common.glsl. Budget per
 * bucket, not per frame: each bucket binds its own window. 256 mat4 is 16KB,
 * the smallest GL_MAX_UNIFORM_BLOCK_SIZE ES3 or WebGL2 may report. */
static constexpr u32 kBonesPerBucket = 256;

/* A rider sees its own body only from a chase camera's seat */
static bool watches_from_behind(PlayerInfo const& rider)
{
    return rider.riding.vehicle != 0 && rider.riding.chase;
}

/* A dead player's camera has backed out of its body: inside it, the head
 * would fill the view */
template<class Proxy>
static bool clear_of_body(Proxy& p, u64 entity)
{
    auto const* cam = p.template get<PlayerCamera>(entity);
    return !cam || cam->spectating || glm::length(cam->view_offset) >= .5f;
}

/* Instances a bucket may hold: what one uniform block window holds, less
 * the instances a window can start ahead of the bucket when it is moved to
 * an aligned offset */
inline u32 bucket_limit(gfx::api& api)
{
    auto const& limits = api.limits().buffers;
    u32 const   held   = materials::block_instances(static_cast<u32>(limits.ubo_size));
    if(!api.workarounds().draw.advance_ubos_by_baseinstance)
        return held;
    u32 const ahead = limits.ubo_alignment > 16 ? limits.ubo_alignment / 16 - 1 : 0;
    return held > ahead ? held - ahead : 1;
}

enum MaterialClass : u8
{
    MatClass_Base    = 0x1,
    MatClass_Chicago = 0x2,
    MatClass_Sotr    = 0x4,
    MatClass_Camo    = 0x8,
    MatClass_Soso    = 0x10, /* Most models; base where it has no program */
    MatClass_TwoSided = 0x20, /* On top of the others: no back-face culling */
    MatClass_Tessellated = 0x40, /* On top of soso: drawn as patches */
};

/* How far to split the uber shader. Splitting cuts register pressure but costs
 * a bucket -- and so a submit -- wherever families meet, so the useful setting
 * is hardware-dependent. `full` is the only mode that leaves no shader
 * spilling, and measured best on NVIDIA Ampere.
 * COFFEE_SHADER_SPLIT=off|sotr|full, default full. */
enum class shader_split_t
{
    off,  /* one program, as before */
    full, /* sotr vs chicago vs the rest */
};

inline shader_split_t shader_split_mode()
{
    return shader_split_t::full;
}

struct PassPrograms
{
    std::shared_ptr<gfx::program_t> combined;
    std::shared_ptr<gfx::program_t> base;
    std::shared_ptr<gfx::program_t> chicago;
    std::shared_ptr<gfx::program_t> sotr;
    std::shared_ptr<gfx::program_t> camo;
    std::shared_ptr<gfx::program_t> soso;
    std::shared_ptr<gfx::program_t> tess;

    std::shared_ptr<gfx::program_t> const& for_classes(u8 classes) const
    {
        if(classes & MatClass_Tessellated)
            return tess;
        classes &= ~MatClass_TwoSided;
        switch(shader_split_mode())
        {
        case shader_split_t::off:
            break;
        case shader_split_t::full:
            if(classes == MatClass_Sotr && sotr)
                return sotr;
            if(classes == MatClass_Chicago && chicago)
                return chicago;
            if(classes == MatClass_Base && base)
                return base;
            if(classes == MatClass_Camo && camo)
                return camo;
            if(classes == MatClass_Soso && soso)
                return soso;
            break;
        }
        return combined;
    }
};

/* Additive, multiply and component-max blending are commutative, so draws in
 * those passes may be regrouped freely. Alpha blending is not: Pass_Glass has
 * to keep its back-to-front order. */
inline bool pass_is_order_independent(Passes pass)
{
    switch(pass)
    {
    case Pass_SkyAdditive:
    case Pass_SkyMultiply:
    case Pass_Additive:
    case Pass_Multiply:
    case Pass_Water:
    case Pass_Max:
    case Pass_FP_Additive:
    case Pass_FP_Multiply:
    case Pass_FP_Max:
        return true;
    default:
        return false;
    }
}

/* Map a shader tag onto the material family whose program can draw it. */
inline u8 material_class_of(blam::tag_class_t tag)
{
    switch(tag)
    {
    case blam::tag_class_t::sotr:
        return MatClass_Sotr;
    case blam::tag_class_t::schi:
    case blam::tag_class_t::scex:
        return MatClass_Chicago;
    case blam::tag_class_t::soso:
        return MatClass_Soso;
    default:
        return MatClass_Base;
    }
}

struct Pass
{
    Pass()
    {
        draws.emplace_back();
    }

    gfx::draw_command                     command;
    PassPrograms                          programs;
    u8                                    material_classes{0};
    std::vector<std::vector<draw_data_t>> draws;
    /* Material families present in each bucket, parallel to `draws`. A bucket
     * holding one family is submitted with that family's program; buckets are
     * broken at family changes rather than reordered, so draw order — which
     * Pass_Glass depends on — is untouched. */
    std::vector<u8> bucket_classes;
    /* Family per sortable draw, parallel to `sort_centers`. */
    std::vector<u8> sort_classes;

    /* Whether each bucket carries skinned draws, parallel to `draws`, and the
     * same per sortable draw. The two never share a bucket: only skinned
     * draws spend window, so mixing them would split batches for nothing. */
    std::vector<u8>  bucket_skinned;
    std::vector<u8>  sort_skinned;
    std::vector<u64> sort_parents;
    std::vector<u32> sort_bones;

    /* Slots spent in the newest bucket and which parents already paid there.
     * Only that bucket is appended to, so one list suffices; bounded by the
     * budget over the smallest skeleton. */
    u32                              open_bones{0};
    std::vector<std::pair<u64, u32>> open_owners;

    /* Start of each bucket's bone window, in matrices, parallel to `draws`.
     * A bone_base only means anything within its own bucket. */
    std::vector<u32> bucket_bone_base;

    /* Instances per bucket, from bucket_limit() */
    u32 bucket_instances{128};

    u8 material_class(blam::tag_class_t tag) const
    {
        u8 const cls = material_class_of(tag);
        return cls == MatClass_Soso && !programs.soso ? static_cast<u8>(MatClass_Base) : cls;
    }

    /* Collapse families that the current mode draws with the same program. */
    static u8 split_family(u8 cls)
    {
        switch(shader_split_mode())
        {
        case shader_split_t::off:
            return cls & (MatClass_TwoSided | MatClass_Tessellated);
        case shader_split_t::full:
            return cls;
        }
        return cls;
    }

    /* Start a new bucket when the current one is full or holds another
     * family, and record the family of whichever bucket we land in. */
    /* What this draw adds to the open bucket: nothing if its parent already
     * paid there. */
    u32 bone_cost(bool skinned, u64 parent, u32 bones) const
    {
        if(!skinned || bones == 0)
            return 0;
        for(auto const& owner : open_owners)
            if(owner.first == parent)
                return 0;
        return bones;
    }

    void open_bucket(
        u8 cls, size_t incoming, bool skinned, u64 parent = 0, u32 bones = 0)
    {
        bucket_classes.resize(draws.size(), 0);
        bucket_skinned.resize(draws.size(), 0);
        size_t num_draws = 0;
        for(auto const& d : draws.back())
            num_draws += d.instances.count;
        bool full = num_draws >= bucket_instances || (num_draws + incoming) > bucket_instances;
        /* Only break where the chosen mode actually needs a different program:
         * in `sotr` mode chicago and base share one, so they share a bucket. */
        u8   effective    = split_family(cls);
        bool other_family = !draws.back().empty() &&
                            split_family(bucket_classes.back()) != effective;
        bool other_skin = !draws.back().empty() &&
                          static_cast<bool>(bucket_skinned.back()) != skinned;
        /* Only skinned buckets run out of window -- that is why the two are
         * kept apart. */
        u32  cost       = bone_cost(skinned, parent, bones);
        bool bones_full = skinned && !draws.back().empty() &&
                          open_bones + cost > kBonesPerBucket;
        if(full || other_family || other_skin || bones_full)
        {
            draws.emplace_back();
            bucket_classes.push_back(0);
            bucket_skinned.push_back(skinned ? 1 : 0);
            open_bones = 0;
            open_owners.clear();
            cost = skinned ? bones : 0;
        }
        bucket_classes.back() |= cls;
        bucket_skinned.back() = skinned ? 1 : 0;
        if(cost)
        {
            open_owners.push_back({parent, open_bones});
            open_bones += cost;
        }
    }

    gfx::buffer_slice_t material_buffer;
    gfx::buffer_slice_t transparent_buffer;
    gfx::buffer_slice_t matrix_buffer;

    std::vector<std::vector<std::shared_ptr<gfx::texture_t>>>
        reflection_textures;

    std::vector<materials::shader_data>      material_staging;
    std::vector<materials::transparent_data> transparent_staging;
    std::vector<PerInstanceData>             matrix_staging;

    Span<materials::shader_data>      material_mapping;
    Span<materials::transparent_data> transparent_mapping;
    Span<PerInstanceData>             matrix_mapping;

    void stage_materials(size_t material_size, size_t transparent_size)
    {
        material_staging.assign(
            material_size / sizeof(materials::shader_data), {});
        transparent_staging.assign(
            transparent_size / sizeof(materials::transparent_data), {});
        material_mapping = Span<materials::shader_data>(material_staging);
        transparent_mapping =
            Span<materials::transparent_data>(transparent_staging);
    }

    void stage_matrices(size_t matrix_size)
    {
        matrix_staging.assign(matrix_size / sizeof(PerInstanceData), {});
        matrix_mapping = Span<PerInstanceData>(matrix_staging);
        caster_bounds.assign(matrix_staging.size(), Vecf4(0.f, 0.f, 0.f, -1.f));
    }

    /*! Per instance, the shadow caster's bounding sphere; radius < 0 = no
     * caster, 0 = size unknown */
    std::vector<Vecf4> caster_bounds;

    std::string name;

    // Flat world-space centers parallel to draws (across all buckets).
    // Only populated for transparent passes; used for depth sorting.
    std::vector<Vecf3> sort_centers;

    model_tracker_t insert_draw(
        draw_data_t const& draw,
        u8                 cls,
        bool               skinned = false,
        u64                parent  = 0,
        u32                bones   = 0)
    {
        open_bucket(cls, draw.instances.count, skinned, parent, bones);

        auto& bucket_ = draws.back();
        auto  it      = std::find_if(
            bucket_.begin(), bucket_.end(), [&draw](draw_data_t const& d) {
                return d.elements.offset == draw.elements.offset;
            });
        if(it != bucket_.end())
        {
            return model_tracker_t{
                .bucket   = static_cast<u16>(draws.size() - 1),
                .draw     = static_cast<u16>(it - bucket_.begin()),
                .instance = static_cast<u16>(it->instances.count++),
                .enabled  = true,
            };
        } else
        {
            bucket_.push_back(draw);
            return model_tracker_t{
                .bucket   = static_cast<u16>(draws.size() - 1),
                .draw     = static_cast<u16>(bucket_.size() - 1),
                .instance = 0,
                .enabled  = true,
            };
        }
    }

    // Transparent passes: one draw per item (no instancing), records
    // center.
    model_tracker_t insert_sortable(
        draw_data_t  draw,
        Vecf3 const& center,
        u8           cls,
        bool         skinned = false,
        u64          parent  = 0,
        u32          bones   = 0)
    {
        draw.instances.count = 1;
        open_bucket(cls, 1, skinned, parent, bones);
        auto& bucket_ = draws.back();
        bucket_.push_back(draw);
        sort_centers.push_back(center);
        sort_classes.push_back(cls);
        sort_skinned.push_back(skinned ? 1 : 0);
        sort_parents.push_back(parent);
        sort_bones.push_back(bones);
        return model_tracker_t{
            .bucket   = static_cast<u16>(draws.size() - 1),
            .draw     = static_cast<u16>(bucket_.size() - 1),
            .instance = 0,
            .enabled  = true,
        };
    }

    // Sort transparent draws back-to-front by distance from cam.
    // Call after update_materials (material slots unchanged by reorder).
    void sort_by_depth(Vecf3 const& cam, bool group_by_family)
    {
        if(sort_centers.empty())
            return;

        std::vector<std::tuple<
            Vecf3,
            draw_data_t,
            std::shared_ptr<gfx::texture_t>,
            u8,
            u8,
            u64,
            u32>>
            flat;
        flat.reserve(sort_centers.size());
        size_t ci = 0;
        for(size_t bi = 0; bi < draws.size(); bi++)
            for(size_t di = 0; di < draws[bi].size(); di++)
            {
                auto const& cubes = reflections_for(bi);
                u8  cls  = ci < sort_classes.size() ? sort_classes[ci] : 0;
                u8  skin = ci < sort_skinned.size() ? sort_skinned[ci] : 0;
                u64 par  = ci < sort_parents.size() ? sort_parents[ci] : 0;
                u32 bn   = ci < sort_bones.size() ? sort_bones[ci] : 0;
                flat.push_back(
                    {sort_centers[ci++],
                     draws[bi][di],
                     di < cubes.size() ? cubes[di] : nullptr,
                     cls,
                     skin,
                     par,
                     bn});
            }

        /* stable: parts at equal distance (e.g. all sky model parts,
         * which share one transform) keep their creation order. */
        std::stable_sort(
            flat.begin(), flat.end(), [&](auto const& a, auto const& b) {
                return glm::distance2(std::get<0>(a), cam) >
                       glm::distance2(std::get<0>(b), cam);
            });

        /* Where blending is commutative, gather the families together so the
         * pass costs a handful of buckets instead of one per family change --
         * sotr and chicago interleave in depth, which otherwise degenerates to
         * roughly a bucket per draw. Stable, so depth order still holds within
         * each family. */
        if(group_by_family)
            std::stable_sort(
                flat.begin(), flat.end(), [](auto const& a, auto const& b) {
                    /* Skinning splits buckets like a family does, and the
                     * two alternate freely without this. */
                    return std::tie(std::get<4>(a), std::get<3>(a)) <
                           std::tie(std::get<4>(b), std::get<3>(b));
                });

        draws.clear();
        draws.emplace_back();
        sort_centers.clear();
        sort_classes.clear();
        sort_skinned.clear();
        sort_parents.clear();
        sort_bones.clear();
        bucket_classes.assign(1, 0);
        bucket_skinned.assign(1, 0);
        bucket_bone_base.clear();
        open_bones = 0;
        open_owners.clear();
        reflection_textures.clear();
        for(auto& [c, d, cube, cls, skin, par, bn] : flat)
        {
            /* Break on family, skinning or a spent window. Sorted order is
             * kept exactly, so this cannot alter blending. */
            u32  cost       = bone_cost(skin != 0, par, bn);
            bool bones_full = skin && !draws.back().empty() &&
                              open_bones + cost > kBonesPerBucket;
            if(draws.back().size() >= bucket_instances || bones_full ||
               (!draws.back().empty() &&
                (split_family(bucket_classes.back()) != split_family(cls) ||
                 bucket_skinned.back() != skin)))
            {
                draws.emplace_back();
                bucket_classes.push_back(0);
                bucket_skinned.push_back(skin);
                open_bones = 0;
                open_owners.clear();
                cost = skin ? bn : 0;
            }
            bucket_classes.back() |= cls;
            bucket_skinned.back() = skin;
            if(cost)
            {
                open_owners.push_back({par, open_bones});
                open_bones += cost;
            }
            draws.back().push_back(d);
            sort_centers.push_back(c);
            sort_classes.push_back(cls);
            sort_skinned.push_back(skin);
            sort_parents.push_back(par);
            sort_bones.push_back(bn);
            if(cube)
                set_reflection(
                    static_cast<u16>(draws.size() - 1),
                    static_cast<u16>(draws.back().size() - 1),
                    cube);
        }
    }

    inline void clear()
    {
        draws.clear();
        draws.emplace_back();
        sort_centers.clear();
        sort_classes.clear();
        bucket_classes.assign(1, 0);
        bucket_skinned.assign(1, 0);
        sort_skinned.clear();
        sort_parents.clear();
        sort_bones.clear();
        open_bones = 0;
        open_owners.clear();
        bucket_bone_base.clear();
        reflection_textures.clear();
        material_classes = 0;
    }

    /* Record the cube for one draw, growing to match `draws`. */
    inline void set_reflection(
        u16 bucket, u16 draw, std::shared_ptr<gfx::texture_t> cube)
    {
        if(reflection_textures.size() <= bucket)
            reflection_textures.resize(bucket + 1);
        auto& b = reflection_textures[bucket];
        if(b.size() <= draw)
            b.resize(draw + 1);
        b[draw] = std::move(cube);
    }

    inline std::vector<std::shared_ptr<gfx::texture_t>> const& reflections_for(
        size_t bucket) const
    {
        static const std::vector<std::shared_ptr<gfx::texture_t>> none;
        return bucket < reflection_textures.size() ? reflection_textures[bucket]
                                                   : none;
    }

    inline materials::shader_data& material_of(size_t idx)
    {
        if(idx >= material_mapping.size())
            Throw(std::out_of_range("material index out of range"));
        return material_mapping[idx];
    }

    inline materials::transparent_data& transparent_of(size_t idx)
    {
        if(idx >= transparent_mapping.size())
            Throw(std::out_of_range("transparent index out of range"));
        return transparent_mapping[idx];
    }

    inline size_t required_storage() const
    {
        u32 total = 0;
        for(auto const& bucket : draws)
            for(auto const& draw : bucket)
                total += draw.instances.count;
        return total * sizeof(materials::shader_data);
    }

    inline size_t required_matrix_storage() const
    {
        return (required_storage() / sizeof(materials::shader_data)) *
               sizeof(PerInstanceData);
    }

    inline size_t required_transparent_storage() const
    {
        return (required_storage() / sizeof(materials::shader_data)) *
               sizeof(materials::transparent_data);
    }
};

/*!
 * Builds the per-frame draw lists and fills the material/matrix buffers
 */
template<typename V>
using DrawListBuilderManifest = compo::SubsystemManifest<
    type_list_t<
        DrawState,
        MeshTrackingData,
        AnimationPlayback,
        const BspReference,
        const SubModel,
        const Model,
        const ObjectSpawn,
        const Visibility,
        const PlayerCamera,
        const PlayerInfo,
        const HeldObject,
        const Attachment,
        const BipedStatus>,
    type_list_t<
        BitmapCache<V>,
        ModelCache<V>,
        ShaderCache<V>,
        RenderingParameters,
        LoadingStatus,
        const CinematicState,
        const BSPCache<V>>,
    empty_list_t>;

template<typename Version = blam::xbox_version_t>
struct DrawListBuilder
    : compo::RestrictedSubsystem<
          DrawListBuilder<Version>,
          DrawListBuilderManifest<Version>>
{
    using type  = DrawListBuilder<Version>;
    using Proxy = compo::proxy_of<DrawListBuilderManifest<Version>>;

    DrawListBuilder(
        gfx::api*             api,
        BlamResources&        resources,
        RenderingParameters&  render,
        ShaderCache<Version>& shader_cache,
        BitmapCache<Version>& bitm_cache)
        : m_api(api)
        , m_resources(resources)
        , m_render_params(render)
        , shader_cache(shader_cache)
        , bitm_cache(bitm_cache)
    {
        /* Ahead of MeshRenderer (3072): produces what it submits */
        this->priority = 3071;

        for(auto& buffered : m_bsp_sets)
            for(u32 vp = 0; vp < kMaxViewports; vp++)
            {
                u32 i = 0;
                for(auto& pass : buffered[vp])
                {
                    pass.command.program = resources.bsp_pipeline;
                    pass.programs        = {
                               .combined = resources.bsp_pipeline,
                               .base     = resources.bsp_pipeline_base,
                               .chicago  = resources.bsp_pipeline_chicago,
                               .sotr     = resources.bsp_pipeline_sotr,
                    };
                    pass.bucket_instances = bucket_limit(*api);
                    pass.name = fmt::format(
                        "BSP::{}::{}",
                        vp,
                        magic_enum::enum_name(static_cast<Passes>(i++)));
                }
            }
        for(auto& buffered : m_model_sets)
            for(u32 vp = 0; vp < kMaxViewports; vp++)
            {
                u32 i = 0;
                for(auto& pass : buffered[vp])
                {
                    pass.command.program = resources.model_pipeline;
                    pass.programs        = {
                               .combined = resources.model_pipeline,
                               .base     = resources.model_pipeline_base,
                               .chicago  = resources.model_pipeline_chicago,
                               .sotr     = resources.model_pipeline_sotr,
                               .camo     = resources.camo,
                               .soso     = resources.model_pipeline_soso,
                               .tess     = resources.model_pipeline_tess,
                    };
                    pass.bucket_instances = bucket_limit(*api);
                    pass.name = fmt::format(
                        "MOD::{}::{}",
                        vp,
                        magic_enum::enum_name(static_cast<Passes>(i++)));
                }
            }
    }

    void start_restricted(Proxy& p, compo::time_point const& time)
    {
        ProfContext _;

        m_submit = m_build;

        m_resources.model_matrix_store->next();
        m_resources.transparent_store->next();
        m_resources.material_store->next();
        m_resources.bone_matrix_buf->next();

        // Performance is terrible on Emscripten when updating every frame
        // We need a more efficient way to update the buffer in that case
        bool invalidated = true; //! compile_info::platform::is_emscripten;
        if(time - last_update <= std::chrono::seconds(10) && !invalidated)
            return;

        /* Clocks are moved on by AnimationController; posing happens per
         * viewport here */
        {
            u32 playbacks = 0;
            for(auto ent : p.template select<AnimationPlayback>())
            {
                ent.template get<AnimationPlayback>().bone_base = kBoneUnposed;
                playbacks++;
            }
            /* Last frame's figures. `denied` above zero means instances fell
             * back to their bind pose for want of window. */
            if(getenv("BLAM_ANIM_STATS"))
                cDebug(
                    "anim_stats: playbacks={} skinned={} blocks={} denied={} "
                    "buckets={} bones={} cap={}/bucket",
                    playbacks,
                    m_bone_work.size(),
                    m_posed_instances,
                    m_denied_instances,
                    m_bone_buckets,
                    m_bone_upload.size(),
                    kMaxBoneMatrices);
        }

        m_epoch++;

        /* Same filter and ordering as MeshRenderer::m_players, so viewport i
         * here is viewport i there. */
        m_views.clear();
        m_cutscene = cutscene_seat(p, p.template subsystem<CinematicState>().playing);
        auto const cutscene = m_cutscene;
        for(auto ent : p.template select<PlayerCamera, PlayerInfo>())
        {
            auto const& [cam, info] = ent.components();
            if(info.is_remote() || !cam.is_active() ||
               (cutscene && info.seat_idx != *cutscene))
                continue;
            if(m_views.size() >= kMaxViewports)
                break;
            m_views.push_back({
                .seat     = info.seat_idx,
                .position = cam.drawn_eye,
                .pixels   = glm::length(Vecf3(glm::row(cam.matrix, 1))) *
                          static_cast<f32>(m_resources.offscreen_size.y) * .5f,
            });
        }
        std::sort(
            m_views.begin(), m_views.end(), [](auto const& a, auto const& b) {
                return a.seat < b.seat;
            });
        if(m_views.empty())
            m_views.push_back({});
        /* Seat 0's reflection in a live mirror goes last */
        if(auto const& mirror = m_render_params.mirror;
           mirror && m_views.size() == 1)
            m_views.push_back(
                {.seat = 0, .position = mirror->eye, .mirror = true});

        last_update = time;
        m_wind_phase = static_cast<u32>(
            std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count() % 64'000'000 *
            65536 / 64'000'000);

        /* One viewport at a time: the per-entity instance offsets in DrawState
         * and MeshTrackingData are scratch, reused by each pass over the
         * world, so a viewport must be built and have its materials populated
         * before the next overwrites them. */
        m_materials_ptr   = 0;
        m_transparent_ptr = 0;
        m_matrix_ptr      = 0;

        for(u32 vp = 0; vp < m_views.size(); vp++)
        {
            m_vp     = vp;
            m_seat   = m_views[vp].seat;
            m_mirror = m_views[vp].mirror;

            generate_draws(p);
            update_materials(p, time);

            for(i32 pi = Pass_LastOpaque + 1; pi < Pass_Count; ++pi)
            {
                if(!pass_is_sorted(static_cast<Passes>(pi)))
                    continue;
                bool grouped =
                    pass_is_order_independent(static_cast<Passes>(pi));
                model_build()[static_cast<Passes>(pi)].sort_by_depth(
                    m_views[vp].position, grouped);
                bsp_build()[static_cast<Passes>(pi)].sort_by_depth(
                    m_views[vp].position, grouped);
            }

            /* Buckets are final only now; the sort rebuilt the transparent
             * ones. */
            allocate_bones(p);
        }
        m_vp     = 0;
        m_seat   = 0;
        m_mirror = false;
    }

    compo::time_point last_update{};

    size_t align_for_gpu_padding(size_t size) const
    {
        u32 padding = m_api->limits().buffers.ubo_alignment;
        /* Zero without UBOs (ES 2) */
        if(padding == 0 || (size % padding) == 0)
            return size;
        u32 mask           = padding - 1;
        u32 unaligned_size = size & mask;
        u32 added_padding  = padding - unaligned_size;
        return size + added_padding;
    }

    gfx::api*             m_api;
    BlamResources&        m_resources;
    RenderingParameters&  m_render_params;
    ShaderCache<Version>& shader_cache;
    BitmapCache<Version>& bitm_cache;

    /* Two sets: one being built for the next frame, one the renderer is
     * submitting from. The GPU storage behind the spans already rotates
     * (revolving_buffer_t, per_frame_bufs=3), so each set naturally lands on
     * a different buffer. */
    /* Splitscreen submits a different set per viewport: a player must not
     * pay for what only the other one can see. */
    static constexpr u32 kMaxViewports = 4;

    /* Instances past the budget fall back to their bind pose rather than read
     * a bone slot that belongs to someone else. */
    static constexpr u32 kMaxBoneMatrices = kBonesPerBucket;

    /* Negative means "no skinning" to the shader. The two values separate
     * "not looked at yet" from "asked and got nothing", so a parent's
     * submodels settle it once between them. */
    static constexpr i32 kBoneUnposed = -1;
    /* light_layer of a seat's own body: its shadows draw it, nothing else */
    static constexpr i32 kLightShadowOnly = 0x40000000;

    /* A seat's own body and held weapon: hidden from its first-person
     * view, but drawn into its shadows from the opaque passes */
    bool shadow_only(Visibility const& vis, bool third_person, Passes pass) const
    {
        return vis.skip_render_for == m_seat && !third_person &&
               vis.visible_for(m_seat, false, true) && pass >= Pass_Opaque &&
               pass <= Pass_LastOpaque;
    }
    static constexpr i32 kBoneDenied  = -2;
    using pass_set_t                  = std::array<Pass, Pass_Count>;

    std::array<std::array<pass_set_t, kMaxViewports>, 2> m_bsp_sets;
    std::array<std::array<pass_set_t, kMaxViewports>, 2> m_model_sets;
    u32                                                  m_build{0};
    u32                                                  m_submit{1};

    struct view_t
    {
        u32   seat{0};
        Vecf3 position{};
        f32   pixels{0.f}; /* a world unit covers at depth 1 */
        bool  mirror{
            false}; /* Its seat's reflection, see RenderingParameters::mirror */
    };

    /* Active local viewports, sorted by seat -- MeshRenderer sorts its own
     * copy the same way, so index i means the same viewport in both. */
    std::vector<view_t> m_views;
    u32                 m_wind_phase{0}; /* of 65536, a turn every 64 s */
    std::optional<u32>  m_cutscene;
    u32                 m_vp{0};         /* viewport currently being built */
    u32                 m_seat{0};       /* its seat, for visibility queries */
    bool                m_mirror{false}; /* it is its seat's reflection */

    /* Store cursors for the frame, shared by every viewport. */
    size_t m_materials_ptr{0};
    size_t m_transparent_ptr{0};
    size_t m_matrix_ptr{0};

    u32 view_count() const
    {
        return static_cast<u32>(m_views.size());
    }

    /* The viewport holding seat 0's reflection, if one was built */
    std::optional<u32> mirror_view() const
    {
        if(m_views.empty() || !m_views.back().mirror)
            return std::nullopt;
        return static_cast<u32>(m_views.size() - 1);
    }

    /* The seat drawn alone this frame for a cutscene, if any */
    std::optional<u32> cutscene() const
    {
        return m_cutscene;
    }

    /* The set the builder writes; the renderer must never see it. */
    pass_set_t& bsp_build()
    {
        return m_bsp_sets[m_build][m_vp];
    }

    pass_set_t& model_build()
    {
        return m_model_sets[m_build][m_vp];
    }

    /* The completed set from the previous frame, for the renderer. */
    pass_set_t const& bsp_submit(u32 vp = 0) const
    {
        return m_bsp_sets[m_submit][std::min(vp, kMaxViewports - 1)];
    }

    pass_set_t const& model_submit(u32 vp = 0) const
    {
        return m_model_sets[m_submit][std::min(vp, kMaxViewports - 1)];
    }

    u32 m_epoch{0};

    /*! Whether a tracker's indices address the set currently being built */
    bool followable(model_tracker_t const& id) const
    {
        return id.enabled && id.epoch == m_epoch;
    }

    /*! Bone matrices for the frame, uploaded by the renderer */
    std::vector<Matf4> m_bone_upload;
    u32                m_posed_instances{0};

    /* One entry per animated instance in a draw list, grouped by bucket
     * before the windows are laid out. Members, so a frame allocates
     * nothing once they have grown. */
    struct bone_work_t
    {
        u16              pass;
        u16              bucket;
        u64              parent;
        generation_idx_t model;
        u32              instance;
        u32              bones;
    };

    std::vector<bone_work_t>         m_bone_work;
    std::vector<std::pair<u64, u32>> m_bone_owners;
    u32                              m_denied_instances{0};
    u32                              m_bone_buckets{0};

    std::vector<Matf4> const& bone_upload() const
    {
        return m_bone_upload;
    }

    void generate_static_draws(
        Proxy& p, size_t& materials_ptr, size_t& transparent_ptr)
    {
        ProfContext           _;
        std::map<Passes, i32> instance_offsets;
        for(Pass& pass : bsp_build())
            pass.clear();

        const bool per_draw_cubes = !m_api->feature_info().texture.cube_array;

        for(auto ent : p.template select<BspReference, DrawState, Visibility>())
        {
            auto&& [bsp, bsp_draw, vis] = ent.components();

            if(!vis.visible_for(m_seat, m_mirror))
                continue;

            Pass& wf              = bsp_build()[bsp_draw.current_pass];
            i32&  instance_offset = instance_offsets[bsp_draw.current_pass];
            wf.command.vertices   = m_resources.bsp_attr;
            wf.command.call       = {
                      .indexed   = true,
                      .instanced = true,
                      .mode      = gfx::drawing::primitive::triangle,
            };
            bsp_draw.draw.data.front().instances.offset = instance_offset;
            instance_offset += bsp_draw.draw.data.front().instances.count;
            auto sh_it   = shader_cache.find(bsp.shader);
            u8   mat_cls = sh_it != shader_cache.end()
                               ? wf.material_class(sh_it->second.tag_class)
                               : MatClass_Base;
            wf.material_classes |= mat_cls;
            model_tracker_t slot{};
            if(pass_is_sorted(bsp_draw.current_pass))
                slot = wf.insert_sortable(
                    bsp_draw.draw.data.front(), bsp.sort_center, mat_cls);
            else
            {
                /* Opaque BSP keeps one instanced bucket per shader family,
                 * as each family is its own program */
                wf.bucket_classes.resize(wf.draws.size(), 0);
                u8 const family = wf.split_family(mat_cls);
                size_t   bucket = 0;
                while(bucket < wf.draws.size() && !wf.draws[bucket].empty() &&
                      wf.split_family(wf.bucket_classes[bucket]) != family)
                    bucket++;
                if(bucket == wf.draws.size())
                {
                    wf.draws.emplace_back();
                    wf.bucket_classes.push_back(0);
                }
                wf.bucket_classes[bucket] |= mat_cls;
                wf.draws[bucket].push_back(bsp_draw.draw.data.front());
                slot.bucket = static_cast<u16>(bucket);
                slot.draw   = static_cast<u16>(wf.draws[bucket].size() - 1);
            }
            if(per_draw_cubes)
                record_reflection_cube(wf, bsp.shader, slot.bucket, slot.draw);
        }

        if(!m_api->feature_info().program.buffer_binding)
            return;

        /* Allocate the material instances from the material pool */
        for(Pass& pass : bsp_build())
        {
            auto transparent_size =
                align_for_gpu_padding(pass.required_transparent_storage());
            auto material_size = align_for_gpu_padding(pass.required_storage());
            pass.material_buffer =
                m_resources.material_store->slice(materials_ptr, material_size);
            pass.transparent_buffer = m_resources.transparent_store->slice(
                transparent_ptr, transparent_size);
            pass.stage_materials(material_size, transparent_size);
            materials_ptr += material_size;
            transparent_ptr += transparent_size;
        }

        auto const& bsp_cache = p.template subsystem<BSPCache<Version>>();
        for(auto ent : p.template select<BspReference, DrawState, Visibility>())
        {
            auto&& [bsp, bsp_draw, vis] = ent.components();

            if(!vis.visible_for(m_seat, m_mirror))
                continue;
            /* Clusters without a sky are indoors, out of the sun */
            bool interior = false;
            if(auto it = bsp_cache.find(bsp.bsp); it != bsp_cache.m_cache.end())
            {
                auto const& clusters = it->second.clusters;
                if(bsp.cluster_idx < clusters.size() && clusters[bsp.cluster_idx].cluster)
                    interior = clusters[bsp.cluster_idx].cluster->sky < 0;
            }
            populate_bsp_material(
                bsp,
                bsp_draw.current_pass,
                bsp_draw.draw.data.front().instances.offset,
                interior);
        }
    }

    /* PerInstanceData::wind: tops bend a fortieth of the plant's height, leaves flutter */
    u32 sway(f32 height, SubModel const& part)
    {
        auto const it      = shader_cache.find(part.shader);
        bool const leaves  = it != shader_cache.end() && it->second.two_sided();
        f32 const  bend    = .025f / height * m_render_params.wind / .05f;
        f32 const  flutter = leaves ? std::min(height * .006f, .03f) * m_render_params.wind / .05f : 0.f;
        auto const byte    = [](f32 v) { return static_cast<u32>(std::clamp(v, 0.f, 1.f) * 255.f + .5f); };
        return m_wind_phase | (std::max(byte(bend), 1u) << 16) | (byte(flutter) << 24);
    }

    /* Opaque parts large enough on screen to be worth cutting finer */
    bool tessellated(SubModel const& part, Model const& model, Passes pass) const
    {
        if(!m_render_params.tessellation || !m_resources.model_pipeline_tess || part.texture_width <= 0.f)
            return false;
        if(pass == Pass_FP_Opaque)
            return true;
        if(pass > Pass_LastOpaque)
            return false;
        auto const& view = m_views[m_vp];
        f32 const   away = std::max(glm::distance(view.position, model.position), .1f);
        return 2.f * model.render_radius * view.pixels / away >= m_render_params.tessellation_size;
    }

    void generate_draws(Proxy& p)
    {
        ProfContext _;

        RenderingParameters* rendering_params;
        p.subsystem(rendering_params);

        ModelCache<Version>* model_cache;
        p.subsystem(model_cache);

        /* Frame-scoped, not call-scoped: every viewport carves its own
         * slices out of the same stores, so restarting at zero would have
         * each one overwrite the last. */
        size_t& materials_ptr   = m_materials_ptr;
        size_t& transparent_ptr = m_transparent_ptr;
        generate_static_draws(p, materials_ptr, transparent_ptr);

        for(Pass& pass : model_build())
            pass.clear();
        m_light_frame++;

        /* Skinned and unskinned go in on separate sweeps: they interleave in
         * entity order, and since the two never share a bucket, inserting
         * them as they come would break one at every alternation. So do
         * two-sided ones (leaves), on two more where there are any.
         *
         * Model lives on the parent entity — resolve it through
         * SubModel::parent, it is never on the submodel entity itself */
        bool any_two_sided = false;
        for(int sweep = 0; sweep < (any_two_sided ? 4 : 2); sweep++)
            for(auto ent :
                p.template select<SubModel, DrawState, MeshTrackingData>())
            {
                auto&& [model, model_draw, track] = ent.components();
                auto const* mod_ptr = p.template get<Model>(model.parent);
                if(!mod_ptr)
                    continue;
                auto         parent = p.template ref<Proxy>(model.parent);
                Model const& mod    = *mod_ptr;

                Visibility const& vis = parent.template get<Visibility>();
                u8 const lod = mod.lod_resolve(vis.lod_for(m_seat, m_mirror));
                /* A rider's chase camera sees its own biped, and its weapon */
                auto const* held  = p.template get<HeldObject>(model.parent);
                auto const* rider = p.template get<PlayerInfo>(
                    held ? held->holder : model.parent);
                /* ... as do the dead, watching their body from behind */
                u64 const  holder = held ? held->holder : model.parent;
                bool const third_person =
                    rider && (watches_from_behind(*rider) || watched_dead(p, holder));
                /* A seat's own legs, where they can be cut out of its body */
                bool const self   = !held && own_body(p, model.parent);
                /* A cutscene seen through a unit's eyes leaves out its head */
                bool const eyes   = holder == p.template subsystem<CinematicState>().first_person;
                bool const hidden = !vis.visible_for(m_seat, m_mirror, third_person || self);
                /* First-person arms and weapon go with the view */
                auto const* attached = p.template get<Attachment>(model.parent);
                if((attached && dead(p, attached->parent)) ||
                   (held && !held->shown) || eyes ||
                   (hidden && !shadow_only(vis, third_person, model_draw.current_pass)) ||
                   !((model.lod_mask >> lod) & 1) || !model.shown(*mod_ptr) ||
                   (!rendering_params->render_scenery &&
                    (ent.tags() & ObjectSkybox) == 0))
                {
                    if(sweep == 0)
                        track.model_id = {};
                    continue;
                }

                auto const sh_it     = shader_cache.find(model.shader);
                bool const two_sided = !pass_is_sorted(model_draw.current_pass) &&
                                       sh_it != shader_cache.end() && sh_it->second.two_sided();
                any_two_sided = any_two_sided || two_sided;
                {
                    /* Transparent goes in once, in entity order: its depth
                     * sort is stable, so insertion order settles draws at
                     * equal distance and resweeping would reorder them. */
                    auto const* a =
                        p.template get<AnimationPlayback>(model.parent);
                    bool const is_skinned =
                        a && a->animating() &&
                        model_cache->bone_count(mod.model) > 0;
                    if(pass_is_sorted(model_draw.current_pass))
                    {
                        if(sweep != 0)
                            continue;
                    } else if((is_skinned ? 1 : 0) + (two_sided ? 2 : 0) != sweep)
                        continue;
                }

                Pass& wf            = model_build()[model_draw.current_pass];
                wf.command.vertices = m_resources.model_attr;
                wf.command.call     = {
                        .indexed   = true,
                        .instanced = true,
                        .mode      = gfx::drawing::primitive::triangle,
                };
                u8 mat_cls = pass_is_postprocess(model_draw.current_pass)
                                   ? MatClass_Camo
                               : sh_it != shader_cache.end()
                                   ? wf.material_class(sh_it->second.tag_class)
                                   : MatClass_Base;
                if(two_sided)
                    mat_cls |= MatClass_TwoSided;
                else if(mat_cls == MatClass_Soso && tessellated(model, mod, model_draw.current_pass))
                    mat_cls |= MatClass_Tessellated;
                wf.material_classes |= mat_cls;

                /* Own buckets for skinned draws, so the window only ever
                 * splits batches that carry bones. */
                auto const* anim =
                    p.template get<AnimationPlayback>(model.parent);
                u32 const  bones   = anim && anim->animating()
                                         ? model_cache->bone_count(mod.model)
                                         : 0;
                bool const skinned = bones > 0;

                auto draw = model_draw.draw.data.front();
                if(m_render_params.lush_plants)
                    draw.elements.count += model.lush_count;

                if(pass_is_sorted(model_draw.current_pass))
                {
                    Vecf3 center   = Vecf3(mod.transform[3]);
                    track.model_id = wf.insert_sortable(
                        draw,
                        center,
                        mat_cls,
                        skinned,
                        model.parent,
                        bones);
                } else
                    track.model_id = wf.insert_draw(
                        draw,
                        mat_cls,
                        skinned,
                        model.parent,
                        bones);
                track.model_id.epoch = m_epoch;
            }

        for(Pass& pass : model_build())
        {
            i32 instance_offset = 0;
            for(auto& bucket : pass.draws)
                for(draw_data_t& draw : bucket)
                {
                    draw.instances.offset = instance_offset;
                    instance_offset += draw.instances.count;
                }
        }

        if(!m_api->feature_info().program.buffer_binding)
            return;

        size_t& matrix_ptr = m_matrix_ptr;
        for(Pass& pass : model_build())
        {
            auto material_size = align_for_gpu_padding(pass.required_storage());
            auto matrix_size =
                align_for_gpu_padding(pass.required_matrix_storage());
            auto transparent_size =
                align_for_gpu_padding(pass.required_transparent_storage());
            pass.material_buffer =
                m_resources.material_store->slice(materials_ptr, material_size);
            pass.matrix_buffer =
                m_resources.model_matrix_store->slice(matrix_ptr, matrix_size);
            pass.transparent_buffer = m_resources.transparent_store->slice(
                transparent_ptr, transparent_size);
            pass.stage_materials(material_size, transparent_size);
            pass.stage_matrices(matrix_size);
            matrix_ptr += matrix_size;
            materials_ptr += material_size;
            transparent_ptr += transparent_size;
        }

        for(auto ent :
            p.template select<SubModel, DrawState, MeshTrackingData>())
        {
            if(!rendering_params->render_scenery &&
               (ent.tags() & ObjectSkybox) == 0)
                continue;
            auto [smodel, sm_draw, track] = ent.components();

            if(!followable(track.model_id))
                continue;

            auto const* model_ptr = p.template get<Model>(smodel.parent);
            if(!model_ptr)
                continue;
            auto         parent = p.template ref<Proxy>(smodel.parent);
            Model const& model  = *model_ptr;

            Pass& pass = model_build()[sm_draw.current_pass];
            if(track.model_id.bucket >= pass.draws.size())
                continue;
            draw_data_t const& draw =
                pass.draws[track.model_id.bucket].at(track.model_id.draw);
            auto instance_id = draw.instances.offset + track.model_id.instance;

            record_reflection_cube(
                pass,
                smodel.shader,
                track.model_id.bucket,
                track.model_id.draw);

            ModelItem<Version>& cache_item =
                model_cache->find(model.model)->second;

            /* allocate_bones fills these once buckets are final. An instance
             * that never animates keeps this and skips skinning. */
            auto&      pid  = pass.matrix_mapping[instance_id];
            bool const self = own_body(p, smodel.parent);
            /* What the body holds moves back with it, into the shadows too */
            auto const* held_by = p.template get<HeldObject>(smodel.parent);
            u64 const   body    = held_by ? held_by->holder : smodel.parent;
            pid.transform = own_body(p, body) ? setback(p, body, model) : model.transform;
            /* Scenery casts too: its baked shadows only fall on the BSP, not
             * on what moves past it */
            f32 const scale = std::max(
                {glm::length(Vecf3(model.transform[0])),
                 glm::length(Vecf3(model.transform[1])),
                 glm::length(Vecf3(model.transform[2]))});
            pass.caster_bounds[instance_id] = Vecf4(
                Vecf3(model.transform[3]), model.render_radius * scale);
            pid.bone_base     = kBoneUnposed;
            pid.inflate       = inflation(smodel, model);
            pid.change_colors = model.change_colors;
            auto const& light = object_light(p, smodel.parent, model);
            pid.light_layer   = light.layer;
            {
                auto const* held  = p.template get<HeldObject>(smodel.parent);
                u64 const   owner = held ? held->holder : smodel.parent;
                auto const* rider = p.template get<PlayerInfo>(owner);
                /* The dead watch their own body from behind */
                bool const third_person =
                    rider && (watches_from_behind(*rider) || watched_dead(p, owner));
                if(!self &&
                   !parent.template get<Visibility>().visible_for(m_seat, m_mirror, third_person))
                    pid.light_layer = kLightShadowOnly;
            }
            if(auto shader = shader_cache.find(smodel.shader);
               shader != shader_cache.end() && shader->second.tag_class == blam::tag_class_t::soso)
                pid.relief = Vecf4(
                    /* Below 1, to keep the layer whole */
                    static_cast<f32>(shader->second.soso.relief) + shader->second.soso.rounding * .499f,
                    smodel.texture_width * TexturePack::relief_max,
                    cache_item.header->uvscale);
            if(smodel.lush_count > 0 && m_render_params.lush_plants)
                pid.relief.x = -2.f;
            pid.wind          = m_render_params.wind > 0.f && cache_item.plant_height > 0.f
                                    ? sway(cache_item.plant_height, smodel) : 0;
            pid.light_uv      = light.uv;
            pid.light_dir     = light.dir;
            u64 const cut     = self ? legs_cut(cache_item) : 0;
            pid.cut_bones[0]  = static_cast<u32>(cut);
            pid.cut_bones[1]  = static_cast<u32>(cut >> 32);
            auto context = model_context(model);
            if(context && shader_cache.numeric(smodel.shader))
                context->numeric_place = numeric_place(p, smodel, model);
            populate_mod2_material(
                smodel,
                sm_draw.current_pass,
                cache_item,
                context,
                instance_id,
                parent.template get<Visibility>().interior);
        }
        std::erase_if(m_object_light, [this](auto const& entry) {
            return entry.second.frame != m_light_frame;
        });
    }

    /* Reserves and fills one bone window per bucket, once the layout is
     * final -- sort_by_depth rebuilds it for the transparent passes.
     *
     * bone_base is bucket-relative, so a bucket only has to fit
     * kMaxBoneMatrices rather than the frame. Parents sharing a bucket share
     * a block; one whose submodels straddle a family split pays per bucket. */
    struct object_light_t
    {
        Vecf3 at{};
        i16   section{-1};
        u32   generation{0};
        u64   frame{0};
        i32   layer{-1};
        u32   uv{0};
        u32   dir{0};
    };

    std::unordered_map<u64, object_light_t> m_object_light;
    u64                                     m_light_frame{0};

    static constexpr f32 light_resample_distance = .25f; /* wu */

    /* Objects take their light from the lightmap below them, as Halo does,
     * looked up again once they move */
    object_light_t const& object_light(Proxy& p, u64 entity, Model const& model)
    {
        auto const& bsp_cache  = p.template subsystem<BSPCache<Version>>();
        auto&       bitm_cache = p.template subsystem<BitmapCache<Version>>();

        Vecf3 at = model.position;
        if(model.origin_object)
            if(auto obj = model.origin_object->template data<blam::scn::object>(
                   bitm_cache.magic);
               obj.has_value())
                at += model.rotation * obj.value()[0].bound_offset;

        u32 const generation =
            bitm_cache.generation ^ (bsp_cache.generation << 16);
        auto& light = m_object_light[entity];
        light.frame = m_light_frame;
        if(light.section == bsp_cache.active_section &&
           light.generation == generation &&
           glm::distance(light.at, at) < light_resample_distance)
            return light;
        light = {
            .at         = at,
            .section    = bsp_cache.active_section,
            .generation = generation,
            .frame      = m_light_frame,
        };

        BSPItem const* bsp = nullptr;
        for(auto const& [id, item] : bsp_cache.m_cache)
            if(item.valid() && item.section_idx == bsp_cache.active_section)
                bsp = &item;
        /* From the origin first: the bound's centre can sit over a surface
         * hidden inside a wall, as a door's does */
        auto sample = bsp ? bsp->light_below(model.position) : std::nullopt;
        if(!sample && bsp && at != model.position)
            sample = bsp->light_below(at);

        struct
        {
            Vecf2 atlas_offset, atlas_scale;
            u32   layer;
        } atlas{};

        if(!sample || !bitm_cache.assign_atlas_data(atlas, sample->light_bitm))
            return light;
        Vecf2 const uv = glm::clamp(
            atlas.atlas_offset + atlas.atlas_scale * sample->uv, 0.f, 1.f);
        f32 const   strength = glm::length(sample->direction);
        Vecf3 const dir =
            strength > 1e-4f ? sample->direction / strength : Vecf3{0, 0, 1};
        auto const snorm8 = [](f32 v) {
            return static_cast<u32>(glm::clamp((v + 1.f) * 127.5f, 0.f, 255.f));
        };
        light.layer = static_cast<i32>(atlas.layer);
        light.uv    = static_cast<u32>(uv.x * 65535.f) |
                   (static_cast<u32>(uv.y * 65535.f) << 16);
        light.dir =
            snorm8(dir.x) | (snorm8(dir.y) << 8) | (snorm8(dir.z) << 16) |
            (static_cast<u32>(glm::clamp(strength, 0.f, 1.f) * 255.f) << 24);
        return light;
    }

    static bool dead(Proxy& p, u64 entity)
    {
        auto const* status = p.template get<BipedStatus>(entity);
        return status && status->dead;
    }

    static bool watched_dead(Proxy& p, u64 entity)
    {
        return dead(p, entity) && clear_of_body(p, entity);
    }

    /* A player's own body in its own view, shown from the legs down where
     * clip distances can cut it; elsewhere it stays hidden */
    bool own_body(Proxy& p, u64 entity) const
    {
        /* Asked of every submodel, few of them players' */
        auto const* info = p.template get<PlayerInfo>(entity);
        if(!info || dead(p, entity))
            return false;
        if(!m_api->feature_info().draw.clip_distance ||
           !p.template subsystem<RenderingParameters>().first_person_legs)
            return false;
        auto const* cam  = p.template get<PlayerCamera>(entity);
        /* Only a body walking about has feet to look at; forge flies */
        return !m_mirror && cam && !info->is_remote() &&
               info->seat_idx == m_seat && info->mode.physics &&
               !cam->cinematic &&
               (info->riding.vehicle == 0 || !info->riding.chase);
    }

    /* The eye sits where the head would, so the legs show set back from
     * under it */
    static Matf4 setback(Proxy& p, u64 entity, Model const& model)
    {
        auto const* cam = p.template get<PlayerCamera>(entity);
        if(!cam)
            return model.transform;
        Vecf3 ahead = glm::transpose(Matf3(cam->rotation)) * Vecf3{0.f, 0.f, -1.f};
        ahead.z     = 0.f;
        if(glm::dot(ahead, ahead) < 1e-6f)
            return model.transform;
        return glm::translate(Matf4(1), -glm::normalize(ahead) * own_body_setback) *
               model.transform;
    }

    static constexpr f32 own_body_setback = .15f; /* wu */

    /* Everything but the pelvis and legs, which are the bone chains that run
     * from below the hips down to the feet in the bind pose; hands hang low
     * too, but reach no feet. Bones past 64 are kept. */
    u64 legs_cut(ModelItem<Version> const& item)
    {
        if(auto it = m_legs_cut.find(item.header); it != m_legs_cut.end())
            return it->second;
        u64& cut = m_legs_cut[item.header];
        cut      = 0;
        if(!item.header || item.inv_bind.empty())
            return cut;
        auto bones = item.header->bones.data(bitm_cache.magic);
        if(!bones.has_value() || bones.value().size() < item.inv_bind.size())
            return cut;
        u32 const        n = static_cast<u32>(item.inv_bind.size());
        std::vector<f32> highest(n), lowest(n);
        f32              low = std::numeric_limits<f32>::max(), high = -low;
        for(u32 i = 0; i < n; i++)
        {
            highest[i] = lowest[i] = glm::inverse(item.inv_bind[i])[3].z;
            low                    = std::min(low, highest[i]);
            high                   = std::max(high, highest[i]);
        }
        /* Children come after their parents */
        for(u32 i = n; i-- > 0;)
        {
            auto const parent = static_cast<u32>(bones.value()[i].parent);
            if(parent >= i)
                continue;
            highest[parent] = std::max(highest[parent], highest[i]);
            lowest[parent]  = std::min(lowest[parent], lowest[i]);
        }
        f32 const hips = low + (high - low) * legs_height;
        f32 const feet = low + (high - low) * feet_height;
        for(u32 i = 0; i < n && i < 64; i++)
            if(highest[i] >= hips || lowest[i] > feet)
                cut |= u64(1) << i;
        /* And the pelvis the legs hang from; the spine above stays cut */
        u64 const legs = ~cut;
        for(u32 i = 0; i < n && i < 64; i++)
        {
            auto const parent = static_cast<u32>(bones.value()[i].parent);
            if(((legs >> i) & 1) && parent < 64 && parent < n)
                cut &= ~(u64(1) << parent);
        }
        return cut;
    }

    /* Of the skeleton, feet up */
    static constexpr f32 legs_height = .6f;
    static constexpr f32 feet_height = .15f;
    std::map<void const*, u64> m_legs_cut;

    void allocate_bones(Proxy& p)
    {
        ModelCache<Version>* model_cache;
        p.subsystem(model_cache);

        RenderingParameters* rendering_params;
        p.subsystem(rendering_params);

        if(m_vp == 0)
        {
            m_bone_upload.clear();
            m_posed_instances  = 0;
            m_denied_instances = 0;
            m_bone_buckets     = 0;
        }

        /* Collected first, grouped by bucket after: entity order has nothing
         * to do with bucket order, and a window must be contiguous. */
        m_bone_work.clear();
        for(auto ent :
            p.template select<SubModel, DrawState, MeshTrackingData>())
        {
            if(!rendering_params->render_scenery &&
               (ent.tags() & ObjectSkybox) == 0)
                continue;
            auto [smodel, sm_draw, track] = ent.components();

            if(!followable(track.model_id))
                continue;

            auto* anim = p.template get<AnimationPlayback>(smodel.parent);
            if(!anim || !anim->animating())
                continue;

            /* Trackers still address the layout only for opaque passes;
             * sort_by_depth rebuilt the transparent ones after these indices
             * were handed out. Those come from the sorted arrays below. */
            if(pass_is_sorted(sm_draw.current_pass))
                continue;

            Pass& pass = model_build()[sm_draw.current_pass];
            if(track.model_id.bucket >= pass.draws.size())
                continue;
            auto const& bucket = pass.draws[track.model_id.bucket];
            if(track.model_id.draw >= bucket.size())
                continue;

            auto const* parent_model = p.template get<Model>(smodel.parent);
            if(!parent_model)
                continue;
            u32 bones = model_cache->bone_count(parent_model->model);
            if(bones == 0)
                continue;

            m_bone_work.push_back({
                .pass     = static_cast<u16>(sm_draw.current_pass),
                .bucket   = track.model_id.bucket,
                .parent   = smodel.parent,
                .model    = parent_model->model,
                .instance = static_cast<u32>(
                    bucket.at(track.model_id.draw).instances.offset +
                    track.model_id.instance),
                .bones = bones,
            });
        }

        /* Transparent passes, read off the layout the sort left behind:
         * sort_parents and sort_bones were rebuilt alongside `draws`, and a
         * sortable draw always holds exactly one instance. */
        for(i32 pi = Pass_LastOpaque + 1; pi < Pass_Count; ++pi)
        {
            if(!pass_is_sorted(static_cast<Passes>(pi)))
                continue;
            Pass&  pass = model_build()[static_cast<Passes>(pi)];
            size_t ci   = 0;
            for(size_t bi = 0; bi < pass.draws.size(); bi++)
                for(size_t di = 0; di < pass.draws[bi].size(); di++, ci++)
                {
                    if(ci >= pass.sort_bones.size() || pass.sort_bones[ci] == 0)
                        continue;
                    u64 const parent = pass.sort_parents[ci];
                    auto*     anim = p.template get<AnimationPlayback>(parent);
                    auto*     mod  = p.template get<Model>(parent);
                    if(!anim || !anim->animating() || !mod)
                        continue;
                    m_bone_work.push_back({
                        .pass     = static_cast<u16>(pi),
                        .bucket   = static_cast<u16>(bi),
                        .parent   = parent,
                        .model    = mod->model,
                        .instance = static_cast<u32>(
                            pass.draws[bi][di].instances.offset),
                        .bones = pass.sort_bones[ci],
                    });
                }
        }

        std::stable_sort(
            m_bone_work.begin(),
            m_bone_work.end(),
            [](bone_work_t const& a, bone_work_t const& b) {
                return std::tie(a.pass, a.bucket) < std::tie(b.pass, b.bucket);
            });

        size_t i = 0;
        while(i < m_bone_work.size())
        {
            u16 const pass_idx   = m_bone_work[i].pass;
            u16 const bucket_idx = m_bone_work[i].bucket;
            Pass&     pass       = model_build()[pass_idx];

            /* Bound at this offset, so it must satisfy
             * UNIFORM_BUFFER_OFFSET_ALIGNMENT: a misaligned bind is rejected
             * and leaves the previous bucket's bones in place. */
            {
                size_t bytes   = m_bone_upload.size() * sizeof(Matf4);
                size_t aligned = align_for_gpu_padding(bytes);
                m_bone_upload.resize(
                    (aligned + sizeof(Matf4) - 1) / sizeof(Matf4));
            }

            size_t const window = m_bone_upload.size();

            /* Windows bind at full width, so the buffer must hold a whole
             * one past this offset. */
            if((window + kMaxBoneMatrices) * sizeof(Matf4) >
               m_resources.bone_matrix_buf->size())
            {
                for(;
                    i < m_bone_work.size() && m_bone_work[i].pass == pass_idx &&
                    m_bone_work[i].bucket == bucket_idx;
                    i++)
                {
                    m_denied_instances++;
                    pass.matrix_mapping[m_bone_work[i].instance].bone_base =
                        kBoneDenied;
                }
                continue;
            }

            m_bone_buckets++;
            pass.bucket_bone_base.resize(pass.draws.size(), 0);
            pass.bucket_bone_base[bucket_idx] = static_cast<u32>(window);

            /* Who already holds a block here. Bounded by the cap over the
             * smallest skeleton, so a linear scan beats a map. */
            m_bone_owners.clear();
            u32 used = 0;

            for(; i < m_bone_work.size() && m_bone_work[i].pass == pass_idx &&
                  m_bone_work[i].bucket == bucket_idx;
                i++)
            {
                auto const& work = m_bone_work[i];

                auto owner = std::find_if(
                    m_bone_owners.begin(),
                    m_bone_owners.end(),
                    [&work](auto const& o) { return o.first == work.parent; });

                i32 local;
                if(owner != m_bone_owners.end())
                    local = static_cast<i32>(owner->second);
                else if(used + work.bones <= kMaxBoneMatrices)
                {
                    local = static_cast<i32>(used);
                    m_bone_upload.resize(window + used + work.bones);
                    auto const& playback =
                        *p.template get<AnimationPlayback>(work.parent);
                    model_cache->evaluate_pose(
                        work.model,
                        playback,
                        Span<Matf4>(
                            m_bone_upload.data() + window + used, work.bones),
                        playback.lookahead);
                    m_bone_owners.push_back({work.parent, used});
                    used += work.bones;
                    m_posed_instances++;
                } else
                {
                    m_denied_instances++;
                    local = kBoneDenied;
                }

                pass.matrix_mapping[work.instance].bone_base = local;
            }
        }
    }

    void update_materials(Proxy& p, time_point const& time)
    {
        if(!m_api->feature_info().program.buffer_binding)
            return;

        RenderingParameters* rendering_params;
        p.subsystem(rendering_params);

        ModelCache<Version>* model_cache;
        p.subsystem(model_cache);

        for(auto ent :
            p.template select<SubModel, DrawState, MeshTrackingData>())
        {
            if(!rendering_params->render_scenery &&
               (ent.tags() & ObjectSkybox) == 0)
                continue;
            auto [smodel, sm_draw, track] = ent.components();
            if(!followable(track.model_id))
                continue;
            Pass& pass = model_build()[sm_draw.current_pass];
            if(track.model_id.bucket >= pass.draws.size())
                continue;
            auto& bucket = pass.draws[track.model_id.bucket];
            if(bucket.empty() || track.model_id.draw >= bucket.size())
                continue;
            draw_data_t const& draw = bucket.at(track.model_id.draw);
            auto instance_id  = draw.instances.offset + track.model_id.instance;
            auto const* model = p.template get<Model>(smodel.parent);
            auto        functions =
                shader_cache.resolved_functions(model_context(*model));
            update_animations(
                model_material_of(sm_draw.current_pass, instance_id),
                smodel.shader,
                time,
                functions);
            if(static_cast<size_t>(instance_id) <
               pass.transparent_mapping.size())
            {
                /* A device's power is its A_out, and the scenario supplies a
                 * real one -- but an A_out set on the object itself is a
                 * deliberate override, so it wins. */
                auto const* obj = p.template get<ObjectSpawn>(smodel.parent);
                if(obj && obj->power >= 0.f && model->object_function[0] < 0.f)
                    functions[0] = obj->power;
                shader_cache.update_transparent_animations(
                    pass.transparent_of(instance_id),
                    smodel.shader,
                    time,
                    functions,
                    shader_cache.change_colors(unit_of(*model), functions));
            }
        }

        for(auto ent : p.template select<BspReference, DrawState, Visibility>())
        {
            auto [bsp, bsp_draw, visibility] = ent.components();

            if(!visibility.visible_for(m_seat, m_mirror))
                continue;

            i32 instance_offset = bsp_draw.draw.data.front().instances.offset;
            update_animations(
                bsp_material_of(bsp_draw.current_pass, instance_offset),
                bsp.shader,
                time);
            Pass& pass = bsp_build()[bsp_draw.current_pass];
            if(instance_offset >= 0 && static_cast<size_t>(instance_offset) <
                                           pass.transparent_mapping.size())
                shader_cache.update_transparent_animations(
                    pass.transparent_of(instance_offset),
                    bsp.shader,
                    time,
                    shader_cache.resolved_functions({}));
        }
    }

    materials::shader_data& model_material_of(Passes which, size_t i)
    {
        return model_build()[which].material_of(i);
    }

    materials::shader_data& bsp_material_of(Passes which, size_t i)
    {
        return bsp_build()[which].material_of(i);
    }

    /* A plasma overlay stands off its model as its offset function says */
    f32 inflation(SubModel const& sub, Model const& model)
    {
        if(!sub.shader.valid())
            return 0.f;
        ShaderItem const& item = shader_cache.get(sub.shader);
        if(item.tag_class != blam::tag_class_t::spla || !item.header)
            return 0.f;
        auto const& offset = item.header->as<blam::shader::shader_plasma>()->offset;
        auto const  src    = static_cast<u32>(offset.source);
        if(offset.amount == 0.f || src < 1 || src > 4)
            return 0.f;
        f32 const value = std::clamp(model.object_function[src - 1], 0.f, 1.f);
        f32 const out = offset.amount * std::pow(value, std::max(offset.exponent, 0.f));
        return out;
    }

    /* The unit tag whose change colours a model carries, if its kind has
     * any */
    blam::scn::unit const* unit_of(Model const& model) const
    {
        blam::tag_t const* tag = model.origin_object;
        if(!tag)
            return nullptr;
        switch(tag->tag_class())
        {
        case blam::tag_class_t::bipd:
        case blam::tag_class_t::vehi:
        case blam::tag_class_t::scen:
            if(auto unit = tag->template data<blam::scn::unit>(shader_cache.magic); unit.has_value())
                return unit.value();
            return nullptr;
        default:
            return nullptr;
        }
    }

    void populate_bsp_material(
        BspReference const& ref,
        Passes              which,
        size_t              i        = 0,
        bool                interior = false)
    {
        Pass&                   pass     = bsp_build()[which];
        materials::shader_data& material = pass.material_of(i);
        shader_cache.populate_material(material, ref.shader, Vecf2{1, 1});
        bitm_cache.assign_atlas_data(material.lightmap, ref.lightmap);
        if(interior)
            material.material.flags |= materials::flag_interior;
        if(material.material.material == materials::id::sotr &&
           i < pass.transparent_mapping.size())
            shader_cache.populate_transparent_material(
                pass.transparent_of(i), ref.shader);
    }

    /* Always built: the object's own function values travel with it even
     * when change colours are off or its tag is not a unit. */
    /* Of the parts sharing a counter's shader, the later ones show the
     * lower digits */
    u8 numeric_place(Proxy& p, SubModel const& sub, Model const& model)
    {
        u8   place = 0;
        bool after = false;
        for(auto const& part : model.parts)
        {
            auto const* other = p.template get<SubModel>(part.id());
            if(!other)
                continue;
            if(other == &sub)
                after = true;
            else if(after && other->shader == sub.shader)
                place++;
        }
        return place;
    }

    std::optional<ShaderCache<halo_version>::material_context> model_context(
        Model const& model)
    {
        ShaderCache<halo_version>::material_context ctxt;
        ctxt.object_function = model.object_function;
        ctxt.meter_value     = model.meter_value;

        blam::tag_t const* tag = model.origin_object ? model.origin_object : model.colors_of;
        if(m_render_params.color_changing && tag)
            switch(tag->tag_class())
            {
            case blam::tag_class_t::bipd:
            case blam::tag_class_t::vehi:
            case blam::tag_class_t::scen:
                ctxt.unit =
                    tag->template data<blam::scn::unit>(shader_cache.magic)
                        .value();
                break;
            default:
                break;
            }
        return ctxt;
    }

    void record_reflection_cube(
        Pass& pass, generation_idx_t const& shader, u16 bucket, u16 draw)
    {
        auto refl = shader_cache.reflection_bitmap(shader);
        if(!refl.valid())
            return;
        auto cube = bitm_cache.cube_texture(refl);
        if(!cube)
            return;
        pass.set_reflection(bucket, draw, std::move(cube));
    }

    void populate_mod2_material(
        SubModel const&                                            sub,
        Passes                                                     which,
        ModelItem<Version> const&                                  model,
        std::optional<ShaderCache<halo_version>::material_context> context,
        size_t                                                     i = 0,
        bool interior                                                = false)
    {
        Pass&                   pass     = model_build()[which];
        materials::shader_data& material = pass.material_of(i);
        shader_cache.populate_material(
            material, sub.shader, model.header->uvscale, context);
        if(interior)
            material.material.flags |= materials::flag_interior;
        if(material.material.material == materials::id::sotr &&
           i < pass.transparent_mapping.size())
            shader_cache.populate_transparent_material(
                pass.transparent_of(i), sub.shader);
    }

    void update_animations(
        materials::shader_data&   material,
        generation_idx_t const&   shader,
        time_point const&         time,
        std::array<f32, 4> const& functions = {{-1.f, -1.f, -1.f, -1.f}})
    {
        shader_cache.update_uv_animations(material, shader, time, functions);
    }
};

template<typename Version = blam::xbox_version_t>
struct MeshRenderer
    : compo::RestrictedSubsystem<
          MeshRenderer<Version>,
          MeshRendererManifest<Version>>
{
    using type  = MeshRenderer;
    using Proxy = compo::proxy_of<MeshRendererManifest<Version>>;

    time_point last_update{};

    struct cached_player_t
    {
        u32   seat_idx;
        Matf4 matrix;
        Vecf3 position;
        Matf3 rotation;
        Matf3 view; /* world to view, for camera-facing geometry */
        f32   focal{1.f};
        f32   aspect{1.f};
        bool  cinematic{false}; /* a cutscene camera: no first-person view */
        bool  scoped{false};    /* nor through a scope */
    };

    gfx::api*            m_api;
    BlamResources&       m_resources;
    RenderingParameters& m_render_params;
    int                  m_render_flags{0x0};
    bool                 m_sky_pass{false}; /* the sky's draws lie beyond any fog */
    bool                 m_write_normals{false}; /* opaque passes fill BlamResources::normal */

    /* Ambient occlusion at half the screen, then blurred into it */
    /* The flashlight gel lit this frame, decoded once per bitmap */
    std::shared_ptr<gfx::texture_2d_t>   m_gel;
    std::shared_ptr<gfx::sampler_t>      m_gel_sampler;
    generation_idx_t                     m_gel_of{};
    bool                                 m_gel_lit{false};
    /* TexturePack's height maps. ES2 has no texture arrays, and goes without */
#if GLEAM_MAX_VERSION_ES != 0x200
    std::shared_ptr<gfx::texture_2da_t>  m_heights;
    std::shared_ptr<gfx::texture_2da_t>  m_reliefs; /* the same for models */
#endif
    std::shared_ptr<gfx::sampler_t>      m_reliefs_sampler;
    std::shared_ptr<gfx::sampler_t>      m_heights_sampler;
    u32                                  m_heights_of{0}; /* TexturePack::revision they came from */
    blam_render::ssr_capture_t           m_ssr;
    Vecf4 const                          m_ssr_off{0.f};
    std::shared_ptr<gfx::rendertarget_t> m_depth_rt;
    blam_render::ssao_pass_t             m_ssao;
    bool                 m_water_modulate{false};
    bool                 m_first_person{false};

    static constexpr double first_person_depth = 0.98;

    ShaderCache<Version>& shader_cache;
    BitmapCache<Version>& bitm_cache;
    BSPCache<Version>&    bsp_cache;

    std::vector<cached_player_t> m_players;

    /* Seat 0's reflection in a live mirror, drawn into its own target before
     * the views and sampled by the mirror's surface */
    bool                                 m_in_mirror{false};
    cached_player_t                      m_mirror_player{};
    std::shared_ptr<gfx::rendertarget_t> m_mirror_rt;
    std::shared_ptr<gfx::texture_2d_t>   m_mirror_color, m_mirror_depth;
    std::shared_ptr<gfx::sampler_t>      m_mirror_sampler;
    Veci2                                m_mirror_size{};
    Vecf4 m_mirror_plane{0.f};  /* Clips its own pass, else zero */
    Vecf4 m_mirror_screen{0.f}; /* 1/screen size, and whether drawn */

    cached_player_t const& view_of(u32 idx) const
    {
        return m_in_mirror ? m_mirror_player : m_players[idx];
    }

    std::shared_ptr<gfx::rendertarget_t> const& target() const
    {
        return m_in_mirror ? m_mirror_rt : m_resources.offscreen;
    }

    auto mirror_uniforms() const
    {
        return std::make_tuple(
            gfx::uniform_pair{
                {"mirror_plane", 36}, semantic::SpanOne(m_mirror_plane)},
            gfx::uniform_pair{
                {"mirror_screen", 37}, semantic::SpanOne(m_mirror_screen)});
    }

    auto ssr_uniforms() const
    {
        return std::make_tuple(
            gfx::uniform_pair{
                {"ssr_prev_camera", 38}, semantic::SpanOne(m_ssr.prev_camera)},
            gfx::uniform_pair{
                {"ssr_params", 42}, semantic::SpanOne(m_in_mirror || m_first_person ? m_ssr_off : m_ssr.params)});
    }

    void add_ssr_samplers(std::vector<gfx::sampler_definition_t>& samplers) const
    {
        /* The first-person pass has its own projection */
        if(m_in_mirror || m_first_person || !m_ssr.active())
            return;
        samplers.push_back(gfx::sampler_definition_t{
            typing::graphics::ShaderStage::Fragment, {"ssr_color"sv, 19}, m_ssr.color_sampler});
        samplers.push_back(gfx::sampler_definition_t{
            typing::graphics::ShaderStage::Fragment, {"ssr_depth"sv, 20}, m_ssr.depth_sampler});
    }

    /* The opaque world as seen this frame, for the next frame's
     * reflections: one view, where the shaders kept the samplers */
    void capture_ssr()
    {
        bool const one_view = m_players.size() == 1;
        m_ssr.capture(
            *m_api, m_resources, m_render_params.ssr && one_view && screen_samplers(*m_api),
            one_view ? m_players[0].matrix : Matf4(1.f));
    }

    void add_pack_samplers(std::vector<gfx::sampler_definition_t>& samplers) const
    {
        if(m_heights_sampler)
            samplers.push_back(gfx::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment, {"parallax_maps"sv, 22}, m_heights_sampler});
    }

    /* Mips average the height and keep the narrowest cone, so a coarser level
     * never lets a ray step past a bump */
    void upload_heights([[maybe_unused]] TexturePack const& pack)
    {
#if GLEAM_MAX_VERSION_ES != 0x200
        if(std::exchange(m_heights_of, pack.revision) == pack.revision || !screen_samplers(*m_api))
            return;
        upload_reliefs(pack);
        m_heights.reset();
        m_heights_sampler.reset();
        auto const& set    = pack[TexturePack::height];
        u32 const   layers = static_cast<u32>(set.images.size());
        if(layers == 0)
            return;
        u32 mips = 1;
        while((set.size >> mips) >= 4)
            mips++;
        auto tex = m_api->alloc_texture(gfx::textures::d2_array, PixDesc(pix_fmt::RG8), mips);
        tex->alloc(size_3d<u32>{set.size, set.size, layers});
        u32             size = set.size;
        std::vector<u8> level;
        level.reserve(static_cast<size_t>(size) * size * 2 * layers);
        for(auto const* image : set.images)
            level.insert(level.end(), image, image + static_cast<size_t>(size) * size * 2);
        for(u32 mip = 0; mip < mips; mip++)
        {
            tex->upload(
                semantic::Span<const u8>(level.data(), level.size()),
                Veci3{0, 0, 0},
                Veci3{static_cast<i32>(size), static_cast<i32>(size), static_cast<i32>(layers)},
                static_cast<i32>(mip));
            u32 const       half = size / 2;
            std::vector<u8> next(static_cast<size_t>(half) * half * 2 * layers);
            for(u32 l = 0; l < layers; l++)
                for(u32 y = 0; y < half; y++)
                    for(u32 x = 0; x < half; x++)
                        for(u32 c = 0; c < 2; c++)
                        {
                            auto at = [&](u32 sx, u32 sy) {
                                return level[((static_cast<size_t>(l) * size + sy) * size + sx) * 2 + c];
                            };
                            u32 const sx = x * 2, sy = y * 2;
                            auto& out = next[((static_cast<size_t>(l) * half + y) * half + x) * 2 + c];
                            if(c == 1)
                                out = std::min({at(sx, sy), at(sx + 1, sy), at(sx, sy + 1), at(sx + 1, sy + 1)});
                            else
                                out = static_cast<u8>(
                                    (at(sx, sy) + at(sx + 1, sy) + at(sx, sy + 1) + at(sx + 1, sy + 1) + 2) / 4);
                        }
            level = std::move(next);
            size  = half;
        }
        auto sampler = tex->sampler();
        sampler->alloc();
        sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear, typing::Filtering::Linear);
        sampler->set_edge_policy(0, typing::WrapPolicy::Repeat);
        sampler->set_edge_policy(1, typing::WrapPolicy::Repeat);
        m_heights         = std::move(tex);
        m_heights_sampler = std::move(sampler);
        cDebug("Texture pack: {} height layers of {}x{}, {} mips", layers, set.size, set.size, mips);
#endif
    }

    /* What tessellated models are moved by */
    void upload_reliefs([[maybe_unused]] TexturePack const& pack)
    {
#if GLEAM_MAX_VERSION_ES != 0x200
        m_reliefs.reset();
        m_reliefs_sampler.reset();
        auto const& set    = pack[TexturePack::relief];
        u32 const   layers = static_cast<u32>(set.images.size());
        if(layers == 0 || !m_resources.model_pipeline_tess)
            return;
        u32 mips = 1;
        while((set.size >> mips) >= 4)
            mips++;
        auto tex = m_api->alloc_texture(gfx::textures::d2_array, PixDesc(pix_fmt::R8), mips);
        tex->alloc(size_3d<u32>{set.size, set.size, layers});
        std::vector<u8> level;
        for(auto const* image : set.images)
            for(size_t i = 0; i < static_cast<size_t>(set.size) * set.size; i++)
                level.push_back(image[i * 2]);
        u32 size = set.size;
        for(u32 mip = 0; mip < mips; mip++)
        {
            tex->upload(
                semantic::Span<const u8>(level.data(), level.size()),
                Veci3{0, 0, 0},
                Veci3{static_cast<i32>(size), static_cast<i32>(size), static_cast<i32>(layers)},
                static_cast<i32>(mip));
            u32 const       half = size / 2;
            std::vector<u8> next;
            for(u32 l = 0; l < layers; l++)
                for(u32 y = 0; y < half; y++)
                    for(u32 x = 0; x < half; x++)
                    {
                        auto const* at = &level[(static_cast<size_t>(l) * size + y * 2) * size + x * 2];
                        next.push_back(static_cast<u8>((at[0] + at[1] + at[size] + at[size + 1] + 2) / 4));
                    }
            level = std::move(next);
            size  = half;
        }
        auto sampler = tex->sampler();
        sampler->alloc();
        sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear, typing::Filtering::Linear);
        sampler->set_edge_policy(0, typing::WrapPolicy::Repeat);
        sampler->set_edge_policy(1, typing::WrapPolicy::Repeat);
        m_reliefs         = std::move(tex);
        m_reliefs_sampler = std::move(sampler);
        cDebug("Texture pack: {} model height layers of {}x{}", layers, set.size, set.size);
#endif
    }

    void add_gel_sampler(std::vector<gfx::sampler_definition_t>& samplers) const
    {
        if(m_gel_lit && m_gel_sampler)
            samplers.push_back(gfx::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment, {"gel_map"sv, 21}, m_gel_sampler});
    }

    /* A gel's +X face as a 2D texture; false until its bitmap is cached */
    bool gel_for(Proxy& p, blam::tagref_t const& gel)
    {
        if(!screen_samplers(*m_api))
            return false;
        auto&      cache = p.template subsystem<BitmapCache<Version>>();
        auto const key   = cache.resolve(gel);
        if(key == m_gel_of && m_gel)
            return true;
        auto plane = cache.alpha_plane(key);
        if(!plane)
            return false;
        auto const& [y, size] = *plane;
        std::vector<u8> rgba(y.size() * 4);
        for(size_t i = 0; i < y.size(); i++)
            std::fill_n(rgba.begin() + static_cast<std::ptrdiff_t>(i * 4), 4, y[i]);
        m_gel = m_api->alloc_texture(gfx::textures::d2, PixDesc(pix_fmt::RGBA8), 1);
        m_gel->alloc(size_3d<u32>{static_cast<u32>(size.x), static_cast<u32>(size.y), 1});
        m_gel->upload(semantic::Span<const u8>(rgba.data(), rgba.size()), Veci2{}, size);
        m_gel_sampler = m_gel->sampler();
        m_gel_sampler->alloc();
        m_gel_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        m_gel_sampler->set_edge_policy(0, typing::WrapPolicy::Clamp);
        m_gel_sampler->set_edge_policy(1, typing::WrapPolicy::Clamp);
        m_gel_of = key;
        return true;
    }

    void add_mirror_sampler(
        std::vector<gfx::sampler_definition_t>& samplers) const
    {
        if(m_mirror_sampler && !m_in_mirror && m_mirror_screen.z > 0.f)
            samplers.push_back(
                gfx::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"mirror_map"sv, 18},
                    m_mirror_sampler});
    }

    blam_render::CascadedShadowMap m_shadows;
    std::vector<draw_data_t>        m_shadow_draws;
    struct static_chunk_t
    {
        Vecf3       center;
        f32         radius;
        draw_data_t draw;
    };
    std::vector<static_chunk_t> m_static_chunks;
    std::unordered_set<u64>         m_shadow_seen;
    std::vector<std::vector<Vecf3>> m_shadow_casters; /*!< What each tile holds, as footprint() */

    EffectDrawer<Version> m_effects;

    std::shared_ptr<gfx::texture_2d_t> meow_tex;
    std::shared_ptr<gfx::sampler_t>    meow_sampler;

    std::shared_ptr<gfx::texture_2d_t> postprocess_tex;
    std::shared_ptr<gfx::sampler_t>    postprocess_sampler;


    DetailObjects<Version>                                 m_detail_objects;
    GrassField<Version>                                    m_grass;
    std::shared_ptr<gfx::program_t>                        grass_program;
    std::shared_ptr<gfx::vertex_array_t>                   grass_vao;
    std::shared_ptr<gfx::buffer_t>                         grass_vbo;
    std::shared_ptr<gfx::buffer_t>                         detail_vbo;
    std::shared_ptr<gfx::vertex_array_t>                   detail_vao;
    std::shared_ptr<gfx::program_t>                        detail_program;
    std::vector<typename DetailObjects<Version>::vertex_t> m_detail_vertices;

    struct pending_change_t
    {
        enum change_t
        {
            skybox,
        } type;

        union
        {
            i16 skybox_id;
        };
    };

    std::vector<pending_change_t> m_pending_changes;

    std::shared_ptr<GameEventBus::queue_type<ClusterChangedEvent>>
        m_cluster_events;

    i16 current_skybox{-1};

    MeshRenderer(
        gfx::api*             api,
        BlamResources&        resources,
        RenderingParameters&  render,
        ShaderCache<Version>& shader_cache,
        BitmapCache<Version>& bitm_cache,
        BSPCache<Version>&    bsp_cache)
        : m_api(api)
        , m_resources(resources)
        , m_render_params(render)
        , shader_cache(shader_cache)
        , bitm_cache(bitm_cache)
        , bsp_cache(bsp_cache)
    {
        this->priority = 3072;
    }

    bool main_thread_only() const override
    {
        return true;
    }

    BSPItem const* get_bsp(generation_idx_t bsp)
    {
        if(!bsp.valid())
            return nullptr;
        auto it = bsp_cache.find(bsp);
        if(it == bsp_cache.m_cache.end())
            return nullptr;
        return &it->second;
    }

    size_t align_for_gpu_padding(size_t size) const
    {
        u32 padding = m_api->limits().buffers.ubo_alignment;
        /* Zero without UBOs (ES 2) */
        if(padding == 0 || (size % padding) == 0)
            return size;
        u32 mask           = padding - 1;
        u32 unaligned_size = size & mask;
        u32 added_padding  = padding - unaligned_size;
        return size + added_padding;
    }

    /* The direction to the sky's outdoor light, like sun_direction() in
     * the shaders; it does not move indoors with the camera */
    Vecf3 sun_direction() const
    {
        for(auto const& light : m_resources.world.lighting)
        {
            Vecf3 dir{light.light_direction};
            if(glm::dot(dir, dir) > 1e-6f &&
               (static_cast<u32>(light.light_direction.w) & 1u))
                return glm::normalize(dir);
        }
        return Vecf3{0.f, 0.f, 1.f};
    }

    /* The world's bounding sphere, from the BSP chunks */
    std::pair<Vecf3, f32> world_sphere(Proxy& p) const
    {
        Vecf3  lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
        size_t chunks = 0;
        for(auto e : p.template select<BspReference>())
        {
            auto const& ref = e.template get<BspReference>();
            if(!ref.has_bounds)
                continue;
            lo = glm::min(lo, ref.bmin);
            hi = glm::max(hi, ref.bmax);
            chunks++;
        }
        if(!chunks)
            return {m_players[0].position, m_shadows.config().max_distance * 2.f};
        return {(lo + hi) * .5f, glm::length(hi - lo) * .5f};
    }

    /* The opaque BSP from the light, once per map and sun: the receivers
     * it hides get no cast shadow, its own shadows being baked */
    void render_occluders(Proxy& p)
    {
        m_shadow_draws.clear();
        for(auto ent : p.template select<BspReference, DrawState>())
        {
            auto const& state = ent.template get<DrawState>();
            if(state.current_pass < Pass_Opaque || state.current_pass > Pass_LastOpaque ||
               state.draw.data.empty())
                continue;
            m_shadow_draws.push_back(state.draw.data.front());
        }
        if(m_shadow_draws.empty())
            return;
        auto      _      = m_api->debug().scope("Shadow occluders");
        Matf4 const light = m_shadows.occluder_matrix();
        auto res = m_api->submit(
            {
                .program       = m_resources.shadow_occluder_pipeline,
                .vertices      = m_resources.bsp_attr,
                .render_target = m_shadows.occluder_target(),
                .call =
                    gfx::draw_command::call_spec_t{
                        .indexed = true,
                        .mode    = gfx::drawing::primitive::triangle,
                    },
                .data = m_shadow_draws,
            },
            gfx::make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                gfx::uniform_pair{{"camera"sv, 1}, semantic::SpanOne<const Matf4>(light)}),
            gfx::view_state{
                .view  = m_shadows.occluder_viewport(),
                .depth = gfx::depth_state{},
            });
        if(res)
            cFatal("submit error: {}", std::get<1>(*res));
    }

    /* Each seat's near cascades and the shared far one. Casters are what
     * some seat sees, culled to each tile; scenery's shadows are baked into
     * the lightmaps, and so are the BSP's. */
    void render_shadows(Proxy& p, DrawListBuilder<Version> const& builder)
    {
        using Shadows = blam_render::CascadedShadowMap;
        if(!m_resources.shadow_pipeline || m_players.empty() || !m_render_params.shadows)
            return;
        u32 const views = std::min<u32>(m_players.size(), Shadows::max_views);
        Shadows::config_t const want{
            .views         = views,
            .view_cascades = std::clamp<u32>(m_render_params.shadow_cascades, 1, 3),
            .resolution    = std::clamp<u32>(
                views > 1 ? m_render_params.shadow_resolution / 2
                          : m_render_params.shadow_resolution,
                256,
                4096),
            .occluder_resolution = m_resources.shadow_occluder_pipeline ? 4096u : 0u,
            .occluder_tiles      = m_resources.shadow_occluder_pipeline != nullptr,
        };
        auto const& have = m_shadows.config();
        if(!m_shadows.valid() || have.views != want.views ||
           have.view_cascades != want.view_cascades || have.resolution != want.resolution)
            m_shadows.alloc(*m_api, want);
        m_shadows.tune(m_render_params.shadow_distance, m_render_params.shadow_split);
        Vecf3 const to_light = sun_direction();
        for(u32 v = 0; v < views; v++)
            m_shadows.update_view(
                v,
                Shadows::frustum_from(
                    glm::inverse(m_players[v].matrix), m_players[v].position),
                to_light);
        auto const [center, radius] = world_sphere(p);
        m_shadows.update_shared(center, radius, to_light);
        if(m_shadows.update_occluder(center, radius, to_light))
            render_occluders(p);
        m_shadows.clear();

        auto        _ = m_api->debug().scope("Cascaded shadows");
        Matf4 light{1.f};
        /* Seats' own bodies draw here only */
        get_renderflag_uniform();
        i32 const flags    = m_render_flags | 0x20000;
        auto      vertex_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair{{"camera"sv, 1}, semantic::SpanOne<const Matf4>(light)},
            gfx::uniform_pair{
                {"render_flags"sv, 31}, semantic::SpanOne<const i32>(flags)});

        /* One seat's opaque objects into a tile, split into the runs of
         * instances that reach it; `once` skips instances already drawn */
        auto draw = [&](u32 seat, u32 tile, bool once) {
            light = m_shadows.light_matrix(tile);
            for(i32 pi = Pass_Opaque; pi <= Pass_LastOpaque; ++pi)
            {
                auto const& pass = builder.model_submit(seat)[static_cast<Passes>(pi)];
                for(size_t bucket_idx = 0; bucket_idx < pass.draws.size(); bucket_idx++)
                {
                    m_shadow_draws.clear();
                    for(auto const& d : pass.draws[bucket_idx])
                    {
                        auto casts = [&](u32 instance) {
                            if(instance >= pass.caster_bounds.size())
                                return false;
                            Vecf4 const& b = pass.caster_bounds[instance];
                            if(b.w < 0.f || !m_shadows.covers(tile, Vecf3(b), b.w))
                                return false;
                            if(!once)
                            {
                                m_shadow_casters[tile].push_back(m_shadows.footprint(tile, Vecf3(b), b.w));
                                return true;
                            }
                            u64 key = d.elements.offset;
                            for(u32 c = 0; c < 3; c++)
                                key = key * 0x9E3779B97F4A7C15ull ^ std::bit_cast<u32>(b[c]);
                            return m_shadow_seen.insert(key).second;
                        };
                        u32 const first = d.instances.offset;
                        for(u32 i = 0; i < d.instances.count;)
                        {
                            if(!casts(first + i))
                            {
                                i++;
                                continue;
                            }
                            u32 run = 1;
                            while(i + run < d.instances.count && casts(first + i + run))
                                run++;
                            auto& part            = m_shadow_draws.emplace_back(d);
                            part.instances.offset = first + i;
                            part.instances.count  = run;
                            i += run;
                        }
                    }
                    if(m_shadow_draws.empty())
                        continue;
                    size_t base = bucket_idx < pass.bucket_bone_base.size()
                                      ? pass.bucket_bone_base[bucket_idx] * sizeof(Matf4)
                                      : 0;
                    size_t span =
                        DrawListBuilder<Version>::kMaxBoneMatrices * sizeof(Matf4);
                    if(base + span > m_resources.bone_matrix_buf->size())
                        base = 0;
                    auto res = m_api->submit(
                        {
                            .program       = m_resources.shadow_pipeline,
                            .vertices      = pass.command.vertices,
                            .render_target = m_shadows.target(),
                            .call          = pass.command.call,
                            .data          = m_shadow_draws,
                        },
                        vertex_u,
                        gfx::make_buffer_list(
                            gfx::buffer_definition_t{
                                typing::graphics::ShaderStage::Vertex,
                                {"MatrixStore"sv, 0},
                                pass.matrix_buffer,
                                sizeof(PerInstanceData),
                            },
                            gfx::buffer_definition_t{
                                typing::graphics::ShaderStage::Vertex,
                                {"BoneMatrices"sv, 3},
                                m_resources.bone_matrix_buf->slice(base, span),
                                0,
                            }),
                        gfx::view_state{
                            .view  = m_shadows.viewport(tile),
                            .depth = gfx::depth_state{},
                        });
                    if(res)
                        cFatal("submit error: {}", std::get<1>(*res));
                }
            }
        };
        m_shadow_seen.clear();
        m_shadow_casters.resize(m_shadows.tiles());
        for(auto& casters : m_shadow_casters)
            casters.clear();
        for(u32 tile = 0; tile < m_shadows.config().shared_cascades; tile++)
            for(u32 v = 0; v < views; v++)
                draw(v, tile, true);
        for(u32 v = 0; v < views; v++)
            for(u32 c = 0; c < m_shadows.config().view_cascades; c++)
                draw(v, m_shadows.view_tile(v, c), false);
        render_occluder_tiles(p, views);
    }

    /* The opaque BSP, depth only: models behind it are never shaded, nor is
     * it behind them, drawn after. Models are mostly alpha tested */
    bool render_depth(DrawListBuilder<Version> const& builder)
    {
        if(!m_render_params.depth_prepass || !m_resources.depth || !m_resources.shadow_occluder_pipeline)
            return false;
        auto _ = m_api->debug().scope("Depth prepass");
        if(!m_depth_rt)
        {
            m_depth_rt = m_api->alloc_rendertarget();
            m_depth_rt->alloc();
            m_depth_rt->attach(gfx::render_targets::attachment::depth, *m_resources.depth, 0);
        }
        Veci2 const size = m_resources.offscreen_size;
        m_depth_rt->resize({0, 0, size.x, size.y});
        for(auto i : stl_types::range<u32>(m_players.size()))
        {
            /* A little behind what is shaded, which must not lose to itself:
             * the two programs round apart, most up close and far from origin */
            auto view         = get_view_state(i);
            view.depth->range = {0.0, 1.0 - 1e-3};
            gfx::cull_state cull{.front_face = true};
            auto const&     pass = builder.bsp_submit(i)[Pass_Opaque];
            for(auto const& draws : pass.draws)
            {
                if(draws.empty())
                    continue;
                auto res = m_api->submit(
                    {
                        .program       = m_resources.shadow_occluder_pipeline,
                        .vertices      = pass.command.vertices,
                        .render_target = m_depth_rt,
                        .call          = pass.command.call,
                        .data          = draws,
                    },
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Vertex,
                        gfx::uniform_pair{
                            {"camera"sv, 1}, semantic::SpanOne<const Matf4>(m_players[i].matrix)}),
                    view,
                    cull);
                if(res)
                    cFatal("submit error: {}", std::get<1>(*res));
            }
        }
        return true;
    }

    /* The opaque BSP around each seat into its cascades' occluder tiles, at
     * their resolution: thin ledges and roofs the world map misses */

    void render_occluder_tiles(Proxy& p, u32 views)
    {
        if(!m_shadows.occluder_tiles_target())
            return;
        m_static_chunks.clear();
        for(auto ent : p.template select<BspReference, DrawState>())
        {
            auto const& [ref, state] = ent.components();
            if(!ref.has_bounds || state.draw.data.empty() ||
               state.current_pass < Pass_Opaque || state.current_pass > Pass_LastOpaque)
                continue;
            m_static_chunks.push_back({
                .center = (ref.bmin + ref.bmax) * .5f,
                .radius = glm::distance(ref.bmin, ref.bmax) * .5f,
                .draw   = state.draw.data.front(),
            });
        }
        auto _ = m_api->debug().scope("Shadow occluder tiles");
        for(u32 v = 0; v < views; v++)
            for(u32 c = 0; c < m_shadows.config().view_cascades; c++)
            {
                u32 const tile = m_shadows.view_tile(v, c);
                m_shadow_draws.clear();
                /* Read only where something casts a shadow */
                auto const& casters = m_shadow_casters[tile];
                if(casters.empty())
                    continue;
                blam_render::caster_grid_t const grid(casters);
                for(auto const& chunk : m_static_chunks)
                    if(m_shadows.covers(tile, chunk.center, chunk.radius) &&
                       grid.touches(m_shadows.footprint(tile, chunk.center, chunk.radius)))
                        m_shadow_draws.push_back(chunk.draw);
                if(m_shadow_draws.empty())
                    continue;
                Matf4 const light = m_shadows.light_matrix(tile);
                auto res = m_api->submit(
                    {
                        .program       = m_resources.shadow_occluder_pipeline,
                        .vertices      = m_resources.bsp_attr,
                        .render_target = m_shadows.occluder_tiles_target(),
                        .call =
                            gfx::draw_command::call_spec_t{
                                .indexed = true,
                                .mode    = gfx::drawing::primitive::triangle,
                            },
                        .data = m_shadow_draws,
                    },
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Vertex,
                        gfx::uniform_pair{
                            {"camera"sv, 1}, semantic::SpanOne<const Matf4>(light)}),
                    gfx::view_state{
                        .view  = m_shadows.viewport(tile),
                        .depth = gfx::depth_state{},
                    });
                if(res)
                    cFatal("submit error: {}", std::get<1>(*res));
            }
    }

    /* What a seat's receivers sample; nothing with shadows off */
    blam_render::CascadedShadowMap::sampling_t const& shadow_sampling(u32 idx) const
    {
        static blam_render::CascadedShadowMap::sampling_t const none{};
        return m_render_params.shadows ? m_shadows.sampling(idx) : none;
    }

    void setup_textures(std::vector<gfx::sampler_definition_t>& samplers)
    {
        samplers.clear();
        bool const etc2 = etc2_on_bc_units(*m_api);

        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"lightmaps"sv, 4},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::RGB565))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_bc1"sv, 0},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        etc2 ? CompFmt(pix_fmt::ETC2, typing::pixels::pix_flags::RGB)
                             : CompFmt(pix_fmt::BCn, comp_flags::BC1))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_bc2"sv, 1},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        CompFmt(pix_fmt::BCn, comp_flags::BC2))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_bc3"sv, 2},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        etc2 ? CompFmt(pix_fmt::ETC2, typing::pixels::pix_flags::RGBA)
                             : CompFmt(pix_fmt::BCn, comp_flags::BC3))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_rgb565"sv, 3},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::RGB565))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_r8"sv, 5},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::R8))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_rg8"sv, 6},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::RG8))
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_rgba4"sv, 7},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::RGBA4))
                    .sampler});

        if(m_api->limits().textures.texture_units <= 8)
            return;

        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_rgba8"sv, 8},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_2da_t>(
                        PixDesc(pix_fmt::RGBA8))
                    .sampler});
#if GLEAM_MAX_VERSION >= 0x301 || GLEAM_MAX_VERSION_ES >= 0x300
        /* Plasma noise volumes */
        if(m_api->feature_info().texture.texture_3d &&
           m_api->limits().textures.texture_units > 13)
            samplers.push_back(
                gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"source_rg8_3d"sv, 13},
                    bitm_cache
                        .template get_bucket<gfx::texture_3d_t>(
                            PixDesc(pix_fmt::RG8), blam::bitm::type_t::tex_3d)
                        .sampler});
#endif
#if GLEAM_MAX_VERSION >= 0x400 || GLEAM_MAX_VERSION_ES >= 0x320
        if(std::get<0>(m_api->api_version()) == 2)
            return;
        if(!m_api->feature_info().texture.cube_array)
            return;
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_cube_bc1"sv, 9},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_cube_array_t>(
                        etc2 ? CompFmt(pix_fmt::ETC2, typing::pixels::pix_flags::RGB)
                             : CompFmt(pix_fmt::BCn, comp_flags::BC1),
                        blam::bitm::type_t::tex_cube)
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_cube_rgb565"sv, 10},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_cube_array_t>(
                        PixDesc(pix_fmt::RGB565), blam::bitm::type_t::tex_cube)
                    .sampler});
        samplers.push_back(
            gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"source_cube_rgba8"sv, 11},
                bitm_cache
                    .template get_bucket<gfx::compat::texture_cube_array_t>(
                        PixDesc(pix_fmt::RGBA8), blam::bitm::type_t::tex_cube)
                    .sampler});
#endif
        for(auto& sampler : samplers)
        {
            std::get<2>(sampler)->set_lod_bias(m_render_params.tex_res);
        }
    }

    auto get_view_state(u32 player_idx)
    {
        using typing::vector_types::Vecd2;
        using typing::vector_types::Veci4;

        const auto depth = gfx::depth_state{
            .range    = m_first_person ? Vecd2{first_person_depth, 1.0}
                                       : Vecd2{0.0, 1.0},
            .reversed = true,
        };

        if(m_in_mirror)
            return gfx::view_state{
#if !defined(COFFEE_EMSCRIPTEN)
                .view = Veci4{0, 0, m_mirror_size.x, m_mirror_size.y},
#endif
                .depth = depth,
            };

        if(m_api->default_rendertarget() == m_resources.offscreen)
            return gfx::view_state{
                .depth = gfx::depth_state{
                    .range    = depth.range,
                    .reversed = true,
                }};

        auto view = Veci4{
            0,
            0,
            m_resources.offscreen_size.x,
            m_resources.offscreen_size.y,
        };

        switch(m_players.size())
        {
        case 1:
            view.y = m_resources.offscreen_size.y;
            view.z = m_resources.offscreen_size.x;
            view.w = m_resources.offscreen_size.y;
            break;
        case 2:
            view.y = (m_resources.offscreen_size.y / 2) * (player_idx + 1);
            view.z = m_resources.offscreen_size.x;
            view.w = m_resources.offscreen_size.y / 2;
            break;
        case 3:
        case 4:
            view.x = (m_resources.offscreen_size.x / 2) * (player_idx % 2);
            view.y = (m_resources.offscreen_size.y / 2) * (player_idx / 2 + 1);
            view.z = m_resources.offscreen_size.x / 2;
            view.w = m_resources.offscreen_size.y / 2;
            break;
        }
        view.y = m_resources.offscreen_size.y - view.y;

        return gfx::view_state{
#if !defined(COFFEE_EMSCRIPTEN)
            .view = view,
#endif
            .depth = depth,
        };
    }

    gfx::uniform_pair<const int> get_renderflag_uniform()
    {
        m_render_flags =
            m_render_params.render_flags() |
            (std::is_same_v<halo_version, blam::xbox_version_t> ? 0x800 : 0) |
            (m_render_params.interior ? 0x8000 : 0) |
            (m_water_modulate ? 0x10000 : 0) | (m_sky_pass ? 0x40000 : 0);
        return gfx::uniform_pair{
            {"render_flags"sv, 31},
            semantic::SpanOne<const int>(m_render_flags),
        };
    }

    std::shared_ptr<gfx::texture_t> reflection_fallback(Pass const& pass)
    {
        if(m_api->feature_info().texture.cube_array)
            return nullptr;
        for(auto const& bucket : pass.reflection_textures)
            for(auto const& cube : bucket)
                if(cube)
                    return cube;
        return nullptr;
    }

    gfx::base_instance_sampler_list reflection_slots(
        Pass const&                            pass,
        size_t                                 bucket,
        std::shared_ptr<gfx::texture_t> const& fallback)
    {
        /* binding = 12 in the shader; unit 0 is source_bc1's */
        gfx::base_instance_sampler_list slots{.first_unit = 12};
        if(fallback)
            slots.slots.push_back(
                gfx::base_instance_sampler_t{
                    .stage    = typing::graphics::ShaderStage::Fragment,
                    .location = {"source_cube"sv, 19},
                    .sampler  = bitm_cache.cube_sampler(),
                    .textures = pass.reflections_for(bucket),
                    .fallback = fallback,
                });
        return slots;
    }

    template<typename... Args>
    void render_pass(Proxy&, u32 idx, f32 t, Pass const& pass, Args&&... extra)
    {
        using namespace typing::vector_types;

        if(!const_config::supports_splitscreen && idx != 0)
            return;
        if(idx >= m_players.size())
            return;

        /* Own bodies clip their upper half away; the shadow pass leaves this
         * off and casts all of them */
        struct clip_scope
        {
            bool on;
            clip_scope(bool enable)
                : on(enable)
            {
    #if GLEAM_MAX_VERSION != 0 || GLEAM_MAX_VERSION_ES >= 0x300
                if(on)
                    gleam::cmd::enable(gleam::group::enable_cap::clip_distance0);
    #endif
            }
            ~clip_scope()
            {
    #if GLEAM_MAX_VERSION != 0 || GLEAM_MAX_VERSION_ES >= 0x300
                if(on)
                    gleam::cmd::disable(gleam::group::enable_cap::clip_distance0);
    #endif
            }
        } clipping{m_api->feature_info().draw.clip_distance};

        auto        _ = m_api->debug().scope(pass.name);
        ProfContext __;

        auto const& player = view_of(idx);

        auto vertex_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair{
                {"camera"sv, 1}, semantic::SpanOne<const Matf4>(player.matrix)},
            get_renderflag_uniform());
        auto fragment_u = std::tuple_cat(gfx::make_uniform_list(
            typing::graphics::ShaderStage::Fragment,
            gfx::uniform_pair{
                {"cameraRotation", 2},
                semantic::SpanOne(player.rotation),
            },
            gfx::uniform_pair{
                {"camera_position", 21},
                semantic::SpanOne(player.position),
            },
            gfx::uniform_pair{
                {"time", 22},
                semantic::SpanOne<const f32>(t),
            },
            get_renderflag_uniform()),
            shadow_sampling(idx).uniforms(),
            mirror_uniforms(),
            ssr_uniforms());
        auto buffers = gfx::make_buffer_list(
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Vertex,
                {"MatrixStore"sv, 0},
                pass.matrix_buffer,
                sizeof(PerInstanceData),
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Vertex,
                {"MaterialProperties"sv, 1},
                pass.material_buffer,
                sizeof(materials::shader_data),
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"WorldProperties"sv, 2},
                m_resources.world_store->slice(0),
                0,
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Vertex,
                {"BoneMatrices"sv, 3},
                /* Replaced per bucket below; each one binds its own window. */
                m_resources.bone_matrix_buf->slice(0),
                0,
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"TransparentProperties"sv, 4},
                pass.transparent_buffer,
                sizeof(materials::transparent_data),
            });

        std::vector<gfx::sampler_definition_t> samplers;
        setup_textures(samplers);
        if(m_shadows.valid() && m_render_params.shadows)
        {
            samplers.push_back(gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"csm_atlas"sv, 15},
                m_shadows.sampler()});
            if(m_shadows.occluder_sampler())
                samplers.push_back(gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"csm_occluder_atlas"sv, 16},
                    m_shadows.occluder_sampler()});
            if(m_shadows.occluder_tiles_sampler())
                samplers.push_back(gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"csm_occluder_tiles"sv, 17},
                    m_shadows.occluder_tiles_sampler()});
        }

        add_mirror_sampler(samplers);
        add_ssr_samplers(samplers);
        add_gel_sampler(samplers);
        add_pack_samplers(samplers);
        auto cube_fallback = reflection_fallback(pass);

        f32 const   rows = m_players.size() > 1 ? 2.f : 1.f;
        Vecf4 const cuts{
            glm::length(Vecf3(glm::row(player.matrix, 1))) *
                static_cast<f32>(m_resources.offscreen_size.y) * .5f / rows,
            std::max(m_render_params.tessellation_edge, 1.f),
            32.f,
            0.f};
        Vecf4 const relief{1.f, m_reliefs_sampler && m_render_params.model_relief ? 1.f : 0.f, TexturePack::relief_max, 0.f};
        auto tess_control_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::TessControl,
            gfx::uniform_pair{{"tessellation"sv, 60}, semantic::SpanOne(cuts)});
        auto tess_eval_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::TessEval,
            gfx::uniform_pair{{"camera"sv, 1}, semantic::SpanOne<const Matf4>(player.matrix)},
            gfx::uniform_pair{{"relief_params"sv, 61}, semantic::SpanOne(relief)},
            gfx::uniform_pair{{"eye"sv, 63}, semantic::SpanOne(player.position)});
        std::vector<gfx::sampler_definition_t> relief_samplers;
        if(m_reliefs_sampler)
            relief_samplers.push_back(gfx::sampler_definition_t{
                typing::graphics::ShaderStage::TessEval, {"relief_maps"sv, 23}, m_reliefs_sampler});

        for(size_t bucket_idx = 0; bucket_idx < pass.draws.size(); bucket_idx++)
        {
            auto const& draw = pass.draws[bucket_idx];

            /* Point the bone block at this bucket's own window; bone_base was
             * handed out relative to it. */
            for(auto& buffer : buffers)
                if(buffer.key.name == "BoneMatrices"sv)
                {
                    size_t base =
                        bucket_idx < pass.bucket_bone_base.size()
                            ? pass.bucket_bone_base[bucket_idx] * sizeof(Matf4)
                            : 0;
                    size_t span = DrawListBuilder<Version>::kMaxBoneMatrices *
                                  sizeof(Matf4);
                    /* allocate_bones keeps every window inside the buffer and
                     * on an aligned offset; this only catches a bucket that
                     * was never given one. */
                    if(base + span > m_resources.bone_matrix_buf->size())
                        base = 0;
                    buffer.buffer =
                        m_resources.bone_matrix_buf->slice(base, span);
                }

            auto cube_slots = reflection_slots(pass, bucket_idx, cube_fallback);

            bool const two_sided = bucket_idx < pass.bucket_classes.size() &&
                                   (pass.bucket_classes[bucket_idx] & MatClass_TwoSided);
            auto const sided = [two_sided](auto state) {
                if constexpr(std::is_same_v<decltype(state), gfx::cull_state>)
                    state.two_sided = two_sided;
                return state;
            };
            u8 const classes = bucket_idx < pass.bucket_classes.size()
                                   ? pass.bucket_classes[bucket_idx]
                                   : pass.material_classes;
            auto     call    = pass.command.call;
            bool const cut   = (classes & MatClass_Tessellated) != 0;
            if(cut)
                call.mode = gfx::drawing::primitive::patch;
            auto submit = [&](auto&... stages) {
                return m_api->submit(
                    {
                        .program       = pass.programs.for_classes(classes),
                        .vertices      = pass.command.vertices,
                        .render_target = target(),
                        .call          = call,
                        .data          = draw,
                    },
                    vertex_u,
                    fragment_u,
                    stages...,
                    buffers,
                    get_view_state(idx),
                    gfx::draw_buffer_t{.index = 0},
                    gfx::draw_buffer_t{.index = m_write_normals ? 1u : 0u},
                    samplers,
                    cube_slots,
                    sided(extra)...);
            };
            auto res = cut ? submit(tess_control_u, tess_eval_u, relief_samplers) : submit();
            if(res)
                cFatal("submit error: {}", std::get<1>(*res));
        }
    }

    template<typename... Args>
    void render_bsp_pass(
        Proxy&, u32 idx, f32 t, Pass const& pass, Args&&... extra)
    {
        using namespace typing::vector_types;

        if(!const_config::supports_splitscreen && idx != 0)
            return;
        if(idx >= m_players.size())
            return;

        auto        _ = m_api->debug().scope(pass.name);
        ProfContext __;

        auto const& player = view_of(idx);

        /* Step 1: Set up shared uniform state + buffers */
        auto vertex_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair{
                {"camera"sv, 1}, semantic::SpanOne(player.matrix)},
            get_renderflag_uniform());
        auto fragment_u = std::tuple_cat(gfx::make_uniform_list(
            typing::graphics::ShaderStage::Fragment,
            gfx::uniform_pair{
                {"camera_position", 21},
                semantic::SpanOne<const Vecf3>(player.position),
            },
            gfx::uniform_pair{
                {"time", 22},
                semantic::SpanOne<const f32>(t),
            },
            get_renderflag_uniform()),
            shadow_sampling(idx).uniforms(),
            mirror_uniforms(),
            ssr_uniforms());
        auto buffers = gfx::make_buffer_list(
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"MaterialProperties"sv, 1},
                pass.material_buffer,
                sizeof(materials::shader_data),
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"WorldProperties"sv, 2},
                m_resources.world_store->slice(0),
                0,
            },
            gfx::buffer_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"TransparentProperties"sv, 4},
                pass.transparent_buffer,
                sizeof(materials::transparent_data),
            });

        /* Step 2: Set up all the textures */
        std::vector<gfx::sampler_definition_t> samplers;
        setup_textures(samplers);
        if(m_shadows.valid() && m_render_params.shadows)
        {
            samplers.push_back(gleam::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"csm_atlas"sv, 15},
                m_shadows.sampler()});
            if(m_shadows.occluder_sampler())
                samplers.push_back(gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"csm_occluder_atlas"sv, 16},
                    m_shadows.occluder_sampler()});
            if(m_shadows.occluder_tiles_sampler())
                samplers.push_back(gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"csm_occluder_tiles"sv, 17},
                    m_shadows.occluder_tiles_sampler()});
        }
        add_mirror_sampler(samplers);
        add_ssr_samplers(samplers);
        add_gel_sampler(samplers);
        add_pack_samplers(samplers);
        auto cube_fallback = reflection_fallback(pass);

        for(size_t bucket_idx = 0; bucket_idx < pass.draws.size(); bucket_idx++)
        {
            auto const& draw = pass.draws[bucket_idx];
            auto cube_slots = reflection_slots(pass, bucket_idx, cube_fallback);
            /* Step 3: DRAW */
            auto res = m_api->submit(
                {
                    .program = pass.programs.for_classes(
                        bucket_idx < pass.bucket_classes.size()
                            ? pass.bucket_classes[bucket_idx]
                            : pass.material_classes),
                    .vertices      = pass.command.vertices,
                    .render_target = target(),
                    .call          = pass.command.call,
                    .data          = draw,
                },
                vertex_u,
                fragment_u,
                buffers,
                get_view_state(idx),
                gfx::draw_buffer_t{.index = 0},
                gfx::draw_buffer_t{.index = m_write_normals ? 1u : 0u},
                /* A reflection turns its faces around */
                gfx::cull_state{
                    .front_face = !m_in_mirror,
                },
                samplers,
                cube_slots,
                std::forward<Args&&>(extra)...);
            if(res)
                cFatal("submit error: {}", std::get<1>(*res));
        }
    }

    void render_debug_lines(Proxy& e)
    {
        if(m_api->workarounds().bugs.adreno)
            return;

        DebugMarkers* markers;
        e.subsystem(markers);
        if(!markers->available())
            return;

        ProfContext _;

        std::vector<gfx::draw_command::data_t> groups;
        RenderingParameters*                   params;
        e.subsystem(params);

        for(auto ent : e.template select<BspReference>())
        {
            if(!params->debug_portals && !params->debug_clusters)
                break;
            BspReference const& bsp_ = ent.template get<BspReference>();
            BSPItem const*      bsp  = get_bsp(bsp_.bsp);

            if(params->debug_portals)
            {
                groups.insert(
                    groups.end(), bsp->portals.begin(), bsp->portals.end());
            } else if(params->debug_clusters)
            {
                u32 cur = params->current_bsp_cluster;
                if(cur < bsp->clusters.size())
                {
                    for(auto const& sub : bsp->clusters[cur].sub)
                        if(sub.debug_color_idx < bsp->portals.size())
                            groups.push_back(bsp->portals[sub.debug_color_idx]);
                }
            }
        }
        for(auto ent : e.template select<DebugDraw>())
        {
            if(!params->debug_markers)
                continue;
            if(!params->debug_triggers && ent.tags() & ObjectTriggerVolume)
                continue;
            DebugDraw const& draw = ent.template get<DebugDraw>();
            if(draw.data.arrays.count == 0)
                continue;
            groups.push_back(draw.data);
            groups.back().instances.offset = draw.color_ptr;
        }

        markers->commit();

        u32 const vert_base  = markers->vert_region_base();
        u32 const color_base = markers->color_region_base();
        for(auto& group : groups)
        {
            group.arrays.offset += vert_base;
            group.instances.offset += color_base;
        }

        Matf4 debug_matrix =
            m_players.empty() ? glm::identity<Matf4>() : m_players[0].matrix;
        m_api->submit(
            {
                .program       = m_resources.debug_lines_pipeline,
                .vertices      = m_resources.debug_attr,
                .render_target = m_resources.offscreen,
                .call =
                    gfx::draw_command::call_spec_t{
                        .indexed = false,
                        .mode    = gfx::drawing::primitive::line_strip,
                    },
                .data = groups,
            },
            gfx::make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                gfx::uniform_pair{
                    {"camera"sv, 0}, semantic::SpanOne(debug_matrix)}),
            get_view_state(0));
    }

    /* The dynamic lights that matter most to the primary view */
    void upload_point_lights(Proxy& p)
    {
        auto const& scene = p.template subsystem<EffectScene>();
        auto&       world = m_resources.world;
        Vecf3 const eye   = m_players.empty() ? Vecf3{} : m_players[0].position;

        std::vector<EffectScene::light_t const*> lights;
        for(auto const& l : scene.lights)
            if(l.radius > 0.f && glm::dot(l.color, l.color) > 1e-4f &&
               glm::distance(l.position, eye) < l.radius + point_light_range)
                lights.push_back(&l);
        auto weight = [&eye](EffectScene::light_t const* l) {
            return (l->color.r + l->color.g + l->color.b) * l->radius /
                   (1.f + glm::distance(l->position, eye));
        };
        size_t const cap   = std::get<0>(m_api->api_version()) >= 4 ? materials::max_point_lights
                                                                    : materials::low_end_point_lights;
        size_t const count = std::min(lights.size(), cap);
        std::partial_sort(
            lights.begin(), lights.begin() + count, lights.end(),
            [&weight](auto a, auto b) { return weight(a) > weight(b); });
        /* One gel a frame: the strongest gelled light's */
        blam::tagref_t const* gel = nullptr;
        for(size_t i = 0; i < count && !gel; i++)
            gel = lights[i]->gel;
        m_gel_lit = gel && gel_for(p, *gel);
        for(size_t i = 0; i < count; i++)
        {
            auto const& l = *lights[i];
            bool const  spot =
                l.cos_cutoff > -.99f && glm::length(l.direction) > 0.f;
            bool const gelled = m_gel_lit && spot && l.gel && l.gel->tag_id == gel->tag_id;
            world.points[i] = {
                .position = Vecf4(l.position, l.radius),
                .color    = Vecf4(l.color, l.cos_falloff),
                .direction =
                    spot ? Vecf4(glm::normalize(l.direction), l.cos_cutoff)
                         : Vecf4(0.f, 0.f, 0.f, -1.f),
                .gel = Vecf4(gelled ? 1.f : 0.f, spot ? l.reach : 0.f, 0.f, 0.f),
            };
        }
        f32 const  sky_gain = hdr_gain(p, p.template subsystem<PostProcessParameters>().hdr_sky);
        bool const sky_changed = sky_gain != world.point_count.z;
        world.point_count.z    = sky_gain;
        bool const had = world.point_count.x > 0.f;
        world.point_count.x = static_cast<f32>(count);
        bool const fogged = refresh_fog_volumes(p, world);
        eye_fog(p);
        f32 const  in_fog = static_cast<f32>(m_eye_fog);
        bool const moved  = in_fog != world.point_count.y;
        world.point_count.y = in_fog;
        if(count == 0 && !had && !fogged && !moved && !sky_changed)
            return;
        auto mapped = m_resources.world_store->template map<materials::world_data>(0);
        if(!mapped.empty())
            mapped[0] = world;
        m_resources.world_store->unmap();
    }

    static constexpr f32 point_light_range = 60.f; /* wu past a light's radius */

    /* An HDR brightening, no further than the display goes now; 1 in SDR */
    f32 hdr_gain(Proxy& p, f32 gain)
    {
        auto const& post = p.template subsystem<PostProcessParameters>();
        if(post.hdr_headroom <= 0.f)
            return 1.f;
        auto* fb = p.template service<comp_app::GraphicsFramebuffer>();
        f32 const room = fb ? std::clamp(fb->hdr_headroom(), 1.f, post.hdr_headroom) : 1.f;
        return std::clamp(gain, 1.f, room);
    }
    i16                  m_eye_fog{-1}; /* The primary eye's cluster's fog plane */

    /* The eye's cluster names the one fog plane the frame is drawn with, as
     * Halo's does: clusters are not split by the planes, so fogging each by
     * its own seams where they meet. Returns the colour laid over
     * what is far from the eye and how much, by the eye's depth in it */
    std::optional<std::pair<Vecf3, f32>> eye_fog(Proxy& p)
    {
        m_eye_fog = -1;
        if(m_players.empty())
            return std::nullopt;
        auto const&    cache = p.template subsystem<BSPCache<Version>>();
        BSPItem const* bsp   = nullptr;
        for(auto const& [id, candidate] : cache.m_cache)
            if(candidate.valid() && candidate.section_idx == cache.active_section)
                bsp = &candidate;
        if(!bsp)
            return std::nullopt;
        Vecf3 const eye     = m_players[0].position;
        auto const  cluster = bsp->find_cluster_tree(eye);
        if(!cluster || *cluster >= bsp->clusters.size())
            return std::nullopt;
        i16 const plane_idx = bsp->clusters[*cluster].fog;
        if(plane_idx < 0 || static_cast<size_t>(plane_idx) >= bsp->fogs.size() ||
           !bsp->fogs[plane_idx].tag || bsp->fogs[plane_idx].planes.empty())
            return std::nullopt;
        m_eye_fog          = plane_idx;
        auto const& volume = bsp->fogs[plane_idx];
        f32         depth  = std::numeric_limits<f32>::max();
        for(auto const& plane : volume.planes)
            depth = std::min(depth, plane.w - glm::dot(Vecf3(plane), eye));
        if(depth <= 0.f)
            return std::nullopt;
        f32 const amount = volume.tag->maximum_density *
                           std::min(depth / std::max(volume.tag->opaque_depth, 1e-3f), 1.f);
        return std::pair{volume.tag->color, amount};
    }

    /* The active BSP's fog volumes into the world UBO; true when changed */
    bool refresh_fog_volumes(Proxy& p, materials::world_data& world)
    {
        auto const&    cache = p.template subsystem<BSPCache<Version>>();
        BSPItem const* bsp   = nullptr;
        for(auto const& [id, candidate] : cache.m_cache)
            if(candidate.valid() && candidate.section_idx == cache.active_section)
                bsp = &candidate;
        std::array<materials::fog_volume, materials::max_fog_volumes> fogs{};
        for(size_t i = 0; bsp && i < bsp->fogs.size() && i < fogs.size(); i++)
        {
            auto const& volume = bsp->fogs[i];
            if(!volume.tag || volume.planes.empty())
                continue;
            fogs[i].color  = Vecf4(volume.tag->color, volume.tag->maximum_density);
            fogs[i].params = Vecf4(
                volume.tag->opaque_distance,
                volume.tag->opaque_depth,
                static_cast<f32>(std::min(volume.planes.size(), materials::max_fog_planes)),
                static_cast<f32>(static_cast<u32>(volume.tag->flags)));
            for(size_t j = 0; j < volume.planes.size() && j < materials::max_fog_planes; j++)
                fogs[i].planes[j] = volume.planes[j];
        }
        bool changed = false;
        for(size_t i = 0; i < fogs.size(); i++)
            if(!(world.fogs[i] == fogs[i]))
            {
                world.fogs[i] = fogs[i];
                changed       = true;
            }
        return changed;
    }

    /* Particles, contrails and light volumes, over the world's transparents */
    void render_effects(Proxy& p, gfx::depth_extended_state const& depth)
    {
        using namespace std::string_view_literals;
        using typing::pixels::CompFmt;
        using typing::pixels::PixDesc;
        using typing::pixels::comp_flags;
        using typing::pixels::pix_fmt;

        auto const& scene = p.template subsystem<EffectScene>();
        /* A scene from before a map switch names the old map's bitmaps */
        if(scene.generation != p.template subsystem<BlamFiles<Version>>().load_generation ||
           p.template subsystem<LoadingStatus>().loaded_map != LoadingStatus::loaded)
            return;
        if(m_players.empty() ||
           (scene.sprites.empty() && scene.ribbons.empty() && scene.meshes.empty() &&
            scene.flares.empty() && scene.decals.empty()) ||
           !m_effects.load(*m_api))
            return;
        m_effects.effect_gain = hdr_gain(p, p.template subsystem<PostProcessParameters>().hdr_effects);
        m_effects.world       = m_render_params.render_fog ? &m_resources.world : nullptr;
        m_effects.interior    = m_render_params.interior;
        m_effects.build(
            scene,
            bitm_cache,
            m_players[0].position,
            p.template subsystem<BlamFiles<Version>>().load_generation);
        std::vector<typename EffectDrawer<Version>::viewer_t> viewers;
        for(auto const& player : m_players)
            viewers.push_back({
                .matrix = player.matrix,
                .seat   = player.seat_idx,
                .focal  = player.focal,
                .aspect = player.aspect,
            });
        m_effects.flare_gain = hdr_gain(p, p.template subsystem<PostProcessParameters>().hdr_flares);
        m_effects.build_flares(scene, bitm_cache, viewers);
        if(m_effects.vertices.empty())
            return;
        m_effects.upload();

        auto bucket = [this](PixDesc const& fmt) {
            return bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(fmt)
                .sampler;
        };
        auto etc2 = [&](typing::pixels::pix_flags flags) {
            return m_api->feature_info().texture.tex.gl.etc2
                       ? bucket(CompFmt(pix_fmt::ETC2, flags))
                       : bucket(CompFmt(pix_fmt::BCn, comp_flags::BC1));
        };
        auto const stage = typing::graphics::ShaderStage::Fragment;
        for(auto i : stl_types::range<u32>(m_players.size()))
        {
            auto const& player = m_players[i];
            Matf3 const to_world = glm::transpose(player.view);
            Vecf3 const right    = to_world * Vecf3{1.f, 0.f, 0.f};
            Vecf3 const up       = to_world * Vecf3{0.f, 1.f, 0.f};
            std::vector<typename EffectDrawer<Version>::batch_t> batches =
                m_effects.batches;
            if(i < m_effects.flare_batches.size() && m_effects.flare_batches[i].count)
                batches.push_back(m_effects.flare_batches[i]);
            for(auto const& batch : batches)
            {
                if(!batch.audience.sees(player.seat_idx))
                    continue;
                m_api->submit(
                    {
                        .program       = m_effects.program,
                        .vertices      = m_effects.array,
                        .render_target = m_resources.offscreen,
                        .call =
                            gfx::draw_command::call_spec_t{
                                .indexed = false,
                                .mode    = gfx::drawing::primitive::triangle,
                            },
                        .data = {{.arrays = {.count = batch.count, .offset = batch.offset}}},
                    },
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Vertex,
                        gfx::uniform_pair{{"camera"sv, 0}, semantic::SpanOne(player.matrix)},
                        gfx::uniform_pair{{"eye"sv, 1}, semantic::SpanOne(player.position)},
                        gfx::uniform_pair{{"cam_right"sv, 2}, semantic::SpanOne(right)},
                        gfx::uniform_pair{{"cam_up"sv, 3}, semantic::SpanOne(up)}),
                    gfx::make_uniform_list(
                        stage,
                        gfx::uniform_pair{{"blend_mode"sv, 4}, semantic::SpanOne(batch.mode)}),
                    gfx::make_sampler_list(
                        gleam::sampler_definition_t{
                            stage, {"source_bc1"sv, 0},
                            bucket(CompFmt(pix_fmt::BCn, comp_flags::BC1))},
                        gleam::sampler_definition_t{
                            stage, {"source_bc2"sv, 1},
                            bucket(CompFmt(pix_fmt::BCn, comp_flags::BC2))},
                        gleam::sampler_definition_t{
                            stage, {"source_bc3"sv, 2},
                            bucket(CompFmt(pix_fmt::BCn, comp_flags::BC3))},
                        gleam::sampler_definition_t{
                            stage, {"source_rgb565"sv, 3}, bucket(PixDesc(pix_fmt::RGB565))},
                        gleam::sampler_definition_t{
                            stage, {"source_r8"sv, 4}, bucket(PixDesc(pix_fmt::R8))},
                        gleam::sampler_definition_t{
                            stage, {"source_rg8"sv, 5}, bucket(PixDesc(pix_fmt::RG8))},
                        gleam::sampler_definition_t{
                            stage, {"source_rgba4"sv, 6}, bucket(PixDesc(pix_fmt::RGBA4))},
                        gleam::sampler_definition_t{
                            stage, {"source_rgba8"sv, 7}, bucket(PixDesc(pix_fmt::RGBA8))},
                        gleam::sampler_definition_t{
                            stage, {"source_etc2_rgb"sv, 8},
                            etc2(typing::pixels::pix_flags::RGB)},
                        gleam::sampler_definition_t{
                            stage, {"source_etc2_rgba"sv, 9},
                            etc2(typing::pixels::pix_flags::RGBA)},
                        gleam::sampler_definition_t{
                            stage, {"source_rgb5a1"sv, 10},
                            m_effects.rgb5a1_fmt
                                ? bucket(*m_effects.rgb5a1_fmt)
                                : bucket(CompFmt(pix_fmt::BCn, comp_flags::BC1))}),
                    gfx::blend_state{batch.blend},
                    gfx::depth_extended_state{depth},
                    get_view_state(i));
            }
        }
    }

    /* Every hook registered for `stage`, once per viewport */
    void run_hooks(
        Proxy& p, RenderHook::stage_t stage, gfx::stencil_state const& stencil = {})
    {
        RenderHook::reflections_t reflections;
        if(m_ssr.active())
            reflections = {m_ssr.prev_camera, m_ssr.params, m_ssr.color_sampler, m_ssr.depth_sampler};
        for(auto const& [at, hook] : p.template subsystem<RenderHooks>().hooks)
        {
            if(at != stage)
                continue;
            for(auto i : stl_types::range<u32>(m_players.size()))
                if(const_config::supports_splitscreen || i == 0)
                    hook->draw(
                        stage,
                        {
                            .seat     = m_players[i].seat_idx,
                            .camera   = m_players[i].matrix,
                            .position = m_players[i].position,
                            .target   = m_resources.offscreen,
                            .state    = get_view_state(i),
                            .stencil  = stencil,
                            .reflections = reflections,
                        });
        }
    }

    /* Blades by the cell, those far off with fewer rows */
    template<typename... Args>
    void render_grass(f32 wind_phase, Args&&... extra)
    {
        using grass_t = GrassField<Version>;
        using blade_t = typename grass_t::blade_t;
        using stage_t = typing::graphics::ShaderStage;

        if(m_grass.cells.empty())
            return;

        auto        _ = m_api->debug().scope("Grass");
        ProfContext __;

        if(!grass_program)
        {
            create_shaders(
                *m_api,
                std::array<shader_pair_t, 1>{{{
                    .vertex_file   = "grass"sv,
                    .fragment_file = "grass"sv,
                    .shader        = grass_program,
                }}});
            grass_vbo = m_api->alloc_buffer(gfx::buffers::vertex, RSCA::WriteOnly | RSCA::Streaming);
            grass_vbo->alloc();
            grass_vbo->commit(size_t{grass_t::slot_count} * grass_t::slot_blades * sizeof(blade_t));
            grass_vao = m_api->alloc_vertex_array();
            grass_vao->alloc();
            constexpr auto instanced = gfx::vertex_attribute::attribute_flags::instanced;
            for(auto attribute :
                {gfx::vertex_attribute::from_member(&blade_t::root).at(0),
                 gfx::vertex_attribute::from_member(&blade_t::chance, gfx::vertex_float_type).at(1),
                 gfx::vertex_attribute::from_member(&blade_t::maps, gfx::vertex_float_type).at(2),
                 gfx::vertex_attribute::from_member(&blade_t::light, gfx::vertex_float_type).at(3),
                 gfx::vertex_attribute::from_member(&blade_t::layers, gfx::vertex_float_type).at(4)})
                grass_vao->add(attribute.with_flags(instanced));
            grass_vao->set_buffer(gfx::buffers::vertex, grass_vbo, 0);
        }

        auto const sampler = [this](std::string_view name, i32 unit, generation_idx_t bitmap) {
            auto const& image = bitm_cache.find(bitmap)->second.image;
            return gfx::sampler_definition_t{
                stage_t::Vertex,
                {name, unit},
                bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(image.fmt, image.mip->type).sampler};
        };
        /* Four texels across the detail map: its average, no other's */
        f32 const average =
            std::max(std::log2(bitm_cache.find(m_grass.detail_bitm)->second.texel_count().x) - 2.f, 0.f);

        std::vector<gfx::sampler_definition_t> samplers{
            sampler("base_map"sv, 0, m_grass.base_bitm),
            sampler("detail_map"sv, 1, m_grass.detail_bitm),
            sampler("light_map"sv, 2, m_grass.light_bitm)};
        if(m_shadows.valid() && m_render_params.shadows)
        {
            samplers.push_back({stage_t::Fragment, {"csm_atlas"sv, 9}, m_shadows.sampler()});
            if(m_shadows.occluder_sampler())
                samplers.push_back({stage_t::Fragment, {"csm_occluder_atlas"sv, 10}, m_shadows.occluder_sampler()});
            if(m_shadows.occluder_tiles_sampler())
                samplers.push_back(
                    {stage_t::Fragment, {"csm_occluder_tiles"sv, 11}, m_shadows.occluder_tiles_sampler()});
        }
        Vecf4 const sun(glm::normalize(sun_direction()), 0.f);

        for(auto view : stl_types::range<u32>(m_players.size()))
        {
            auto const& player = m_players[view];
            f32 const   reach  = std::clamp(m_render_params.grass_distance, 1.f, 16.f);
            auto const  near   = m_grass.visible(player.position, player.matrix, reach, [this](u32 first, auto const& blades) {
                grass_vbo->update(first * sizeof(blade_t), semantic::Bytes::ofContainer(blades).view);
            });
            Vecf4 const eye(player.position, reach);
            Vecf4 const wind(wind_phase * glm::two_pi<f32>(), m_render_params.wind, 0.f, 0.f);
            for(u32 const rows : {3u, 1u})
            {
                std::vector<gfx::draw_command::data_t> draws;
                for(auto const& [away, cell] : near)
                    if((away < reach * .4f) == (rows > 1))
                    {
                        /* As grass.vert thins them */
                        f32 const share = m_render_params.grass_density *
                                          glm::mix(1.f, .2f, glm::smoothstep(.15f, .9f, away / reach));
                        draws.push_back({
                            .arrays    = {.count = rows * 2 + 1},
                            .instances = {
                                .count  = std::max(static_cast<u32>(static_cast<f32>(cell->count) * std::min(share, 1.f)), 1u),
                                .offset = static_cast<u32>(cell->slot) * grass_t::slot_blades}});
                    }
                if(draws.empty())
                    continue;
                Vecf4 const blade(
                    static_cast<f32>(rows), m_render_params.grass_height, m_render_params.grass_density, average);
                auto res = m_api->submit(
                    {
                        .program       = grass_program,
                        .vertices      = grass_vao,
                        .render_target = m_resources.offscreen,
                        .call          = {.instanced = true, .mode = gfx::drawing::primitive::triangle_strip},
                        .data          = std::move(draws),
                    },
                    gfx::make_uniform_list(
                        stage_t::Vertex,
                        gfx::uniform_pair{{"camera"sv, 0}, semantic::SpanOne(player.matrix)},
                        gfx::uniform_pair{{"eye"sv, 1}, semantic::SpanOne(eye)},
                        gfx::uniform_pair{{"blade"sv, 2}, semantic::SpanOne(blade)},
                        gfx::uniform_pair{{"wind"sv, 3}, semantic::SpanOne(wind)}),
                    std::tuple_cat(
                        gfx::make_uniform_list(
                            stage_t::Fragment,
                            gfx::uniform_pair{{"seen_from"sv, 4}, semantic::SpanOne(eye)},
                            gfx::uniform_pair{{"sun"sv, 5}, semantic::SpanOne(sun)},
                            get_renderflag_uniform()),
                        shadow_sampling(view).uniforms()),
                    gfx::make_buffer_list(gfx::buffer_definition_t{
                        stage_t::Fragment, {"WorldProperties"sv, 2}, m_resources.world_store->slice(0), 0}),
                    samplers,
                    get_view_state(view),
                    extra...);
                if(res)
                {
                    auto [err, msg] = *res;
                    cWarning("Failed to draw grass: {}: {}", gleam::detail::draw_error_to_string(err), msg);
                    return;
                }
            }
        }
    }

    /* Every viewport's sprites go into one upload, then one draw per
     * viewport and sprite plate */
    template<typename... Args>
    void render_detail_objects(Args&&... extra)
    {
        using vertex_t = typename DetailObjects<Version>::vertex_t;

        if(m_detail_objects.cells.empty())
            return;

        auto        _ = m_api->debug().scope("Detail objects");
        ProfContext __;

        if(!detail_program)
        {
            create_shaders(
                *m_api,
                std::array<shader_pair_t, 1>{{{
                    .vertex_file   = "detail_object"sv,
                    .fragment_file = "detail_object"sv,
                    .shader        = detail_program,
                }}});
            detail_vbo = m_api->alloc_buffer(
                gfx::buffers::vertex, RSCA::WriteOnly | RSCA::Streaming);
            detail_vbo->alloc();
            detail_vao = m_api->alloc_vertex_array();
            detail_vao->alloc();
            detail_vao->add(
                gfx::vertex_attribute::from_member(&vertex_t::position).at(0));
            detail_vao->add(
                gfx::vertex_attribute::from_member(&vertex_t::tex_coord).at(1));
            detail_vao->add(
                gfx::vertex_attribute::from_member(
                    &vertex_t::color, gfx::vertex_float_type)
                    .at(2));
            detail_vao->set_buffer(gfx::buffers::vertex, detail_vbo, 0);
        }

        struct draw_t
        {
            u32 view, group, offset, count;
        };

        std::vector<draw_t> draws;
        m_detail_vertices.clear();
        for(auto i : stl_types::range<u32>(m_players.size()))
        {
            m_detail_objects.build(m_players[i].position);
            for(auto const& [g, group] :
                stl_types::const_enumerate(m_detail_objects.groups))
            {
                if(group.vertices.empty())
                    continue;
                draws.push_back({
                    .view   = i,
                    .group  = static_cast<u32>(g),
                    .offset = static_cast<u32>(m_detail_vertices.size()),
                    .count  = static_cast<u32>(group.vertices.size()),
                });
                m_detail_vertices.insert(
                    m_detail_vertices.end(),
                    group.vertices.begin(),
                    group.vertices.end());
            }
        }
        if(draws.empty())
            return;
        detail_vbo->commit(
            semantic::Bytes::ofContainer(m_detail_vertices).view);

        for(auto const& draw : draws)
        {
            auto const& group = m_detail_objects.groups[draw.group];
            auto        item  = bitm_cache.find(group.bitmap);
            if(item == bitm_cache.m_cache.end())
                continue;
            auto const& image  = item->second.image;
            i32 const   source = static_cast<i32>(group.source);
            auto        res    = m_api->submit(
                {
                              .program       = detail_program,
                              .vertices      = detail_vao,
                              .render_target = m_resources.offscreen,
                              .call = {.mode = gfx::drawing::primitive::triangle},
                              .data =
                        {{.arrays =
                                        {.count = draw.count, .offset = draw.offset}}},
                },
                gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                                  {"camera"sv, 0},
                        semantic::SpanOne(m_players[draw.view].matrix)}),
                gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Fragment,
                    gfx::uniform_pair{
                                  {"texture_source"sv, 1},
                        semantic::SpanOne<const i32>(source)},
                    gfx::uniform_pair{
                                  {"bias"sv, 2},
                        semantic::SpanOne<const f32>(image.bias)}),
                gfx::make_sampler_list(
                    gfx::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                                  {"source"sv, 0},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                image.fmt, image.mip->type)
                            .sampler}),
                get_view_state(draw.view),
                std::forward<Args&&>(extra)...);
            if(res)
            {
                auto [err, msg] = *res;
                cWarning(
                    "Failed to draw detail objects: {}: {}",
                    gleam::detail::draw_error_to_string(err),
                    msg);
                return;
            }
        }
    }

    void upload_draw_lists(DrawListBuilder<Version> const& builder)
    {
        if(!m_api->feature_info().program.buffer_binding)
            return;

        ProfContext _("MeshRenderer::upload_draw_lists");

        std::vector<gleam::buffer_t*> discarded;
        auto                          upload = [&discarded](
                          gfx::buffer_slice_t const& target, auto const& src) {
            using value_type = typename std::decay_t<decltype(src)>::value_type;
            if(src.empty() || !target.valid())
                return;
            auto slice = target;
            if(auto* parent = slice.parent();
               std::find(discarded.begin(), discarded.end(), parent) ==
               discarded.end())
            {
                slice.discard_parent();
                discarded.push_back(parent);
            }
            slice.update(Span<const value_type>(src));
        };

        auto upload_set = [&upload](auto const& passes) {
            for(auto const& pass : passes)
            {
                upload(pass.material_buffer, pass.material_staging);
                upload(pass.transparent_buffer, pass.transparent_staging);
                upload(pass.matrix_buffer, pass.matrix_staging);
            }
        };

        for(u32 vp = 0; vp < builder.view_count(); vp++)
        {
            upload_set(builder.bsp_submit(vp));
            upload_set(builder.model_submit(vp));
        }

        if(!builder.bone_upload().empty())
            m_resources.bone_matrix_buf->update(
                0, Span<const Matf4>(builder.bone_upload()));
    }

    void start_restricted(Proxy& p, time_point const& time)
    {
        ProfContext _;

        if(m_cluster_events)
            m_cluster_events->poll();

        upload_draw_lists(p.template subsystem<DrawListBuilder<Version>>());
        {
            TexturePack const* pack;
            p.subsystem(pack);
            upload_heights(*pack);
        }

        /* Collect active local players sorted by seat_idx */
        m_players.clear();
        auto const cutscene = p.template subsystem<DrawListBuilder<Version>>().cutscene();
        for(auto const entity : p.template select<PlayerCamera, PlayerInfo>())
        {
            auto const& [cam, info] = entity.components();
            if(info.is_remote() || !cam.is_active() ||
               (cutscene && info.seat_idx != *cutscene))
                continue;
            m_players.push_back({
                .seat_idx = info.seat_idx,
                .matrix   = cam.matrix,
                .position = cam.drawn_eye,
                .rotation = glm::mat3_cast(
                    cam.cinematic ? cam.cinematic->rotation : cam.camera.rotation),
                .view     = Matf3(view_rotation(cam)),
                .focal    = 1.f / std::tan(glm::radians(cam.cinematic ? cam.cinematic->fov : cam.camera.fieldOfView) * .5f),
                .aspect   = cam.camera.aspect,
                .cinematic = cam.cinematic.has_value(),
                .scoped    = cam.scoped,
            });
        }
        std::sort(
            m_players.begin(),
            m_players.end(),
            [](auto const& a, auto const& b) {
                return a.seat_idx < b.seat_idx;
            });
        /* The menu's backdrop is one view, whoever joined a split screen game */
        if(auto const* map = p.template subsystem<BlamFiles<Version>>().container.map;
           map && map->map_type == blam::maptype_t::ui && m_players.size() > 1)
            m_players.resize(1);

        // Performance is terrible on Emscripten when updating every frame
        // We need a more efficient way to update the buffer in that case
        // Also we don't use this data when rendering using legacy codepath
        // We create our own batching there based on different rules

        RenderingParameters const* rendering_props;
        p.subsystem(rendering_props);

        if(rendering_props->debug_clear)
            m_resources.offscreen->clear(
                Vecf4(rendering_props->clear_color, 1.f));
        else
        {
            bool skybox_found{false};
            for(auto const& skybox : p.template select<WorldInfo>())
            {
                skybox_found           = true;
                WorldInfo const& world = skybox.template get<WorldInfo>();
                if(!world.skybox)
                    continue;
                /* The background lies beyond any fog the eye is in */
                Vecf3 clear = world.skybox->outdoor_fog.color;
                if(auto fog = eye_fog(p))
                    clear = glm::mix(clear, fog->first, fog->second);
                m_resources.offscreen->clear(Vecf4(clear, 1));
            }
            if(!skybox_found)
                m_resources.offscreen->clear(Vecf4{0, 0, 0, 1});
        }
        if(m_resources.normal)
            m_resources.offscreen->clear(Vecf4(0.f), 1);

        // Check if shaders are compiled
        do
        {
            LoadingStatus* loading_state;
            p.subsystem(loading_state);

            auto shader_state = m_resources.check_shaders_ready();
            if(shader_state.has_error())
            {
                /* Loading waits on these forever, so say why once */
                if(!std::exchange(m_shader_failed, true))
                    cWarning("Shader program failed, loading cannot finish: {}",
                             std::get<0>(shader_state.error()));
                return;
            }
            loading_state->set_shader_progress(
                shader_state.value().ready, shader_state.value().total);
            loading_state->check_all_loaded(true);
            if(loading_state->loading)
                return;
        } while(false);

        /* to_f32 gives seconds-since-epoch (~1.7e9). At that magnitude
         * float32 precision is ~128 s, so adjacent frames are identical
         * and UV animations freeze. Wrap to a shorter cycle. */
        f32 t = std::fmod(stl_types::chrono::to_f32(time), 3600.f);

        gfx::system& system       = p.template subsystem<gfx::system>();
        auto         render_timer = system.gpu_timer("MeshRenderer full pass");

        auto blend_for_pass = [](Passes pass) -> gfx::blend_state {
            switch(pass)
            {
            case Pass_SkyAdditive:
            case Pass_Additive:
            case Pass_FP_Additive:
                return {.additive = true};
            case Pass_SkyMultiply:
            case Pass_Multiply:
            case Pass_FP_Multiply:
                return {.multiply = true};
            case Pass_Max:
            case Pass_FP_Max:
                return {.maximum = true};
            case Pass_Water:
                return {.additive = true};
            default:
                return {};
            }
        };

        upload_point_lights(p);

        /* Primary player is always the first one (seat_idx == 0) */
        u32 primary_player = 0;

        /* Read-only view of what the builder produced this frame */
        auto const& builder = p.template subsystem<DrawListBuilder<Version>>();

        // Opaque world geometry — all players, depth write + stencil write.
        gfx::stencil_state opaque_stencil{
            .depth_pass = gfx::stencil_state::operation_t::write,
            .mask       = 0x1,
            .reference  = 0x1,
        };
        gfx::cull_state cull_front{
            .front_face = true,
        };
        render_shadows(p, builder);
        render_mirror(p, t, builder, opaque_stencil, blend_for_pass);
        bool const depth_first = render_depth(builder);
        m_write_normals = m_resources.normal != nullptr;
        for(i32 pi = Pass_Opaque; pi <= Pass_LastOpaque; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            for(auto i : stl_types::range<u32>(m_players.size()))
            {
                if(!depth_first)
                    render_bsp_pass(
                        p, i, t, builder.bsp_submit(i)[pass], opaque_stencil);
                render_pass(
                    p,
                    i,
                    t,
                    builder.model_submit(i)[pass],
                    opaque_stencil,
                    cull_front);
            }
        }
        for(i32 pi = Pass_Opaque; depth_first && pi <= Pass_LastOpaque; ++pi)
            for(auto i : stl_types::range<u32>(m_players.size()))
                render_bsp_pass(p, i, t, builder.bsp_submit(i)[static_cast<Passes>(pi)], opaque_stencil);

        // Grass of the resident section, alpha tested
        auto const& container = p.template subsystem<BlamFiles<Version>>().container;
        /* A client with no map yet has no tag index to ask */
        m_detail_objects.update(
            bsp_cache,
            bitm_cache,
            container.map && container.tags ? container.scenario().value_or(nullptr)
                                             : nullptr);
        m_write_normals = false;
        render_detail_objects(opaque_stencil);
        if(m_render_params.grass && m_api->feature_info().draw.base_instance)
        {
            m_grass.update(bsp_cache, bitm_cache, p.template subsystem<ShaderCache<Version>>());
            render_grass(static_cast<f32>(builder.m_wind_phase) / 65536.f, opaque_stencil);
        }
        run_hooks(p, RenderHook::AfterOpaque, opaque_stencil);
        /* Halo 2/3 run their own over the normals they fill */
        if(container.map)
            render_ssao();
        capture_ssr();

        // Special case for 3 players; black out the 4th quadrant
        if(m_players.size() == 3 && !compile_info::platform::is_emscripten)
        {
            ScreenClear* clear;
            p.subsystem(clear);

            while(!meow_tex)
            {
                auto pause_tex =
                    ktx::load_from("textures/meow.0.etc2"_rsc.data());
                if(!pause_tex)
                {
                    cWarning("Failed to load blanking texture");
                    break;
                }
                auto        meow_data = std::move(pause_tex.value());
                auto const& meow_size = meow_data.mips.at(0).size;
                meow_tex              = m_api->alloc_texture(
                    gfx::textures::d2,
                    CompFmt(
                        comp_app::pix_fmt::ETC2, typing::pixels::pix_flags::RG),
                    1);
                meow_tex->alloc(size_3d<u32>{meow_size.x, meow_size.y, 1u});
                meow_tex->upload(
                    meow_data.mips.at(0).data,
                    Veci2{},
                    Veci2{meow_size.x, meow_size.y});
                meow_sampler = meow_tex->sampler();
                meow_sampler->alloc();
                meow_sampler->set_edge_policy(
                    1, typing::WrapPolicy::MirrorClamp);
                meow_tex->set_swizzle(
                    gfx::textures::swizzle_t::red,
                    gfx::textures::swizzle_t::red,
                    gfx::textures::swizzle_t::red,
                    gfx::textures::swizzle_t::alpha);
                break;
            }

            auto size =
                p.template service<comp_app::GraphicsFramebuffer>()->size();
            clear->extra_quads.push_back({
                .position    = Vecf2(size.w / 2.f, 0),
                .size        = Vecf2(size.w / 2.f, size.h / 2.f),
                .atlas_scale = Vecf2{1.f, -1.f},
                .sampler     = meow_sampler,
            });
        }

        {
            gfx::depth_extended_state sky_depth{.depth_write = false};
            m_sky_pass = true;
            for(i32 pi = Pass_SkyOpaque; pi <= Pass_LastSky; ++pi)
            {
                auto pass  = static_cast<Passes>(pi);
                auto blend = blend_for_pass(pass);
                for(auto i : stl_types::range<u32>(m_players.size()))
                    render_pass(
                        p,
                        i,
                        t,
                        builder.model_submit(i)[pass],
                        blend,
                        sky_depth);
            }
            m_sky_pass = false;
        }

        run_hooks(p, RenderHook::AfterSky);

        // Transparent world geometry — primary player, no depth write.
        gfx::depth_extended_state transparent_depth{.depth_write = false};
        for(i32 pi = Pass_LastOpaque + 1; m_render_params.render_transparent && pi <= Pass_Max; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            for(auto i : stl_types::range<u32>(m_players.size()))
            {
                if(pass == Pass_Water)
                {
                    m_water_modulate = true;
                    render_pass(
                        p,
                        i,
                        t,
                        builder.model_submit(i)[pass],
                        gfx::blend_state{.multiply = true},
                        transparent_depth);
                    render_bsp_pass(
                        p,
                        i,
                        t,
                        builder.bsp_submit(i)[pass],
                        gfx::blend_state{.multiply = true},
                        transparent_depth);
                    m_water_modulate = false;
                }
                auto blend = blend_for_pass(pass);
                render_pass(
                    p,
                    i,
                    t,
                    builder.model_submit(i)[pass],
                    blend,
                    transparent_depth);
                render_bsp_pass(
                    p,
                    i,
                    t,
                    builder.bsp_submit(i)[pass],
                    blend,
                    transparent_depth);
            }
        }

        run_hooks(p, RenderHook::AfterTransparent);
        if(m_render_params.render_transparent)
            render_effects(p, transparent_depth);

        /* Only camouflage reads the copy of the scene */
        auto has_draws = [](Pass const& pass) {
            return std::any_of(pass.draws.begin(), pass.draws.end(), [](auto const& d) { return !d.empty(); });
        };
        bool camouflage = false;
        for(auto i : stl_types::range<u32>(m_players.size()))
            camouflage = camouflage || has_draws(builder.model_submit(i)[Pass_Postprocess]) ||
                         has_draws(builder.model_submit(i)[Pass_FP_Postprocess]);
        if(camouflage)
        {
            if(!postprocess_tex)
            {
                postprocess_tex = m_api->alloc_texture(
                    gfx::textures::d2,
                    m_resources.color->m_format,
                    1);
                postprocess_sampler = postprocess_tex->sampler();
                postprocess_sampler->alloc();
            }
            /* Width and height only: the depths differ */
            auto const post_size = m_resources.color->size();
            auto const have      = postprocess_tex->size();
            if(have.w != post_size.w || have.h != post_size.h)
                postprocess_tex->alloc({post_size.w, post_size.h, 1});
            m_api->perform_copy(m_resources.color, postprocess_tex);
        }

        PostProcessParameters const* postproc;
        p.subsystem(postproc);

        /* Camo reads the scene as it was before first-person */
        auto render_camo = [&](Passes pass) {
            m_first_person = pass_is_first_person(pass);
            for(auto i : stl_types::range<u32>(m_players.size()))
            {
                /* UV units of displacement at the silhouette. */
                render_pass(
                    p,
                    i,
                    t,
                    builder.model_submit(i)[pass],
                    transparent_depth,
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Fragment,
                        gfx::uniform_pair{
                            gfx::uniform_key{"camo_scale"sv, 24},
                            semantic::SpanOne(postproc->camo_scale)
                        }),
                    gfx::make_sampler_list(
                        gfx::sampler_definition_t{
                            typing::graphics::ShaderStage::Fragment,
                            gfx::uniform_key{"source_scene"sv, 12},
                            postprocess_sampler,
                        }));
            }
            m_first_person = false;
        };

        if(camouflage)
            render_camo(Pass_Postprocess);

        // First-person models, each seat only draws its own
        m_first_person = true;
        for(i32 pi = Pass_FP_Opaque; pi <= Pass_LastFP; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            for(auto i : stl_types::range<u32>(m_players.size()))
            {
                if(m_players[i].cinematic || m_players[i].scoped)
                    continue;
                if(pass == Pass_FP_Opaque)
                    render_pass(
                        p,
                        i,
                        t,
                        builder.model_submit(i)[pass],
                        opaque_stencil,
                        cull_front);
                else
                    render_pass(
                        p,
                        i,
                        t,
                        builder.model_submit(i)[pass],
                        blend_for_pass(pass),
                        transparent_depth);
            }
        }
        m_first_person = false;

        if(camouflage)
            render_camo(Pass_FP_Postprocess);

        render_debug_lines(p);
    }

    /* Occlusion of the opaque world from its depth and normals, multiplied
     * into the scene before the sky and transparents */
    void render_ssao()
    {
        if(m_players.size() != 1)
            return;
        m_ssao.draw(
            *m_api, m_resources, m_resources.bsp_attr, m_render_params,
            {.camera = m_players[0].matrix, .eye = m_players[0].position});
    }

    /* Seat 0's reflection through a live mirror's plane, into a target at a
     * fraction of the screen: the world above the mirror, the sky and what
     * is drawn over them */
    template<typename Stencil, typename BlendFor>
    void render_mirror(
        Proxy&                          p,
        f32                             t,
        DrawListBuilder<Version> const& builder,
        Stencil&                        opaque_stencil,
        BlendFor&&                      blend_for_pass)
    {
        auto const& mirror = m_render_params.mirror;
        auto const  view   = builder.mirror_view();
        m_mirror_screen    = Vecf4(0.f);
        /* Adreno 3xx shaders go without the mirror's clip, see MIRROR_CLIP */
        if(!mirror || !view || m_players.size() != 1 || !screen_samplers(*m_api) ||
           m_api->workarounds().bugs.adreno_3xx)
            return;
        auto _ = m_api->debug().scope("Mirror");

        auto const  full = m_resources.offscreen_size;
        Veci2 const size(
            std::max(
                1, static_cast<i32>(full.x * m_render_params.mirror_scale)),
            std::max(
                1, static_cast<i32>(full.y * m_render_params.mirror_scale)));
        if(!m_mirror_rt)
        {
            m_mirror_rt    = m_api->alloc_rendertarget();
            m_mirror_color = m_api->alloc_texture(
                gfx::textures::d2, m_resources.color->m_format, 1);
            m_mirror_depth = m_api->alloc_texture(
                gfx::textures::d2, m_resources.depth->m_format, 1);
            m_mirror_rt->alloc();
            m_mirror_sampler = m_mirror_color->sampler();
            m_mirror_sampler->alloc();
        }
        if(size != m_mirror_size)
        {
            using gfx::render_targets::attachment;
            m_mirror_color->alloc(
                size_3d<u32>{
                    static_cast<u32>(size.x), static_cast<u32>(size.y)});
            m_mirror_depth->alloc(
                size_3d<u32>{
                    static_cast<u32>(size.x), static_cast<u32>(size.y)});
            m_mirror_rt->attach(attachment::color, *m_mirror_color, 0);
            m_mirror_rt->attach(attachment::depth, *m_mirror_depth, 0);
            m_mirror_rt->resize({0, 0, size.x, size.y});
            m_mirror_size = size;
        }

        Vecf3 const n(mirror->plane);
        Matf3 const flip         = Matf3(1.f) - 2.f * glm::outerProduct(n, n);
        m_mirror_player          = m_players[0];
        m_mirror_player.matrix   = mirror->mvp;
        m_mirror_player.position = mirror->eye;
        m_mirror_player.rotation = flip * m_players[0].rotation;
        m_mirror_plane           = mirror->plane;
        m_mirror_rt->clear(Vecf4(0, 0, 0, 1));
        m_mirror_rt->clear(0.0); /* Reversed depth */

        m_in_mirror = true;
        for(i32 pi = Pass_Opaque; pi <= Pass_LastOpaque; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            render_bsp_pass(
                p, 0, t, builder.bsp_submit(*view)[pass], opaque_stencil);
            render_pass(
                p,
                0,
                t,
                builder.model_submit(*view)[pass],
                opaque_stencil,
                gfx::cull_state{.front_face = false});
        }
        gfx::depth_extended_state sky_depth{.depth_write = false};
        m_sky_pass = true;
        for(i32 pi = Pass_SkyOpaque; pi <= Pass_LastSky; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            render_pass(
                p,
                0,
                t,
                builder.model_submit(*view)[pass],
                blend_for_pass(pass),
                sky_depth);
        }
        m_sky_pass = false;
        /* Holograms and glass over the floor, as the views draw them */
        gfx::depth_extended_state transparent_depth{.depth_write = false};
        for(i32 pi = Pass_LastOpaque + 1; pi <= Pass_Max; ++pi)
        {
            auto pass = static_cast<Passes>(pi);
            if(pass == Pass_Water)
            {
                m_water_modulate = true;
                render_pass(p, 0, t, builder.model_submit(*view)[pass], gfx::blend_state{.multiply = true}, transparent_depth);
                render_bsp_pass(p, 0, t, builder.bsp_submit(*view)[pass], gfx::blend_state{.multiply = true}, transparent_depth);
                m_water_modulate = false;
            }
            render_pass(p, 0, t, builder.model_submit(*view)[pass], blend_for_pass(pass), transparent_depth);
            render_bsp_pass(p, 0, t, builder.bsp_submit(*view)[pass], blend_for_pass(pass), transparent_depth);
        }
        m_in_mirror = false;

        m_mirror_plane  = Vecf4(0.f);
        m_mirror_screen = Vecf4(1.f / full.x, 1.f / full.y, 1.f, 0.f);
    }

    bool m_shader_failed{false};
};

template<typename Ver = blam::xbox_version_t>
struct LegacyMeshRenderer
    : compo::RestrictedSubsystem<
          LegacyMeshRenderer<Ver>,
          LegacyMeshRendererManifest<Ver>>
{
    using type  = LegacyMeshRenderer<Ver>;
    using Proxy = compo::proxy_of<LegacyMeshRendererManifest<Ver>>;

    LegacyMeshRenderer()
    {
        /* Where MeshRenderer runs, so it overlaps the physics step */
        this->priority = 3072;
    }

    struct LegacyBatch
    {
        gfx::draw_command::call_spec_t         call;
        std::vector<gfx::draw_command::data_t> data;
        std::shared_ptr<gfx::texture_t>        lightmap;
        std::shared_ptr<gfx::sampler_t>        lightmap_sampler;
        std::vector<gfx::texture_t*>           base_map;
        std::shared_ptr<gfx::sampler_t>        base_sampler;
        std::vector<Vecf2>                     base_map_scale;
        std::vector<gfx::texture_t*>           micro_map;
        std::shared_ptr<gfx::sampler_t>        micro_sampler;
        std::vector<Vecf2>                     micro_map_scale;
        f32                                    micro_mix{1.f}; /*!< 0: no micro map */
    };

    EffectDrawer<Ver> m_effects;

    bool m_lightmaps{true}; /*!< Off: the BSP drawn unlit, as a workaround */

    LegacyMaterials<Ver> m_materials;
    std::vector<u16>     m_bsp_indices; /*!< This frame's visible BSP chunks, by group */

    /*! GL ES 2 has no base vertex: each chunk is a draw of its own. Chunks
     *  sharing a vertex block become one draw, indexed from m_bsp_indices */
    void merge_bsp_chunks(BlamResources const& resources, std::vector<gfx::draw_command::data_t>& data)
    {
        std::stable_sort(data.begin(), data.end(), [](auto const& a, auto const& b) {
            return a.elements.vertex_offset < b.elements.vertex_offset;
        });
        std::vector<gfx::draw_command::data_t> merged;
        for(auto const& chunk : data)
        {
            size_t const first = chunk.elements.offset / sizeof(u16);
            if(first + chunk.elements.count > resources.bsp_indices.size())
                continue;
            if(merged.empty() || merged.back().elements.vertex_offset != chunk.elements.vertex_offset)
            {
                merged.push_back(chunk);
                merged.back().elements.count  = 0;
                merged.back().elements.offset = m_bsp_indices.size() * sizeof(u16);
            }
            auto const from = resources.bsp_indices.begin() + static_cast<std::ptrdiff_t>(first);
            m_bsp_indices.insert(m_bsp_indices.end(), from, from + chunk.elements.count);
            merged.back().elements.count += chunk.elements.count;
        }
        data = std::move(merged);
    }

    struct skinning_t
    {
        u32 offset{0};
        u32 rows{0};
    };

    std::map<u64, skinning_t> m_skinned_parents;
    std::vector<Vecf4>        m_bone_rows;
    std::vector<Matf4>        m_pose;

    /* An animating object's bones as affine rows with its transform folded
     * in, posed once per frame. Null when it has nothing to skin with. */
    skinning_t const* skin(
        Proxy& p, ModelCache<Ver>& cache, u64 parent, Model const& mod)
    {
        if(auto it = m_skinned_parents.find(parent);
           it != m_skinned_parents.end())
            return it->second.rows ? &it->second : nullptr;
        skinning_t& out  = m_skinned_parents[parent];
        auto const* anim = p.template get<AnimationPlayback>(parent);
        if(!anim || !anim->animating())
            return nullptr;
        u32 const bones = cache.bone_count(mod.model);
        if(bones == 0 || bones > m_materials.max_bones)
            return nullptr;
        ProfContext _("legacy_render: Skinning pose");
        m_pose.assign(bones, Matf4(1));
        cache.evaluate_pose(
            mod.model,
            *anim,
            semantic::Span<Matf4>(m_pose.data(), bones),
            anim->lookahead);
        out.offset = static_cast<u32>(m_bone_rows.size());
        out.rows   = bones * 3;
        Matf4a const transform(mod.transform);
        for(auto const& bone : m_pose)
        {
            Matf4a const m = transform * Matf4a(bone);
            for(auto r : stl_types::range<u32>(3))
                m_bone_rows.push_back(
                    Vecf4(m[0][r], m[1][r], m[2][r], m[3][r]));
        }
        return &out;
    }

    void start_restricted(Proxy& p, time_point const& time)
    {
        f32 t = std::fmod(stl_types::chrono::to_f32(time), 3600.f);
        legacy_render(p, t, time);
        if(p.template subsystem<RenderingParameters>().legacy_enhanced)
            render_effects(p);
    }

    /* Particles, contrails, decals and lens flares for the first player */
    void render_effects(Proxy& p)
    {
        using namespace std::string_view_literals;
        using typing::vector_types::Vecd2;
        using effect_drawer = EffectDrawer<Ver>;

        auto const& scene = p.template subsystem<EffectScene>();
        if(scene.generation !=
               p.template subsystem<BlamFiles<Ver>>().load_generation ||
           p.template subsystem<LoadingStatus>().loaded_map !=
               LoadingStatus::loaded)
            return;
        if(scene.sprites.empty() && scene.ribbons.empty() && scene.meshes.empty() &&
           scene.flares.empty() && scene.decals.empty())
            return;

        PlayerCamera const* cam{};
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, camera] = player.components();
            if(info.seat_idx == 0)
                cam = &camera;
        }
        gfx::system& api = p.template subsystem<gfx::system>();
        if(!cam || !m_effects.load_legacy(api))
            return;

        ProfContext       _;
        BitmapCache<Ver>& bitm_cache = p.template subsystem<BitmapCache<Ver>>();
        Vecf3 const       eye        = cam->drawn_eye;
        m_effects.world    = p.template subsystem<RenderingParameters>().render_fog
                                 ? &p.template subsystem<BlamResources>().world
                                 : nullptr;
        m_effects.interior = p.template subsystem<RenderingParameters>().interior;
        m_effects.build(
            scene,
            bitm_cache,
            eye,
            p.template subsystem<BlamFiles<Ver>>().load_generation,
            0u);
        m_effects.build_flares(
            scene,
            bitm_cache,
            {{
                .matrix = cam->matrix,
                .seat   = 0,
                .focal =
                    1.f / std::tan(glm::radians(cam->camera.fieldOfView) * .5f),
                .aspect = cam->camera.aspect,
            }});
        if(m_effects.vertices.empty())
            return;
        m_effects.group_by_texture();
        m_effects.upload();

        std::vector<typename effect_drawer::texture_run_t> runs;
        for(auto const& batch : m_effects.batches)
            effect_drawer::split_by_texture(m_effects.vertices, batch, runs);
        for(auto const& batch : m_effects.flare_batches)
            effect_drawer::split_by_texture(m_effects.vertices, batch, runs);

#if GLEAM_MAX_VERSION >= 0x300 || GLEAM_MAX_VERSION_ES >= 0x300
        f32 const la_textures = 0.f;
#else
        /* Without RG textures, two-channel images upload as luminance-alpha */
        f32 const la_textures =
            api.feature_info().texture.tex.ext.rg8 ? 0.f : 1.f;
#endif
        Matf3 const to_world  = glm::transpose(Matf3(view_rotation(*cam)));
        Vecf3 const right     = to_world * Vecf3{1.f, 0.f, 0.f};
        Vecf3 const up        = to_world * Vecf3{0.f, 1.f, 0.f};
        auto const  stage     = typing::graphics::ShaderStage::Fragment;
        auto const& resources = p.template subsystem<BlamResources>();

        for(auto const& run : runs)
        {
            std::shared_ptr<gfx::sampler_t> sampler;
            Vecf2                           texel_count{1.f, 1.f};
            if(run.format != 0)
            {
                auto const& fmt =
                    m_effects.formats[run.format % m_effects.formats.size()];
                if(!fmt)
                    continue;
                auto bucket =
                    bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(
                        *fmt);
                auto sub =
                    bucket.template texture_as<gfx::compat::texture_2da_t>()
                        .subtexture(run.layer);
                if(!sub)
                    continue;
                sampler = bucket.sampler;
                sampler->rebind(sub);
                if(auto it = m_effects.rgb5a1_texels.find(run.layer);
                   run.format == effect_drawer::rgb5a1_code &&
                   it != m_effects.rgb5a1_texels.end())
                    texel_count = it->second;
            } else
            {
                /* Untextured glow: the shader ignores the sampler */
                for(auto const& other : m_effects.formats)
                    if(other)
                    {
                        sampler = bitm_cache
                                      .template get_bucket<
                                          gfx::compat::texture_2da_t>(*other)
                                      .sampler;
                        break;
                    }
                if(!sampler)
                    continue;
            }

            /* GL_MAX is not core in ES2 */
            gfx::blend_state blend = run.batch.blend;
            if(blend.maximum)
                blend = {.additive = true};
            f32 const format = static_cast<f32>(run.format);

            api.submit(
                {
                    .program       = m_effects.program,
                    .vertices      = m_effects.array,
                    .render_target = resources.offscreen,
                    .call =
                        gfx::draw_command::call_spec_t{
                            .indexed = false,
                            .mode    = gfx::drawing::primitive::triangle,
                        },
                    .data =
                        {{.arrays =
                              {.count  = run.batch.count,
                               .offset = run.batch.offset}}},
                },
                gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"camera"sv}, semantic::SpanOne(cam->matrix)},
                    gfx::uniform_pair{{"eye"sv}, semantic::SpanOne(eye)},
                    gfx::uniform_pair{
                        {"cam_right"sv}, semantic::SpanOne(right)},
                    gfx::uniform_pair{{"cam_up"sv}, semantic::SpanOne(up)}),
                gfx::make_uniform_list(
                    stage,
                    gfx::uniform_pair{{"format"sv}, semantic::SpanOne(format)},
                    gfx::uniform_pair{
                        {"blend_mode"sv}, semantic::SpanOne(run.batch.mode)},
                    gfx::uniform_pair{
                        {"la_textures"sv}, semantic::SpanOne(la_textures)},
                    gfx::uniform_pair{
                        {"texel_count"sv}, semantic::SpanOne(texel_count)}),
                gfx::make_sampler_list(
                    gleam::sampler_definition_t{
                        stage, {"source"sv, 0}, sampler}),
                gfx::blend_state{blend},
                gfx::depth_extended_state{.depth_write = false},
                gfx::view_state{
                    .depth =
                        gfx::depth_state{
                            .range    = Vecd2{0.0, 1.0},
                            .reversed = true,
                        },
                });
        }
    }

    using legacy_materials = LegacyMaterials<Ver>;

    static constexpr double first_person_depth = 0.98;

    static bool pass_is_opaque(Passes pass)
    {
        return pass == Pass_Opaque || pass == Pass_Alphatest ||
               pass == Pass_FP_Opaque;
    }

    static bool pass_is_sky(Passes pass)
    {
        return pass >= Pass_SkyOpaque && pass <= Pass_LastSky;
    }

    /* Opaque passes write depth; the sky draws behind everything and
     * first-person in front of it, the rest blends like MeshRenderer, GL_MAX
     * being additive on ES2 */
    template<typename... Lists>
    static void submit_pass(
        gfx::api&                api,
        gfx::draw_command const& cmd,
        Passes                   pass,
        bool                     strict,
        bool                     two_sided,
        Lists&... lists)
    {
        using typing::vector_types::Vecd2;
        Vecd2 const range = pass_is_first_person(pass)
                                ? Vecd2{first_person_depth, 1.0}
                                : Vecd2{0.0, 1.0};
        if(pass_is_opaque(pass))
        {
            api.submit(
                cmd,
                lists...,
                gfx::cull_state{.front_face = true, .two_sided = two_sided},
                gfx::view_state{
                    .depth =
                        gfx::depth_state{
                            .range          = range,
                            .reversed       = true,
                            .strict_greater = strict,
                        },
                });
            return;
        }
        gfx::blend_state blend{};
        switch(pass)
        {
        case Pass_SkyAdditive:
        case Pass_Additive:
        case Pass_Max:
        case Pass_FP_Additive:
        case Pass_FP_Max:
            blend = {.additive = true};
            break;
        case Pass_SkyMultiply:
        case Pass_Multiply:
        case Pass_FP_Multiply:
            blend = {.multiply = true};
            break;
        default:
            break;
        }
        bool const sky = pass_is_sky(pass);
        api.submit(
            cmd,
            lists...,
            blend,
            gfx::view_state{
                .depth =
                    gfx::depth_state{
                        .range          = sky ? Vecd2{0.0, 0.0} : range,
                        .reversed       = true,
                        .strict_greater = false,
                    },
            },
            gfx::depth_extended_state{.depth_write = false});
    }

    /* One material, any geometry: the uniforms every variant may read */
    template<typename GeometryList>
    void draw_material(
        typename legacy_materials::frame_t const&    frame,
        typename legacy_materials::material_t const& mat,
        typename legacy_materials::map_t const&      light,
        typename legacy_materials::geometry_t        kind,
        std::shared_ptr<gfx::vertex_array_t> const&  vertices,
        gfx::draw_command::call_spec_t const&        call,
        std::vector<gfx::draw_command::data_t>       data,
        Passes                                       pass,
        GeometryList&                                geometry,
        std::array<u32, 4> const                     own_colors = {},
        std::span<const std::byte>                   client_elements = {})
    {
        using map_t = typename legacy_materials::map_t;

        map_t const lightmap = mat.lit && m_lightmaps ? light : map_t{};
        auto const& program =
            m_materials.program_for(frame, mat, kind, lightmap);
        if(!program)
            return;

        bool const  senv = mat.data.material.material == materials::id::senv ||
                          mat.data.material.material == materials::id::spla;
        auto const& in   = mat.data.material.inputs;
        Vecf4 const perpendicular = senv ? in[0] : in[1];
        Vecf4 const parallel      = senv ? in[1] : in[2];
        Vecf4 const plasma(
            mat.data.material.inputs1,
            std::fmod(std::chrono::duration<f32>(frame.time.time_since_epoch()).count(), 600.f),
            0.f);
        f32 const   brightness    = mat.data.material.inputs1[0];
        /* Alpha names the change colour's source A..D; the object's own wins */
        Vecf4 change_color = in[0];
        {
            i32 const src  = static_cast<i32>(change_color.a + .5f) - 1;
            change_color.a = change_color.a > .5f ? 1.f : 0.f;
            if(src >= 0 && src < 4 && (own_colors[src] >> 24) != 0)
            {
                u32 const own = own_colors[src];
                change_color  = Vecf4(
                    Vecf3(own & 0xffu, (own >> 8) & 0xffu, (own >> 16) & 0xffu) / 255.f, 1.f);
            }
        }
        std::array<Vecf4, legacy_materials::transparent_stages> color0{};
        for(u32 i = 0; i < color0.size(); i++)
            color0[i] = mat.transparent.stages[i].color0;

        auto vertex_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair{
                {"camera"sv}, semantic::SpanOne<const Matf4>(frame.camera)},
            gfx::uniform_pair{
                {"eye"sv}, semantic::SpanOne<const Vecf3>(frame.eye)},
            gfx::uniform_pair{
                {"map_uv"sv},
                semantic::Span<const Vecf4>(
                    mat.map_uv.data(), mat.map_uv.size())},
            gfx::uniform_pair{
                {"key_light"sv},
                semantic::SpanOne<const Vecf3>(frame.key_light)},
            gfx::uniform_pair{
                {"ambient"sv}, semantic::SpanOne<const Vecf3>(frame.ambient)},
            gfx::uniform_pair{
                {"inflate"sv}, semantic::SpanOne<const f32>(mat.inflate)},
            gfx::uniform_pair{
                {"sky_lights"sv},
                semantic::Span<const Vecf4>(
                    frame.lights.data(), frame.lights.size())});
        auto fragment_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Fragment,
            gfx::uniform_pair{
                {"perpendicular"sv},
                semantic::SpanOne<const Vecf4>(perpendicular)},
            gfx::uniform_pair{
                {"parallel"sv}, semantic::SpanOne<const Vecf4>(parallel)},
            gfx::uniform_pair{
                {"plasma"sv}, semantic::SpanOne<const Vecf4>(plasma)},
            gfx::uniform_pair{
                {"lightmap_brightness"sv},
                semantic::SpanOne<const f32>(brightness)},
            gfx::uniform_pair{
                {"self_illum"sv}, semantic::Span<const Vecf4>(&in[3], 3)},
            gfx::uniform_pair{
                {"change_color"sv}, semantic::SpanOne<const Vecf4>(change_color)},
            gfx::uniform_pair{
                {"color0"sv},
                semantic::Span<const Vecf4>(color0.data(), color0.size())},
            gfx::uniform_pair{
                {"map_fade"sv},
                semantic::Span<const Vecf4>(mat.fade.data(), mat.fade.size())});
        auto              samplers = m_materials.samplers(mat, lightmap);
        gfx::draw_command cmd{
            .program       = program,
            .vertices      = vertices,
            .render_target = frame.resources->offscreen,
            .call          = call,
            .data          = std::move(data),
            .client_elements = client_elements,
        };
        submit_pass(
            *frame.api,
            cmd,
            pass,
            kind != legacy_materials::geometry_t::bsp,
            kind != legacy_materials::geometry_t::bsp && mat.two_sided,
            vertex_u,
            fragment_u,
            geometry,
            samplers);
    }

    /* legacy_enhanced: the tags' own materials, drawn in MeshRenderer's pass
     * order */
    void enhanced_render(
        Proxy& p, f32 t, time_point const& time, PlayerCamera const& cam)
    {
        using geometry_t = typename legacy_materials::geometry_t;
        using probe_t    = typename legacy_materials::probe_t;
        using map_t      = typename legacy_materials::map_t;

        RenderingParameters const& props =
            p.template subsystem<RenderingParameters>();
        BlamResources const& resources = p.template subsystem<BlamResources>();
        BitmapCache<Ver>& bitm_cache = p.template subsystem<BitmapCache<Ver>>();
        ShaderCache<Ver>& shader_cache =
            p.template subsystem<ShaderCache<Ver>>();
        ModelCache<Ver>& model_cache = p.template subsystem<ModelCache<Ver>>();
        BSPCache<Ver> const& bsp_cache = p.template subsystem<BSPCache<Ver>>();
        gfx::system&         api       = p.template subsystem<gfx::system>();

        typename legacy_materials::frame_t frame{
            .api       = &api,
            .resources = &resources,
            .bitm      = &bitm_cache,
            .shaders   = &shader_cache,
            .camera    = cam.matrix,
            .eye       = cam.seen_from(),
            .time      = time,
        };
        legacy_materials::world_lighting(frame, resources.world);
        m_materials.begin_frame();

        ProfContext                          _;
        gfx::draw_command::call_spec_t const bsp_call{
            .indexed = true,
            .mode    = gfx::drawing::primitive::triangle,
        };
        gfx::draw_command::call_spec_t const model_call{
            .indexed = true,
            .mode    = gfx::drawing::primitive::triangle,
        };
        /* The BSP is in world space already; a list may not be empty */
        Vecf4 const no_probe{};
        auto        no_geometry = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair{
                       {"probe"sv}, semantic::SpanOne<const Vecf4>(no_probe)});

        /* BSP by shader and lightmap page */
        struct bsp_group_t
        {
            generation_idx_t                       shader;
            generation_idx_t                       lightmap;
            Passes                                 pass;
            std::vector<gfx::draw_command::data_t> data;
        };

        std::map<std::pair<cache_id_t, cache_id_t>, bsp_group_t> bsp_groups;
        for(auto const& ent :
            p.template select<BspReference, DrawState, Visibility>())
        {
            auto const& [bsp_ref, bsp_draw, vis] = ent.components();
            if(!vis.visible_for(0) || !bsp_ref.shader.valid() ||
               bsp_draw.draw.data.empty() ||
               bsp_draw.current_pass == Pass_Water)
                continue;
            auto& group    = bsp_groups[{bsp_ref.shader.i, bsp_ref.lightmap.i}];
            group.shader   = bsp_ref.shader;
            group.lightmap = bsp_ref.lightmap;
            group.pass     = bsp_draw.current_pass;
            group.data.push_back(bsp_draw.draw.data.front());
        }
        auto bsp_vertices = resources.bsp_attr;
        if(resources.bsp_merged_attr && !resources.bsp_indices.empty())
        {
            m_bsp_indices.clear();
            for(auto& [_, group] : bsp_groups)
                merge_bsp_chunks(resources, group.data);
            bsp_vertices = resources.bsp_merged_attr;
        }
        auto draw_bsp = [&](bsp_group_t const& group) {
            auto& mat = m_materials.cached(frame, group.shader, Vecf2{1, 1});
            if(!mat.ok)
                return;
            map_t const light = m_materials.map_of(bitm_cache, group.lightmap);
            draw_material(
                frame,
                mat,
                light,
                geometry_t::bsp,
                bsp_vertices,
                bsp_call,
                group.data,
                group.pass,
                no_geometry,
                {},
                bsp_vertices == resources.bsp_merged_attr ? std::as_bytes(std::span<const u16>(m_bsp_indices))
                                                          : std::span<const std::byte>{});
        };

        /* Models: opaque parts batched by shader, geometry and lightmap page,
         * the rest drawn one by one */
        struct model_draw_t
        {
            generation_idx_t  shader;
            Passes            pass;
            DrawState const*  draw;
            Model const*      model;
            skinning_t const* bones;
            probe_t const*    probe;
            Vecf2             base_scale;
            f32               distance;
        };

        struct model_batch_t
        {
            model_draw_t       first;
            std::vector<Vecf4> instances;
        };

        std::vector<model_draw_t> singles;
        std::map<
            std::tuple<cache_id_t, u64, cache_id_t, blam::tag_t const*>,
            model_batch_t>
            batches;

        bool const skinning = props.render_model_bones;
        m_skinned_parents.clear();
        m_bone_rows.clear();

        for(auto ent : p.template select<SubModel, DrawState>())
        {
            auto const& [sm, sm_draw] = ent.components();
            if(pass_is_postprocess(sm_draw.current_pass) ||
               sm_draw.draw.data.empty())
                continue;
            auto const* mod = p.template get<Model>(sm.parent);
            if(!mod || !sm.shader.valid())
                continue;
            auto              parent = p.template ref<Proxy>(sm.parent);
            Visibility const& vis    = parent.template get<Visibility>();
            /* A rider's chase camera sees its own biped, and its weapon, as
             * does the death camera; first-person arms go with the view */
            auto dead = [&p](u64 entity) {
                auto const* status = p.template get<BipedStatus>(entity);
                return status && status->dead;
            };
            auto const* held  = p.template get<HeldObject>(sm.parent);
            u64 const   owner = held ? held->holder : sm.parent;
            auto const* rider = p.template get<PlayerInfo>(owner);
            bool const  third_person =
                rider && (watches_from_behind(*rider) || (dead(owner) && clear_of_body(p, owner)));
            auto const* attached = p.template get<Attachment>(sm.parent);
            if((attached && dead(attached->parent)) ||
               (held && !held->shown) ||
               !vis.visible_for(0, false, third_person) || !sm.shown(*mod) ||
               !((sm.lod_mask >> mod->lod_resolve(vis.lod_for(0))) & 1))
                continue;
            bool const sky = (parent.tags() & ObjectSkybox) != 0;
            if(!props.render_scenery && !sky)
                continue;
            auto model_it = model_cache.find(mod->model);
            if(model_it == model_cache.end())
                continue;

            model_draw_t draw{
                .shader = sm.shader,
                .pass   = sm_draw.current_pass,
                .draw   = &sm_draw,
                .model  = mod,
                .bones =
                    skinning ? skin(p, model_cache, sm.parent, *mod) : nullptr,
                .probe      = sky ? nullptr
                                  : &m_materials.probe(
                                   bsp_cache, bitm_cache, sm.parent, *mod),
                .base_scale = model_it->second.header->uvscale,
                .distance   = glm::distance(mod->position, frame.eye),
            };
            if(draw.probe && !draw.probe->bitm.valid())
                draw.probe = nullptr;
            if(draw.bones || !pass_is_opaque(draw.pass))
            {
                singles.push_back(draw);
                continue;
            }
            auto const& geom  = sm_draw.draw.data.front();
            auto&       batch = batches[{
                sm.shader.i,
                geom.elements.offset,
                draw.probe ? draw.probe->bitm.i : cache_id_t{},
                mod->origin_object}];
            if(batch.instances.empty())
                batch.first = draw;
            Matf4 const& m = mod->transform;
            for(auto r : stl_types::range<u32>(3))
                batch.instances.push_back(
                    Vecf4(m[0][r], m[1][r], m[2][r], m[3][r]));
            batch.instances.push_back(
                draw.probe ? legacy_materials::probe_uv(*draw.probe) : Vecf4{});
            batch.instances.push_back(
                draw.probe ? legacy_materials::probe_direction(*draw.probe)
                           : Vecf4{});
        }

        auto draw_batch = [&](model_batch_t const& batch) {
            auto const& first = batch.first;
            auto&       mat =
                m_materials.cached(frame, first.shader, first.base_scale);
            if(!mat.ok)
                return;
            map_t const light =
                first.probe ? m_materials.map_of(bitm_cache, first.probe->bitm)
                            : map_t{};
            u32 const per_draw =
                m_materials.model_batch * legacy_materials::instance_vectors;
            auto geom             = first.draw->draw.data.front();
            geom.instances.count  = 1;
            geom.instances.offset = 0;
            for(size_t off = 0; off < batch.instances.size(); off += per_draw)
            {
                size_t const n =
                    std::min<size_t>(per_draw, batch.instances.size() - off);
                auto instances = gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"instances"sv},
                        semantic::Span<const Vecf4>(
                            batch.instances.data() + off, n)});
                draw_material(
                    frame,
                    mat,
                    light,
                    geometry_t::batched,
                    resources.model_attr,
                    model_call,
                    std::vector<gfx::draw_command::data_t>(
                        n / legacy_materials::instance_vectors, geom),
                    first.pass,
                    instances);
            }
        };
        auto draw_single = [&](model_draw_t const& draw) {
            auto mat = m_materials.material(
                frame,
                draw.shader,
                draw.base_scale,
                material_context(shader_cache, props, *draw.model));
            if(!mat.ok)
                return;
            map_t const light =
                draw.probe ? m_materials.map_of(bitm_cache, draw.probe->bitm)
                           : map_t{};
            std::array<Vecf4, 5> instance{};
            if(draw.probe)
                instance[3] = legacy_materials::probe_uv(*draw.probe),
                instance[4] = legacy_materials::probe_direction(*draw.probe);
            if(draw.bones)
            {
                auto geometry = gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"bones"sv},
                        semantic::Span<const Vecf4>(
                            m_bone_rows.data() + draw.bones->offset,
                            draw.bones->rows)},
                    gfx::uniform_pair{
                        {"probe"sv},
                        semantic::Span<const Vecf4>(instance.data() + 3, 2)});
                draw_material(
                    frame,
                    mat,
                    light,
                    geometry_t::skinned,
                    resources.model_attr,
                    model_call,
                    draw.draw->draw.data,
                    draw.pass,
                    geometry,
                    draw.model->change_colors);
                return;
            }
            Matf4 const& m = draw.model->transform;
            for(auto r : stl_types::range<u32>(3))
                instance[r] = Vecf4(m[0][r], m[1][r], m[2][r], m[3][r]);
            auto geom             = draw.draw->draw.data.front();
            geom.instances.count  = 1;
            geom.instances.offset = 0;
            auto geometry         = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                gfx::uniform_pair{
                            {"instances"sv},
                    semantic::Span<const Vecf4>(
                        instance.data(), instance.size())});
            draw_material(
                frame,
                mat,
                light,
                geometry_t::batched,
                resources.model_attr,
                model_call,
                {geom},
                draw.pass,
                geometry,
                draw.model->change_colors);
        };

        /* Farthest first, so alpha blending stacks; stable for the sky's
         * parts at one distance */
        std::stable_sort(
            singles.begin(), singles.end(), [](auto const& a, auto const& b) {
                return a.distance > b.distance;
            });

        /* Where blending ignores order, items go by program to save binds */
        auto program_of = [&](generation_idx_t const& shader,
                              Vecf2 const&            scale,
                              geometry_t              kind,
                              map_t const&            light) -> void const* {
            auto& mat = m_materials.cached(frame, shader, scale);
            return m_materials
                .program_for(frame, mat, kind, mat.lit ? light : map_t{})
                .get();
        };

        struct job_t
        {
            void const*          program;
            bsp_group_t const*   group;
            model_batch_t const* batch;
            model_draw_t const*  single;
        };

        std::vector<job_t> jobs;
        auto               draw_pass = [&](Passes pass) {
            jobs.clear();
            for(auto const& [_, group] : bsp_groups)
                if(group.pass == pass)
                    jobs.push_back({.group = &group});
            for(auto const& [_, batch] : batches)
                if(batch.first.pass == pass)
                    jobs.push_back({.batch = &batch});
            for(auto const& draw : singles)
                if(draw.pass == pass)
                    jobs.push_back({.single = &draw});
            if(pass_is_opaque(pass) || pass_is_order_independent(pass))
            {
                for(auto& job : jobs)
                {
                    auto const* draw =
                        job.batch ? &job.batch->first : job.single;
                    job.program =
                        job.group ? program_of(
                                        job.group->shader,
                                        Vecf2{1, 1},
                                        geometry_t::bsp,
                                        m_materials.map_of(
                                            bitm_cache, job.group->lightmap))
                                                : program_of(
                                        draw->shader,
                                        draw->base_scale,
                                        draw->bones ? geometry_t::skinned
                                                                  : geometry_t::batched,
                                        draw->probe
                                                          ? m_materials.map_of(
                                                  bitm_cache, draw->probe->bitm)
                                                          : map_t{});
                }
                std::stable_sort(
                    jobs.begin(), jobs.end(), [](auto const& a, auto const& b) {
                        return std::less<void const*>{}(a.program, b.program);
                    });
            }
            for(auto const& job : jobs)
                if(job.group)
                    draw_bsp(*job.group);
                else if(job.batch)
                    draw_batch(*job.batch);
                else
                    draw_single(*job.single);
        };

        Coffee::Profiler::PushContext("legacy_render: Enhanced opaque");
        for(i32 pi = Pass_Opaque; pi <= Pass_LastOpaque; ++pi)
            draw_pass(static_cast<Passes>(pi));
        Coffee::Profiler::PopContext();

        Coffee::Profiler::PushContext("legacy_render: Enhanced sky");
        for(i32 pi = Pass_SkyOpaque; pi <= Pass_LastSky; ++pi)
            draw_pass(static_cast<Passes>(pi));
        Coffee::Profiler::PopContext();

        Coffee::Profiler::PushContext("legacy_render: Enhanced transparent");
        for(i32 pi = Pass_LastOpaque + 1; pi <= Pass_Max; ++pi)
        {
            if(pi == Pass_Water)
                render_water(p, t, cam.matrix);
            else
                draw_pass(static_cast<Passes>(pi));
        }
        Coffee::Profiler::PopContext();

        /* The seat's own view models, which Visibility keeps to it */
        if(cam.cinematic || cam.scoped)
            return;
        Coffee::Profiler::PushContext("legacy_render: Enhanced first person");
        for(i32 pi = Pass_FP_Opaque; pi <= Pass_LastFP; ++pi)
            draw_pass(static_cast<Passes>(pi));
        Coffee::Profiler::PopContext();
    }

    /* Change colours and object functions, as MeshRenderer::model_context */
    static std::optional<typename ShaderCache<Ver>::material_context>
    material_context(
        ShaderCache<Ver>&          cache,
        RenderingParameters const& props,
        Model const&               model)
    {
        typename ShaderCache<Ver>::material_context ctxt;
        ctxt.object_function   = model.object_function;
        ctxt.meter_value       = model.meter_value;
        blam::tag_t const* tag = model.origin_object ? model.origin_object : model.colors_of;
        if(props.color_changing && tag)
            switch(tag->tag_class())
            {
            case blam::tag_class_t::bipd:
            case blam::tag_class_t::vehi:
            case blam::tag_class_t::scen:
                ctxt.unit =
                    tag->template data<blam::scn::unit>(cache.magic).value();
                break;
            default:
                break;
            }
        return ctxt;
    }

    void render_water(Proxy& p, f32 t, Matf4 const& camera)
    {
        using typing::vector_types::Vecd2;

        BlamResources const& resources = p.template subsystem<BlamResources>();
        gfx::system*         api       = &p.template subsystem<gfx::system>();
        BitmapCache<Ver>& bitm_cache = p.template subsystem<BitmapCache<Ver>>();
        ShaderCache<Ver>& shader_cache =
            p.template subsystem<ShaderCache<Ver>>();

        Coffee::Profiler::PushContext("legacy_render: Water BSP");
        for(auto const& ref : p.template select<BspReference, DrawState>())
        {
            auto const& [bsp_ref, bsp_draw] = ref.components();
            if(!bsp_ref.shader.valid())
                continue;
            auto sh_it = shader_cache.find(bsp_ref.shader);
            if(sh_it == shader_cache.end())
                continue;
            if(sh_it->second.tag_class != blam::tag_class_t::swat)
                continue;
            generation_idx_t base_id = sh_it->second.swat.base;
            if(!base_id.valid())
                continue;
            auto b_it = bitm_cache.find(base_id);
            if(b_it == bitm_cache.end())
                continue;
            BitmapItem const& b = b_it->second;
            auto              base_tex =
                bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(
                    b.image.fmt);
            base_tex.sampler->rebind(
                base_tex.template texture_as<gfx::compat::texture_2da_t>()
                    .subtexture(b.image.layer));

            std::vector<gfx::sampler_definition_t> samplers;
            samplers.push_back(
                gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"base"sv, 0},
                    base_tex.sampler});

            /* Ripple layer (swat bump/ripple map) */
            i32 has_ripple = 0;
            if(auto rid = sh_it->second.swat.bump; rid.valid())
            {
                if(auto r_it = bitm_cache.find(rid); r_it != bitm_cache.end())
                {
                    BitmapItem const& rb = r_it->second;
                    auto              rtex =
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                rb.image.fmt);
                    rtex.sampler->rebind(
                        rtex.template texture_as<gfx::compat::texture_2da_t>()
                            .subtexture(rb.image.layer));
                    samplers.push_back(
                        gleam::sampler_definition_t{
                            typing::graphics::ShaderStage::Fragment,
                            {"ripple"sv, 1},
                            rtex.sampler});
                    has_ripple = 1;
                }
            }

            /* Lightmap modulation */
            i32   has_light = 0;
            Vecf2 light_scale{1, 1}, light_offset{0, 0};
            if(bsp_ref.lightmap.valid() && m_lightmaps)
            {
                if(auto l_it = bitm_cache.find(bsp_ref.lightmap);
                   l_it != bitm_cache.end())
                {
                    BitmapItem const& lm = l_it->second;
                    auto              ltex =
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                lm.image.fmt);
                    ltex.sampler->rebind(
                        ltex.template texture_as<gfx::compat::texture_2da_t>()
                            .subtexture(lm.image.layer));
                    samplers.push_back(
                        gleam::sampler_definition_t{
                            typing::graphics::ShaderStage::Fragment,
                            {"lightmap"sv, 2},
                            ltex.sampler});
                    light_scale  = lm.image.scale;
                    light_offset = lm.image.offset;
                    has_light    = 1;
                }
            }

            auto vtx_u = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                gfx::uniform_pair{
                    {"camera"sv}, semantic::SpanOne<const Matf4>(camera)});
            auto frg_u = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Fragment,
                gfx::uniform_pair{{"time"sv}, semantic::SpanOne<const f32>(t)},
                gfx::uniform_pair{
                    {"has_ripple"sv}, semantic::SpanOne<const i32>(has_ripple)},
                gfx::uniform_pair{
                    {"has_light"sv}, semantic::SpanOne<const i32>(has_light)},
                gfx::uniform_pair{
                    {"light_scale"sv},
                    semantic::SpanOne<const Vecf2>(light_scale)},
                gfx::uniform_pair{
                    {"light_offset"sv},
                    semantic::SpanOne<const Vecf2>(light_offset)});
            api->submit(
                {
                    .program       = resources.water_pipeline,
                    .vertices      = resources.bsp_attr,
                    .render_target = resources.offscreen,
                    .call =
                        gfx::draw_command::call_spec_t{
                            .indexed = true,
                            .mode    = gfx::drawing::primitive::triangle,
                        },
                    .data = bsp_draw.draw.data,
                },
                vtx_u,
                frg_u,
                samplers,
                gfx::blend_state{}, /* standard src-alpha transparency */
                gfx::view_state{
                    .depth =
                        gfx::depth_state{
                            .range    = Vecd2{0.0, 1.0},
                            .reversed = true,
                        },
                });
        }
        Coffee::Profiler::PopContext();
    }

    void legacy_render(Proxy& p, f32 t, time_point const& time)
    {
        using typing::vector_types::Vecd2;

        BlamResources const& resources = p.template subsystem<BlamResources>();

        do
        {
            LoadingStatus* loading_state;
            p.subsystem(loading_state);

            auto shader_state = resources.check_shaders_ready();
            if(shader_state.has_error())
            {
                /* Loading waits on these forever, so say why once */
                if(!std::exchange(m_shader_failed, true))
                    cWarning("Shader program failed, loading cannot finish: {}",
                             std::get<0>(shader_state.error()));
                return;
            }
            loading_state->set_shader_progress(
                shader_state.value().ready, shader_state.value().total);
            loading_state->check_all_loaded(true);
            if(loading_state->loading)
                return;
        } while(false);

        RenderingParameters const* rendering_props;
        gfx::system*               api;
        p.subsystem(rendering_props);
        p.subsystem(api);
        m_lightmaps = rendering_props->render_lightmaps;
        BitmapCache<Ver>& bitm_cache = p.template subsystem<BitmapCache<Ver>>();
        ShaderCache<Ver>& shader_cache =
            p.template subsystem<ShaderCache<Ver>>();

        PlayerCamera const* player_cam{};
        for(auto player : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, camera] = player.components();
            if(info.seat_idx != 0)
                continue;
            player_cam = &camera;
        }

        if(!player_cam)
            cWarning("No player camera");

        if(rendering_props->legacy_enhanced && player_cam &&
           m_materials.load(*api))
        {
            enhanced_render(p, t, time, *player_cam);
            return;
        }

        ProfContext                       _;
        /* By shader too, so a batch's chunks share textures and can merge */
        std::map<std::pair<cache_id_t, cache_id_t>, LegacyBatch> batches;
        for(auto const& ent :
            p.template select<BspReference, DrawState, Visibility>())
        {
            auto const& [bsp_ref, bsp_draw, vis] = ent.components();
            if(!vis.visible_for(0))
                continue;
            if(!bsp_ref.shader.valid() || !bsp_ref.lightmap.valid())
                continue;
            ShaderItem const& shader =
                shader_cache.find(bsp_ref.shader)->second;
            if(shader.tag_class != blam::tag_class_t::senv)
                continue;
            BitmapItem const& lightm =
                bitm_cache.find(bsp_ref.lightmap)->second;
            // blam::shader::shader_env const* senv =
            //     reinterpret_cast<blam::shader::shader_env const*>(
            //         shader.header);
            LegacyBatch& batch = batches[{bsp_ref.lightmap.i, bsp_ref.shader.i}];
            auto         light_bucket =
                bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(
                    lightm.image.fmt);

            auto setup_texture = [&](generation_idx_t                 ref,
                                     std::vector<gfx::texture_t*>&    array,
                                     std::shared_ptr<gfx::sampler_t>& sampler) {
                if(!ref.valid())
                {
                    array.push_back(nullptr);
                    return;
                }
                BitmapItem const& bitm = bitm_cache.find(ref)->second;
                auto              bucket =
                    bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(
                        bitm.image.fmt);
                array.push_back(
                    bucket.template texture_as<gfx::compat::texture_2da_t>()
                        .subtexture(bitm.image.layer)
                        .get());
                sampler = bucket.sampler;
            };

            // Texture setup
            batch.lightmap =
                light_bucket.template texture_as<gfx::compat::texture_2da_t>()
                    .subtexture(lightm.image.layer);
            batch.lightmap_sampler = light_bucket.sampler;

            setup_texture(
                shader.senv.base_bitm, batch.base_map, batch.base_sampler);
            setup_texture(
                shader.senv.micro_bitm, batch.micro_map, batch.micro_sampler);
            batch.micro_mix = shader.senv.micro_bitm.valid() ? 1.f : 0.f;

            // Draw call setup
            batch.call = bsp_draw.draw.call;
            batch.data.push_back(bsp_draw.draw.data.front());
        }

        bool const merge = resources.bsp_merged_attr && !resources.bsp_indices.empty();
        if(merge)
        {
            m_bsp_indices.clear();
            for(auto& [_, batch] : batches)
            {
                merge_bsp_chunks(resources, batch.data);
                batch.base_map.resize(batch.data.size(), batch.base_map.empty() ? nullptr : batch.base_map.front());
                batch.micro_map.resize(batch.data.size(), batch.micro_map.empty() ? nullptr : batch.micro_map.front());
            }
        }

        Coffee::Profiler::PushContext("legacy_render: Opaque BSP");
        for(auto const& [_, light_group] : batches)
        {
            Vecf2 base_map_scale{1, 1};
            Vecf2 micro_map_scale{8, 8};
            f32   lightmap_mix = m_lightmaps ? 1.f : 0.f;
            auto  vertex_u = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Vertex,
                gfx::uniform_pair{
                     {"camera"sv},
                    semantic::SpanOne<const Matf4>(player_cam->matrix)});
            auto fragment_u = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Fragment,
                gfx::uniform_pair{
                    {"base_map_scale"sv},
                    semantic::SpanOne<const Vecf2>(base_map_scale)},
                gfx::uniform_pair{
                    {"micro_map_scale"sv},
                    semantic::SpanOne<const Vecf2>(micro_map_scale)},
                gfx::uniform_pair{
                    {"micro_mix"sv},
                    semantic::SpanOne<const f32>(light_group.micro_mix)},
                gfx::uniform_pair{
                    {"lightmap_mix"sv},
                    semantic::SpanOne<const f32>(lightmap_mix)});
            light_group.lightmap_sampler->rebind(light_group.lightmap);
            std::vector<gfx::sampler_definition_t> samplers;
            samplers.push_back(
                gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"lightmap"sv, 0},
                    light_group.lightmap_sampler});
            auto texture_lists = gfx::make_instance_textures(
                gfx::instance_texture_t{
                    .stage    = typing::graphics::ShaderStage::Fragment,
                    .uniform  = gfx::uniform_key{"base_map"sv, 1},
                    .sampler  = light_group.base_sampler,
                    .textures = light_group.base_map,
                },
                gfx::instance_texture_t{
                    .stage    = typing::graphics::ShaderStage::Fragment,
                    .uniform  = gfx::uniform_key{"micro_map"sv, 2},
                    .sampler  = light_group.micro_sampler,
                    .textures = light_group.micro_map,
                });
            ProfContext __("Draw submission");
            api->submit(
                {
                    .program       = resources.bsp_pipeline,
                    .vertices      = merge ? resources.bsp_merged_attr : resources.bsp_attr,
                    .render_target = resources.offscreen,
                    .call =
                        gfx::draw_command::call_spec_t{
                            .indexed = true,
                            .mode    = gfx::drawing::primitive::triangle,
                        },
                    .data            = light_group.data,
                    .client_elements = merge ? std::as_bytes(std::span<const u16>(m_bsp_indices))
                                             : std::span<const std::byte>{},
                },
                vertex_u,
                fragment_u,
                samplers,
                texture_lists,
                gfx::cull_state{.front_face = true},
                gfx::view_state{
                    .depth =
                        gfx::depth_state{
                            .range    = Vecd2{0.0, 1.0},
                            .reversed = true,
                        },
                });
        }
        Coffee::Profiler::PopContext();

        render_water(p, t, player_cam->matrix);

        if(!rendering_props->render_scenery)
            return;

        ModelCache<Ver>* model_cache;
        p.subsystem(model_cache);

        Coffee::Profiler::PushContext("legacy_render: Scenery");
        Matf4 const& camera = player_cam->matrix;

        constexpr u32 model_batch_size = 32;

        struct ModelBatch
        {
            generation_idx_t          shader;
            gfx::draw_command::data_t geom;
            Vecf2                     base_scale{1, 1};
            std::vector<Matf4>        transforms;
        };

        std::map<std::pair<cache_id_t, u64>, ModelBatch> soso_batches;

        /* Model lives on the parent entity, SubModel on its children —
         * they are never on the same entity, so Model cannot be part of
         * the fused select here */
        for(auto ent : p.template select<SubModel, DrawState>())
        {
            auto const& [sm, sm_draw] = ent.components();
            if(pass_is_first_person(sm_draw.current_pass))
                continue;
            auto const* mod_ptr = p.template get<Model>(sm.parent);
            if(!mod_ptr)
                continue;
            auto         parent = p.template ref<Proxy>(sm.parent);
            Model const& mod    = *mod_ptr;
            Visibility const& vis = parent.template get<Visibility>();
            auto const*       held = p.template get<HeldObject>(sm.parent);
            if((held && !held->shown) || !vis.visible_for(0) || !sm.shader.valid() ||
               !sm.shown(mod) ||
               !((sm.lod_mask >> mod.lod_resolve(vis.lod_for(0))) & 1))
                continue;

            auto shader_it = shader_cache.find(sm.shader);
            if(shader_it == shader_cache.end())
                continue;
            ShaderItem const& shitem   = shader_it->second;
            auto              model_it = model_cache->find(mod.model);
            if(model_it == model_cache->end())
                continue;
            ModelItem<Ver> const& mitem = model_it->second;

            /* schi/scex (incl. the sky dome) — simplified multi-map combiner.
             * Distinct per-object map sets and few instances; drawn inline as a
             * single-instance batch (models[0], glw_InstanceID==0). */
            if(shitem.tag_class == blam::tag_class_t::schi ||
               shitem.tag_class == blam::tag_class_t::scex)
            {
                auto vtx_u = gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"camera"sv, 1},
                        semantic::SpanOne<const Matf4>(camera)},
                    gfx::uniform_pair{
                        {"models"sv, 2},
                        semantic::SpanOne<const Matf4>(mod.transform)});
                auto const& maps = shitem.tag_class == blam::tag_class_t::schi
                                       ? shitem.schi.maps
                                       : shitem.scex.maps;
                static constexpr std::array<std::string_view, 4> map_names = {
                    {"map0"sv, "map1"sv, "map2"sv, "map3"sv}};
                std::vector<gfx::sampler_definition_t> samplers;
                Vecf2                                  scale0{1, 1};
                i32                                    count = 0;
                for(i32 i = 0; i < 4; i++)
                {
                    if(!maps[i].valid())
                        break; /* chicago maps are contiguous from 0 */
                    auto it = bitm_cache.find(maps[i]);
                    if(it == bitm_cache.end())
                        break;
                    BitmapItem const& b = it->second;
                    auto              bkt =
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                b.image.fmt);
                    auto sub =
                        bkt.template texture_as<gfx::compat::texture_2da_t>()
                            .subtexture(b.image.layer);
                    bkt.sampler->rebind(sub);
                    samplers.push_back(
                        gleam::sampler_definition_t{
                            typing::graphics::ShaderStage::Fragment,
                            {map_names[i], i},
                            bkt.sampler});
                    if(i == 0)
                        scale0 = b.image.scale;
                    count++;
                }
                if(count == 0)
                    continue;
                auto frg_u = gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Fragment,
                    gfx::uniform_pair{
                        {"map_count"sv, 4},
                        semantic::SpanOne<const i32>(count)},
                    gfx::uniform_pair{
                        {"base_map_scale"sv, 5},
                        semantic::SpanOne<const Vecf2>(scale0)});
                api->submit(
                    {
                        .program       = resources.chicago_pipeline,
                        .vertices      = resources.model_attr,
                        .render_target = resources.offscreen,
                        .call =
                            gfx::draw_command::call_spec_t{
                                .indexed = true,
                                .mode = gfx::drawing::primitive::triangle,
                            },
                        .data = sm_draw.draw.data,
                    },
                    vtx_u,
                    frg_u,
                    samplers,
                    gfx::cull_state{.front_face = true},
                    gfx::view_state{
                        .depth =
                            gfx::depth_state{
                                .range          = Vecd2{0.0, 0.0},
                                .reversed       = true,
                                .strict_greater = false,
                            },
                    },
                    gfx::depth_extended_state{.depth_write = false});
                continue;
            }

            /* soso — standard single-diffuse scenery; accumulate identical
             * instances into a batch keyed by shader + part geometry. */
            generation_idx_t base_bitm = shitem.soso.base_bitm;
            if(!base_bitm.valid())
                continue;
            auto bitm_it = bitm_cache.find(base_bitm);
            if(bitm_it == bitm_cache.end())
                continue;
            if(sm_draw.draw.data.empty())
                continue;

            auto const& geom = sm_draw.draw.data.front();
            auto& batch = soso_batches[{sm.shader.i, geom.elements.offset}];
            if(batch.transforms.empty())
            {
                batch.shader                = sm.shader;
                batch.geom                  = geom;
                batch.geom.instances.count  = 1;
                batch.geom.instances.offset = 0;
                batch.base_scale =
                    bitm_it->second.image.scale * mitem.header->uvscale;
            }
            batch.transforms.push_back(mod.transform);
        }

        /* Emit one batched draw per identical group (splitting runs longer than
         * the uniform-array cap). The program, base texture, sampler and frag
         * uniform are bound once per group; only the transform array changes.
         */
        for(auto const& [key, batch] : soso_batches)
        {
            auto shader_it = shader_cache.find(batch.shader);
            if(shader_it == shader_cache.end())
                continue;
            generation_idx_t base_bitm = shader_it->second.soso.base_bitm;
            auto             bitm_it   = bitm_cache.find(base_bitm);
            if(bitm_it == bitm_cache.end())
                continue;

            BitmapItem const& base = bitm_it->second;
            auto              base_tex =
                bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(
                    base.image.fmt);
            auto base_sub =
                base_tex.template texture_as<gfx::compat::texture_2da_t>()
                    .subtexture(base.image.layer);
            base_tex.sampler->rebind(base_sub);

            auto frg_u = gfx::make_uniform_list(
                typing::graphics::ShaderStage::Fragment,
                gfx::uniform_pair{
                    {"base_map_scale"sv, 3},
                    semantic::SpanOne<const Vecf2>(batch.base_scale)});

            std::vector<gfx::sampler_definition_t> samplers;
            samplers.push_back(
                gleam::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"diffuse"sv, 0},
                    base_tex.sampler});

            for(size_t off = 0; off < batch.transforms.size();
                off += model_batch_size)
            {
                size_t n = std::min<size_t>(
                    model_batch_size, batch.transforms.size() - off);
                auto vtx_u = gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"camera"sv, 1},
                        semantic::SpanOne<const Matf4>(camera)},
                    gfx::uniform_pair{
                        {"models"sv, 2},
                        semantic::Span<const Matf4>(
                            batch.transforms.data() + off, n)});
                std::vector<gfx::draw_command::data_t> data(n, batch.geom);
                api->submit(
                    {
                        .program       = resources.model_pipeline,
                        .vertices      = resources.model_attr,
                        .render_target = resources.offscreen,
                        .call =
                            gfx::draw_command::call_spec_t{
                                .indexed = true,
                                .mode = gfx::drawing::primitive::triangle,
                            },
                        .data = data,
                    },
                    vtx_u,
                    frg_u,
                    samplers,
                    gfx::cull_state{.front_face = true},
                    gfx::view_state{
                        .depth =
                            gfx::depth_state{
                                .range          = Vecd2{0.0, 1.0},
                                .reversed       = true,
                                .strict_greater = true,
                            },
                    });
            }
        }
        Coffee::Profiler::PopContext();
    }

    bool m_shader_failed{false};
};

f32 ScreenClear::world_scale(Proxy& e)
{
    f32 const   chosen = std::clamp(e.subsystem<RenderingParameters>().render_scale, .3f, 1.f);
    auto const& frames = e.subsystem<FramePressure>();
    auto&       a      = m_auto;
    auto const  now    = std::chrono::steady_clock::now();
    f32 const   s      = a.last == decltype(a.last){} ? 0.f : std::chrono::duration<f32>(now - a.last).count();
    a.last             = now;
    if(frames.target_ms <= 0.f)
    {
        a = {.last = now};
        return chosen;
    }
    if(s <= 0.f || s > .25f)
        return std::clamp(chosen * a.factor, .3f, 1.f);
    a.hold = std::max(a.hold - s, 0.f);
    a.calm = frames.level == pressure::nominal ? a.calm + s : 0.f;
    if((a.since += s) < 1.f)
        return std::clamp(chosen * a.factor, .3f, 1.f);
    a.since       = 0.f;
    f32 const was = a.factor;
    auto      tell = [&e](pressure::cause_t cause) {
        GameEvent       ev{.type = GameEvent::FrameCause};
        FrameCauseEvent learned{.cause = cause};
        e.subsystem<GameEventBus>().inject(ev, &learned);
    };
    /* A smaller world that ran no faster: drawing is not what costs */
    if(std::exchange(a.tried, false))
    {
        bool const faster = frames.frame_ms < a.before_ms * .95f;
        tell(faster ? pressure::gpu : pressure::cpu);
        if(!faster)
        {
            a.factor = std::min(a.factor + .1f, 1.f);
            a.hold   = 20.f;
        }
    } else if(frames.level >= pressure::fair && frames.cause != pressure::cpu && a.hold <= 0.f && a.factor > .55f)
    {
        a.before_ms = frames.frame_ms;
        a.factor -= .1f;
        a.tried = true;
    } else if(a.calm >= 5.f && a.factor < 1.f)
    {
        /* At the rate asked for, as under vsync: back up, slowly */
        a.factor = std::min(a.factor + .05f, 1.f);
        a.calm   = 0.f;
    }
    if(a.factor != was)
        cDebug("Auto quality: resolution {}%", std::lround(std::clamp(chosen * a.factor, .3f, 1.f) * 100.f));
    return std::clamp(chosen * a.factor, .3f, 1.f);
}

void ScreenClear::start_restricted(Proxy& e, const time_point&)
{
    auto& api = e.subsystem<gfx::system>();
    auto  _   = api.debug().scope("ScreenClear::start_restricted");
    auto& resources = e.subsystem<BlamResources>();
    /* The world is drawn at a share of the window, stretched over it after */
    if(auto* window = e.service<comp_app::GraphicsFramebuffer>();
       window && resources.color && api.default_rendertarget() != resources.offscreen)
    {
        f32 const   scale = world_scale(e);
        auto const  full  = window->size();
        Veci2 const size(
            std::max(1, static_cast<i32>(std::lround(static_cast<f32>(full.w) * scale))),
            std::max(1, static_cast<i32>(std::lround(static_cast<f32>(full.h) * scale))));
        if(full.w > 0 && full.h > 0 && size != resources.offscreen_size)
        {
            auto const extent = size_3d<u32>{static_cast<u32>(size.x), static_cast<u32>(size.y)};
            resources.color->alloc(extent);
            resources.depth->alloc(extent);
            if(resources.normal)
                resources.normal->alloc(extent);
            resources.offscreen->resize(typing::geometry::rect<i32>(0, 0, size.x, size.y));
            resources.offscreen_size = size;
        }
    }
    if(std::get<0>(api.api_version()) == 2)
        resources.offscreen = scaled_es2(e, api, resources) ? es2_target : api.default_rendertarget();
    resources.offscreen->clear(0.0);
    /* Straight to the window (GL ES 2): what nothing draws over is otherwise
     * whatever the last frame left */
    if(std::get<0>(api.api_version()) == 2)
        resources.offscreen->clear(Vecf4{0.f, 0.f, 0.f, 1.f});
}

bool ScreenClear::scaled_es2(Proxy& e, gfx::system& api, BlamResources&)
{
    auto*     window = e.service<comp_app::GraphicsFramebuffer>();
    f32 const scale  = world_scale(e);
    if(!window || scale > .999f || es2_failed)
        return false;
    auto const full = window->size();
    if(full.w <= 0 || full.h <= 0)
        return false;
    Veci2 const size(
        std::max(1, static_cast<i32>(std::lround(static_cast<f32>(full.w) * scale))),
        std::max(1, static_cast<i32>(std::lround(static_cast<f32>(full.h) * scale))));
    if(!es2_target)
    {
        using namespace Coffee::resource_literals;
        es2_failed  = true;
        es2_program = api.alloc_program();
        es2_program->add(gfx::program_t::stage_t::Vertex, api.alloc_shader("shaders/legacy_present.vert"_rsc.data()));
        es2_program->add(gfx::program_t::stage_t::Fragment, api.alloc_shader("shaders/legacy_present.frag"_rsc.data()));
        if(auto res = es2_program->compile(); res.has_error())
        {
            cWarning("Failed to compile the scaled world's present shader: {}", std::get<0>(res.error()));
            return false;
        }
        if(!quad_vao)
            load_quad(api);
        es2_target = api.alloc_rendertarget();
        es2_target->alloc();
        es2_color = api.alloc_texture(gfx::textures::d2, PixDesc(typing::pixels::pix_fmt::RGBA8), 1);
        /* A renderbuffer: GL ES 2 depth textures need OES_depth_texture and an
         * unsized format, where a DEPTH_COMPONENT16 renderbuffer is core. 16
         * bits fight at a distance, so 24 where OES_depth24 offers it */
        es2_target->attach_renderbuffer(
            gfx::render_targets::attachment::depth,
            PixDesc(api.feature_info().rendertarget.depth24 ? typing::pixels::pix_fmt::Depth24 : typing::pixels::pix_fmt::Depth16));
        es2_sampler = es2_color->sampler();
        es2_sampler->alloc();
        es2_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        es2_failed = false;
    }
    if(size != es2_size)
    {
        using gfx::render_targets::attachment;
        auto const extent = size_3d<u32>{static_cast<u32>(size.x), static_cast<u32>(size.y)};
        es2_color->alloc(extent);
        es2_target->attach(attachment::color, *es2_color, 0);
        es2_target->resize(typing::geometry::rect<i32>(0, 0, size.x, size.y));
        es2_size = size;
        /* GL_FRAMEBUFFER_COMPLETE */
        if(auto const status = es2_target->status(); status != 0x8CD5)
        {
            cWarning("Scaled world target incomplete ({:#x}), drawing at full size", status);
            es2_failed = true;
            es2_target.reset();
            return false;
        }
    }
    /* The legacy renderer draws with the viewport it finds, which is global
     * state on GL ES 2 */
    es2_window = Veci2(full.w, full.h);
    api.default_rendertarget()->resize(typing::geometry::rect<i32>(0, 0, size.x, size.y));
    return true;
}

void ScreenClear::present_es2(gfx::system& api)
{
    using namespace std::string_view_literals;
    api.default_rendertarget()->resize(typing::geometry::rect<i32>(0, 0, es2_window.x, es2_window.y));
    api.default_rendertarget()->clear(Vecf4{0.f, 0.f, 0.f, 1.f});
    // clang-format off
    auto result = api.submit(gfx::draw_command{
                     .program = es2_program,
                     .vertices = quad_vao,
                     .call = {
                          .indexed = false,
                          .mode = gfx::drawing::primitive::triangle_fan,
                     },
                     .data = {{ .arrays = { .count = 4, }}},
                 },
                 gfx::make_sampler_list(
                     gfx::sampler_definition_t{
                         typing::graphics::ShaderStage::Fragment,
                         {"source"sv, 0},
                         es2_sampler,
                     }));
    // clang-format on
    if(result.has_value())
        cWarning("Presenting the scaled world failed: {}", std::get<1>(*result));
}

std::shared_ptr<gfx::sampler_t> ScreenClear::bloom_pass(gfx::system& api, BlamResources& resources, f32 exposure)
{
    using namespace std::string_view_literals;
    using stage_t = typing::graphics::ShaderStage;
    if(!bloom_bright_program || !blur_down_program || !blur_up_program || !offscreen_sampler)
        return {};
    auto const size   = resources.offscreen_size;
    auto const shrunk = [size](std::size_t shift) {
        return Veci2(std::max(size.x >> shift, 1), std::max(size.y >> shift, 1));
    };
    auto const resize = [&](level_t& level, std::size_t shift) {
        if(!level.texture)
        {
            level.texture = api.alloc_texture(gfx::textures::d2, resources.color->m_format, 1);
            level.target  = api.alloc_rendertarget();
            level.target->alloc();
        }
        level.size = shrunk(shift);
        level.texture->alloc(size_3d<u32>{static_cast<u32>(level.size.x), static_cast<u32>(level.size.y), 1});
        level.target->attach(gfx::render_targets::attachment::color, *level.texture, 0);
        level.target->resize({0, 0, level.size.x, level.size.y});
        level.sampler = level.texture->sampler();
        level.sampler->alloc();
        level.sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
        level.sampler->set_edge_policy(0, typing::WrapPolicy::Clamp);
        level.sampler->set_edge_policy(1, typing::WrapPolicy::Clamp);
    };
    if(bloom_size != size)
    {
        bloom_size = size;
        for(std::size_t i = 0; i < bloom_scene.size(); i++)
            resize(bloom_scene[i], i + 1);
        for(std::size_t i = 0; i < bloom_chain.size(); i++)
            resize(bloom_chain[i], i + 2);
    }

    Matf4 const transform = glm::scale(glm::translate(glm::identity<Matf4>(), Vecf3{-1, -1, 0}), Vecf3{2, 2, 1});
    auto        vertex_u  = gfx::make_uniform_list(stage_t::Vertex, gfx::uniform_pair{{"transform"sv}, semantic::SpanOne(transform)});
    bool        failed    = false;
    auto draw = [&](auto const& program, level_t const& into, auto samplers, auto fragment_u, bool additive = false) {
        /* Tilers load what a target held unless it is cleared first */
        if(!additive)
            into.target->clear(Vecf4(0.f));
        auto result = api.submit(
            gfx::draw_command{
                .program       = program,
                .vertices      = quad_vao,
                .render_target = into.target,
                .call          = {.indexed = false, .mode = gfx::drawing::primitive::triangle_fan},
                .data          = {{.arrays = {.count = 4}}},
            },
            samplers,
            vertex_u,
            fragment_u,
            gfx::view_state{.view = typing::vector_types::Veci4{0, 0, into.size.x, into.size.y}},
            gfx::blend_state{.additive = additive});
        if(result.has_value() && !failed)
        {
            cWarning("ScreenClear bloom failed: {}", std::get<1>(*result));
            failed = true;
        }
    };
    /* Dual Kawase, halving or doubling `from` into `into` */
    f32 const one  = 1.f;
    auto      blur = [&](auto const& program, std::shared_ptr<gfx::sampler_t> const& from, level_t const& into, bool additive = false) {
        Vecf2 const halfpixel = .5f / Vecf2(into.size);
        draw(
            program,
            into,
            gfx::make_sampler_list(gfx::sampler_definition_t{stage_t::Fragment, {"source"sv, 0}, from}),
            gfx::make_uniform_list(
                stage_t::Fragment,
                gfx::uniform_pair{{"halfpixel"sv}, semantic::SpanOne(halfpixel)},
                gfx::uniform_pair{{"blur_offset"sv}, semantic::SpanOne(one)}),
            additive);
    };

    /* The world at 1/2 to 1/32 size: 1/4 is what may bloom, 1/32 its surroundings */
    blur(blur_down_program, offscreen_sampler, bloom_scene[0]);
    for(std::size_t i = 1; i < bloom_scene.size(); i++)
        blur(blur_down_program, bloom_scene[i - 1].sampler, bloom_scene[i]);

    /* GLSL 100 has no binding layout, and gleam leaves units to it where GL has them */
    i32 const surroundings_unit = 1;
    /* Exposure, the least that blooms, how far over its surroundings it fully blooms */
    Vecf3 const curve{exposure, 1.2f, .6f};
    draw(
        bloom_bright_program,
        bloom_chain[0],
        gfx::make_sampler_list(
            gfx::sampler_definition_t{stage_t::Fragment, {"source"sv, 0}, bloom_scene[1].sampler},
            gfx::sampler_definition_t{stage_t::Fragment, {"surroundings"sv, 1}, bloom_scene[4].sampler}),
        gfx::make_uniform_list(
            stage_t::Fragment,
            gfx::uniform_pair{{"bloom_curve"sv}, semantic::SpanOne(curve)},
            gfx::uniform_pair{{"surroundings"sv}, semantic::SpanOne(surroundings_unit)}));

    /* Halved to 1/32, then doubled back to 1/4, each size adding to the next */
    for(std::size_t i = 1; i < bloom_chain.size(); i++)
        blur(blur_down_program, bloom_chain[i - 1].sampler, bloom_chain[i]);
    for(std::size_t i = bloom_chain.size() - 1; i > 0; i--)
        blur(blur_up_program, bloom_chain[i].sampler, bloom_chain[i - 1], true);
    return failed ? nullptr : bloom_chain[0].sampler;
}

void ScreenClear::end_restricted(Proxy& e, const time_point&)
{
    auto& api       = e.subsystem<gfx::system>();
    auto& resources = e.subsystem<BlamResources>();

    if(std::get<0>(api.api_version()) == 2)
    {
        if(es2_target && resources.offscreen == es2_target)
            present_es2(api);
        return;
    }

    auto _            = api.debug().scope("ScreenClear::end_restricted");
    auto render_timer = api.gpu_timer("ScreenClear Full screen render");

    if(!quad_program)
        load_resources(api, e.subsystem<BlamResources>());

    auto& postprocess   = e.subsystem<PostProcessParameters>();
    f32   display_scale = postprocess.scale;

    Matf4 transform = glm::scale(
        glm::translate(glm::identity<Matf4>(), Vecf3{-1, -1, 0}),
        Vecf3{2, 2, 1});
    transform = glm::scale(transform, Vecf3{display_scale, display_scale, 1.f});
    Vecf2 uvscale{1.f, 1.f};
    Vecf2 offset{0, 0};

    std::shared_ptr<gfx::sampler_t> blur_source = offscreen_sampler;
    Vecf2                           blur_spacing{0.f, 0.f};

    if(postprocess.blur > 0.00001f && offscreen_sampler && blur_chain[0])
    {
        /* blur is a fraction of screen height; the kernel in the composite
         * reaches ~3 texels of whichever level the chain stops at */
        Veci2 level_size = resources.offscreen_size;
        f32   radius     = postprocess.blur * static_cast<f32>(level_size.y);

        std::weak_ptr<gfx::texture_t> source = offscreen_sampler->m_source;
        std::size_t                   level  = 0;

        do
        {
            level_size.x = std::max(level_size.x / 2, 1);
            level_size.y = std::max(level_size.y / 2, 1);
            api.perform_downscale(
                source,
                blur_chain[level],
                size_2d<u32>{
                    static_cast<u32>(level_size.x),
                    static_cast<u32>(level_size.y)});
            source = blur_chain[level];
            level++;
        } while(level < blur_chain.size() &&
                radius > 3.f * static_cast<f32>(1u << level));

        blur_source  = blur_chain_samplers[level - 1];
        blur_spacing = Vecf2{
            1.f / static_cast<f32>(level_size.x),
            1.f / static_cast<f32>(level_size.y)};
    }

    int effect_mode = postprocess.rgb_comp.length() > 0 ? 2
                      : postprocess.blur > 0            ? 1
                                                        : 0;

    Vecf4 tint{1, 1, 1, 1};
    f32 const exposure = postprocess.exposure * postprocess.user_exposure;
    f32 const gamma    = postprocess.gamma * postprocess.user_gamma;
    i32   tonemap = postprocess.tonemap ? 1 : 0;
    i32   overlay_tonemap = 1;
    f32   sdr_only        = 0.f;
    /* No further than the display goes, so highlights roll off instead of clipping */
    f32 headroom = postprocess.hdr_headroom;
    if(auto* fb = e.service<comp_app::GraphicsFramebuffer>(); headroom > 0.f && fb)
        headroom = std::clamp(fb->hdr_headroom(), 1.f, headroom);
    i32   no_test         = 0;
    /* One sample's reach, 0 for none; the other effects take samples of their own */
    Vecf2       fxaa_texel{0.f};
    Vecf2 const no_fxaa{0.f};
    if(postprocess.fxaa && postprocess.blur <= 0.f && postprocess.rgb_comp == Vecf4(0.f) && resources.color)
        fxaa_texel = 1.f / glm::max(Vecf2(resources.offscreen_size), Vecf2(1.f));

    static constexpr std::array<f32, 4> bloom_strengths{0.f, .25f, .5f, .9f};
    f32                             bloom_strength = 0.f;
    f32 const                       no_bloom       = 0.f;
    i32 const                       bloom_unit     = 2; /* GLSL 100 has no binding layout */
    std::shared_ptr<gfx::sampler_t> bloom_sampler  = offscreen_sampler;
    if(postprocess.glow > 0 && resources.color)
        if(auto bloomed = bloom_pass(api, resources, exposure))
        {
            bloom_sampler  = std::move(bloomed);
            bloom_strength = bloom_strengths.at(std::min<size_t>(static_cast<size_t>(postprocess.glow), 3));
        }

    /* Scopes' blurs, all with the first's mask */
    std::array<Vecf4, 4> zoom_views{};
    Vecf4                zoom_spans{0.f};
    std::array<Vecf4, 4> zoom_masks{Vecf4(0, 0, 1, 1), Vecf4(0, 0, 1, 1), Vecf4(0, 0, 1, 1), Vecf4(0, 0, 1, 1)};
    i32                  zoom_count = 0;
    for(auto const& blur : postprocess.zoom_blurs)
        if(zoom_count < 4 && blur.mask &&
           (zoom_count > 0 || zoom_mask_for(api, e.subsystem<BitmapCache<halo_version>>(), blur)))
        {
            zoom_views[zoom_count] = blur.view;
            zoom_spans[zoom_count] = blur.span;
            zoom_masks[zoom_count] = blur.mask_rect;
            zoom_count++;
        }
    i32 const no_zoom = 0;

    std::array<Vecf4, 4> vision_views{};
    Vecf4                vision_strengths{0.f};
    i32                  vision_count = 0;
    for(auto const& vision : postprocess.visions)
        if(vision_count < 4)
        {
            vision_views[vision_count]     = vision.view;
            vision_strengths[vision_count] = vision.strength;
            vision_count++;
        }
    auto      zoom_sampler = zoom_mask_sampler ? zoom_mask_sampler : offscreen_sampler;

    auto params_v = gfx::make_uniform_list(
        typing::graphics::ShaderStage::Vertex,
        gfx::uniform_pair{{"transform"sv}, semantic::SpanOne(transform)});
    auto params_f = gfx::make_uniform_list(
        typing::graphics::ShaderStage::Fragment,
        gfx::uniform_pair{{"gamma"sv}, semantic::SpanOne(gamma)},
        gfx::uniform_pair{{"scale"sv}, semantic::SpanOne(uvscale)},
        gfx::uniform_pair{{"offset"sv}, semantic::SpanOne(offset)},
        gfx::uniform_pair{
            {"exposure"sv}, semantic::SpanOne(exposure)},
        gfx::uniform_pair{{"blur_distance"}, semantic::SpanOne(blur_spacing)},
        gfx::uniform_pair{
            {"rgb_comp_defocus"}, semantic::SpanOne(postprocess.rgb_comp)},
        gfx::uniform_pair{{"mode"}, semantic::SpanOne(effect_mode)},
        gfx::uniform_pair{{"tint"}, semantic::SpanOne(tint)},
        gfx::uniform_pair{{"tone_curve"}, semantic::SpanOne(postprocess.tone_curve)},
        gfx::uniform_pair{{"tonemap"}, semantic::SpanOne(tonemap)},
        gfx::uniform_pair{{"hdr_headroom"}, semantic::SpanOne(headroom)},
        gfx::uniform_pair{{"hdr_highlights"}, semantic::SpanOne(postprocess.hdr_highlights)},
        gfx::uniform_pair{{"hdr_test"}, semantic::SpanOne(postprocess.hdr_test)},
        gfx::uniform_pair{{"fxaa_texel"}, semantic::SpanOne(fxaa_texel)},
        gfx::uniform_pair{{"bloom_strength"}, semantic::SpanOne(bloom_strength)},
        gfx::uniform_pair{{"bloom"}, semantic::SpanOne(bloom_unit)},
        gfx::uniform_pair{{"zoom_views"}, semantic::Span<const Vecf4>(zoom_views.data(), zoom_views.size())},
        gfx::uniform_pair{{"zoom_spans"}, semantic::SpanOne(zoom_spans)},
        gfx::uniform_pair{{"zoom_masks"}, semantic::Span<const Vecf4>(zoom_masks.data(), zoom_masks.size())},
        gfx::uniform_pair{{"zoom_count"}, semantic::SpanOne(zoom_count)},
        gfx::uniform_pair{{"vision_views"}, semantic::Span<const Vecf4>(vision_views.data(), vision_views.size())},
        gfx::uniform_pair{{"vision_strengths"}, semantic::SpanOne(vision_strengths)},
        gfx::uniform_pair{{"vision_count"}, semantic::SpanOne(vision_count)});

    // clang-format off
    auto composite_result = api.submit(gfx::draw_command{
                    .program = quad_program,
                    .vertices = quad_vao,
                    .call = {
                         .indexed = false,
                         .mode = gfx::drawing::primitive::triangle_fan,
                    },
                    .data = {{ .arrays = { .count = 4, }}},
                },
                gfx::make_sampler_list(
                    gfx::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source"sv, 0},
                        blur_source,
                    },
                    gfx::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"zoom_mask"sv, 1},
                        zoom_sampler,
                    },
                    gfx::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"bloom"sv, 2},
                        bloom_sampler,
                    }),
                params_v,
                std::move(params_f));
    // clang-format on
    if(composite_result.has_value())
        cWarning(
            "ScreenClear composite failed: {}", std::get<1>(*composite_result));

    comp_app::interfaces::GraphicsFramebuffer* framebuffer =
        e.service<comp_app::GraphicsFramebuffer>();

    auto fb_size = framebuffer->size();
    Vecf2 item_scale{2.f / fb_size.w, 2.f / fb_size.h};
    f32   one = 1.f;
    Vecf2 no_blur{0.f, 0.f};
    effect_mode = 0;
    i32   no_curve = 0;

    params_f = gfx::make_uniform_list(
        typing::graphics::ShaderStage::Fragment,
        gfx::uniform_pair{{"gamma"sv}, semantic::SpanOne(one)},
        gfx::uniform_pair{{"scale"sv}, semantic::SpanOne(uvscale)},
        gfx::uniform_pair{{"offset"sv}, semantic::SpanOne(offset)},
        gfx::uniform_pair{{"exposure"sv}, semantic::SpanOne(one)},
        gfx::uniform_pair{{"blur_distance"}, semantic::SpanOne(no_blur)},
        gfx::uniform_pair{
            {"rgb_comp_defocus"}, semantic::SpanOne(postprocess.rgb_comp)},
        gfx::uniform_pair{{"mode"}, semantic::SpanOne(effect_mode)},
        gfx::uniform_pair{{"tint"}, semantic::SpanOne(tint)},
        gfx::uniform_pair{{"tone_curve"}, semantic::SpanOne(no_curve)},
        gfx::uniform_pair{{"tonemap"}, semantic::SpanOne(overlay_tonemap)},
        gfx::uniform_pair{{"hdr_headroom"}, semantic::SpanOne(sdr_only)},
        gfx::uniform_pair{{"hdr_highlights"}, semantic::SpanOne(sdr_only)},
        gfx::uniform_pair{{"hdr_test"}, semantic::SpanOne(no_test)},
        gfx::uniform_pair{{"fxaa_texel"}, semantic::SpanOne(no_fxaa)},
        gfx::uniform_pair{{"bloom_strength"}, semantic::SpanOne(no_bloom)},
        gfx::uniform_pair{{"bloom"}, semantic::SpanOne(bloom_unit)},
        gfx::uniform_pair{{"zoom_views"}, semantic::Span<const Vecf4>(zoom_views.data(), zoom_views.size())},
        gfx::uniform_pair{{"zoom_spans"}, semantic::SpanOne(zoom_spans)},
        gfx::uniform_pair{{"zoom_masks"}, semantic::Span<const Vecf4>(zoom_masks.data(), zoom_masks.size())},
        gfx::uniform_pair{{"zoom_count"}, semantic::SpanOne(no_zoom)},
        gfx::uniform_pair{{"vision_views"}, semantic::Span<const Vecf4>(vision_views.data(), vision_views.size())},
        gfx::uniform_pair{{"vision_strengths"}, semantic::SpanOne(vision_strengths)},
        gfx::uniform_pair{{"vision_count"}, semantic::SpanOne(no_zoom)});

    for(screen_quad_t const& draw : extra_quads)
    {
        if(draw.sampler.expired())
            continue;

        tint = draw.tint.value_or(Vecf4{1, 1, 1, 1});

        Vecf3 translation(Vecf2(draw.position) * item_scale - 1.f, 0.f);
        Vecf3 scale(
            draw.size.x * item_scale.x, draw.size.y * item_scale.y, 1.f);

        uvscale = draw.atlas_scale;
        offset  = draw.atlas_offset;

        transform = glm::scale(
            glm::translate(glm::identity<Matf4>(), translation), scale);
        // clang-format off
        api.submit(gfx::draw_command{
                    .program = quad_program,
                    .vertices = quad_vao,
                    .call = {
                         .indexed = false,
                         .mode = gfx::drawing::primitive::triangle_fan,
                    },
                    .data = {{ .arrays = { .count = 4 }}},
                },
                gfx::make_sampler_list(gfx::sampler_definition_t{
                    typing::graphics::ShaderStage::Fragment,
                    {"source"sv},
                    draw.sampler.lock()
                }),
                params_v,
                params_f,
                gfx::blend_state{});
        // clang-format on
    }

    extra_quads.clear();
}

bool ScreenClear::zoom_mask_for(
    gfx::system& api, BitmapCache<halo_version>& cache, PostProcessParameters::zoom_blur_t const& blur)
{
    auto const key = cache.resolve(*blur.mask, blur.image);
    if(zoom_mask_of == key)
        return zoom_mask != nullptr;
    /* Not cached yet: asked again next frame */
    auto plane = cache.alpha_plane(key);
    if(!plane)
        return false;
    zoom_mask_of            = key;
    auto const& [alpha, size] = *plane;
    std::vector<u8> rgba(alpha.size() * 4);
    for(size_t i = 0; i < alpha.size(); i++)
        std::fill_n(rgba.begin() + static_cast<std::ptrdiff_t>(i * 4), 4, alpha[i]);
    zoom_mask = api.alloc_texture(gfx::textures::d2, PixDesc(pix_fmt::RGBA8), 1);
    zoom_mask->alloc(size_3d<u32>{static_cast<u32>(size.x), static_cast<u32>(size.y), 1});
    zoom_mask->upload(semantic::Span<const u8>(rgba.data(), rgba.size()), Veci2{}, size);
    zoom_mask_sampler = zoom_mask->sampler();
    zoom_mask_sampler->alloc();
    zoom_mask_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
    zoom_mask_sampler->set_edge_policy(0, typing::WrapPolicy::Clamp);
    zoom_mask_sampler->set_edge_policy(1, typing::WrapPolicy::Clamp);
    return true;
}

void ScreenClear::load_quad(gleam::system& api)
{
    using vecb4 = typing::vectors::tvector<libc_types::i8, 4>;
    using vecb2 = typing::vectors::tvector<libc_types::i8, 2>;

    struct vertex_t
    {
        vecb2 pos;
        vecb2 tex;
    };

    quad_vbo = api.alloc_buffer(gfx::buffers::vertex, RSCA::ReadOnly);
    quad_vbo->alloc();
    std::array<vecb4, 6> vbo = {{
        vecb4{0, 0, 0, 0},
        vecb4{127, 0, 127, 0},
        vecb4{127, 127, 127, 127},
        vecb4{0, 127, 0, 127},

    }};
    quad_vbo->commit(vbo);
    quad_vao = api.alloc_vertex_array();
    quad_vao->alloc();
    quad_vao->add(
        gfx::vertex_attribute::from_member(
            &vertex_t::pos, gfx::vertex_float_type));
    auto tex = gfx::vertex_attribute::from_member(
        &vertex_t::tex, gfx::vertex_float_type);
    tex.index = 1;
    quad_vao->add(tex);
    quad_vao->set_buffer(gfx::buffers::vertex, quad_vbo, 0);
    quad_vao->set_attribute_names({
        {"pos", 0},
        {"tex", 1},
    });
    quad_vao->force_attribute_names();
}

void ScreenClear::load_resources(gleam::system& api, BlamResources& resources)
{
    if(!quad_vao)
        load_quad(api);

    if(resources.color)
    {
        for(std::size_t i = 0; i < blur_chain.size(); i++)
        {
            blur_chain[i] = api.alloc_texture(
                gfx::textures::d2, resources.color->m_format, 1);
            blur_chain[i]->alloc(size_3d<u32>{16, 16, 1});

            auto& sampler = blur_chain_samplers[i];
            sampler       = blur_chain[i]->sampler();
            sampler->alloc();
            sampler->set_filtering(
                typing::Filtering::Linear, typing::Filtering::Linear);
        }
    }

    quad_program = api.alloc_program();
    quad_program->add(
        gfx::program_t::stage_t::Vertex,
        api.alloc_shader(
            semantic::mem_chunk<const char>::ofContainer(
                blam::loading::screen_clear_vert)));
    quad_program->add(
        gfx::program_t::stage_t::Fragment,
        api.alloc_shader(
            semantic::mem_chunk<const char>::ofContainer(
                blam::loading::screen_clear_frag)));
    if(auto res = quad_program->compile(); res.has_error())
        cDebug("Error compiling quad shader: {0}", res.error());

    auto compile_blur_stage =
        [&api](std::string_view fragment, std::string_view name) {
            auto program = api.alloc_program();
            program->add(
                gfx::program_t::stage_t::Vertex,
                api.alloc_shader(
                    semantic::mem_chunk<const char>::ofContainer(
                        blam::loading::screen_clear_vert)));
            program->add(
                gfx::program_t::stage_t::Fragment,
                api.alloc_shader(
                    semantic::mem_chunk<const char>::ofContainer(fragment)));
            if(auto res = program->compile(); res.has_error())
                cDebug("Error compiling {0} shader: {1}", name, res.error());
            return program;
        };

    blur_down_program =
        compile_blur_stage(blam::loading::blur_down_frag, "blur downsample");
    blur_up_program =
        compile_blur_stage(blam::loading::blur_up_frag, "blur upsample");
    bloom_bright_program =
        compile_blur_stage(blam::loading::bloom_bright_frag, "bloom");

    if(resources.color)
    {
        offscreen_sampler = resources.color->sampler();
        offscreen_sampler->alloc();
        offscreen_sampler->set_filtering(
            typing::Filtering::Linear, typing::Filtering::Linear);
        offscreen_sampler->set_edge_policy(0, typing::WrapPolicy::Clamp);
        offscreen_sampler->set_edge_policy(1, typing::WrapPolicy::Clamp);
    }

}

void alloc_renderer(EntityContainer& container)
{
    ProfContext _;
    auto&       api = container.subsystem_cast<gfx::system>();

    alloc_frame_pressure(container);
    container.register_subsystem_inplace<ScreenClear>();
    /* Others hook in either way; the ES 2.0 renderer just never calls them */
    container.register_subsystem_inplace<RenderHooks>();
    if(std::get<0>(api.api_version()) == 2)
    {
        container
            .register_subsystem_inplace<LegacyMeshRenderer<halo_version>>();
    } else
    {
        container.register_subsystem_inplace<DrawListBuilder<halo_version>>(
            &api,
            std::ref(container.subsystem_cast<BlamResources>()),
            std::ref(container.subsystem_cast<RenderingParameters>()),
            std::ref(container.subsystem_cast<ShaderCache<halo_version>>()),
            std::ref(container.subsystem_cast<BitmapCache<halo_version>>()));
        container.register_subsystem_inplace<MeshRenderer<halo_version>>(
            &api,
            std::ref(container.subsystem_cast<BlamResources>()),
            std::ref(container.subsystem_cast<RenderingParameters>()),
            std::ref(container.subsystem_cast<ShaderCache<halo_version>>()),
            std::ref(container.subsystem_cast<BitmapCache<halo_version>>()),
            std::ref(container.subsystem_cast<BSPCache<halo_version>>()));
#ifndef DISABLE_GAMEPLAY_RENDERERS
        alloc_gravity_storm(container);
        alloc_monitors(container);
#endif
    }
}

void alloc_loading_screen(EntityContainer& container)
{
#ifndef DISABLE_LOADING_SCREEN
    auto& api = container.subsystem_cast<gfx::system>();
    if(std::get<0>(api.api_version()) == 2)
        return;
    auto& screen = container.register_subsystem_inplace<LoadingScreen>();
    screen.load_resources(api);
    /* Linked, with their vertex arrays' attributes, before the map's programs
     * are queued, or they wait behind them */
    auto wait = [](gfx::program_t& program) {
        while(program.m_async_waiting)
            if(auto ready = program.check_async_ready(); !ready.has_value())
                break;
    };
    for(auto const& [program, vao] :
        {std::pair{screen.loading_program, screen.quad_vao},
         std::pair{screen.zoom_program, screen.quad_vao},
         std::pair{screen.ring_program, screen.loading_vao}})
    {
        wait(*program);
        api.prepare_program(*program, *vao);
        wait(*program);
    }
#endif
}
