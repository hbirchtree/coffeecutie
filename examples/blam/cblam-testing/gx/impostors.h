#pragma once

#include "components.h"
#include "gx/textures.h"

#include <coffee/graphics/apis/gexxo/rhi_draw.h>

#include <map>
#include <memory_resource>
#include <optional>

namespace gx {

/* Pictures of models seen from the side, for those far off that have no lower
 * detail levels of their own. Trees, mostly */
struct impostors_t
{
    static constexpr f32 margin = 1.06f; /*!< Around the model in its picture */

    struct entry_t
    {
        f32         bottom{0.f}, top{0.f}; /*!< Along the model's z */
        f32         reach{0.f};            /*!< From its z axis */
        bool        measured{false};
        bool        never{false}; /*!< Has too few vertices, or parts that blend */
        texture_ptr texture;      /*!< None until there is a picture */
        Vecf3       facing{0.f};  /*!< The way it was looked at */
        u32         retry_at{0};

        u16 height() const
        {
            return reach * 4.f < top - bottom ? 256 : 128;
        }
        u16 width() const
        {
            return reach * 2.f > (top - bottom) * .6f ? 128 : 64;
        }

        /* Seen from too far round for its picture */
        bool stale(Vecf3 const& now) const
        {
            return !texture || glm::dot(now, facing) < .94f;
        }
    };

    /* What to draw a model with for its picture */
    struct shot_t
    {
        Matf4                               view;
        gexxo::draw_command::perspective_t lens;
    };

    entry_t& of(Model const& model)
    {
        return m_entries[{model.model.i, model.permutations}];
    }
    /* From here to end() what is drawn goes to the picture. Nothing when there is no room */
    std::optional<shot_t> begin(
        entry_t& entry, Model const& model, Vecf3 const& facing, std::pmr::memory_resource& memory);
    void end(entry_t& entry, Vecf3 const& facing, GXColor const& clear);
    /* After the GP is done with them */
    void clear()
    {
        m_entries.clear();
    }

  private:
    std::map<std::pair<cache_id_t, u32>, entry_t> m_entries; /*!< By model and permutations */
};

/* Leaves out texels that are more clear than not */
inline void cut_out(bool on)
{
    GX_SetAlphaCompare(on ? GX_GEQUAL : GX_ALWAYS, 128, GX_AOP_AND, GX_ALWAYS, 0);
    /* Or depth is written for those too */
    GX_SetZCompLoc(on ? GX_FALSE : GX_TRUE);
}

} // namespace gx
