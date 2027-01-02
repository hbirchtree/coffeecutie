#pragma once

#include "caching/caching.h"
#include "gx/textures.h"

using libc_types::i32; /* sotr.h takes it from its includer */
#include "../../gx-bsp/sotr.h"

#include <array>
#include <map>
#include <vector>

namespace gx {

/* A shader tag as TEV stages: what stays the same from frame to frame */
struct material_t
{
    enum kind_t : u8
    {
        none,        /*!< Nothing here draws it yet */
        environment, /*!< senv: base, detail and lightmap */
        model,       /*!< soso: base times light */
        layers,      /*!< schi, scex: up to four maps combined */
        combiners,   /*!< sotr */
        water,       /*!< swat */
    };

    /* How a map scrolls along u or v (animation_function, seconds, tiles) */
    struct uv_anim_t
    {
        blam::shader::animation_function function{};
        f32                              period{0.f}, scale{1.f};
    };

    struct layer_t
    {
        generation_idx_t map;
        Vecf2            scale{1.f}, offset{0.f};
        uv_anim_t        u, v;

        Matf4 matrix(f32 secs) const;
    };

    struct constants_t
    {
        Vecf4                            lower{0.f}, upper{0.f}, color1{0.f};
        blam::shader::animation_function function{};
        f32                              period{0.f};
        blam::shader::animation_src      source{};
    };

    /* A gun's rounds: its first map's frames are digits */
    struct counter_t
    {
        blam::tagref_t const* digits{nullptr};
        u32                   limit{1};
        bool                  down{false};

        /* place: 0 for the ones */
        i16 digit(f32 function, u32 place) const;
    };

    kind_t                               kind{none};
    std::shared_ptr<gexxo::program_t>    program; /*!< layers and combiners */
    std::vector<layer_t>                 maps;    /*!< environment: base, detail; model: base */
    std::vector<constants_t>             constants;
    std::vector<gx_sotr::konst_recipe_t> recipes;
    counter_t                            counter;

    /* The TEV's constants at a time; functions are the object's, as sources name them */
    std::array<std::optional<Vecf4>, 4> konst(f32 secs, std::array<f32, 4> const& functions) const;
};

struct material_store
{
    material_t const& get(ShaderCache<halo_version>& shaders, gexxo::api& api, generation_idx_t shader);

    void clear()
    {
        m_materials.clear();
    }

  private:
    std::map<cache_id_t, material_t> m_materials;
};

/* The TEV programs that don't depend on a tag */
struct programs_t
{
    explicit programs_t(gexxo::api& api);

    std::shared_ptr<gexxo::program_t> texture;            /*!< One map as it is, times nothing */
    std::shared_ptr<gexxo::program_t> lightmapped;        /*!< tex0 * tex1 */
    std::shared_ptr<gexxo::program_t> lightmapped_detail; /*!< tex0 * tex2 * 2 * tex1 */
    std::shared_ptr<gexxo::program_t> lit;                /*!< tex0 times the vertex light */
    std::shared_ptr<gexxo::program_t> lit_flat;           /*!< The vertex light alone */
    std::shared_ptr<gexxo::program_t> tinted;             /*!< tex0 times the vertex colour, alpha too */
};

} // namespace gx
