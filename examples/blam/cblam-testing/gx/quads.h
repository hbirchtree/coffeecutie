#pragma once

#include "gx/textures.h"

#include <coffee/graphics/apis/gexxo/rhi.h>

#include <array>
#include <functional>
#include <optional>
#include <vector>

namespace gx {

/* Triangles that change every frame, for effects and the HUD: gathered into
 * runs that share a texture, then sent straight to the GP */
struct quads_t
{
    enum kind_t : u8
    {
        alpha,           /*!< Texture times colour, over what is behind */
        text,            /*!< As alpha, from a font's atlas */
        coverage,        /*!< The colour, as much as the texel is bright */
        add,             /*!< Black adds nothing */
        multiply,        /*!< Towards white where the alpha is low */
        double_multiply, /*!< As multiply, grey changes nothing */
        hud,             /*!< Premultiplied: alpha is how much of what is behind it hides */
        meter,           /*!< Lit where the texel's ramp is under the fill */
        darken,          /*!< The brighter the texel, the darker what is behind */
        clear_of,        /*!< The colour where the texel is dark */
        solid,           /*!< The colour alone, premultiplied */
        cutout,          /*!< As it is where the texel isn't clear, with depth */
        kinds,
    };

    struct vertex_t
    {
        Vecf3             position;
        std::array<u8, 4> color;
        Vecf2             tex;
    };

    struct target_t
    {
        Matf4 const*                                      view{nullptr}; /*!< None: positions are clip space */
        std::optional<gexxo::draw_command::perspective_t> lens;
        bool                                              depth{false};
        std::function<void(kind_t)>                       fog{}; /*!< Before each run */
    };

    explicit quads_t(gexxo::api& api);
    /* Once GX is up: before that, its write pipe hangs the console */
    static void load_swap_tables();

    /* What the next vertices are drawn with */
    void use(kind_t kind, texture_ptr const& texture, f32 fill = 0.f, Vecf4 const& empty = Vecf4{0.f});
    void add_vertex(Vecf3 const& position, std::array<u8, 4> const& color, Vecf2 const& tex)
    {
        if(m_count % block_size == 0)
            start_block();
        m_block[m_count++ % block_size] = {position, color, tex};
    }
    /* A rectangle in clip space, y up; rect is left, top, right, bottom */
    void add_rect(Vecf4 const& rect, std::array<u8, 4> const& color, Vecf4 const& uv = {0.f, 0.f, 1.f, 1.f});
    void flush(target_t const& target);

    static std::array<u8, 4> pack(Vecf4 const& c)
    {
        auto part = [](f32 v) { return static_cast<u8>(std::clamp(v, 0.f, 1.f) * 255.f); };
        return {part(c.r), part(c.g), part(c.b), part(c.a)};
    }

  private:
    /* How a texture's channels are to be read */
    enum swap_t : u8
    {
        as_is,
        intensity_alpha, /*!< Halo's A8Y8, which MapTranscode stores the other way around */
        green_alpha,     /*!< Its alpha was dropped: how bright it is stands in */
        swaps,
    };

    struct run_t
    {
        kind_t      kind;
        texture_ptr texture;
        f32         fill;
        Vecf4       empty;
        u32         offset;
    };

    void start_block();
    std::shared_ptr<gexxo::program_t> const& program(kind_t kind, gexxo::texture_t const* texture);

    gexxo::api&                                                            m_api;
    /* Vertices in pieces of whole triangles: a growing array finds no room
     * in a full heap. Sent before a flush returns */
    static constexpr u32                                                   block_size = 1020;
    std::vector<std::shared_ptr<gexxo::buffer_t>>                          m_blocks;
    std::shared_ptr<gexxo::vertex_array_t>                                 m_array;
    vertex_t*                                                              m_block{nullptr}; /*!< The one being filled */
    u32                                                                    m_count{0};
    std::array<std::array<std::shared_ptr<gexxo::program_t>, swaps>, kinds> m_programs;
    std::vector<run_t>                                                     m_runs;
};

} // namespace gx
