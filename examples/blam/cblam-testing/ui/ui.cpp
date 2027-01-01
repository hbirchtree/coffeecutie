#include "ui/ui.h"

#include <glm/gtc/packing.hpp>
#include <bit>
#include <cctype>
#include <set>

#include "coffee/core/types/input/event_types.h"
#include "audio/sounds.h"
#include "components.h"
#include "data.h"
#include "graphics_api.h"
#include "ui/hud.h"
#include "caching/shader_compiler.h"
#include "ui/ui_caching.h"
#include "ui/ui_data.h"
#include "ui/ui_keyboard.h"

#include <coffee/core/files/cfiles.h>
#include <coffee/graphics/apis/gleam/rhi_submit.h>
#include <coffee/image/font.h>
#include <utf8cpp/utf8.h>
#include <glm/gtx/matrix_transform_2d.hpp>
#include <magic_enum/magic_enum.hpp>
#include <peripherals/semantic/chunk.h>
#include <peripherals/stl/enumerate.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

/* Handler ids run past magic_enum's default range */
template<>
struct magic_enum::customize::enum_range<blam::ui_element::function_t>
{
    static constexpr int min = 0;
    static constexpr int max = 255;
};

using semantic::RSCA;

/* One open menu, owned by a seat (or any seat, for the main menu) */
struct UIScreen
{
    using value_type = UIScreen;
    using type       = compo::alloc::VectorContainer<value_type>;
    using tag_type   = type;

    static constexpr u32 any_seat = ~0u;

    struct frame_t
    {
        generation_idx_t widget;
        /* Child index per level, root first. Kept per frame so going back
         * restores the previous selection. */
        std::vector<u16> focus{};
        /* Text entry the engine overlays on name screens */
        std::optional<VirtualKeyboard> keyboard{};
        /* The provider's row below a column list's own that has focus */
        std::optional<u16> extra{};
        /* The provider's page this screen shows, if any */
        std::string page{};
        /* The provider's canvas drawn in place of the widget, if any */
        std::string canvas{};
        /* replace_self_with_widget on a child swaps only that slot; slots
         * are child indices from the root. Quadrants share one tag, so this
         * can't live in the cache. Each slot keeps its earlier widgets for
         * back, last on top. */
        std::vector<std::pair<std::vector<u16>, std::vector<generation_idx_t>>> replaced{};
        /* For widgets that close themselves after a while */
        std::chrono::steady_clock::time_point opened{std::chrono::steady_clock::now()};

        generation_idx_t at(
            std::vector<u16> const& slot, generation_idx_t original) const
        {
            for(auto const& [where, widgets] : replaced)
                if(where == slot)
                    return widgets.back();
            return original;
        }

        void replace(std::vector<u16> const& slot, generation_idx_t widget)
        {
            for(auto& [where, widgets] : replaced)
                if(where == slot)
                {
                    widgets.push_back(widget);
                    return;
                }
            replaced.emplace_back(slot, std::vector<generation_idx_t>{widget});
        }

        /* Puts the slot's previous widget back; false when it has none */
        bool restore(std::vector<u16> const& slot)
        {
            for(auto it = replaced.begin(); it != replaced.end(); ++it)
                if(it->first == slot)
                {
                    it->second.pop_back();
                    if(it->second.empty())
                        replaced.erase(it);
                    return true;
                }
            return false;
        }
    };

    u32                  seat{any_seat};
    blam::vec4i16        box{0, 0, 640, 480};
    generation_idx_t     home; /*!< shown by UINavigation::open */
    std::vector<frame_t> stack; /*!< back() is on screen; empty = closed */
    /* Pause menus by split-screen player count, sorted; opened in the
     * pausing player's viewport */
    std::vector<std::pair<u32, generation_idx_t>> variants;

    /* Selected value of each spinner_list, until settings back them */
    std::vector<std::pair<blam::ui_element const*, u16>> spinner_values;

    bool accepts(u32 seat_idx) const
    {
        return seat == any_seat || seat == seat_idx;
    }

    u16& spinner_value(blam::ui_element const* spinner)
    {
        for(auto& [widget, value] : spinner_values)
            if(widget == spinner)
                return value;
        return spinner_values.emplace_back(spinner, 0).second;
    }

    u16 spinner_value(blam::ui_element const* spinner) const
    {
        for(auto const& [widget, value] : spinner_values)
            if(widget == spinner)
                return value;
        return 0;
    }
};

using UIRendererManifest = compo::SubsystemManifest<
    type_list_t<UIScreen>,
    type_list_t<
        gfx::system,
        RenderingParameters,
        ScreenText,
        UIEventBus,
        UIDataSource,
        const HudScene>,
    type_list_t<
        comp_app::DisplayInfo,
        comp_app::GraphicsFramebuffer,
        comp_app::MouseInput,
        comp_app::KeyboardInput,
        comp_app::BasicEventBus<Coffee::Input::CIEvent>,
        comp_app::EventBus<SoundEvent>>>;

struct UIRenderer : compo::RestrictedSubsystem<UIRenderer, UIRendererManifest>
{
    using type  = UIRenderer;
    using Proxy = compo::proxy_of<UIRendererManifest>;

    struct vertex_t
    {
        Vecf2 position;
        Vecf2 tex_coord;
    };

    struct instance_vertex_t
    {
        Vecf4                        color;
        Vecf4                        tex_scale_offset{};
        typing::vector_types::Vecui4 texture_source{};
        /* x: draw_flags_t; meters: y the empty color as RGBA8, z the fill */
        u32 extra[4] = {};
    };

    /* GL ES 2: the quad's instance data repeated on its vertices */
    struct legacy_vertex_t
    {
        Vecf2 position;
        Vecf2 tex_coord;
        Vecf4 color;
        Vecf4 tex_scale_offset;
        Vecf4 params; /* flags, meter fill */
        Vecf4 empty;
    };

    enum draw_flags_t : u32
    {
        use_alpha = 0x1, /* the color's alpha fades the texel */
        meter     = 0x2,
        solid     = 0x4, /* the color alone */
        premultiplied = 0x8, /* the texel's color is its coverage, and the
                              * color's alpha how much it covers */
        darken = 0x10, /* the texel's brightness is how dark what is behind turns */
        clear_of = 0x40, /* the color where the texel is dark: a tint inside a mask */
        glow = 0x80, /* solid, its alpha scaled by the vertices' second texture coordinate */
        plasma = 0x20, /* Xbox: noise veins over the texel; y the noise's layer, z/w its atlas rect as halves,
                        * bits 16+ of x the time */
    };

    struct atlas_intermediate_t
    {
        Vecf2 atlas_offset;
        Vecf2 atlas_scale;
        u32   layer;
    };

    UIRenderer(
        gfx::api&                     api,
        UIElementCache<halo_version>& ui_cache,
        BitmapCache<halo_version>&    bitm_cache,
        FontCache<halo_version>&      font_cache)
        : api(api)
        , ui_cache(ui_cache)
        , bitm_cache(bitm_cache)
        , font_cache(font_cache)
    {
        using namespace std::string_view_literals;

        priority = 850;

        /* GL ES 2 draws through load_legacy() instead */
        m_legacy = std::get<0>(api.api_version()) == 2;
        if(m_legacy)
            return;

        m_instance_slots = materials::ui_instances(
            static_cast<libc_types::u32>(api.limits().buffers.ubo_size));
        create_shaders(
            api,
            std::array<shader_pair_t, 1>{{
                {
                    .vertex_file   = "ui"sv,
                    .fragment_file = "ui"sv,
                    .shader        = ui_painter,
                },
            }});
        vertices = api.alloc_buffer(
            gfx::buffers::vertex, RSCA::WriteOnly | RSCA::Streaming);
        instance_vertices = api.alloc_buffer(
            gfx::buffers::constants, RSCA::WriteOnly | RSCA::Streaming);
        array = api.alloc_vertex_array();

        vertices->alloc();
        instance_vertices->alloc();
        array->alloc();

        array->add(gfx::vertex_attribute::from_member(&vertex_t::position));
        array->add(
            gfx::vertex_attribute::from_member(&vertex_t::tex_coord).at(1));
        array->set_buffer(gfx::buffers::vertex, vertices, 0);
    }

    gfx::api&                     api;
    UIElementCache<halo_version>& ui_cache;
    BitmapCache<halo_version>&    bitm_cache;
    FontCache<halo_version>&      font_cache;

    /* Lines set in a full typeface, each rasterized once into the font
     * atlas's spare layer, where its coverage is drawn like a glyph's */
    struct typeset_key_t
    {
        std::string text;
        u32         px;
        u32         max_width;

        auto operator<=>(typeset_key_t const&) const = default;
    };
    struct typeset_entry_t
    {
        Vecf4 uv;     /*!< as glyph_uv */
        Vecf2 size;   /*!< px */
        Vecf2 origin; /*!< pen start of the baseline in it, px */
        f32   advance{0.f}; /*!< pen travel, px */
    };
    std::optional<image::font::typeface>       m_typeface;
    std::unique_ptr<Coffee::Resource>          m_typeface_file;
    std::vector<std::vector<std::byte>>        m_extra_fonts;
    bool                                       m_typeface_tried{false};
    std::map<typeset_key_t, typeset_entry_t>   m_typeset;
    u32                                        m_typeset_generation{~0u};
    Veci2                                      m_typeset_shelf{0, 0};
    i32                                        m_typeset_shelf_height{0};

    std::shared_ptr<gfx::program_t>      ui_painter;
    std::shared_ptr<gfx::buffer_t>       vertices;
    std::shared_ptr<gfx::buffer_t>       instance_vertices;
    std::shared_ptr<gfx::vertex_array_t> array;

    /* GL ES 2 draws through load_legacy() */
    bool                                 m_legacy{false};
    bool                                 m_legacy_failed{false};
    std::map<u32, std::shared_ptr<gfx::program_t>> m_legacy_programs; /*!< By format << 8 | mode */
    std::shared_ptr<gfx::buffer_t>       m_legacy_vertices;
    std::shared_ptr<gfx::vertex_array_t> m_legacy_array;
    std::shared_ptr<gfx::sampler_t>      m_legacy_sampler;
    std::shared_ptr<gfx::texture_2d_t>   m_legacy_white;
    std::vector<legacy_vertex_t>         m_legacy_data;
    static inline Vecf4 const glow_color{.9f, .03f, .02f, .8f}; /*!< Hurt glow at its strongest */

    Vecf2                           screen_size;
    Vecf2                           mouse_pos;
    Vecf2                           m_mouse_raw{};
    bool                            m_bus_subscribed{false};
    bool                            m_mouse_active{false};
    bool                            m_click_pending{false};
    CIMouseButtonEvent::MouseButton mouse_buttons{CIMouseButtonEvent::NoneBtn};
    generation_idx_t                m_cursor_bitmap;
    /* Xbox: the noise its selected items and their descriptions carry */
    generation_idx_t                m_plasma_noise;
    generation_idx_t                m_default_font; /*!< for text with none */
    std::optional<Vecf2>            m_clip_x; /*!< Glyphs are cut to this span, a marquee's box */
    generation_idx_t                m_hud_font;     /*!< hudg's, for messages */
    VirtualKeyboardData             m_keyboard;
    /* The provider row being drawn in place of the widgets' own text */
    UIDataSource::extra_row_t const* m_row_override{nullptr};
    UIScreen::frame_t const*         m_drawn_frame{nullptr}; /*!< Top of the screen being drawn */
    UIScreen const*                  m_drawn_screen{nullptr};

    /* hudg's button icons, drawn for "%a-button" style tokens in text */
    struct button_icon_t
    {
        generation_idx_t image;
        Vecf4            uv{};     /*!< sprite: left, top, right, bottom */
        Vecf2            size{};   /*!< in texels */
        f32              advance{};
        Vecf4            color{1, 1, 1, 1};
        std::u16string   text; /*!< drawn instead, for text-only entries */
    };
    std::vector<button_icon_t> m_button_icons;
    button_icon_t              m_padlock; /*!< UIDataSource::padlock and padlock_char */
    /* The shader's instance array, UI_INSTANCES */
    size_t m_instance_slots{512};
    /* Scroll position of each PC column list */
    std::map<blam::ui_element const*, u16> m_column_first;
    std::map<std::string, std::vector<generation_idx_t>> m_named_images; /*!< This map's */

    /* Tokens become private-use characters until they are drawn */
    static constexpr char16_t first_icon_char = 0xE000;

    /* Provider hooks; valid during end_restricted */
    UIDataSource*               m_data{nullptr};
    u32                         m_seat{};         /*!< seat of the event */
    u64                         m_screen_id{};    /*!< entity of its screen */
    std::optional<u16>          m_selected;       /*!< nearest list's focus */
    std::set<blam::ui_element::function_t> m_unprovided; /*!< functions logged once */

    /* What the event being applied did, for its sound */
    struct outcome_t
    {
        bool                  moved{false};  /*!< a value or a row changed */
        bool                  acted{false};  /*!< something took the button */
        bool                  failed{false}; /*!< what it ran said no */
        blam::tag_t const*    sound{nullptr}; /*!< its handler's own */
    };
    outcome_t m_outcome;

    /* A handler waiting on a provider's UIFunctionDone */
    struct pending_t
    {
        u64                                token;
        u64                                screen_id;
        UIElementItem const*               widget;
        blam::ui_element::event_handler_t const* handler;
        std::vector<u16>                   slot{};
    };
    std::vector<pending_t> m_pending;

    std::shared_ptr<UIEventBus::queue_type<UIFunctionDone>> m_done_queue;
    std::vector<UIFunctionDone>                              m_done;

    std::shared_ptr<UIEventBus::queue_type<UINavigation>> m_nav_queue;
    std::vector<UINavigation> m_nav_events; /*!< filled by m_nav_queue */

    std::shared_ptr<UIEventBus::queue_type<UIOpenWidget>> m_open_queue;
    std::vector<UIOpenWidget>                             m_open_events;

    /* A real keyboard, while a screen asks for text; Enter and Escape as
     * the accept and back they are on that screen */
    bool                                                m_typing{false};
    std::vector<std::variant<CIKeyEvent, CIWriteEvent>> m_typed;

    struct widget_data_t
    {
        std::vector<vertex_t>&          vertex_data;
        std::vector<instance_vertex_t>& instance_data;
        blam::vec4i16                   box;
    };

    /* All in 640x480 UI space */
    struct layout_data_t
    {
        Vecf2 origin; /*!< the screen's root */
        Vecf2 frame;  /*!< child offsets summed down to this widget */
        /* Focus path below this widget; empty when it isn't on the path */
        gsl::span<u16 const> focus;
        /* Item the owning list has focused, for extended descriptions */
        std::optional<u32> index;
        /* And the string telling of it, where there is one to each */
        std::optional<u32> told{};
        /* Stack entry whose slot replacements apply, and this widget's slot */
        UIScreen::frame_t const* stack_frame{nullptr};
        std::vector<u16>         slot{};
        /* Generated list item this widget belongs to; item_root is the
         * template's own container, which keeps its normal background */
        UIDataSource::list_t const* list{nullptr};
        std::optional<u16>          item{};
        bool                        item_root{false};
        /* Rows the engine fills below a widget whose game data input names
         * them, e.g. the pregame's players: repeated children by order */
        UIDataSource::list_t const* rows{nullptr};
        bool                        row{false}; /*!< item is a row's; its text only replaces when given */
        /* A column list's row: 1 the focused one, 0 another, -1 not a row */
        libc_types::i8 column_row{-1};
        /* The root of a list's description of its focused item, or of a
         * panel placed for one controller (a split screen seat's) */
        bool describes{false};
        /* The seat of the split screen panel this lies in */
        u32 seat{UIScreen::any_seat};
    };

    Vecf2 window_to_ui(Vecf2 const& point)
    {
        // DO NOT TOUCH
        // A LOT OF TRIAL AND ERROR WENT INTO THIS EQUATION!11!!
        auto normalized = point / screen_size;
        f32  aspect     = screen_size.x / screen_size.y;
        auto x_offset   = (screen_size.x - 640) / (2.f * screen_size.x);
        auto x_scale    = 1.f - x_offset * 2.f;
        auto offset     = Vecf2(x_offset, 0);

        auto offset_normalized = normalized - offset;
        return offset_normalized * Vecf2(640 / x_scale, 480);
    }

    Vecf2 ui_to_screen(Vecf2 const& ui_point)
    {
        f32   x_offset   = (screen_size.x - 640) / (2.f * screen_size.x);
        f32   x_scale    = 1.f - x_offset * 2.f;
        Vecf2 normalized = ui_point / Vecf2(640.f / x_scale, 480.f);
        return (normalized + Vecf2(x_offset, 0.f)) * screen_size;
    }

    bool mouse_in_bounds(Vecf2 const& ui_min, Vecf2 const& ui_max)
    {
        Vecf2 smin = ui_to_screen(ui_min);
        Vecf2 smax = ui_to_screen(ui_max);
        return m_mouse_raw.x > smin.x && m_mouse_raw.x < smax.x &&
               m_mouse_raw.y > smin.y && m_mouse_raw.y < smax.y;
    }

    bool mouse_down(
        CIMouseButtonEvent::MouseButton button = CIMouseButtonEvent::LeftButton)
    {
        return mouse_buttons & button;
    }

    /* Walk the widget tree depth-first. Child offsets add up, a widget's
     * bounds only place itself.
     * visit(el, min, max, layout) -> bool: return false to skip children. */
    template<typename Fn>
    void traverse_widget(
        generation_idx_t const& item, layout_data_t const& layout, Fn&& visit)
    {
        UIElementItem& el = ui_cache.find(item)->second;
        if(!el.visible || (m_data && !m_data->shown(el.tag_name)) || hidden_on_page(el.tag_name))
            return;

        auto& bounds = el.ui_element->bounds;
        // bounds stored [y1, x1, y2, x2] as [.x, .y, .z, .w]
        Vecf2 const min = layout.frame + Vecf2(bounds.y, bounds.x);
        Vecf2 const max = layout.frame + Vecf2(bounds.w, bounds.z);

        if(!visit(el, min, max, layout))
            return;

        std::optional<u16> focused;
        if(!layout.focus.empty())
            focused = layout.focus.front();

        /* Its bounds are screen-absolute, and its images follow the list's
         * focused item; a provider row or page focused has none */
        bool const provided = rows_for(m_drawn_frame, el.tag_name) && m_drawn_frame &&
                              (m_drawn_frame->extra || in_place(m_drawn_frame, el.tag_name));
        if(el.extended_description.valid() && !provided)
        {
            /* A column list's rows also name the focused item for it */
            auto const* described = column_rows(el).empty() ? nullptr : rows_of(el);
            traverse_widget(
                el.extended_description,
                layout_data_t{
                    .origin = layout.origin,
                    .frame  = layout.origin,
                    .index  = focused.value_or(0),
                    .told   = describes_focus(el) ? focused
                              : focused             ? spinner_choice(el, *focused)
                                                    : std::nullopt,
                    .list   = described,
                    .item   = described ? std::optional<u16>(described->get()) : std::nullopt,
                    .row    = described != nullptr,
                    .describes = true,
                    .seat      = layout.seat,
                },
                visit);
        }

        if(el.children.empty())
            return;
        auto children_opt = el.ui_element->child_widgets.data(bitm_cache.magic);
        if(!children_opt.has_value())
            return;
        auto const children = children_opt.value();
        /* Generated items are centred on the selected one */
        auto const* list     = list_of(el);
        auto const* rows     = list ? nullptr : rows_of(el);
        if(!rows)
            rows = layout.rows;
        /* Children sharing a tag are a widget's rows, in order; so are a
         * column list's list_item children, scrolled to the selection */
        std::map<std::string_view, u16> row_counts, row_at;
        auto const shown  = column_rows(el);
        u16 const  scroll = shown.empty() ? 0 : column_first(el, static_cast<u16>(shown.size()));
        if(rows && !list)
            for(auto const& child : el.children)
                if(auto const* item = find_item(child))
                    row_counts[item->tag_name]++;
        i32 const   first    = list ? static_cast<i32>(list->get()) -
                                    static_cast<i32>(el.children.size() / 2)
                                    : 0;
        for(auto const& [i, child] : stl_types::const_enumerate(el.children))
        {
            std::optional<u16> item = layout.item;
            bool               row  = layout.row;
            auto const*        from = list ? list : layout.list;
            /* A column row's selection arrows show only while it has focus;
             * its scroll buttons never, the rows are never scrolled */
            if(layout.column_row >= 0)
            {
                std::string_view const name = children[i].name.str();
                if(name.starts_with("scroll_") || (name == "list_item_arrows" && layout.column_row == 0))
                    continue;
            }
            if(list)
            {
                i32 const at = first + static_cast<i32>(i);
                if(at < 0 || at >= static_cast<i32>(list->count()))
                    continue;
                item = static_cast<u16>(at);
            } else if(auto const at = std::find(shown.begin(), shown.end(), i); at != shown.end())
            {
                u16 const shows = scroll + static_cast<u16>(at - shown.begin());
                if(shows >= rows->count())
                    continue;
                item = shows;
                row  = true;
                from = rows;
            } else if(auto const* child_item = rows ? find_item(child) : nullptr;
                      child_item && row_counts[child_item->tag_name] > 1)
            {
                u16 const at = row_at[child_item->tag_name]++;
                if(at >= rows->count() || (rows->has && !rows->has(child_item->tag_name, at)))
                    continue;
                item = at;
                row  = true;
                from = rows;
            }
            auto const& meta  = children[i];
            bool const  panel = (static_cast<u32>(meta.flags) &
                                static_cast<u32>(
                                    blam::ui_element::child_widget_t::flags_t::use_custom_controller_index)) != 0;
            auto        slot  = layout.slot;
            slot.push_back(static_cast<u16>(i));
            auto const widget =
                layout.stack_frame ? layout.stack_frame->at(slot, child) : child;
            traverse_widget(
                widget,
                layout_data_t{
                    .origin = layout.origin,
                    .frame  = layout.frame + Vecf2(meta.horizontal_offset,
                                                   meta.vertical_offset),
                    .focus  = focused == i ? layout.focus.subspan(1)
                                           : gsl::span<u16 const>{},
                    .index       = layout.index,
                    .told        = layout.told,
                    .stack_frame = layout.stack_frame,
                    .slot        = std::move(slot),
                    .list        = from,
                    .item        = item,
                    .item_root   = list != nullptr,
                    .rows        = rows,
                    .row         = row,
                    .column_row  = std::find(shown.begin(), shown.end(), i) == shown.end() ? libc_types::i8(-1)
                                   : item == rows->get()                              ? libc_types::i8(1)
                                                                                      : libc_types::i8(0),
                    .describes = panel,
                    .seat      = panel ? static_cast<u32>(meta.custom_controller_index) : layout.seat,
                },
                visit);
        }
    }

    using eh_t = blam::ui_element::event_handler_t;

    UIElementItem* find_item(generation_idx_t const& id)
    {
        auto it = ui_cache.find(id);
        return it != ui_cache.end() ? &it->second : nullptr;
    }

    static bool tabs_through_children(UIElementItem const& el)
    {
        using flags_t = blam::ui_element::flags_t;
        return has_flag(el, flags_t::dpad_ud_tabs_through_children) ||
               has_flag(el, flags_t::dpad_lr_tabs_through_children) ||
               has_flag(el, flags_t::dpad_ud_tabs_through_items) ||
               has_flag(el, flags_t::dpad_lr_tabs_through_items);
    }

    /* A list whose description has a string to each entry, the focused
     * one's shown */
    bool describes_focus(UIElementItem const& el) const
    {
        using input_t = blam::ui_element::data_function_t;
        auto inputs   = el.ui_element->data_inputs.data(bitm_cache.magic);
        return inputs.has_value() && std::ranges::any_of(inputs.value(), [](auto const& input) {
                   return input.function == input_t::player_settings_menu_update_desc ||
                          input.function == input_t::playlist_settings_menu_update_desc ||
                          input.function == input_t::gametype_select_menu_update_desc ||
                          input.function == input_t::multiplayer_type_menu_update_desc ||
                          input.function == input_t::difficulty_menu_update_desc;
               });
    }

    /* A spinner menu's description has a string to each choice, row after row */
    std::optional<u16> spinner_choice(UIElementItem const& menu, u16 focused)
    {
        u16 at = 0;
        for(auto const& [i, row] : stl_types::const_enumerate(menu.children))
        {
            auto const* item = find_item(row);
            if(!item)
                continue;
            UIElementItem const* spinner = nullptr;
            for(auto child : item->children)
                if(auto const* inner = find_item(child);
                   inner && inner->ui_element->widget_type == blam::ui_element::widget_type_t::spinner_list)
                    spinner = inner;
            if(!spinner)
                continue;
            /* One string to a value in the map's own list, one to a generated list */
            auto const choices = std::max<size_t>(spinner->text_strings.size(), 1);
            if(i != focused)
            {
                at += static_cast<u16>(choices);
                continue;
            }
            u16 const value = spinner->text_strings.empty() ? 0 : spinner_get(m_drawn_screen, *spinner);
            /* Choices added past the map's own have no description */
            return value < choices ? static_cast<u16>(at + value) : std::numeric_limits<u16>::max();
        }
        return std::nullopt;
    }

    static bool has_flag(UIElementItem const& el, blam::ui_element::flags_t f)
    {
        return static_cast<u32>(el.ui_element->flags) & static_cast<u32>(f);
    }

    /* The provider's rows, for a widget whose game data input fills the
     * repeated children below it */
    UIDataSource::list_t const* rows_of(UIElementItem const& el) const
    {
        using items_t = blam::ui_element::list_items_t;
        bool const column = el.ui_element->widget_type == blam::ui_element::widget_type_t::column_list;
        if(!m_data || (!column && (el.ui_element->list_items.flags & items_t::list_items_generated_in_code)))
            return nullptr;
        auto inputs = el.ui_element->data_inputs.data(bitm_cache.magic);
        if(!inputs.has_value())
            return nullptr;
        for(auto const& input : inputs.value())
            if(auto const* rows = m_data->list(input.function))
                return rows;
        return nullptr;
    }

    /* The provider's list, for a widget whose items are generated in code;
     * a column list (Xbox's server list) has rows to fill instead */
    UIDataSource::list_t const* list_of(UIElementItem const& el) const
    {
        using items_t = blam::ui_element::list_items_t;
        if(!m_data || !(el.ui_element->list_items.flags &
                        items_t::list_items_generated_in_code) ||
           el.ui_element->widget_type == blam::ui_element::widget_type_t::column_list)
            return nullptr;
        auto inputs = el.ui_element->data_inputs.data(bitm_cache.magic);
        if(!inputs.has_value())
            return nullptr;
        for(auto const& input : inputs.value())
            if(auto const* list = m_data->list(input.function))
                return list;
        return nullptr;
    }

    /* A column list's items take focus with no handlers of their own, but
     * not its headings: bare text with no background */
    bool focusable_child(UIElementItem const& parent, UIElementItem const& child)
    {
        using flags_t = blam::ui_element::flags_t;
        bool const heading = child.ui_element->widget_type == blam::ui_element::widget_type_t::text_box &&
                             child.background.empty() && !focusable(child);
        if(child.visible && !heading &&
           parent.ui_element->widget_type ==
               blam::ui_element::widget_type_t::column_list &&
           (has_flag(parent, flags_t::dpad_ud_tabs_through_items) ||
            has_flag(parent, flags_t::dpad_lr_tabs_through_items)))
            return true;
        return focusable(child);
    }

    /* A PC column list's rows: its list_item children, past any chooser
     * above them. They show a window of the list's items. */
    std::vector<u16> column_rows(UIElementItem const& el)
    {
        std::vector<u16> out;
        if(el.ui_element->widget_type != blam::ui_element::widget_type_t::column_list || list_of(el) ||
           !rows_of(el))
            return out;
        for(auto const& [i, child] : stl_types::const_enumerate(el.children))
            if(auto const* item = find_item(child);
               item && (item->tag_name.find("list_item") != std::string::npos ||
                        item->tag_name.starts_with("server_item_")) &&
               item->tag_name.find("chooser") == std::string::npos)
                out.push_back(static_cast<u16>(i));
        return out;
    }

    /* The first item a column list's rows show, scrolled just enough to
     * keep the selection in view */
    u16 column_first(UIElementItem const& el, u16 shown)
    {
        auto const* rows  = rows_of(el);
        u16 const   count = rows->count();
        u16 const   sel   = rows->get();
        auto&       first = m_column_first[el.ui_element];
        if(sel < first)
            first = sel;
        else if(shown > 0 && sel >= first + shown)
            first = sel - shown + 1;
        first = std::min<u16>(first, count > shown ? count - shown : 0);
        return first;
    }

    /* The row showing the selection */
    std::optional<u16> column_focus(UIElementItem const& el)
    {
        auto const shown = column_rows(el);
        if(shown.empty())
            return std::nullopt;
        u16 const at = rows_of(el)->get() - column_first(el, static_cast<u16>(shown.size()));
        return shown[std::min<size_t>(at, shown.size() - 1)];
    }

    /* Can the widget, or anything below it, take input? */
    bool focusable(UIElementItem const& el)
    {
        using widget_type = blam::ui_element::widget_type_t;

        if(!el.visible || (m_data && !m_data->shown(el.tag_name)))
            return false;
        /* Takes left/right itself, with no handlers or children */
        if(el.ui_element->widget_type == widget_type::spinner_list)
            return true;
        auto handlers = el.ui_element->event_handlers.data(bitm_cache.magic);
        if(handlers.has_value() && handlers.value().size() > 0)
            return true;
        for(auto const& child : el.children)
            if(auto* item = find_item(child); item && focusable(*item))
                return true;
        return false;
    }

    /* First focusable child at or after `from`, stepping and wrapping */
    std::optional<u16> next_focusable(
        UIElementItem const& el, i32 from, i32 step)
    {
        i32 const count = static_cast<i32>(el.children.size());
        for(i32 n = 0; n < count; ++n)
        {
            i32 idx = ((from + step * n) % count + count) % count;
            if(auto* child = find_item(el.children[idx]);
               child && focusable_child(el, *child))
                return static_cast<u16>(idx);
        }
        return std::nullopt;
    }

    /* Walk the frame's focus path from the root, re-picking indices that
     * are out of range or point at something that can't take focus */
    std::vector<UIElementItem*> resolve_focus(UIScreen::frame_t& frame)
    {
        std::vector<UIElementItem*> path;
        for(auto* el = find_item(frame.widget); el;)
        {
            path.push_back(el);
            auto const depth = path.size() - 1;
            if(frame.focus.size() <= depth)
                frame.focus.resize(depth + 1, u16(~0));
            auto& idx     = frame.focus[depth];
            if(idx == u16(~0) && m_data)
                if(auto const* start = m_data->focus_start(el->tag_name))
                    idx = (*start)();
            auto* current = idx < el->children.size()
                                ? find_item(el->children[idx])
                                : nullptr;
            if(!current || !focusable_child(*el, *current))
            {
                auto first = next_focusable(*el, 0, 1);
                if(!first)
                    break;
                idx = *first;
            }
            if(auto const shown = column_rows(*el); std::find(shown.begin(), shown.end(), idx) != shown.end())
                idx = column_focus(*el).value_or(idx);
            std::vector<u16> const slot(
                frame.focus.begin(), frame.focus.begin() + depth + 1);
            el = find_item(frame.at(slot, el->children[idx]));
        }
        frame.focus.resize(path.empty() ? 0 : path.size() - 1);
        return path;
    }

    static eh_t::type_t handler_type(UINavigation::action_t action)
    {
        using t = eh_t::type_t;
        switch(action)
        {
        case UINavigation::accept:
            return t::a_btn;
        case UINavigation::option:
            return t::y_btn;
        case UINavigation::option_2:
            return t::x_btn;
        case UINavigation::copy:
        case UINavigation::pick_map:
            return t::left_thumb; /* no tag handles these; bound buttons do */
        case UINavigation::back:
            return t::b_btn;
        case UINavigation::open:
        case UINavigation::close:
            break;
        case UINavigation::up:
            return t::dpad_up;
        case UINavigation::down:
            return t::dpad_down;
        case UINavigation::left:
            return t::dpad_left;
        case UINavigation::right:
            return t::dpad_right;
        }
        return t::a_btn;
    }

    /* PC's back and cancel buttons, and screens that take B themselves */
    static bool backs_out(blam::ui_element::function_t function)
    {
        using f = blam::ui_element::function_t;
        return function == f::mouse_emit_back_event || function == f::gamespy_back_handler ||
               function == f::controls_back_handler;
    }

    void ask_password(UIScreen& screen, blam::ui_element::function_t function)
    {
        ask_text(screen, function, {}, true);
    }

    /* The keyboard over the current widget; its text goes to `function` */
    void ask_text(UIScreen& screen, blam::ui_element::function_t function, std::u16string title, bool secret)
    {
        screen.stack.push_back({.widget = screen.stack.back().widget});
        auto& keyboard      = screen.stack.back().keyboard.emplace();
        keyboard.function   = function;
        keyboard.secret     = secret;
        keyboard.title      = std::move(title);
        keyboard.max_length = function == blam::ui_element::function_t::ss_edit_server_name ? 32 : 64;
    }

    /* PC's server settings rows, whose screens never existed */
    static std::optional<std::pair<std::u16string, bool>> asks_text(blam::ui_element::function_t function)
    {
        using func_t = blam::ui_element::function_t;
        if(function == func_t::ss_edit_server_name)
            return std::pair{std::u16string(u"Enter a server name"), false};
        if(function == func_t::ss_edit_server_password)
            return std::pair{std::u16string(u"Enter a server password"), true};
        return std::nullopt;
    }

    /* Returns true if the widget has a handler for the event */
    bool run_handlers(
        UIScreen&               screen,
        UIElementItem const&    el,
        eh_t::type_t            type,
        std::vector<u16> const& slot = {})
    {
        auto handlers = el.ui_element->event_handlers.data(bitm_cache.magic);
        if(!handlers.has_value())
            return false;

        bool handled = false, goes_back = false;
        for(auto const& eh : handlers.value())
        {
            /* PC tags put confirm on the left mouse button, or on a
             * list's activator */
            bool matches = eh.event_type == type ||
                           (type == eh_t::type_t::a_btn &&
                            (eh.event_type == eh_t::type_t::left_mouse ||
                             eh.event_type == eh_t::type_t::custom_activator));
            if(!matches)
                continue;
            /* A click made into an accept; a real one goes on to the row's children */
            if(type == eh_t::type_t::a_btn && eh.event_type != type &&
               eh.function == blam::ui_element::function_t::mouse_emit_accept_event)
                continue;

            auto flags = static_cast<u32>(eh.flags);
            if(flags == 0)
                continue;
            handled = true;
            bool const pressed = type != eh_t::type_t::created && type != eh_t::type_t::deleted &&
                                 type != eh_t::type_t::get_focus && type != eh_t::type_t::lose_focus;
            if(pressed)
            {
                m_outcome.acted = true;
                if(auto it = eh.sound.valid() ? ui_cache.index.find(eh.sound.tag_id) : ui_cache.index.end();
                   it != ui_cache.index.end())
                    m_outcome.sound = &(*it);
            }

            if(auto const ask = asks_text(eh.function); ask && m_keyboard.valid())
            {
                ask_text(screen, eh.function, ask->first, ask->second);
                continue;
            }
            auto const result = run_function(el, eh, type);
            m_outcome.failed |= pressed && result == ui_result_t::failed;
            if(result == ui_result_t::pending)
                m_pending.back().slot = slot;
            else if(result == ui_result_t::password)
            {
                if(!m_keyboard.valid())
                    continue;
                ask_password(screen, eh.function);
            } else
                finish_handler(screen, el, eh, result == ui_result_t::ok, slot);
            goes_back |= backs_out(eh.function);
            if(screen.stack.empty())
                break;
        }
        /* Once, though a button's mouse handler matches its A too */
        if(goes_back)
            go_back(screen);
        return handled;
    }

    /* A column list's provider rows: down past its last row goes into them,
     * up from the first back out; left and right step their values */
    /* The page a frame shows on `list`, if it shows one there */
    UIDataSource::page_t const* page_on(UIScreen::frame_t const* frame, std::string_view list) const
    {
        if(!m_data || !frame || frame->page.empty())
            return nullptr;
        auto const* page = m_data->page(frame->page);
        return page && page->list == list ? page : nullptr;
    }

    /* Whether the page being drawn hides a widget of its screen */
    bool hidden_on_page(std::string_view widget) const
    {
        if(!m_data || !m_drawn_frame || m_drawn_frame->page.empty())
            return false;
        auto const* page = m_data->page(m_drawn_frame->page);
        return page && page->hidden && page->hidden(widget);
    }

    /* Whether a list's provider rows stand in place of its own */
    bool in_place(UIScreen::frame_t const* frame, std::string_view list) const
    {
        return page_on(frame, list) || (m_data && m_data->rows_in_place(list));
    }

    /* A list's provider rows: a page's in place of its own, else below them */
    std::vector<UIDataSource::extra_row_t> const* rows_for(UIScreen::frame_t const* frame, std::string_view list) const
    {
        if(auto const* page = page_on(frame, list))
            return &page->rows;
        return m_data ? m_data->extra_rows(list) : nullptr;
    }

    template<typename Path>
    bool extra_rows(UIScreen& screen, UIScreen::frame_t& frame, Path const& path, UINavigation const& nav)
    {
        if(!m_data)
            return false;
        for(size_t depth = path.size(); depth-- > 0;)
        {
            bool const  paged = page_on(&frame, path[depth]->tag_name) != nullptr;
            auto const* rows  = rows_for(&frame, path[depth]->tag_name);
            if(!rows || rows->empty() || depth >= frame.focus.size() || path[depth]->children.empty())
                continue;
            u16 const last = template_row(*path[depth]);
            /* The child after the rows, a PC screen's button bar */
            bool const after = last + 1u < path[depth]->children.size();
            /* Rows in place of the list's own: its hidden rows hand over */
            bool const replaced = !paged && in_place(&frame, path[depth]->tag_name);
            if(!frame.extra && replaced && frame.focus[depth] <= last)
            {
                frame.extra = 0;
                return true;
            }
            if(!frame.extra && paged)
                frame.extra = 0;
            else if(!frame.extra)
            {
                if(nav.action == UINavigation::down && frame.focus[depth] == last)
                    frame.extra = 0;
                else if(nav.action == UINavigation::up && after && frame.focus[depth] == last + 1u)
                    frame.extra = static_cast<u16>(rows->size() - 1);
                else
                    return false;
                return true;
            }
            u16& at = *frame.extra;
            switch(nav.action)
            {
            case UINavigation::up:
                if(at > 0)
                    --at;
                else if(!paged && !replaced)
                    frame.extra.reset();
                return true;
            case UINavigation::down:
                if(at + 1u < rows->size())
                    ++at;
                else if(after && !paged)
                {
                    frame.extra.reset();
                    frame.focus.resize(depth + 1);
                    frame.focus[depth] = last + 1;
                }
                return true;
            case UINavigation::left:
            case UINavigation::right: {
                auto const& row  = (*rows)[at];
                i32 const   last = std::max<i32>(static_cast<i32>(row.values.size()) - 1, 0);
                i32 const   step = nav.action == UINavigation::left ? -1 : 1;
                i32 const   from = static_cast<i32>(row.get());
                i32 const   to   = std::clamp(from + step, 0, last);
                m_outcome.moved |= to != from;
                row.set(static_cast<u16>(to));
                return true;
            }
            case UINavigation::accept: {
                if((*rows)[at].press)
                {
                    m_outcome.acted = true;
                    (*rows)[at].press();
                    return true;
                }
                auto const* page   = (*rows)[at].page.empty() ? nullptr : m_data->page((*rows)[at].page);
                auto const  widget = page ? find_widget(page->screen) : generation_idx_t{};
                /* On a page, the hidden rows under the focus act on nothing */
                if(!widget.valid())
                    return paged;
                m_outcome.acted  = true;
                std::string name = (*rows)[at].page;
                open_widget(screen, widget, false);
                screen.stack.back().page  = std::move(name);
                screen.stack.back().extra = 0;
                return true;
            }
            default:
                return false;
            }
        }
        return false;
    }

    /* The column list's last own row, which provider rows follow and look
     * like: its last "op_" child, else its last child but a button bar */
    u16 template_row(UIElementItem const& host)
    {
        for(size_t i = host.children.size(); i-- > 0;)
            if(auto const* item = find_item(host.children[i]); item && item->tag_name.starts_with("op_"))
                return static_cast<u16>(i);
        for(size_t i = host.children.size(); i-- > 0;)
            if(auto const* item = find_item(host.children[i]); item && !item->tag_name.ends_with("button_bar"))
                return static_cast<u16>(i);
        return static_cast<u16>(host.children.size() - 1);
    }

    /* The row provider rows look like: the last own row with a spinner, so
     * a value shows as one, else the last row */
    u16 style_row(UIElementItem const& host)
    {
        using widget_type = blam::ui_element::widget_type_t;
        u16 const last = template_row(host);
        for(size_t i = last + 1u; i-- > 0;)
            if(auto const* item = find_item(host.children[i]); item && item->tag_name.starts_with("op_"))
                for(auto child : item->children)
                    if(auto const* inner = find_item(child);
                       inner && inner->ui_element->widget_type == widget_type::spinner_list)
                        return static_cast<u16>(i);
        return last;
    }

    /* A provider's binding wins over the screen's own copy */
    u16 spinner_get(UIScreen const* screen, UIElementItem const& el) const
    {
        if(auto const* list = list_of(el))
            return list->get();
        if(m_data)
            if(auto const* value = m_data->value(el.tag_name))
                return value->get();
        return screen ? screen->spinner_value(el.ui_element) : 0;
    }

    void spinner_set(UIScreen& screen, UIElementItem const& el, u16 value)
    {
        m_outcome.moved |= value != spinner_get(&screen, el);
        if(auto const* list = list_of(el))
        {
            list->set(value);
            return;
        }
        if(m_data)
            if(auto const* bound = m_data->value(el.tag_name))
            {
                bound->set(value);
                return;
            }
        screen.spinner_value(el.ui_element) = value;
    }

    /* Sends the event to the child whose custom controller index is the
     * seat, or to every child that names none */
    bool dispatch_to_controller(
        UIScreen&                screen,
        UIScreen::frame_t const& frame,
        UIElementItem const&     el,
        std::vector<u16> const&  slot,
        UINavigation const&      nav)
    {
        using child_flags_t = blam::ui_element::child_widget_t::flags_t;

        auto children = el.ui_element->child_widgets.data(bitm_cache.magic);
        if(!children.has_value())
            return false;
        bool handled = false;
        for(auto const& [i, meta] : stl_types::const_enumerate(children.value()))
        {
            if(i >= el.children.size())
                break;
            bool const own = static_cast<u32>(meta.flags) &
                             static_cast<u32>(
                                 child_flags_t::use_custom_controller_index);
            if(own && static_cast<u32>(meta.custom_controller_index) !=
                          nav.seat_idx)
                continue;
            auto child_slot = slot;
            child_slot.push_back(static_cast<u16>(i));
            auto* child = find_item(frame.at(child_slot, el.children[i]));
            if(!child)
                continue;
            /* The child's own focus path is not tracked; its handlers are
             * on the quadrant widgets themselves */
            if(m_data)
                m_data->set_seat(nav.seat_idx);
            bool const took = run_handlers(screen, *child, handler_type(nav.action), child_slot) ||
                              (!screen.stack.empty() && panel_input(screen, *child, el.children[i], child_slot, nav));
            if(m_data)
                m_data->set_seat(UIScreen::any_seat);
            handled |= took;
            if(screen.stack.empty())
                break;
        }
        return handled;
    }

    /* What a panel's own widget leaves: back to the panel's previous
     * widget, and left and right to the spinner inside it */
    bool panel_input(
        UIScreen&               screen,
        UIElementItem const&    panel,
        generation_idx_t        original,
        std::vector<u16> const& slot,
        UINavigation const&     nav)
    {
        using widget_type = blam::ui_element::widget_type_t;

        auto& frame = screen.stack.back();
        if(nav.action == UINavigation::back)
        {
            if(!frame.restore(slot))
                return false;
            if(m_data)
                m_data->went_back(panel.tag_name, nav.seat_idx);
            fire_created(screen, frame.at(slot, original), slot);
            return true;
        }
        if(nav.action != UINavigation::left && nav.action != UINavigation::right)
            return false;
        auto const* spinner = find_descendant(panel, [](UIElementItem const& el) {
            return el.ui_element->widget_type == widget_type::spinner_list;
        });
        if(!spinner)
            return false;
        auto const* list  = list_of(*spinner);
        u16 const   count = list ? list->count() : static_cast<u16>(spinner->text_strings.size());
        if(count == 0)
            return false;
        i32 const at = static_cast<i32>(spinner_get(&screen, *spinner)) + (nav.action == UINavigation::left ? -1 : 1);
        spinner_set(screen, *spinner, static_cast<u16>(std::clamp<i32>(at, 0, count - 1)));
        return true;
    }

    template<typename Pred>
    UIElementItem const* find_descendant(UIElementItem const& el, Pred&& pred)
    {
        for(auto const& child : el.children)
            if(auto const* item = find_item(child))
            {
                if(pred(*item))
                    return item;
                if(auto const* below = find_descendant(*item, pred))
                    return below;
            }
        return nullptr;
    }

    static bool opens_keyboard(blam::ui_element::function_t function)
    {
        using func_t = blam::ui_element::function_t;
        return function == func_t::mp_profile_change_name ||
               function == func_t::player_profile_change_name;
    }

    /* The provider runs before the handler opens or closes anything, since
     * it often sets up what the next widget shows */
    ui_result_t run_function(
        UIElementItem const& el, eh_t const& eh, eh_t::type_t type)
    {
        if(!(static_cast<u32>(eh.flags) &
             static_cast<u32>(eh_t::flags_t::run_function)))
            return ui_result_t::ok;
        /* These get the text once the keyboard is done */
        if(opens_keyboard(eh.function) && m_keyboard.valid())
            return ui_result_t::ok;
        if(!m_data)
            return ui_result_t::ok;

        UIFunctionCall const call{
            .function = eh.function,
            .event    = type,
            .seat     = m_seat,
            .widget   = el.ui_element,
            .selected = m_selected,
            .token    = m_data->next_token(),
        };
        auto result = m_data->call(call);
        if(!result)
        {
            if(m_unprovided.insert(eh.function).second)
                cDebug(
                    "UI: no provider for function {} ({})",
                    magic_enum::enum_name(eh.function),
                    el.tag_name);
            return ui_result_t::ok;
        }
        if(*result == ui_result_t::pending)
            m_pending.push_back({call.token, m_screen_id, &el, &eh});
        return *result;
    }

    /* Everything a handler does after its function */
    void finish_handler(
        UIScreen&               screen,
        UIElementItem const&    el,
        eh_t const&             eh,
        bool                    ok,
        std::vector<u16> const& slot = {})
    {
        auto flags = static_cast<u32>(eh.flags);
        auto has   = [flags](eh_t::flags_t f) {
            return (flags & static_cast<u32>(f)) != 0;
        };

        if(!ok)
        {
            /* The widget's conditional widgets are the failure branch */
            using cond_t = blam::ui_element::conditional_widget_t;
            if(!has(eh_t::flags_t::try_to_branch_on_failure))
                return;
            auto conditionals =
                el.ui_element->conditional_widgets.data(bitm_cache.magic);
            if(!conditionals.has_value())
                return;
            for(cond_t const& cond : conditionals.value())
                if(cond.flags & cond_t::load_if_event_handler_function_fails)
                    if(auto widget = ui_cache.predict(cond.widget_tag);
                       widget.valid())
                    {
                        open_widget(screen, widget, false);
                        return;
                    }
            return;
        }

        if(has(eh_t::flags_t::close_all_widgets))
            screen.stack.clear();
        else if(has(eh_t::flags_t::close_current_widget) &&
                !screen.stack.empty())
        {
            /* Closing itself runs its deleted handlers, e.g. the update
             * check's OK opening the server list */
            auto const closed = screen.stack.back().widget;
            screen.stack.pop_back();
            if(auto* gone = find_item(closed))
                run_handlers(screen, *gone, eh_t::type_t::deleted);
        }
        else if(has(eh_t::flags_t::go_back_to_previous_widget))
            go_back(screen);

        if(has(eh_t::flags_t::open_widget) ||
           has(eh_t::flags_t::replace_self_with_widget))
        {
            auto widget = ui_cache.predict(eh.widget);
            if(!widget.valid())
                return;
            cDebug(
                "open_widget: {}",
                eh.widget.name.to_string(bitm_cache.magic));
            /* A child replaces only its own slot, e.g. one player's
             * quadrant; a top-level widget replaces the whole entry */
            if(has(eh_t::flags_t::replace_self_with_widget) && !slot.empty() &&
               !screen.stack.empty())
            {
                screen.stack.back().replace(slot, widget);
                fire_created(screen, widget, slot);
                return;
            }
            open_widget(
                screen,
                widget,
                has(eh_t::flags_t::replace_self_with_widget));

            /* The name screens are placeholders; the function that
             * opens them brings up the keyboard, prompt 9 for game
             * settings (41) and 8 for player profiles (66) */
            if(has(eh_t::flags_t::run_function) && m_keyboard.valid() &&
               opens_keyboard(eh.function))
            {
                auto& keyboard    = screen.stack.back().keyboard.emplace();
                keyboard.function = eh.function;
                /* Maps whose keyboard font has Hangul (Korean releases) */
                auto const font   = font_cache.find(m_keyboard.font_id);
                keyboard.hangul_allowed =
                    font != font_cache.end() && font->second.glyph_map.contains(0xAC00);
                keyboard.prompt   =
                    static_cast<u16>(
                        eh.function == blam::ui_element::function_t::mp_profile_change_name 
                            ? 9 
                            : 8);
            }
        }
    }

    generation_idx_t find_widget(std::string_view path)
    {
        for(blam::tag_t const& tag : ui_cache.index)
            if(tag.matches(blam::tag_class_t::DeLa) &&
               tag.to_name().to_string(ui_cache.magic) == path)
                return ui_cache.predict(tag.as_ref());
        return {};
    }

    void open_widget(UIScreen& screen, generation_idx_t widget, bool replace)
    {
        using flags_t = blam::ui_element::flags_t;

        /* A widget flagged dont_push_history is left out of the back stack */
        if(!screen.stack.empty())
            if(auto* top = find_item(screen.stack.back().widget);
               top && has_flag(*top, flags_t::dont_push_history))
                replace = true;

        if(replace && !screen.stack.empty())
            screen.stack.back() = {.widget = widget};
        else
            screen.stack.push_back({.widget = widget});
        fire_created(screen, widget);
    }

    /* A widget and everything below it runs its created handlers when it
     * appears, e.g. a lobby clearing its joins */
    void fire_created(
        UIScreen& screen, generation_idx_t widget, std::vector<u16> slot = {})
    {
        auto* el = find_item(widget);
        if(!el)
            return;
        run_handlers(screen, *el, eh_t::type_t::created, slot);
        for(auto const& [i, child] : stl_types::const_enumerate(el->children))
        {
            auto child_slot = slot;
            child_slot.push_back(static_cast<u16>(i));
            fire_created(screen, child, std::move(child_slot));
        }
    }

    void go_back(UIScreen& screen)
    {
        using flags_t = blam::ui_element::flags_t;

        if(screen.stack.size() > 1)
        {
            screen.stack.pop_back();
            return;
        }
        if(screen.stack.empty())
            return;
        auto* top = find_item(screen.stack.back().widget);
        if(top && has_flag(*top, flags_t::return_to_main_menu_if_no_history))
        {
            /* The main menu lives in ui.map, not in a game map */
            cDebug("UI: return to main menu requested, closing instead");
            screen.stack.clear();
        }
    }

    /* The pause menu sized for the split, over the pausing seat's view:
     * one, two stacked, or quarters as the world is drawn */
    void place_pause(UIScreen& screen, HudScene const& hud, u32 seat) const
    {
        u32 const views = std::max<u32>(hud.views.size(), 1);
        u32       k     = 0;
        for(u32 i = 0; i < hud.views.size(); i++)
            if(hud.views[i].seat == seat)
                k = i;
        screen.seat  = seat;
        screen.home  = screen.variants.back().second;
        screen.box.x = screen.box.y = 0;
        /* PC ships only the full-screen menu */
        if(screen.variants.back().first < views)
            return;
        for(auto const& [players, widget] : screen.variants)
            if(players >= views)
            {
                screen.home = widget;
                break;
            }
        /* UI space is 480 high and centred, so a wide screen's quarters
         * are centred off the 4:3 ones */
        f32 const aspect = screen_size.y > 0.f ? screen_size.x / screen_size.y : 4.f / 3.f;
        f32 const centre = 320.f + (k % 2 ? 120.f : -120.f) * aspect;
        screen.box.x     = views <= 2 ? 0 : static_cast<i16>(centre - 160.f);
        screen.box.y = views <= 1   ? 0
                       : views == 2 ? static_cast<i16>(240 * k)
                                    : static_cast<i16>(240 * (k / 2));
    }

    /* What the keyboard on top of the screen was asked for; a provider can
     * reject it and keep the keyboard up */
    void enter_text(UIScreen& screen)
    {
        auto const& keyboard = *screen.stack.back().keyboard;
        if(!keyboard.secret)
            cDebug("UI: entered name \"{}\"", std::string(keyboard.text.begin(), keyboard.text.end()));
        std::optional<ui_result_t> result;
        if(m_data)
            result = m_data->call(UIFunctionCall{
                .function = keyboard.function,
                .event    = eh_t::type_t::a_btn,
                .seat     = m_seat,
                .text     = keyboard.text,
            });
        if(result != ui_result_t::failed && result != ui_result_t::password)
            go_back(screen);
    }

    void navigate_canvas(UIScreen& screen, UIDataSource::canvas_t const& canvas, UINavigation::action_t action)
    {
        auto const elements = canvas.elements();
        auto const buttons  = static_cast<u16>(
            std::count_if(elements.begin(), elements.end(), [](auto const& element) { return element.button; }));
        u16 const focus = screen.stack.back().extra.value_or(0);
        switch(action)
        {
        case UINavigation::up:
        case UINavigation::left:
            screen.stack.back().extra = focus > 0 ? focus - 1 : 0;
            break;
        case UINavigation::down:
        case UINavigation::right:
            screen.stack.back().extra = focus + 1 < buttons ? focus + 1 : focus;
            break;
        case UINavigation::accept:
            m_outcome.acted = focus < buttons;
            if(focus < buttons)
                canvas.press(focus);
            break;
        case UINavigation::back:
            go_back(screen);
            canvas.leave();
            break;
        default:
            break;
        }
        if(canvas.focus && screen.stack.back().extra.value_or(0) != focus)
            canvas.focus(screen.stack.back().extra.value_or(0));
    }

    /* One line within [min_x, max_x] in the typeface (the font's size);
     * scrolling left round the box when it is wider, with a gap before it
     * comes round again */
    void push_marquee(
        widget_data_t& data, FontItem const& font, std::u16string text, f32 min_x, f32 max_x, f32 baseline, Vecf4 const& color)
    {
        std::replace(text.begin(), text.end(), u'\n', u' ');
        /* In word runs, each a typeset line the atlas can hold; the typeface
         * drops a run's edge spaces, so they are put back between runs */
        constexpr size_t            run_length = 24;
        std::vector<std::u16string> runs;
        std::vector<bool>           spaced; /* a space follows the run */
        for(std::u16string_view rest = text; !rest.empty();)
        {
            size_t end  = rest.size();
            size_t skip = 0;
            if(end > run_length)
            {
                auto const space = rest.rfind(u' ', run_length);
                end              = space == rest.npos || space == 0 ? run_length : space;
                skip             = space == rest.npos || space == 0 ? 0 : 1;
            }
            runs.emplace_back(rest.substr(0, end));
            spaced.push_back(skip != 0);
            rest.remove_prefix(end + skip);
        }
        f32 const        space = measure_menu(font, u"a a", true) - measure_menu(font, u"aa", true);
        std::vector<f32> widths;
        f32              width = 0.f;
        for(size_t i = 0; i < runs.size(); i++)
            width += widths.emplace_back(measure_menu(font, runs[i], true) + (spaced[i] ? space : 0.f));
        auto const draw = [&](f32 x) {
            for(size_t i = 0; i < runs.size(); x += widths[i++])
                push_menu_text(data, font, runs[i], x, baseline, color, true);
        };
        if(width <= max_x - min_x)
        {
            draw(min_x);
            return;
        }
        constexpr f32 speed = 40.f; /* UI units a second */
        f32 const     loop  = width + (max_x - min_x) * .5f;
        /* Whole milliseconds into the current loop, so floats stay small */
        auto const period = std::max<long long>(static_cast<long long>(loop / speed * 1000.f), 1);
        auto const ms     = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        f32 const shift = static_cast<f32>(ms % period) * (speed / 1000.f);
        m_clip_x = Vecf2(min_x, max_x);
        draw(min_x - shift);
        draw(min_x - shift + loop);
        m_clip_x.reset();
    }

    void draw_canvas(widget_data_t data, UIDataSource::canvas_t const& canvas, u16 focus)
    {
        draw_elements(data, canvas.elements(), focus);
    }

    void draw_elements(widget_data_t data, std::vector<UIDataSource::canvas_t::element_t> const& elements, u16 focus)
    {
        auto const font   = m_default_font.valid() ? font_cache.find(m_default_font) : font_cache.end();
        u16        button = 0;
        for(auto const& element : elements)
        {
            bool const  focused = element.button && button++ == focus;
            Vecf2 const min     = Vecf2(data.box.x, data.box.y) + Vecf2(element.box[0], element.box[1]);
            Vecf2 const size(element.box[2], element.box[3]);
            if(element.fill[3] > 0.f)
                push_solid(data, min, min + size, Vecf4(element.fill[0], element.fill[1], element.fill[2], element.fill[3]));
            if(auto const& images = images_of(element.bitmap); !images.empty())
            {
                auto const& image = images[std::min<size_t>(element.image + focused, images.size() - 1)];
                push_image(
                    data, min, min + size, image,
                    element.content[0] > 0.f ? std::optional(Vecf2(element.content[0], element.content[1])) : std::nullopt);
            }
            if(element.text.empty() || font == font_cache.end() || !font->second.font)
                continue;
            f32 baseline = min.y + static_cast<f32>(font->second.font->ascend_height);
            if(element.marquee)
            {
                push_marquee(
                    data, font->second, element.text, min.x, min.x + size.x, baseline,
                    element.bright ? Vecf4(1.f) : Vecf4(.157f, .588f, 1.f, 1.f));
                continue;
            }
            for(auto const& line : layout_lines(font->second, expand_tokens(element.text), size.x))
            {
                f32 const indent = element.centred ? (size.x - text_width(font->second, line)) * .5f : 0.f;
                push_text(
                    data, font->second, line, min.x + indent, baseline,
                    element.bright ? Vecf4(1.f) : Vecf4(.157f, .588f, 1.f, 1.f));
                baseline += font->second.line_height();
            }
        }
    }

    /* A bitmap tag's images, by its path */
    std::vector<generation_idx_t> const& images_of(std::string const& bitmap)
    {
        auto [it, fresh] = m_named_images.try_emplace(bitmap);
        if(fresh && !bitmap.empty())
            for(blam::tag_t const& tag : ui_cache.index)
                if(tag.matches(blam::tag_class_t::bitm) && tag.to_name().to_string(ui_cache.magic) == bitmap)
                {
                    it->second = bitm_cache.resolve_all(tag.as_ref());
                    break;
                }
        return it->second;
    }

    void type_text(UIScreen& screen)
    {
        for(auto const& event : m_typed)
        {
            if(screen.stack.empty() || !screen.stack.back().keyboard)
                return;
            auto& keyboard = *screen.stack.back().keyboard;
            if(auto const* write = std::get_if<CIWriteEvent>(&event))
                keyboard.type(utf8::utf8to16(utf8::replace_invalid(write->text)));
            else if(auto const key = std::get<CIKeyEvent>(event).key; key == CK_BackSpace)
                keyboard.erase();
            else if(!std::get<CIKeyEvent>(event).pressed())
                continue;
            else if(key == CK_Escape)
                go_back(screen);
            else if(key == CK_EnterCR || key == CK_EnterNL || key == CK_KP_Enter)
                enter_text(screen);
        }
    }

    /* Events enter at the root and move down the focus path while the
     * widget passes unhandled events on, as the tag flags describe */
    void apply(UIScreen& screen, UINavigation const& nav)
    {
        using flags_t = blam::ui_element::flags_t;

        m_seat     = nav.seat_idx;
        m_selected = std::nullopt;

        if(nav.action == UINavigation::open)
        {
            if(screen.stack.empty() && screen.home.valid())
                open_widget(screen, screen.home, false);
            return;
        }
        if(nav.action == UINavigation::close)
        {
            screen.stack.clear();
            return;
        }
        if(screen.stack.empty())
            return;
        if(auto const& top = screen.stack.back(); m_data && !top.keyboard && top.page.empty())
        {
            auto const* item = top.canvas.empty() ? find_item(top.widget) : nullptr;
            if(m_data->grabbed(item ? std::string_view(item->tag_name) : std::string_view(top.canvas), nav.action))
                return;
        }
        if(auto const* canvas = m_data ? m_data->canvas(screen.stack.back().canvas) : nullptr)
        {
            navigate_canvas(screen, *canvas, nav.action);
            return;
        }
        if(auto& keyboard = screen.stack.back().keyboard)
        {
            m_outcome.moved = m_outcome.acted = true;
            switch(nav.action)
            {
            case UINavigation::up:
                keyboard->move(0, -1);
                break;
            case UINavigation::down:
                keyboard->move(0, 1);
                break;
            case UINavigation::left:
                keyboard->move(-1, 0);
                break;
            case UINavigation::right:
                keyboard->move(1, 0);
                break;
            case UINavigation::accept:
                if(keyboard->press(m_keyboard))
                    enter_text(screen);
                break;
            case UINavigation::back:
                go_back(screen);
                break;
            default:
                break;
            }
            return;
        }
        auto& frame = screen.stack.back();
        auto  path  = resolve_focus(frame);

        /* The selection a provider sees: the nearest list's focused item */
        /* A generated list focused itself holds the pick too */
        if(auto const* leaf = !path.empty() && tabs_through_children(*path.back()) ? list_of(*path.back()) : nullptr)
            m_selected = leaf->get();
        else
        for(size_t depth = path.size() - 1; depth-- > 0;)
            if(tabs_through_children(*path[depth]))
            {
                /* A generated list's focused child is a slot, its pick the list's */
                auto const  shown = column_rows(*path[depth]);
                auto const* list  = list_of(*path[depth]);
                m_selected        = list            ? list->get()
                                    : shown.empty() ? frame.focus[depth]
                                                    : rows_of(*path[depth])->get();
                break;
            }

        if(extra_rows(screen, frame, path, nav))
            return;

        bool const vertical =
            nav.action == UINavigation::up || nav.action == UINavigation::down;
        bool const horizontal = nav.action == UINavigation::left ||
                                nav.action == UINavigation::right;
        i32 const  step =
            nav.action == UINavigation::up || nav.action == UINavigation::left
                 ? -1
                 : 1;

        for(size_t depth = 0; depth < path.size(); ++depth)
        {
            auto&                  el = *path[depth];
            std::vector<u16> const slot(
                frame.focus.begin(), frame.focus.begin() + depth);
            if(run_handlers(screen, el, handler_type(nav.action), slot))
                return;

            /* Children here belong to controllers, not to focus: each
             * player's quadrant takes that player's input, and what none
             * takes, back above all, falls through */
            if(has_flag(el, flags_t::pass_unhandled_events_to_all_children))
            {
                if(dispatch_to_controller(screen, frame, el, slot, nav))
                    return;
                break;
            }

            if(horizontal &&
               el.ui_element->widget_type ==
                   blam::ui_element::widget_type_t::spinner_list &&
               has_flag(el, flags_t::dpad_lr_tabs_through_items))
            {
                /* Clamped: the arrows mark the ends of the range */
                auto const* list  = list_of(el);
                auto const* extra = m_data ? m_data->extra_items(el.tag_name) : nullptr;
                i32 const   last  = static_cast<i32>(std::max<size_t>(
                                       list ? list->count()
                                            : el.text_strings.size() + (extra ? extra->size() : 0),
                                       1)) -
                                   1;
                spinner_set(
                    screen,
                    el,
                    static_cast<u16>(std::clamp(
                        static_cast<i32>(spinner_get(&screen, el)) + step,
                        0,
                        last)));
                return;
            }

            bool const tabs =
                (vertical &&
                 (has_flag(el, flags_t::dpad_ud_tabs_through_children) ||
                  has_flag(el, flags_t::dpad_ud_tabs_through_items))) ||
                (horizontal &&
                 (has_flag(el, flags_t::dpad_lr_tabs_through_children) ||
                  has_flag(el, flags_t::dpad_lr_tabs_through_items)));
            if(auto const shown = column_rows(el); tabs && vertical && depth + 1 < path.size() && !shown.empty())
            {
                /* Within the rows the selection moves and they scroll; past
                 * either end focus leaves them, and comes back to it */
                auto&      idx    = frame.focus[depth];
                auto const* rows  = rows_of(el);
                bool const on_row = std::find(shown.begin(), shown.end(), idx) != shown.end();
                i32 const  sel    = static_cast<i32>(rows->get()) + step;
                if(on_row && sel >= 0 && sel < static_cast<i32>(rows->count()))
                {
                    rows->set(static_cast<u16>(sel));
                    m_outcome.moved = true;
                    idx = column_focus(el).value_or(idx);
                    frame.focus.resize(depth + 1);
                    return;
                }
                if(on_row)
                    idx = step > 0 ? shown.back() : shown.front();
                if(auto next = next_focusable(el, idx + step, step))
                {
                    bool const into = std::find(shown.begin(), shown.end(), *next) != shown.end();
                    idx             = into ? column_focus(el).value_or(*next) : *next;
                    frame.focus.resize(depth + 1);
                }
                return;
            }
            if(tabs && depth + 1 < path.size())
            {
                auto& idx  = frame.focus[depth];
                auto  next = next_focusable(el, idx + step, step);
                cDebug("Trying to switch to next element");
                if(next && *next != idx)
                {
                    cDebug("Switching element");
                    /* Focus handlers may change the stack, so `frame` is
                     * done with before they run */
                    auto* lost   = path[depth + 1];
                    auto* gained = find_item(el.children[*next]);
                    idx          = *next;
                    frame.focus.resize(depth + 1);
                    run_handlers(screen, *lost, eh_t::type_t::lose_focus);
                    if(gained && !screen.stack.empty())
                        run_handlers(screen, *gained, eh_t::type_t::get_focus);
                }
                return;
            }

            if(!has_flag(el, flags_t::pass_unhandled_events_to_focused_child))
                break;
        }

        if(m_data)
            for(auto const* el : path)
                if(m_data->pressed(el->tag_name, nav.action, nav.seat_idx))
                {
                    m_outcome.acted = true;
                    return;
                }
        /* B/back with no handler goes to the previous widget; a handler
         * replaces this, so tags that also want it set the flag */
        if(nav.action == UINavigation::back)
        {
            go_back(screen);
            return;
        }
        cDebug(
            "UI: unhandled {} for seat {}",
            magic_enum::enum_name(nav.action),
            nav.seat_idx);
    }

    /* Where a screen is: its depth, panels' replacements and focus */
    auto place_of(UIScreen& screen)
    {
        size_t                     panels = 0;
        std::vector<u16>           focus;
        std::optional<u16>         extra;
        if(!screen.stack.empty())
        {
            auto& top = screen.stack.back();
            resolve_focus(top);
            for(auto const& [slot, widgets] : top.replaced)
                panels += widgets.size();
            focus = top.focus;
            extra = top.extra;
        }
        return std::make_tuple(screen.stack.size(), panels, std::move(focus), extra);
    }

    /* apply(), and the sound of what came of it. The tags seldom name one:
     * the Xbox game knows these four by name */
    void apply_aloud(Proxy& e, UIScreen& screen, UINavigation const& nav)
    {
        m_outcome         = {};
        auto const before = place_of(screen);
        apply(screen, nav);
        bool const elsewhere = place_of(screen) != before;

        std::string_view name;
        switch(nav.action)
        {
        case UINavigation::up:
        case UINavigation::down:
        case UINavigation::left:
        case UINavigation::right:
            name = elsewhere || m_outcome.moved ? "cursor" : "";
            break;
        case UINavigation::back:
            name = elsewhere || m_outcome.acted ? "back" : "";
            break;
        case UINavigation::open:
        case UINavigation::close:
            break;
        default:
            name = m_outcome.acted || elsewhere ? "forward" : "";
            break;
        }
        if(m_outcome.failed)
            play(e, "flag_failure");
        else if(m_outcome.sound)
            play(e, *m_outcome.sound);
        else if(!name.empty())
            play(e, name);
    }

    void play(Proxy& e, std::string_view name)
    {
        auto const path = "sound\\sfx\\ui\\" + std::string(name);
        if(auto tag = ui_cache.index.tag_of(path); tag.has_value())
            play(e, **tag);
    }

    /* The pause menus are silent */
    void play(Proxy& e, blam::tag_t const& sound)
    {
        auto* bus = e.service<comp_app::EventBus<SoundEvent>>();
        if(!bus || !ui_cache.main_menu)
            return;
        SoundEvent     ev{.type = SoundEvent::play_sound};
        PlaySoundEvent play{.sound_tag = &sound, .relative = true};
        bus->inject(ev, &play);
    }

    /* One quad per glyph, appended straight into the frame's UI buffers --
     * for_each_glyph only owns where each one goes */
    void push_text(
        widget_data_t&      data,
        FontItem const&     font,
        std::u16string_view text,
        f32                 start_x,
        f32                 baseline_y,
        Vecf4 const&        color)
    {
        constexpr u32 kFontSource = 15u; /* TEX_FONT */
        u32 const     tex_source  = (kFontSource << 24) | font.atlas_layer;

        /* Runs of glyphs between inline button icons */
        f32 pen = start_x;
        while(!text.empty())
        {
            auto const icon_at = std::find_if(
                text.begin(), text.end(), [this](char16_t c) {
                    return icon_of(c) != nullptr;
                });
            auto const run =
                text.substr(0, static_cast<size_t>(icon_at - text.begin()));
            push_glyphs(data, font, run, pen, baseline_y, color, tex_source);
            pen += font.measure(run);
            text.remove_prefix(run.size());
            if(text.empty())
                break;

            auto const& icon = *icon_of(text.front());
            if(icon.image.valid())
            {
                /* Centred on the line, as the Xbox menus draw it */
                f32 const middle =
                    baseline_y - (static_cast<f32>(font.font->ascend_height) -
                                  font.font->descend_height) *
                                     0.5f;
                Vecf2 const top_left = Vecf2(pen, middle - icon.size.y * 0.5f);
                push_quad(
                    data,
                    top_left,
                    top_left + icon.size,
                    icon.image,
                    icon.uv,
                    Vecf3(icon.color));
            }
            pen += icon.advance;
            text.remove_prefix(1);
        }
    }

    button_icon_t const* icon_of(char16_t c) const
    {
        if(c == UIDataSource::padlock_char)
            return &m_padlock;
        auto const idx = static_cast<size_t>(c - first_icon_char);
        return c >= first_icon_char && idx < m_button_icons.size()
                   ? &m_button_icons[idx]
                   : nullptr;
    }

    /* Width including inline icons */
    f32 text_width(FontItem const& font, std::u16string_view text) const
    {
        f32 width = 0.f;
        for(char16_t c : text)
            width += icon_of(c) ? icon_of(c)->advance
                                : font.measure(std::u16string_view(&c, 1));
        return width;
    }

    /* "%a-button" and friends become an icon character, or the icon's text */
    std::u16string expand_tokens(std::u16string_view text) const
    {
        static constexpr std::u16string_view names[] = {
            u"a-button",     u"b-button",      u"x-button",
            u"y-button",     u"black-button",  u"white-button",
            u"left-trigger", u"right-trigger", u"dpad-up",
            u"dpad-down",    u"dpad-left",     u"dpad-right",
            u"start-button", u"back-button",   u"left-thumb",
            u"right-thumb",  u"left-stick",    u"right-stick",
        };
        std::u16string out;
        out.reserve(text.size());
        for(size_t i = 0; i < text.size(); ++i)
        {
            bool matched = false;
            if(text[i] == u'%')
                for(size_t n = 0; n < std::size(names) && n < m_button_icons.size();
                    ++n)
                    if(text.substr(i + 1).starts_with(names[n]))
                    {
                        auto const& icon = m_button_icons[n];
                        if(icon.text.empty())
                            out.push_back(
                                static_cast<char16_t>(first_icon_char + n));
                        else
                            out += icon.text;
                        i += names[n].size();
                        matched = true;
                        break;
                    }
            if(!matched)
                out.push_back(text[i]);
        }
        return out;
    }

    void push_glyphs(
        widget_data_t&      data,
        FontItem const&     font,
        std::u16string_view text,
        f32                 start_x,
        f32                 baseline_y,
        Vecf4 const&        color,
        u32                 tex_source)
    {
        font.for_each_glyph(
            text, start_x, baseline_y, [&](GlyphEntry const& g, f32 gx, f32 gy) {
                f32 gx2 = gx + g.bitmap_width;
                f32 gy2 = gy + g.bitmap_height;
                f32 u1 = 0.f, u2 = 1.f;
                if(m_clip_x)
                {
                    if(gx2 <= m_clip_x->x || gx >= m_clip_x->y || gx2 <= gx)
                        return;
                    f32 const w = gx2 - gx;
                    if(gx < m_clip_x->x)
                        u1 = (m_clip_x->x - gx) / w, gx = m_clip_x->x;
                    if(gx2 > m_clip_x->y)
                        u2 = 1.f - (gx2 - m_clip_x->y) / w, gx2 = m_clip_x->y;
                }

                std::array<vertex_t, 6> glyph_verts = {{
                    {{gx, gy}, {u1, 0}},
                    {{gx2, gy}, {u2, 0}},
                    {{gx2, gy2}, {u2, 1}},
                    {{gx, gy}, {u1, 0}},
                    {{gx2, gy2}, {u2, 1}},
                    {{gx, gy2}, {u1, 1}},
                }};
                data.vertex_data.insert(
                    data.vertex_data.end(), glyph_verts.begin(), glyph_verts.end());

                instance_vertex_t inst{};
                inst.color            = color;
                inst.tex_scale_offset = font.glyph_uv(g);
                inst.texture_source.x = tex_source;
                data.instance_data.push_back(inst);
            });
    }

    /* The platform's typeface where it draws text (the browser), else the
     * bundled font file; none without either, and the HUD font stands in.
     * Fonts put in the config's fonts/ fill in what the bundled one lacks */
    void load_typeface()
    {
        using namespace Coffee::resource_literals;
        if(std::exchange(m_typeface_tried, true))
            return;
        std::vector<image::font::font_file> files;
        m_typeface_file = std::make_unique<Coffee::Resource>("fonts/NotoSansKR-Regular.otf"_rsc);
        if(Coffee::FileMap(*m_typeface_file))
            files.push_back({.data = std::as_bytes(std::span(
                                 m_typeface_file->data_ro.data(), m_typeface_file->data_ro.size()))});
        for(auto const& path : extra_font_paths())
        {
            std::ifstream in(path, std::ios::binary);
            std::vector<char> bytes{std::istreambuf_iterator<char>(in), {}};
            if(bytes.empty())
                continue;
            auto& kept = m_extra_fonts.emplace_back(bytes.size());
            std::memcpy(kept.data(), bytes.data(), bytes.size());
            files.push_back({.data = std::span<std::byte const>(kept)});
            cDebug("Chat font: {}", path.string());
        }
        m_typeface = image::font::typeface::platform("sans-serif", files);
        if(!m_typeface && !files.empty())
            m_typeface = image::font::typeface::open(files);
        if(!m_typeface)
            cWarning("No typeface for chat: the HUD font draws it");
    }

    static std::vector<std::filesystem::path> extra_font_paths()
    {
        using namespace Coffee::resource_literals;
        std::vector<std::filesystem::path> out;
        std::error_code                    ec;
        for(auto const& entry : std::filesystem::directory_iterator("fonts"_config.resource(), ec))
        {
            auto ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](char c) { return std::tolower(c); });
            if(entry.is_regular_file() && (ext == ".ttf" || ext == ".otf" || ext == ".ttc"))
                out.push_back(entry.path());
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    /* A line's place in the spare layer, set the first time it is asked
     * for; when the layer is full, everything is set again from scratch */
    typeset_entry_t const* typeset(std::string const& text, f32 px, f32 max_width)
    {
        auto& textures = font_cache.font_textures;
        if(!m_typeface || !textures || font_cache.typeset_atlas == 0 || text.empty())
            return nullptr;
        i32 const atlas = static_cast<i32>(font_cache.typeset_atlas);
        if(m_typeset_generation != font_cache.typeset_generation)
        {
            m_typeset.clear();
            m_typeset_shelf        = {0, 0};
            m_typeset_shelf_height = 0;
            m_typeset_generation   = font_cache.typeset_generation;
        }
        typeset_key_t key{text, static_cast<u32>(px + .5f), static_cast<u32>(max_width)};
        if(auto it = m_typeset.find(key); it != m_typeset.end())
            return &it->second;
        image::font::text_bounds const bounds{
            .max_width = max_width > 0.f ? max_width : std::numeric_limits<f32>::infinity(),
            .max_lines = 1,
        };
        auto const metrics = m_typeface->measure(text, static_cast<f32>(key.px), bounds);
        if(metrics.empty())
            return nullptr;
        /* Rows a multiple of 4 wide for the upload, a texel apart */
        i32 const w = (metrics.width + 1 + 3) & ~3;
        i32 const h = metrics.height + 1;
        if(w > atlas || h > atlas)
            return nullptr;
        if(m_typeset_shelf.x + w > atlas)
            m_typeset_shelf = {0, m_typeset_shelf.y + std::exchange(m_typeset_shelf_height, 0)};
        if(m_typeset_shelf.y + h > atlas)
        {
            m_typeset.clear();
            m_typeset_shelf        = {0, 0};
            m_typeset_shelf_height = 0;
        }
        std::vector<std::byte> coverage(static_cast<size_t>(w) * h);
        if(!m_typeface->rasterize(
               text, static_cast<f32>(key.px), {.pixels = coverage, .stride = static_cast<size_t>(w)}, bounds))
            return nullptr;
        textures->upload(
            semantic::Span<const u8>(reinterpret_cast<u8 const*>(coverage.data()), coverage.size()),
            Veci3{m_typeset_shelf.x, m_typeset_shelf.y, static_cast<i32>(font_cache.typeset_layer)},
            Veci3{w, h, 1});
        f32 const size = static_cast<f32>(atlas);
        auto& entry = m_typeset[std::move(key)] = typeset_entry_t{
            .uv     = Vecf4(w / size, h / size, m_typeset_shelf.x / size, m_typeset_shelf.y / size),
            .size   = Vecf2(w, h),
            .origin  = Vecf2(metrics.origin_x, metrics.baseline),
            .advance = metrics.advance,
        };
        m_typeset_shelf.x += w;
        m_typeset_shelf_height = std::max(m_typeset_shelf_height, h);
        return &entry;
    }

    /* A view's typeset lines, `scale` px to a HUD unit; in the HUD font
     * where there is no typeface */
    void push_typeset(HudScene::view_t const& view, f32 scale, widget_data_t& data)
    {
        load_typeface();
        for(auto line : view.typeset)
        {
            if(line.centred && m_typeface)
            {
                f32 width = 0.f;
                for(auto const& run : line.runs)
                    if(auto const* set = typeset(run.text, line.size * scale, 0.f))
                        width += set->advance / scale;
                line.at.x -= width * .5f;
            }
            if(line.backing.a > 0.f)
                push_solid(
                    data,
                    line.at - Vecf2(backing_pad, line.size + backing_pad),
                    line.at + Vecf2(line.max_width + backing_pad, line.size * backing_descent + backing_pad),
                    line.backing);
            if(line.shadow)
                push_runs(line, line.at + Vecf2(shadow_offset), Vecf4(0.f, 0.f, 0.f, 1.f), scale, data);
            push_runs(line, line.at, std::nullopt, scale, data);
        }
    }

    /* A line's runs from `at`, each in its color or all in `color` */
    void push_runs(
        HudScene::typeset_t const& line, Vecf2 at, std::optional<Vecf4> color, f32 scale, widget_data_t& data)
    {
        constexpr u32 font_source = 15u; /* TEX_FONT */
        if(!m_typeface)
        {
            auto const font = m_hud_font.valid() ? font_cache.find(m_hud_font) : font_cache.end();
            if(font == font_cache.end() || !font->second.font || line.runs.empty())
                return;
            std::string text;
            for(auto const& run : line.runs)
                text += run.text;
            auto const wide = utf8::utf8to16(utf8::replace_invalid(text));
            push_glyphs(
                data, font->second, wide, at.x, at.y, color.value_or(line.runs.front().color),
                (font_source << 24) | font->second.atlas_layer);
            return;
        }
        f32 pen = 0.f; /* HUD units along the line */
        for(auto const& run : line.runs)
        {
            f32 const room = line.max_width > 0.f ? line.max_width - pen : 0.f;
            if(data.instance_data.size() >= m_instance_slots || (line.max_width > 0.f && room <= 0.f))
                break;
            auto const* set = typeset(run.text, line.size * scale, room * scale);
            if(!set)
                continue;
            Vecf2 const min = at + Vecf2(pen, 0.f) - set->origin / scale;
            Vecf2 const max = min + set->size / scale;
            std::array<vertex_t, 6> const verts = {{
                {{min.x, min.y}, {0, 0}},
                {{max.x, min.y}, {1, 0}},
                {{max.x, max.y}, {1, 1}},
                {{min.x, min.y}, {0, 0}},
                {{max.x, max.y}, {1, 1}},
                {{min.x, max.y}, {0, 1}},
            }};
            data.vertex_data.insert(data.vertex_data.end(), verts.begin(), verts.end());
            instance_vertex_t inst{};
            inst.color            = color.value_or(run.color);
            inst.tex_scale_offset = set->uv;
            inst.texture_source.x = (font_source << 24) | font_cache.typeset_layer;
            data.instance_data.push_back(inst);
            pen += set->advance / scale;
        }
    }
    static constexpr f32 shadow_offset   = 1.f;  /* HUD units */
    static constexpr f32 backing_pad     = 2.f;  /* HUD units around a line */
    static constexpr f32 backing_descent = .3f;  /* of the em, under the baseline */

    Vecf2 image_size(generation_idx_t const& im)
    {
        atlas_intermediate_t tmp{};
        auto const*          img = bitm_cache.assign_atlas_data(tmp, im)->image.mip;
        return Vecf2(img->isize.x, img->isize.y);
    }

    /* One textured quad; the bitmap is stretched to the rect. `content` is
     * the used part of a padded image, in texels from its top-left. */
    void push_image(
        widget_data_t&          data,
        Vecf2                   min,
        Vecf2                   max,
        generation_idx_t const& im,
        std::optional<Vecf2>    content = std::nullopt)
    {
        Vecf2 const isize   = image_size(im);
        Vecf2 const imscale = content ? *content / isize
                                      : glm::min((max - min) / isize, Vecf2(1.f));
        push_quad(data, min, max, im, Vecf4(0, 0, imscale.x, imscale.y));
    }

    /* Engine-drawn plasma over an Xbox panel: the noise's place in the
     * atlas and a time that wraps every 65536 / 100 s */
    void add_plasma(instance_vertex_t& inst)
    {
        if(!m_plasma_noise.valid())
            return;
        atlas_intermediate_t noise{};
        bitm_cache.assign_atlas_data(noise, m_plasma_noise);
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        inst.extra[0] |= plasma | (static_cast<u32>(ms / 10) << 16);
        inst.extra[1] = noise.layer;
        inst.extra[2] = glm::packHalf2x16(noise.atlas_scale);
        inst.extra[3] = glm::packHalf2x16(noise.atlas_offset);
    }

    /* A quad sampling `uv` (left, top, right, bottom) of an image, tinted */
    void push_quad(
        widget_data_t&          data,
        Vecf2                   min,
        Vecf2                   max,
        generation_idx_t const& im,
        Vecf4                   uv,
        Vecf3                   tint = Vecf3(1.f))
    {
        std::array<vertex_t, 6> verts = {{
            {.position = {min.x, min.y}, .tex_coord = {0, 0}},
            {.position = {max.x, min.y}, .tex_coord = {1, 0}},
            {.position = {max.x, max.y}, .tex_coord = {1, 1}},
            {.position = {min.x, min.y}, .tex_coord = {0, 0}},
            {.position = {max.x, max.y}, .tex_coord = {1, 1}},
            {.position = {min.x, max.y}, .tex_coord = {0, 1}},
        }};
        data.vertex_data.insert(
            data.vertex_data.end(), verts.begin(), verts.end());

        atlas_intermediate_t tmp{};
        bitm_cache.assign_atlas_data(tmp, im);
        instance_vertex_t inst{.color = Vecf4(tint, 0.f)};
        inst.tex_scale_offset = Vecf4(
            tmp.atlas_scale * Vecf2(uv.z - uv.x, uv.w - uv.y),
            tmp.atlas_offset + tmp.atlas_scale * Vecf2(uv.x, uv.y));
        inst.texture_source.x = tmp.layer;
        data.instance_data.push_back(inst);
    }

    struct hud_batch_t
    {
        Matf3 matrix;
        u32               count;
        gfx::blend_state  blend;
    };

    /* Each seat's HUD, mapped onto its viewport; one batch per view */
    std::vector<hud_batch_t> push_hud(HudScene const& scene, widget_data_t data)
    {
        std::vector<hud_batch_t> out;
        if(!scene.backdrops.empty())
        {
            u32 const first = static_cast<u32>(data.vertex_data.size());
            for(auto const& panel : scene.backdrops)
                if(!panel.bitmap)
                    push_solid(data, panel.min, panel.max, panel.color);
                else if(auto const image = bitm_cache.resolve(*panel.bitmap); image.valid())
                    push_quad(data, panel.min, panel.max, image, panel.uv);
            out.push_back({Matf3(1), static_cast<u32>(data.vertex_data.size()) - first, {}});
        }
        size_t const views = scene.views.size();
        for(size_t k = 0; k < views; k++)
        {
            auto const& view  = scene.views[k];
            /* The world's split: one, two stacked, or quarters */
            Vecf2 const size  = views <= 1   ? Vecf2(2.f, 2.f)
                                : views == 2 ? Vecf2(2.f, 1.f)
                                             : Vecf2(1.f, 1.f);
            Vecf2 const top_left =
                views <= 2 ? Vecf2(-1.f, 1.f - size.y * k)
                           : Vecf2(-1.f + size.x * (k % 2), 1.f - size.y * (k / 2));
            Matf3 const matrix = glm::translate(Matf3(1), top_left) *
                                 glm::scale(Matf3(1), Vecf2(size.x / view.width, -size.y / HudScene::height));
            if(!view.masks.empty())
            {
                u32 const masks_first = static_cast<u32>(data.vertex_data.size());
                for(auto const& mask : view.masks)
                {
                    auto const image = bitm_cache.resolve(*mask.bitmap, mask.image);
                    if(!image.valid() || data.instance_data.size() >= m_instance_slots)
                        continue;
                    push_quad(data, mask.min, mask.max, image, mask.uv);
                    data.instance_data.back().extra[0] = darken;
                }
                if(u32 const count = static_cast<u32>(data.vertex_data.size()) - masks_first)
                    out.push_back({matrix, count, {.premultiplied = true}});
            }
            u32 const first = static_cast<u32>(data.vertex_data.size());
            if(view.tint.a > 0.f && view.tint_in_masks && !view.masks.empty())
            {
                for(auto const& mask : view.masks)
                {
                    auto const image = bitm_cache.resolve(*mask.bitmap, mask.image);
                    if(!image.valid() || data.instance_data.size() >= m_instance_slots)
                        continue;
                    push_quad(data, mask.min, mask.max, image, mask.uv);
                    data.instance_data.back().color    = view.tint;
                    data.instance_data.back().extra[0] = clear_of;
                }
            } else if(view.tint.a > 0.f)
                push_solid(data, {0.f, 0.f}, {view.width, HudScene::height}, view.tint);
            if(!view.glows.empty())
                push_glow(data, view);
            for(auto const& sprite : view.sprites)
            {
                if(data.instance_data.size() >= m_instance_slots)
                    break;
                auto const image = bitm_cache.resolve(*sprite.bitmap, sprite.image);
                if(!image.valid())
                    continue;
                push_quad(data, sprite.min, sprite.max, image, sprite.uv);
                if(sprite.rotation != 0.f)
                {
                    Vecf2 const centre = (sprite.min + sprite.max) * .5f;
                    f32 const   c = std::cos(sprite.rotation), s = std::sin(sprite.rotation);
                    for(size_t v = data.vertex_data.size() - 6; v < data.vertex_data.size(); v++)
                    {
                        Vecf2 const d                   = data.vertex_data[v].position - centre;
                        data.vertex_data[v].position = centre + Vecf2(d.x * c - d.y * s, d.x * s + d.y * c);
                    }
                }
                auto& inst    = data.instance_data.back();
                inst.color    = sprite.color;
                inst.extra[0] = premultiplied;
                if(sprite.fill >= 0.f)
                {
                    auto const channel = [](f32 v) {
                        return static_cast<u32>(std::clamp(v, 0.f, 1.f) * 255.f + .5f);
                    };
                    inst.extra[0] |= meter;
                    inst.extra[1] = channel(sprite.empty.r) | channel(sprite.empty.g) << 8 |
                                    channel(sprite.empty.b) << 16 | channel(sprite.empty.a) << 24;
                    inst.extra[2] = std::bit_cast<u32>(sprite.fill);
                }
            }
            /* Text: its icons with the sprites, its glyphs after them */
            std::vector<glyph_line_t> lines;
            auto const font_id = view.menu_font ? m_default_font : m_hud_font;
            auto const font    = font_id.valid() && !view.texts.empty() ? font_cache.find(font_id) : font_cache.end();
            if(font != font_cache.end() && font->second.font)
                lay_out_hud_text(view, font->second, data, lines);
            out.push_back({matrix, static_cast<u32>(data.vertex_data.size()) - first, {.premultiplied = true}});
            if(lines.empty() && view.typeset.empty())
                continue;
            u32 const text_first = static_cast<u32>(data.vertex_data.size());
            constexpr u32 font_source = 15u; /* TEX_FONT */
            for(auto const& line : lines)
                push_glyphs(
                    data,
                    font->second,
                    line.text,
                    line.pen.x,
                    line.pen.y,
                    line.color,
                    (font_source << 24) | font->second.atlas_layer);
            /* Pixels per HUD unit in this view's viewport */
            push_typeset(view, screen_size.y * size.y * .5f / HudScene::height, data);
            out.push_back({matrix, static_cast<u32>(data.vertex_data.size()) - text_first, {}});
        }

        /* Letterbox bars and the fade go over the whole screen */
        u32 const   first = static_cast<u32>(data.vertex_data.size());
        f32 const   bar   = scene.letterbox * 2.f;
        if(bar > 0.f)
        {
            push_solid(data, {-1.f, -1.f}, {1.f, -1.f + bar}, Vecf4(0, 0, 0, 1));
            push_solid(data, {-1.f, 1.f - bar}, {1.f, 1.f}, Vecf4(0, 0, 0, 1));
        }
        if(scene.fade.a > 0.f)
            push_solid(data, {-1.f, -1.f}, {1.f, 1.f}, scene.fade);
        if(data.vertex_data.size() > first)
            out.push_back({Matf3(1), static_cast<u32>(data.vertex_data.size()) - first, {}});
        return out;
    }

    /* A line's glyphs, drawn after the HUD's premultiplied sprites */
    struct glyph_line_t
    {
        std::u16string_view text;
        Vecf2               pen; /*!< start of the baseline */
        Vecf4               color;
    };

    /* Runs flow left to right, '\n' back to the left edge a line down;
     * icons hang from the top of their line */
    void lay_out_hud_text(
        HudScene::view_t const& view, FontItem const& font, widget_data_t& data, std::vector<glyph_line_t>& lines)
    {
        f32 const ascend = font.font->ascend_height;
        f32 const height = font.line_height() + font.font->leadin_height;
        f32       bottom = 0.f; /* of the text before */
        for(auto const& text : view.texts)
        {
            Vecf2 pen = text.at + Vecf2(0.f, ascend);
            if(text.below)
                pen.y = std::max(pen.y, bottom + ascend);
            for(auto const& run : text.runs)
            {
                std::u16string_view rest = run.text;
                while(!rest.empty())
                {
                    auto const          end  = rest.find(u'\n');
                    std::u16string_view line = rest.substr(0, end);
                    if(!line.empty())
                        lines.push_back({line, pen, text.color});
                    pen.x += font.measure(line);
                    if(end == std::u16string_view::npos)
                        break;
                    pen = Vecf2(text.at.x, pen.y + height);
                    rest.remove_prefix(end + 1);
                }
                if(auto const& icon = run.icon; icon && data.instance_data.size() < m_instance_slots)
                {
                    auto const image = bitm_cache.resolve(*icon->bitmap, icon->image);
                    if(image.valid())
                    {
                        Vecf2 const top = Vecf2(pen.x, pen.y - ascend);
                        push_quad(data, top + icon->min, top + icon->max, image, icon->uv);
                        auto& inst    = data.instance_data.back();
                        inst.color    = icon->color;
                        inst.extra[0] = premultiplied;
                    }
                }
                pen.x += run.advance;
            }
            bottom = pen.y - ascend + height;
        }
    }

    /* Rings in from the view's edges, strongest a little inside the edge and
     * easing off in steps to clear: the blend between the vertices is the
     * glow. On the sides it is deepest towards a hurt and tapers off, a
     * chevron pointing at it; at the top and bottom a band that fades */
    void push_glow(widget_data_t& data, HudScene::view_t const& view)
    {
        constexpr u32 segments = 96;
        /* Distance in from the edge as a share of the way to the centre, and the strength there */
        constexpr std::array<std::pair<f32, f32>, 6> steps = {
            {{1.f, .35f}, {.94f, .85f}, {.89f, 1.f}, {.81f, .55f}, {.72f, .18f}, {.62f, 0.f}}};
        Vecf2 const centre{view.width * .5f, HudScene::height * .5f};
        auto const  edge = [&](f32 a) {
            Vecf2 const d{std::cos(a), std::sin(a)};
            return centre + d * std::min(centre.x / std::max(std::abs(d.x), 1e-4f), centre.y / std::max(std::abs(d.y), 1e-4f));
        };
        /* How deep the band reaches, 0 to 1, and how strong it is there */
        auto const at = [&](f32 a) {
            Vecf2 const d{std::cos(a), std::sin(a)};
            f32         depth = 0.f, strength = 0.f;
            for(auto const& glow : view.glows)
            {
                bool const side = std::abs(glow.dir.x) * centre.y > std::abs(glow.dir.y) * centre.x;
                if(glm::dot(glow.dir, glow.dir) <= 0.f)
                {
                    depth = 1.f;
                    strength += glow.strength * .5f;
                } else if(side)
                {
                    /* A triangle along that whole side: flat across its middle, then
                     * tapering to its corners */
                    constexpr f32 flat = .15f; /* of the half height */
                    Vecf2 const   e    = edge(a) - centre;
                    bool const    on   = std::abs(std::abs(e.x) - centre.x) < 1e-3f && (e.x > 0.f) == (glow.dir.x > 0.f);
                    f32 const     t    = std::abs(e.y) / centre.y;
                    f32 const     w    = on ? std::min((1.f - t) / (1.f - flat), 1.f) : 0.f;
                    depth          = std::max(depth, w);
                    strength += glow.strength * std::min(w * 2.f, 1.f);
                } else if(f32 const w = std::pow(std::max(glm::dot(d, glow.dir), 0.f), 3.f); w > 0.f)
                {
                    /* Top and bottom: a rounded band, fading along the edge */
                    depth = 1.f;
                    strength += glow.strength * w;
                }
            }
            return std::pair{depth, std::min(strength, 1.f)};
        };
        for(u32 i = 0; i < segments; i++)
        {
            f32 const a0 = glm::two_pi<f32>() * static_cast<f32>(i) / segments;
            f32 const a1 = glm::two_pi<f32>() * static_cast<f32>(i + 1) / segments;
            auto const [d0, s0] = at(a0);
            auto const [d1, s1] = at(a1);
            if(s0 <= 0.f && s1 <= 0.f)
                continue;
            Vecf2 const o0 = edge(a0) - centre, o1 = edge(a1) - centre;
            /* Inwards: straight across from the sides, so a side's triangle has straight
             * slopes; towards the middle from the top and bottom */
            auto const in = [&](Vecf2 o, f32 r, f32 d) {
                bool const side = std::abs(std::abs(o.x) - centre.x) < 1e-3f;
                return side ? centre + o - Vecf2(o.x * (1.f - r) * d, 0.f) : centre + o * (1.f - (1.f - r) * d);
            };
            for(size_t k = 0; k + 1 < steps.size() && data.instance_data.size() < m_instance_slots; k++)
            {
                auto const [r0, w0] = steps[k];
                auto const [r1, w1] = steps[k + 1];
                Vecf2 const p0 = in(o0, r0, d0), p1 = in(o1, r0, d1), q0 = in(o0, r1, d0), q1 = in(o1, r1, d1);
                std::array<vertex_t, 6> verts = {{
                    {.position = q0, .tex_coord = {0.f, s0 * w1}},
                    {.position = p0, .tex_coord = {0.f, s0 * w0}},
                    {.position = p1, .tex_coord = {0.f, s1 * w0}},
                    {.position = q0, .tex_coord = {0.f, s0 * w1}},
                    {.position = p1, .tex_coord = {0.f, s1 * w0}},
                    {.position = q1, .tex_coord = {0.f, s1 * w1}},
                }};
                data.vertex_data.insert(data.vertex_data.end(), verts.begin(), verts.end());
                instance_vertex_t inst{.color = glow_color};
                inst.extra[0] = solid | glow;
                data.instance_data.push_back(inst);
            }
        }
    }

    void push_solid(widget_data_t& data, Vecf2 min, Vecf2 max, Vecf4 const& color)
    {
        if(data.instance_data.size() >= m_instance_slots)
            return;
        std::array<vertex_t, 6> verts = {{
            {.position = {min.x, min.y}},
            {.position = {max.x, min.y}},
            {.position = {max.x, max.y}},
            {.position = {min.x, min.y}},
            {.position = {max.x, max.y}},
            {.position = {min.x, max.y}},
        }};
        data.vertex_data.insert(data.vertex_data.end(), verts.begin(), verts.end());
        instance_vertex_t inst{.color = color};
        inst.extra[0] = solid;
        data.instance_data.push_back(inst);
    }

    /* Menu text the tag font can't draw, or all of it if `always`, set in
     * the typeface instead, at the font's size */
    typeset_entry_t const* typeset_menu(FontItem const& font, std::u16string_view text, bool always = false)
    {
        bool const whole = !always && std::all_of(text.begin(), text.end(), [&font](char16_t c) {
            return font.glyph_map.contains(static_cast<u16>(c));
        });
        if(whole || screen_size.y <= 0.f)
            return nullptr;
        load_typeface();
        return typeset(utf8::utf16to8(text), font.line_height() * menu_px(), 0.f);
    }

    f32 menu_px() const
    {
        return screen_size.y / 480.f;
    }

    f32 measure_menu(FontItem const& font, std::u16string_view text, bool always = false)
    {
        if(auto const* set = typeset_menu(font, text, always))
            return set->advance / menu_px();
        return font.measure(text);
    }

    void push_menu_text(
        widget_data_t&      data,
        FontItem const&     font,
        std::u16string_view text,
        f32                 x,
        f32                 baseline,
        Vecf4 const&        color,
        bool                always = false)
    {
        auto const* set = typeset_menu(font, text, always);
        if(!set)
        {
            push_text(data, font, text, x, baseline, color);
            return;
        }
        constexpr u32 font_source = 15u; /* TEX_FONT */
        Vecf2         min         = Vecf2(x, baseline) - set->origin / menu_px();
        Vecf2         max         = min + set->size / menu_px();
        f32           u1 = 0.f, u2 = 1.f;
        if(m_clip_x)
        {
            if(max.x <= m_clip_x->x || min.x >= m_clip_x->y || max.x <= min.x)
                return;
            f32 const w = max.x - min.x;
            if(min.x < m_clip_x->x)
                u1 = (m_clip_x->x - min.x) / w, min.x = m_clip_x->x;
            if(max.x > m_clip_x->y)
                u2 = 1.f - (max.x - m_clip_x->y) / w, max.x = m_clip_x->y;
        }
        std::array<vertex_t, 6> const verts = {{
            {{min.x, min.y}, {u1, 0}},
            {{max.x, min.y}, {u2, 0}},
            {{max.x, max.y}, {u2, 1}},
            {{min.x, min.y}, {u1, 0}},
            {{max.x, max.y}, {u2, 1}},
            {{min.x, max.y}, {u1, 1}},
        }};
        data.vertex_data.insert(data.vertex_data.end(), verts.begin(), verts.end());
        instance_vertex_t inst{};
        inst.color            = color;
        inst.tex_scale_offset = set->uv;
        inst.texture_source.x = (font_source << 24) | font_cache.typeset_layer;
        data.instance_data.push_back(inst);
    }

    void draw_keyboard(widget_data_t data, VirtualKeyboard const& keyboard)
    {
        using layout = VirtualKeyboardLayout;

        auto font_it = font_cache.find(m_keyboard.font_id);
        if(font_it == font_cache.end() || font_it->second.glyph_map.empty())
            return;
        FontItem const& font   = font_it->second;
        Vecf2 const     origin = Vecf2(data.box.x, data.box.y);
        f32 const       middle = (static_cast<f32>(font.font->ascend_height) -
                            font.font->descend_height) *
                           0.5f;
        Vecf4 const     white{1, 1, 1, 1};
        Vecf4 const     blue{0.25f, 0.6f, 1.f, 1.f};

        if(m_keyboard.background.valid())
            push_image(
                data,
                origin,
                origin + Vecf2(layout::background_w, layout::background_h),
                m_keyboard.background,
                Vecf2(layout::background_w, layout::background_h));

        if(!keyboard.title.empty() || keyboard.secret || keyboard.prompt < m_keyboard.labels.size())
            push_text(
                data,
                font,
                !keyboard.title.empty() ? keyboard.title
                : keyboard.secret       ? u"Enter a password"
                                        : m_keyboard.labels[keyboard.prompt],
                origin.x + layout::panel_x,
                origin.y + layout::field_y - 12.f,
                white);

        /* Text field, with the cursor as an underscore */
        f32 const field_baseline =
            origin.y + layout::field_y + layout::field_h * 0.5f + middle;
        f32 const text_x = origin.x + layout::field_x;
        auto const shown  = keyboard.shown();
        push_menu_text(data, font, shown, text_x, field_baseline, white);
        push_text(
            data,
            font,
            u"_",
            text_x + measure_menu(font, std::u16string_view(shown).substr(0, keyboard.shown_cursor())),
            field_baseline,
            white);

        for(auto const& [i, slot] : stl_types::const_enumerate(keyboard.slots()))
        {
            if(i >= keyboard.slot_count())
                break;
            Vecf2 const centre   = origin + Vecf2(slot.x, slot.y);
            bool const  selected = i == keyboard.selected;

            if(slot.key < m_keyboard.keys.size())
            {
                auto const& key = m_keyboard.keys[slot.key];
                auto const& im  = selected ? key.selected
                                  : keyboard.engaged(slot.key) ? key.sticky
                                                               : generation_idx_t{};
                if(im.valid())
                {
                    Vecf2 const half = image_size(im) * 0.5f;
                    push_image(data, centre - half, centre + half, im);
                }
            }

            auto const label = std::u16string(keyboard.label(m_keyboard, slot.key));
            push_menu_text(
                data,
                font,
                label,
                centre.x - measure_menu(font, label) * 0.5f,
                centre.y + middle,
                selected ? white : blue);
        }
    }

    void process_render(
        generation_idx_t const& item,
        widget_data_t           data,
        gsl::span<u16 const>    focus  = {},
        UIScreen const*         screen = nullptr)
    {
        using widget_type = blam::ui_element::widget_type_t;

        Vecf2 const root(data.box.x, data.box.y);
        /* Column lists the provider adds rows to, and where they sit */
        std::vector<std::pair<UIElementItem const*, Vecf2>> hosts;
        std::set<UIElementItem const*> hidden; /* A page's list's own rows */
        UIScreen::frame_t const* top = screen && !screen->stack.empty() ? &screen->stack.back() : nullptr;
        m_drawn_frame                = top;
        m_drawn_screen               = screen;
        std::vector<f32> tops; /* Every widget's top, for what lies below a list */
        auto visit = [&](UIElementItem& el,
                Vecf2                min,
                Vecf2                max,
                layout_data_t const& layout) -> bool {
                if(!m_row_override && hidden.contains(&el))
                    return false;
                if(m_data)
                    m_data->set_seat(layout.seat != UIScreen::any_seat ? layout.seat
                                     : screen                          ? screen->seat
                                                                       : UIScreen::any_seat);
                tops.push_back(min.y);
                if(top && !top->page.empty() && !m_row_override)
                {
                    /* The screen's help speaks of its own rows */
                    if(el.tag_name.ends_with("_help"))
                        return false;
                    /* Headers are pictures of their screen's name */
                    if(el.tag_name.starts_with("header_") && !el.background.empty())
                    {
                        auto const* page = m_data ? m_data->page(top->page) : nullptr;
                        auto        font = font_cache.find(m_default_font);
                        if(page && font != font_cache.end() && !font->second.glyph_map.empty())
                            push_text(data, font->second, page->title, min.x, max.y - 4.f, Vecf4{0.2f, 0.55f, 1.f, 1.f});
                        return false;
                    }
                }
                if(m_data && !m_row_override && rows_for(top, el.tag_name))
                {
                    hosts.emplace_back(&el, layout.frame);
                    /* A page's rows stand where the list's own were */
                    if(in_place(top, el.tag_name))
                    {
                        bool const paged = page_on(top, el.tag_name) != nullptr;
                        for(auto child : el.children)
                            if(auto const* item = find_item(child); item && (paged || item->tag_name.starts_with("op_")))
                                hidden.insert(item);
                    }
                }
                /* Rows, and what else is in their list, e.g. its headers */
                auto const* from    = layout.list ? layout.list : layout.rows;
                auto const  picture = from && from->picture ? from->picture(el.tag_name, layout.item.value_or(0))
                                                            : std::nullopt;
                if(picture && *picture < 0)
                {
                    if(*picture == UIDataSource::padlock && m_padlock.image.valid())
                        push_image(data, min, max, m_padlock.image);
                } else if(!el.background.empty())
                {
                    /* Description images hold one image per list item, as
                     * do a generated item's pictures; elsewhere image 1 is
                     * the focused look */
                    auto item_image =
                        layout.item && !layout.item_root && layout.list &&
                                layout.list->image
                            ? std::optional<u16>(
                                  layout.list->image(*layout.item))
                            : std::nullopt;
                    if(picture)
                        item_image = static_cast<u16>(*picture);
                    if(auto const* pick = !item_image && m_data ? m_data->image(el.tag_name) : nullptr)
                        if(auto const picked = (*pick)(); picked && *picked >= 0)
                            item_image = static_cast<u16>(*picked);
                    /* A game data input may pick the picture, as it does text */
                    if(!item_image && m_data)
                        if(auto inputs = el.ui_element->data_inputs.data(bitm_cache.magic); inputs.has_value())
                            for(auto const& input : inputs.value())
                                if(auto const* pick = m_data->index(input.function))
                                    if(auto const picked = (*pick)(); picked && *picked >= 0)
                                        item_image = static_cast<u16>(*picked);
                    /* A generated list's chosen item looks focused: the list
                     * itself holds the focus */
                    bool const chosen = layout.item_root && layout.list && layout.item && layout.list->get &&
                                        !layout.row && *layout.item == layout.list->get();
                    auto const& im =
                        item_image
                            ? el.background[std::min<size_t>(
                                  *item_image, el.background.size() - 1)]
                        : layout.index
                            ? (*layout.index < el.background.size()
                                   ? el.background[*layout.index]
                                   : el.background[0])
                        : (el.focused || chosen) && el.background.size() >= 2
                            ? el.background[1]
                            : el.background[0];
                    push_image(data, min, max, im);
                    if constexpr(std::is_same_v<halo_version, blam::xbox_version_t>)
                    {
                        /* The selected item, and the panel describing it */
                        bool const selected = !item_image && !layout.index && (el.focused || chosen) &&
                                              el.background.size() >= 2;
                        if(selected || layout.describes)
                            add_plasma(data.instance_data.back());
                    }
                }

                bool const is_spinner = el.ui_element->widget_type ==
                                        widget_type::spinner_list;
                if(is_spinner)
                {
                    /* Arrow bounds share the frame of the spinner's own */
                    auto const& sl    = el.ui_element->spinner_list;
                    auto        arrow = [&](auto const& images, auto const& b) {
                        if(!images.empty())
                            push_image(
                                data,
                                layout.frame + Vecf2(b.y, b.x),
                                layout.frame + Vecf2(b.w, b.z),
                                images[0]);
                    };
                    /* A row that opens a page has no values to step through */
                    if(!m_row_override || !m_row_override->values.empty())
                    {
                        arrow(el.spinner_header, sl.header_bounds);
                        arrow(el.spinner_footer, sl.footer_bounds);
                    }
                    /* Its items are the children, not a string, when it has any */
                    if(list_of(el) && !el.children.empty())
                        return true;
                }

                if(el.ui_element->widget_type != widget_type::text_box &&
                   !is_spinner)
                    return true;

                auto const& tb = el.ui_element->text_box;
                /* Some generated item templates name no font, or one with no glyphs */
                auto const font_id =
                    el.font_id.valid() ? el.font_id : m_default_font;
                if(!font_id.valid())
                    return false;
                auto font_it = font_cache.find(font_id);
                if((font_it == font_cache.end() || font_it->second.glyph_map.empty()) && m_default_font.valid())
                    font_it = font_cache.find(m_default_font);
                if(font_it == font_cache.end())
                    return false;
                FontItem const& font_item = font_it->second;
                if(font_item.glyph_map.empty())
                    return false;

                /* A spinner shows its selected value from the same list */
                i32 str_idx = is_spinner ? spinner_get(screen, el)
                                         : tb.string_list_index;
                if(!is_spinner && layout.told)
                    str_idx = static_cast<i32>(*layout.told);
                /* A game data input may pick which of its strings shows */
                UIDataSource::index_text_t const* past = nullptr;
                if(!is_spinner && m_data)
                    if(auto inputs = el.ui_element->data_inputs.data(bitm_cache.magic); inputs.has_value())
                        for(auto const& input : inputs.value())
                            if(auto const* pick = m_data->index(input.function))
                                if(auto const picked = (*pick)())
                                    str_idx = *picked, past = m_data->index_text(input.function);
                std::u16string_view text;
                std::u16string      past_text = past && str_idx >= 0 ? (*past)(str_idx) : std::u16string{};
                if(!past_text.empty())
                    text = past_text;
                else if(str_idx >= 0 &&
                   static_cast<size_t>(str_idx) < el.text_strings.size())
                    text = el.text_strings[static_cast<size_t>(str_idx)];
                else if(auto const* extra = is_spinner && m_data ? m_data->extra_items(el.tag_name) : nullptr;
                        extra && str_idx >= 0 &&
                        static_cast<size_t>(str_idx) - el.text_strings.size() < extra->size())
                    text = (*extra)[static_cast<size_t>(str_idx) - el.text_strings.size()];
                /* Engine-filled text: the provider rewrites the tag's */
                std::u16string provided;
                if(m_data)
                    if(auto const* bound =
                           m_data->text(el.tag_name))
                    {
                        provided = (*bound)(text);
                        text     = provided;
                    }
                if(m_data)
                    if(auto const* bound = m_data->seat_text(el.tag_name))
                    {
                        provided = (*bound)(text, m_data->seat());
                        text     = provided;
                    }
                if(auto const* own = is_spinner ? list_of(el) : nullptr; own && own->text)
                {
                    provided = own->text(el.tag_name, own->get());
                    text     = provided;
                }
                if(layout.list && layout.item && layout.list->text &&
                   !(layout.list->keeps && layout.list->keeps(el.tag_name, *layout.item)))
                {
                    auto given = layout.list->text(el.tag_name, *layout.item);
                    if(!layout.row || !given.empty())
                    {
                        provided = std::move(given);
                        text     = provided;
                    }
                }
                if(m_row_override)
                {
                    auto const& row = *m_row_override;
                    u16 const   at  = row.get();
                    provided        = !is_spinner              ? row.label
                                      : at < row.values.size() ? row.values[at]
                                                               : std::u16string{};
                    text            = provided;
                }
                if(text.empty())
                    return false;
                std::u16string const expanded = expand_tokens(text);
                text                          = expanded;

                f32 const box_w = max.x - min.x;
                f32 const line_h =
                    static_cast<f32>(font_item.font->ascend_height) +
                    font_item.font->descend_height +
                    font_item.font->leadin_height;
                if(m_data && m_data->marquee(el.tag_name))
                {
                    Vecf4 color = tb.remapped_color();
                    if(color == Vecf4{})
                        color = Vecf4{1, 1, 1, 1};
                    /* Set in the typeface, so the box's own font sizes it even
                     * without glyphs of its own (Custom Edition's ticker) */
                    load_typeface();
                    auto const  own  = font_cache.find(el.font_id);
                    auto const& size = m_typeface && own != font_cache.end() && own->second.font ? own->second : font_item;
                    push_marquee(
                        data, size, std::u16string(text), min.x + tb.horizontal_offset, max.x,
                        min.y + static_cast<f32>(tb.vertical_offset) + static_cast<f32>(size.font->ascend_height),
                        color);
                    return false;
                }

                using just_t = blam::ui_element::text_box_t::justification_t;
                auto const lines =
                    layout_lines(font_item, text, box_w - tb.horizontal_offset);

                /* The tag's alpha applies as-is, so alpha 0 hides the text;
                 * only a colour that was never set falls back to white */
                Vecf4 color = tb.remapped_color();
                if(color == Vecf4{})
                    color = Vecf4{1, 1, 1, 1};

                /* One quad per glyph, appended straight into the frame's UI
                 * buffers -- for_each_glyph only owns where each one goes. */
                for(auto const& [line_idx, line] :
                    stl_types::const_enumerate(lines))
                {
                    f32 const text_width = this->text_width(font_item, line);
                    f32       start_x    = min.x + tb.horizontal_offset;
                    if(tb.justification == just_t::center)
                        start_x = min.x + (box_w - text_width) * 0.5f;
                    else if(tb.justification == just_t::right)
                        start_x = min.x + box_w - text_width - tb.horizontal_offset;
                    /* Centred text ignores the offsets, as the Xbox
                     * spinner values show */
                    f32 const baseline_y =
                        min.y +
                        (tb.justification == just_t::center
                             ? 0.f
                             : static_cast<f32>(tb.vertical_offset)) +
                        static_cast<f32>(font_item.font->ascend_height) +
                        line_h * static_cast<f32>(line_idx);
                    push_text(data, font_item, line, start_x, baseline_y, color);
                }
                return false;
            };
        traverse_widget(
            item,
            layout_data_t{
                .origin      = root,
                .frame       = root,
                .focus       = focus,
                .stack_frame = screen && !screen->stack.empty()
                                   ? &screen->stack.back()
                                   : nullptr,
            },
            visit);
        if(m_data)
            m_data->set_seat(UIScreen::any_seat);

        /* Each provider row, in the look of the list's last own row and
         * spaced as its rows are */
        for(auto const& [host, frame] : hosts)
        {
            auto const* rows     = rows_for(top, host->tag_name);
            bool const  paged    = in_place(top, host->tag_name);
            auto        children = host->ui_element->child_widgets.data(bitm_cache.magic);
            if(!children.has_value() || children.value().empty() || host->children.empty())
                continue;
            u16 const   at      = template_row(*host);
            auto const& last    = children.value()[at];
            /* The first two rows' pitch; a separator may sit above the last */
            i16 spacing = at >= 1 ? static_cast<i16>(children.value()[1].vertical_offset - children.value()[0].vertical_offset)
                                  : i16(30);
            if(spacing <= 0)
                spacing = 30;
            /* A page's rows start where the list's first own row is, and
             * look like it in a list of plain items */
            u16  first = at;
            bool plain = paged;
            for(u16 c = 0; paged && c <= at; c++)
                if(auto const* item = find_item(host->children[c]); item && item->tag_name.starts_with("op_"))
                {
                    first = std::min(first, c);
                    plain = false;
                }
            if(plain)
                first = 0;
            /* Plain items may span the list alike, their text placed apart */
            auto const item_top = [&](u16 c) {
                i32         top  = children.value()[c].vertical_offset;
                auto const* item = find_item(host->children[c]);
                if(!item)
                    return top;
                top += item->ui_element->bounds.x;
                auto inner = item->ui_element->child_widgets.data(bitm_cache.magic);
                if(auto const* text = item->children.empty() ? nullptr : find_item(item->children[0]);
                   text && inner.has_value() && !inner.value().empty())
                    top += inner.value()[0].vertical_offset + text->ui_element->bounds.x;
                return top;
            };
            if(plain && at >= 1 && item_top(1) > item_top(0))
                spacing = static_cast<i16>(item_top(1) - item_top(0));
            i32 const base = paged ? children.value()[first].vertical_offset - spacing : last.vertical_offset;
            /* Closer together where they would run into what is below the
             * list, a screen's button bar */
            f32 const row_top = frame.y + base;
            f32       below   = std::numeric_limits<f32>::max();
            for(f32 top : tops)
                if(top > row_top + spacing / 2)
                    below = std::min(below, top);
            if(f32 const room = below - row_top - spacing; !plain && !rows->empty() && room < spacing * static_cast<f32>(rows->size()))
                spacing = static_cast<i16>(std::max(room / static_cast<f32>(rows->size()), spacing * .75f));
            u16 const      look     = plain ? first : style_row(*host);
            UIElementItem* row_item = find_item(host->children[look]);
            for(auto const& [i, row] : stl_types::const_enumerate(*rows))
            {
                bool const focused = screen && !screen->stack.empty() && screen->stack.back().extra == i;
                m_row_override     = &row;
                if(row_item)
                    row_item->focused = focused;
                traverse_widget(
                    host->children[look],
                    layout_data_t{
                        .origin = root,
                        .frame  = frame + Vecf2(children.value()[look].horizontal_offset,
                                               base + spacing * static_cast<i32>(i + 1)),
                    },
                    visit);
                if(row_item)
                    row_item->focused = false;
                m_row_override = nullptr;
            }
        }
    }

    /* Split on line breaks, then wrap words to `width` */
    std::vector<std::u16string_view> layout_lines(
        FontItem const& font, std::u16string_view text, f32 width) const
    {
        constexpr auto npos = std::u16string_view::npos;

        std::vector<std::u16string_view> lines;
        while(true)
        {
            auto const          nl   = text.find(u'\n');
            std::u16string_view para = text.substr(0, nl);
            if(!para.empty() && para.back() == u'\r')
                para.remove_suffix(1);

            while(text_width(font, para) > width)
            {
                size_t cut = npos;
                for(auto i = para.find(u' '); i != npos;
                    i      = para.find(u' ', i + 1))
                {
                    if(text_width(font, para.substr(0, i)) > width)
                        break;
                    cut = i;
                }
                if(cut == npos || cut == 0)
                    break;
                lines.push_back(para.substr(0, cut));
                para.remove_prefix(cut + 1);
            }
            lines.push_back(para);

            if(nl == npos)
                break;
            text.remove_prefix(nl + 1);
        }
        return lines;
    }

    void start_restricted(Proxy&, time_point const&)
    {
    }

    bool load_legacy()
    {
        using namespace Coffee::resource_literals;
        if(m_legacy_array)
            return true;
        if(m_legacy_failed)
            return false;
        m_legacy_failed = true;
        if(!legacy_program(0, 0))
            return false;
        m_legacy_vertices = api.alloc_buffer(
            gfx::buffers::vertex, RSCA::WriteOnly | RSCA::Streaming);
        m_legacy_vertices->alloc();
        m_legacy_array = api.alloc_vertex_array();
        m_legacy_array->alloc();
        using v = legacy_vertex_t;
        m_legacy_array->add(gfx::vertex_attribute::from_member(&v::position));
        m_legacy_array->add(
            gfx::vertex_attribute::from_member(&v::tex_coord).at(1));
        m_legacy_array->add(
            gfx::vertex_attribute::from_member(&v::color).at(2));
        m_legacy_array->add(
            gfx::vertex_attribute::from_member(&v::tex_scale_offset).at(3));
        m_legacy_array->add(
            gfx::vertex_attribute::from_member(&v::params).at(4));
        m_legacy_array->add(
            gfx::vertex_attribute::from_member(&v::empty).at(5));
        m_legacy_array->set_buffer(gfx::buffers::vertex, m_legacy_vertices, 0);
        m_legacy_array->set_attribute_names({
            {"position", 0},
            {"tex_coord", 1},
            {"color", 2},
            {"tex_scale_offset", 3},
            {"params", 4},
            {"empty", 5},
        });
        /* What solid quads bind, they never sample it */
        m_legacy_white =
            api.alloc_texture(gfx::textures::d2, PixDesc(pix_fmt::RGBA8), 1);
        m_legacy_white->alloc(size_3d<u32>{1, 1, 1});
        std::array<u8, 4> const white{{255, 255, 255, 255}};
        m_legacy_white->upload(
            semantic::Span<const u8>(white.data(), white.size()),
            Veci2{},
            Veci2{1, 1});
        m_legacy_failed = false;
        return true;
    }

    /* A quad's flags as the MODE of ui_legacy.frag */
    static u32 legacy_mode(u32 flags)
    {
        if(flags & 4)
            return flags & 128 ? 1 : 2;
        if(flags & 2)
            return 3;
        if(flags & 8)
            return 4;
        if(flags & 16)
            return 5;
        if(flags & 1)
            return 6;
        return 0;
    }

    /* One program per texture format and quad mode, built when first drawn */
    std::shared_ptr<gfx::program_t> legacy_program(u32 format, u32 mode)
    {
        using namespace Coffee::resource_literals;
        u32 const key = format << 8 | mode;
        if(auto it = m_legacy_programs.find(key); it != m_legacy_programs.end())
            return it->second;
        gfx::shader_t::constants_t constants;
        constants["FORMAT"] = std::to_string(format);
        constants["MODE"]   = std::to_string(mode);
        auto program        = api.alloc_program();
        program->add(
            gfx::program_t::stage_t::Vertex,
            api.alloc_shader("shaders/ui_legacy.vert"_rsc.data(), constants));
        program->add(
            gfx::program_t::stage_t::Fragment,
            api.alloc_shader("shaders/ui_legacy.frag"_rsc.data(), constants));
        if(auto res = program->compile(); res.has_error())
        {
            cWarning(
                "Failed to compile UI shader {:x}: {}", key, std::get<0>(res.error()));
            program.reset();
        }
        return m_legacy_programs[key] = program;
    }

    /* A texture_source's layer, and the sampler it filters like */
    std::shared_ptr<gfx::texture_t> legacy_texture(
        u32 source, std::shared_ptr<gfx::sampler_t>& filtering)
    {
        using typing::pixels::CompFmt;
        u32 const              code  = source >> 24;
        u32 const              layer = source & 0xFFFFFF;
        std::optional<PixDesc> fmt;
        switch(code)
        {
        case 1:
            fmt = CompFmt(pix_fmt::BCn, comp_flags::BC1);
            break;
        case 2:
            fmt = CompFmt(pix_fmt::BCn, comp_flags::BC2);
            break;
        case 3:
            fmt = CompFmt(pix_fmt::BCn, comp_flags::BC3);
            break;
        case 4:
            fmt = PixDesc(pix_fmt::RGB565);
            break;
        case 5:
        case 9:
        case 10:
        case 11:
            fmt = PixDesc(pix_fmt::R8);
            break;
        case 6:
            fmt = PixDesc(pix_fmt::RG8);
            break;
        case 7:
            fmt = PixDesc(pix_fmt::RGBA4);
            break;
        case 8:
            fmt = PixDesc(pix_fmt::RGBA8);
            break;
        case 15:
            filtering = font_cache.font_sampler;
            return font_cache.font_textures->subtexture(layer);
        case 12:
            fmt = PixDesc(pix_fmt::RG8);
            break;
        case 13:
            fmt = CompFmt(pix_fmt::ETC2, typing::pixels::pix_flags::RGB);
            break;
        case 14:
            fmt = CompFmt(pix_fmt::ETC2, typing::pixels::pix_flags::RGBA);
            break;
        default:
            return nullptr;
        }
        auto& bucket =
            bitm_cache.template get_bucket<gfx::compat::texture_2da_t>(*fmt);
        filtering = bucket.sampler;
        return bucket.template texture_as<gfx::compat::texture_2da_t>()
            .subtexture(layer);
    }

    /* GL ES 2 has no instance buffer or texture arrays: each quad carries
     * its instance data, and a draw is a run of quads on one texture */
    void draw_legacy(
        std::vector<vertex_t> const&                          verts,
        std::vector<instance_vertex_t> const&                 instances,
        std::vector<std::tuple<Matf3, u32, u32, gfx::blend_state>> const& ranges)
    {
        using namespace std::string_view_literals;
        if(!load_legacy())
            return;

        m_legacy_data.clear();
        m_legacy_data.reserve(verts.size());
        for(size_t i = 0; i < verts.size(); i++)
        {
            auto const& inst  = instances.at(i / 6);
            u32 const   empty = inst.extra[1];
            m_legacy_data.push_back({
                .position         = verts[i].position,
                .tex_coord        = verts[i].tex_coord,
                .color            = inst.color,
                .tex_scale_offset = inst.tex_scale_offset,
                .params           = Vecf4(
                    static_cast<f32>(inst.extra[0]),
                    std::bit_cast<f32>(inst.extra[2]),
                    0.f,
                    0.f),
                .empty = Vecf4(
                             empty & 0xFF,
                             (empty >> 8) & 0xFF,
                             (empty >> 16) & 0xFF,
                             empty >> 24) /
                         255.f,
            });
        }
        m_legacy_vertices->commit(Bytes::ofContainer(m_legacy_data).view);

        /* Decided at run time: an ES 3 build on an ES 2 device without
         * EXT_texture_rg gets luminance-alpha textures too */
        auto const& rg          = api.feature_info().texture.tex;
        f32 const   la_textures = rg.gl.rg8 || rg.ext.rg8 ? 0.f : 1.f;
        for(auto const& [matrix, offset, count, blend] : ranges)
            for(u32 first = offset; first < offset + count;)
            {
                u32 const source = instances.at(first / 6).texture_source.x;
                u32 const mode   = legacy_mode(instances.at(first / 6).extra[0]);
                u32       last   = first;
                while(last < offset + count &&
                      instances.at(last / 6).texture_source.x == source &&
                      legacy_mode(instances.at(last / 6).extra[0]) == mode)
                    last += 6;

                std::shared_ptr<gfx::sampler_t> filtering;
                auto texture = legacy_texture(source, filtering);
                u32  format  = source >> 24;
                if(!texture)
                    texture = m_legacy_white, format = 0;
                auto program = legacy_program(format, mode);
                if(!program)
                {
                    first = last;
                    continue;
                }
                if(!m_legacy_sampler)
                {
                    m_legacy_sampler = texture->sampler();
                    m_legacy_sampler->alloc();
                }
                m_legacy_sampler->rebind(texture);
                if(filtering)
                    m_legacy_sampler->set_filtering(
                        filtering->m_mag, filtering->m_min, filtering->m_mip);

                api.submit(
                    gfx::draw_command{
                        .program  = program,
                        .vertices = m_legacy_array,
                        .call =
                            {
                                .instanced = false,
                                .mode      = gfx::drawing::primitive::triangle,
                            },
                        .data =
                            {
                                {.arrays =
                                     {.count = last - first, .offset = first}},
                            },
                    },
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Vertex,
                        gfx::uniform_pair{
                            {"screen_scale"sv}, semantic::SpanOne(matrix)}),
                    gfx::make_uniform_list(
                        typing::graphics::ShaderStage::Fragment,
                        gfx::uniform_pair{
                            {"la_textures"sv}, semantic::SpanOne(la_textures)}),
                    gfx::make_sampler_list(
                        gleam::sampler_definition_t{
                            typing::graphics::ShaderStage::Fragment,
                            {"source"sv, 0},
                            m_legacy_sampler}),
                    gfx::blend_state{blend});
                first = last;
            }
    }

    void end_restricted(Proxy& e, time_point const&)
    {
        using namespace std::string_view_literals;
        using typing::pixels::CompFmt;

        auto* fb    = e.service<comp_app::GraphicsFramebuffer>();
        screen_size = Vecf2(fb->size().w, fb->size().h);

        f32  aspect = 1.f / fb->size().aspect();
        auto screen_scale =
            glm::scale(Matf3(1), Vecf2{aspect / 320.f * 1.33f, -1.f / 240.f}) *
            glm::translate(Matf3(1), Vecf2{-320.f, -240.f});

        if(!m_bus_subscribed)
        {
            m_bus_subscribed = true;
            using Coffee::Input::CIControllerAtomicEvent;
            using Coffee::Input::CIEvent;
            using Coffee::Input::CIMouseMoveEvent;
            if(auto* bus = e.service<comp_app::BasicEventBus<CIEvent>>())
            {
                bus->addEventFunction<CIMouseMoveEvent>(
                    1024, [this](CIEvent&, CIMouseMoveEvent* mv) {
                        m_mouse_raw    = {mv->origin.x, mv->origin.y};
                        m_mouse_active = true;
                    });
                bus->addEventFunction<CIMouseButtonEvent>(
                    1024, [this](CIEvent&, CIMouseButtonEvent* mb) {
                        m_mouse_active = true;
                        if(mb->mod & CIMouseButtonEvent::Pressed)
                        {
                            mouse_buttons |= mb->btn;
                            if(mb->btn == CIMouseButtonEvent::LeftButton)
                                m_click_pending = true;
                        } else
                            mouse_buttons &= mouse_buttons ^ mb->btn;
                    });
                /* Ahead of what the keys do otherwise; releases still go
                 * through, for keys held since before */
                bus->addEventFunction<CIKeyEvent>(1, [this](CIEvent& ev, CIKeyEvent* key) {
                    if(!m_typing || !(key->mod & CIKeyEvent::PressedModifier) || key->key == CK_Up ||
                       key->key == CK_Down || key->key == CK_Left || key->key == CK_Right)
                        return;
                    m_typed.emplace_back(*key);
                    ev.type = CIEvent::NoneType;
                });
                bus->addEventFunction<CIWriteEvent>(1, [this](CIEvent&, CIWriteEvent* write) {
                    if(m_typing)
                        m_typed.emplace_back(*write);
                });
                bus->addEventFunction<CIControllerAtomicEvent>(
                    1024, [this](CIEvent&, CIControllerAtomicEvent*) {
                        m_mouse_active = false;
                    });
            }
            /* Producers may be on any thread; poll() delivers here */
            m_nav_queue =
                e.subsystem<UIEventBus>().addQueuedEventFunction<UINavigation>(
                    0, [this](UIEvent&, UINavigation* nav) {
                        m_nav_events.push_back(*nav);
                    });
            m_done_queue =
                e.subsystem<UIEventBus>().addQueuedEventFunction<UIFunctionDone>(
                    0, [this](UIEvent&, UIFunctionDone* done) {
                        m_done.push_back(*done);
                    });
            m_open_queue =
                e.subsystem<UIEventBus>().addQueuedEventFunction<UIOpenWidget>(
                    0, [this](UIEvent&, UIOpenWidget* open) {
                        m_open_events.push_back(*open);
                    });
        }
        mouse_pos = window_to_ui(m_mouse_raw);
        m_data = &e.subsystem<UIDataSource>();
        bool typing = false;
        m_nav_queue->poll();
        m_done_queue->poll();
        m_open_queue->poll();

        std::vector<vertex_t>          vertex_data;
        std::vector<instance_vertex_t> instance_vertex_data;

        /* The HUD first, under any menu, a batch per viewport */
        std::vector<hud_batch_t> hud_batches;
        if(auto const& params = e.subsystem<RenderingParameters>();
           params.render_hud && !params.render_ui)
            hud_batches = push_hud(
                e.subsystem<HudScene>(),
                widget_data_t{
                    .vertex_data   = vertex_data,
                    .instance_data = instance_vertex_data,
                    .box           = {},
                });
        u32 const hud_vert_count = static_cast<u32>(vertex_data.size());

        /* Runs with the UI hidden too, open has to reach a closed menu */
        bool const render_ui = e.subsystem<RenderingParameters>().render_ui;
        auto&      ui_bus    = e.subsystem<UIEventBus>();

        /* Handlers whose provider has now finished pick up where they
         * stopped; a screen that closed meanwhile is simply skipped */
        for(auto const& done : m_done)
        {
            auto it = std::find_if(
                m_pending.begin(), m_pending.end(), [&done](pending_t const& p) {
                    return p.token == done.token;
                });
            if(it == m_pending.end())
                continue;
            auto const pending = *it;
            m_pending.erase(it);
            if(!done.ok)
                play(e, "flag_failure");
            for(auto const& entity : e.select<UIScreen>())
                if(entity.id() == pending.screen_id)
                {
                    auto& screen = e.ref<Proxy>(entity.id()).get<UIScreen>();
                    if(!screen.stack.empty())
                        finish_handler(
                            screen,
                            *pending.widget,
                            *pending.handler,
                            done.ok,
                            pending.slot);
                }
        }
        m_done.clear();
        for(auto const& entity : e.select<UIScreen>())
        {
            auto  ref    = e.ref<Proxy>(entity.id());
            auto& screen = ref.get<UIScreen>();
            m_screen_id  = entity.id();

            type_text(screen);
            for(auto const& nav : m_nav_events)
            {
                if(!screen.accepts(nav.seat_idx))
                    continue;
                bool const was_open = !screen.stack.empty();
                if(nav.action == UINavigation::open && !was_open && !screen.variants.empty())
                    place_pause(screen, e.subsystem<HudScene>(), nav.seat_idx);
                apply_aloud(e, screen, nav);
                if(!screen.variants.empty() && screen.stack.empty())
                    screen.seat = UIScreen::any_seat;
                if(was_open && screen.stack.empty() &&
                   nav.action != UINavigation::close)
                {
                    UIEvent     ev{.type = UIEvent::menu_leave};
                    UIMenuLeave leave{.seat_idx = nav.seat_idx};
                    ui_bus.inject(ev, &leave);
                }
            }
            typing |= !screen.stack.empty() && screen.stack.back().keyboard;
        }
        m_nav_events.clear();
        m_typed.clear();
        if(auto* keys = e.service<comp_app::KeyboardInput>(); keys && typing != m_typing)
            typing ? keys->startWriting() : keys->stopWriting();
        m_typing = typing;

        for(auto const& open : m_open_events)
        {
            if(open.widget.empty())
            {
                for(auto const& entity : e.select<UIScreen>())
                    if(auto& screen = e.ref<Proxy>(entity.id()).get<UIScreen>();
                       screen.accepts(open.seat_idx) && !screen.stack.empty() && m_keyboard.valid())
                    {
                        if(auto const ask = asks_text(open.ask))
                            ask_text(screen, open.ask, ask->first, ask->second);
                        else
                            ask_password(screen, open.ask);
                    }
                continue;
            }
            bool const canvas = m_data->canvas(open.widget) != nullptr;
            /* A provider's page opens on its screen, its rows in place of the list's */
            auto const* page   = canvas ? nullptr : m_data->page(open.widget);
            auto const  widget = canvas ? generation_idx_t{} : find_widget(page ? page->screen : open.widget);
            if(!canvas && !widget.valid())
            {
                cWarning("UI: no widget {}", open.widget);
                continue;
            }
            for(auto const& entity : e.select<UIScreen>())
            {
                auto& screen = e.ref<Proxy>(entity.id()).get<UIScreen>();
                if(!screen.accepts(open.seat_idx))
                    continue;
                m_screen_id = entity.id();
                m_seat      = open.seat_idx;
                if(!canvas)
                {
                    open_widget(screen, widget, false);
                    if(page && !screen.stack.empty())
                    {
                        screen.stack.back().page  = open.widget;
                        screen.stack.back().extra = 0;
                    }
                } else if(!screen.stack.empty())
                {
                    auto const& opened = *m_data->canvas(open.widget);
                    screen.stack.push_back({.widget = screen.stack.back().widget,
                                            .extra  = opened.start ? std::optional(opened.start()) : std::nullopt,
                                            .canvas = open.widget});
                }
            }
        }
        m_open_events.clear();

        /* A widget timed to close does, as if closed by a handler: a save
         * dialog going on to the main menu */
        for(auto const& entity : e.select<UIScreen>())
        {
            auto& screen = e.ref<Proxy>(entity.id()).get<UIScreen>();
            if(screen.stack.empty())
                continue;
            /* A placeholder holding the keyboard waits for it */
            auto const* top = find_item(screen.stack.back().widget);
            if(!top || screen.stack.back().keyboard || top->ui_element->millis_to_auto_close <= 0 ||
               std::chrono::steady_clock::now() - screen.stack.back().opened <
                   std::chrono::milliseconds(top->ui_element->millis_to_auto_close))
                continue;
            m_screen_id = entity.id();
            m_seat      = screen.seat == UIScreen::any_seat ? 0 : screen.seat;
            screen.stack.pop_back();
            run_handlers(screen, *top, eh_t::type_t::deleted);
        }

        if(render_ui)
        {
            for(auto const& entity : e.select<UIScreen>())
            {
                auto  ref    = e.ref<Proxy>(entity.id());
                auto& screen = ref.get<UIScreen>();

                if(screen.stack.empty())
                    continue;

                if(auto const* canvas = m_data->canvas(screen.stack.back().canvas))
                {
                    draw_canvas(
                        widget_data_t{
                            .vertex_data   = vertex_data,
                            .instance_data = instance_vertex_data,
                            .box           = screen.box,
                        },
                        *canvas,
                        screen.stack.back().extra.value_or(0));
                    continue;
                }

                /* The name screens close themselves at once; the keyboard
                 * brings its own full-screen background and header */
                if(auto const& keyboard = screen.stack.back().keyboard)
                {
                    draw_keyboard(
                        widget_data_t{
                            .vertex_data   = vertex_data,
                            .instance_data = instance_vertex_data,
                            .box           = screen.box,
                        },
                        *keyboard);
                    continue;
                }

                /* The focused item is the child of the deepest widget that
                 * tabs through its children; a row's label below it and the
                 * containers above it keep their normal background */
                auto           path = resolve_focus(screen.stack.back());
                UIElementItem* leaf = path.size() > 1 ? path.back() : nullptr;
                for(size_t depth = path.size() - 1; depth-- > 0;)
                    if(tabs_through_children(*path[depth]))
                    {
                        leaf = path[depth + 1];
                        break;
                    }
                if(leaf && !screen.stack.back().extra)
                    leaf->focused = true;
                process_render(
                    screen.stack.back().widget,
                    widget_data_t{
                        .vertex_data   = vertex_data,
                        .instance_data = instance_vertex_data,
                        .box           = screen.box,
                    },
                    screen.stack.back().focus,
                    &screen);
                if(leaf)
                    leaf->focused = false;
                auto const& frame = screen.stack.back();
                auto const* page  = m_data && !frame.page.empty() ? m_data->page(frame.page) : nullptr;
                auto const* top   = find_item(frame.widget);
                if(page && page->focus)
                    page->focus(frame.extra.value_or(0));
                /* A page's overlay is its own, not its screen's */
                auto const* overlay = !m_data ? nullptr
                                      : page  ? m_data->overlay(frame.page)
                                      : top   ? m_data->overlay(top->tag_name)
                                              : nullptr;
                if(overlay)
                    draw_elements(
                        widget_data_t{
                            .vertex_data   = vertex_data,
                            .instance_data = instance_vertex_data,
                            .box           = screen.box,
                        },
                        (*overlay)(),
                        0xffff);
            }
            m_click_pending = false;
        }

        u32 ui_vert_count = static_cast<u32>(vertex_data.size()) - hud_vert_count;

        /* Overlay text, in window pixels like the cursor */
        auto&     screen_text = e.subsystem<ScreenText>();
        u32 const text_start  = static_cast<u32>(vertex_data.size());
        auto const font_it = m_default_font.valid() && !screen_text.lines.empty()
                                 ? font_cache.find(m_default_font)
                                 : font_cache.end();
        if(font_it != font_cache.end())
        {
            FontItem const& font = font_it->second;
            widget_data_t   data{
                  .vertex_data   = vertex_data,
                  .instance_data = instance_vertex_data,
                  .box           = {},
            };
            for(auto const& line : screen_text.lines)
            {
                auto const          expanded = expand_tokens(line.text);
                std::u16string_view text     = expanded;
                /* Whole glyphs that fit */
                if(line.max_width > 0.f)
                    while(!text.empty() && text_width(font, text) > line.max_width)
                        text.remove_suffix(1);
                push_text(
                    data,
                    font,
                    text,
                    line.baseline.x - text_width(font, text) * line.align,
                    line.baseline.y,
                    line.color);
            }
        }
        screen_text.lines.clear();
        u32 const text_count =
            static_cast<u32>(vertex_data.size()) - text_start;
        u32 const cursor_start = static_cast<u32>(vertex_data.size());

        bool cursor_visible = m_mouse_active && m_cursor_bitmap.valid();
        if(cursor_visible)
        {
            atlas_intermediate_t tmp{};
            auto const*          bitm =
                bitm_cache.assign_atlas_data(tmp, m_cursor_bitmap);
            auto const*             img = bitm->image.mip;
            Vecf2                   csz{(f32)img->isize.x, (f32)img->isize.y};
            Vecf2                   cmin  = m_mouse_raw;
            Vecf2                   cmax  = m_mouse_raw + csz;
            std::array<vertex_t, 6> verts = {{
                {.position = {cmin.x, cmin.y}, .tex_coord = {0, 0}},
                {.position = {cmax.x, cmin.y}, .tex_coord = {1, 0}},
                {.position = {cmax.x, cmax.y}, .tex_coord = {1, 1}},
                {.position = {cmin.x, cmin.y}, .tex_coord = {0, 0}},
                {.position = {cmax.x, cmax.y}, .tex_coord = {1, 1}},
                {.position = {cmin.x, cmax.y}, .tex_coord = {0, 1}},
            }};
            vertex_data.insert(vertex_data.end(), verts.begin(), verts.end());
            instance_vertex_t inst{};
            inst.color            = {1, 1, 1, 1};
            inst.tex_scale_offset = Vecf4(
                tmp.atlas_scale.x,
                tmp.atlas_scale.y,
                tmp.atlas_offset.x,
                tmp.atlas_offset.y);
            inst.texture_source.x = tmp.layer;
            instance_vertex_data.push_back(inst);
        }

        if(vertex_data.empty())
            return;

        auto cursor_scale =
            glm::scale(
                Matf3(1), Vecf2{2.f / screen_size.x, -2.f / screen_size.y}) *
            glm::translate(
                Matf3(1), Vecf2{-screen_size.x / 2.f, -screen_size.y / 2.f});

        if(m_legacy)
        {
            std::vector<std::tuple<Matf3, u32, u32, gfx::blend_state>> ranges;
            u32                                            hud_offset = 0;
            for(auto const& [matrix, count, blend] : hud_batches)
            {
                ranges.emplace_back(matrix, hud_offset, count, blend);
                hud_offset += count;
            }
            ranges.emplace_back(
                screen_scale, hud_vert_count, ui_vert_count, gfx::blend_state{});
            ranges.emplace_back(cursor_scale, text_start, text_count, gfx::blend_state{});
            if(cursor_visible)
                ranges.emplace_back(cursor_scale, cursor_start, 6, gfx::blend_state{});
            draw_legacy(vertex_data, instance_vertex_data, ranges);
            return;
        }

        if(instance_vertex_data.size() < m_instance_slots)
            instance_vertex_data.resize(m_instance_slots);

        vertices->commit(Bytes::ofContainer(vertex_data).view);
        instance_vertices->commit(
            Bytes::ofContainer(instance_vertex_data).view);

        auto etc2_sampler = [&](typing::pixels::pix_flags flags) {
            if(!api.feature_info().texture.tex.gl.etc2)
                flags = typing::pixels::pix_flags::None;
            return flags == typing::pixels::pix_flags::None
                       ? bitm_cache
                             .template get_bucket<gfx::compat::texture_2da_t>(
                                 CompFmt(pix_fmt::BCn, comp_flags::BC1))
                             .sampler
                       : bitm_cache
                             .template get_bucket<gfx::compat::texture_2da_t>(
                                 CompFmt(pix_fmt::ETC2, flags))
                             .sampler;
        };

        auto do_submit = [&](Matf3 const& matrix, u32 offset, u32 count, gfx::blend_state blend = {}) {
            api.submit(
                gfx::draw_command{
                    .program  = ui_painter,
                    .vertices = array,
                    .call =
                        {
                            .instanced = false,
                            .mode      = gfx::drawing::primitive::triangle,
                        },
                    .data =
                        {
                            {.arrays = {.count = count, .offset = offset}},
                        },
                },
                gfx::make_uniform_list(
                    typing::graphics::ShaderStage::Vertex,
                    gfx::uniform_pair{
                        {"screen_scale"sv, 0}, semantic::SpanOne(matrix)}),
                gfx::make_sampler_list(
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_bc1"sv, 0},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                CompFmt(pix_fmt::BCn, comp_flags::BC1))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_bc2"sv, 1},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                CompFmt(pix_fmt::BCn, comp_flags::BC2))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_bc3"sv, 2},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                CompFmt(pix_fmt::BCn, comp_flags::BC3))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_rgba4"sv, 3},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                PixDesc(pix_fmt::RGBA4))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_rgba8"sv, 4},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                PixDesc(pix_fmt::RGBA8))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_font"sv, 5},
                        font_cache.font_sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_rg8"sv, 6},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                PixDesc(pix_fmt::RG8))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_etc2_rgb"sv, 7},
                        etc2_sampler(typing::pixels::pix_flags::RGB)},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_etc2_rgba"sv, 8},
                        etc2_sampler(typing::pixels::pix_flags::RGBA)},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_r8"sv, 9},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                PixDesc(pix_fmt::R8))
                            .sampler},
                    gleam::sampler_definition_t{
                        typing::graphics::ShaderStage::Fragment,
                        {"source_rgb565"sv, 10},
                        bitm_cache
                            .template get_bucket<gfx::compat::texture_2da_t>(
                                PixDesc(pix_fmt::RGB565))
                            .sampler}),
                gfx::make_buffer_list(
                    gfx::buffer_definition_t{
                        .stage  = typing::graphics::ShaderStage::Fragment,
                        .key    = {"InstanceData"sv, 0},
                        .buffer = instance_vertices->slice(0),
                        .stride = 0,
                    }),
                blend);
        };

        u32 hud_offset = 0;
        for(auto const& [matrix, count, blend] : hud_batches)
        {
            do_submit(matrix, hud_offset, count, blend);
            hud_offset += count;
        }
        if(ui_vert_count > 0)
            do_submit(screen_scale, hud_vert_count, ui_vert_count);
        if(text_count > 0)
            do_submit(cursor_scale, text_start, text_count);
        if(cursor_visible)
            do_submit(cursor_scale, cursor_start, 6);
    }
};

void alloc_ui_system(compo::EntityContainer& e)
{
    ProfContext _;
    auto&       gfx = e.subsystem_cast<gfx::system>();
    e.register_subsystem_inplace<UIRenderer>(
        std::ref(e.subsystem_cast<gfx::system>()),
        std::ref(e.subsystem_cast<UIElementCache<halo_version>>()),
        std::ref(e.subsystem_cast<BitmapCache<halo_version>>()),
        std::ref(e.subsystem_cast<FontCache<halo_version>>()));
    e.register_component_inplace<UIScreen>();
    e.register_subsystem_inplace<ScreenText>();
    e.register_subsystem_inplace<UIEventBus>();
    e.register_subsystem_inplace<UIDataSource>();
}

void load_ui_items(
    compo::EntityContainer& e, MapChangedEvent<halo_version>& data)
{
    auto& fonts       = e.subsystem_cast<FontCache<halo_version>>();
    auto& ui_elements = e.subsystem_cast<UIElementCache<halo_version>>();

    fonts.load_from(data.container);
    ui_elements.load_from(data.container);

    blam::tag_index_view<halo_version> tag_view(data.container);

    // Preload large_ui font for text_box widgets
    generation_idx_t large_ui_font;
    for(blam::tag_t const& tag : tag_view)
    {
        if(!tag.matches(blam::tag_class_t::font))
            continue;
        auto name = tag.to_name().to_string(data.container.magic);
        if(name.find("large_ui") != std::string_view::npos)
        {
            large_ui_font = fonts.predict(tag.as_ref());
            break;
        }
    }

    // Parse pause_game_options strings
    std::vector<std::u16string> pause_strings;
    for(blam::tag_t const& tag : tag_view)
    {
        if(!tag.matches(blam::tag_class_t::unicode_string))
            continue;
        auto name = tag.to_name().to_string(data.container.magic);
        if(name.find("pause_game_options") == std::string_view::npos)
            continue;

        std::vector<std::u16string> strings;
        for(auto& text : ui_elements.strings_of(tag))
            if(!text.empty())
                strings.push_back(std::move(text));
        if(strings.empty())
            continue;

        bool is_mp = name.find("multiplayer") != std::string_view::npos;
        if(is_mp || pause_strings.empty())
            pause_strings = std::move(strings);
        if(is_mp)
            break;
    }

    // Build widget tree
    std::vector<generation_idx_t> root_widgets;
    for(blam::tag_t const& tag : tag_view)
    {
        if(tag.matches(blam::tag_class_t::Soul))
            root_widgets = ui_elements.explore(tag.as_ref());
    }

    cDebug(
        "UI load: {} pause strings, font valid={}, {} root widgets",
        pause_strings.size(),
        large_ui_font.valid(),
        root_widgets.size());

    // Collect text_boxes with accumulated screen Y, sort, then assign strings
    // in visual top-to-bottom order so the string list index matches screen
    // position.
    if(!pause_strings.empty() && large_ui_font.valid())
    {
        struct Entry
        {
            generation_idx_t id;
            i32              screen_y;
        };

        std::vector<Entry> entries;

        std::function<void(generation_idx_t, i32)> collect =
            [&](generation_idx_t id, i32 parent_y) {
                auto it = ui_elements.find(id);
                if(it == ui_elements.end())
                    return;
                UIElementItem const& item = it->second;
                using wt                  = blam::ui_element::widget_type_t;

                /* bounds stored [y1, x1, y2, x2]; .x = y1 */
                i32 this_y = parent_y + item.ui_element->bounds.x;

                if(item.ui_element->widget_type == wt::text_box &&
                   it->second.text_strings.empty())
                    entries.push_back({id, this_y});

                auto child_meta =
                    item.ui_element->child_widgets.data(data.container.magic);
                if(!child_meta.has_value())
                    return;
                for(size_t i = 0; i < item.children.size(); i++)
                {
                    i32 child_y =
                        this_y + child_meta.value()[i].vertical_offset;
                    collect(item.children[i], child_y);
                }
            };

        if(!root_widgets.empty())
            collect(root_widgets[0], 0);

        std::stable_sort(
            entries.begin(), entries.end(), [](Entry const& a, Entry const& b) {
                return a.screen_y < b.screen_y;
            });

        /* Map pause menu button names to their string index in the
         * pause_strings list.  The game engine assigns strings by game logic,
         * not tag data; button names are the only stable identifier available
         * to us. */
        static constexpr std::array<std::pair<std::string_view, i32>, 4>
            kButtonStringMap{{
                {"resume_game_button", 0},
                {"quit_netgame_button", 1},
                {"change_settings_button", 2},
                {"game_options_button",
                 3}, /* repurposed as team select in MP */
            }};

        for(auto& [id, y] : entries)
        {
            auto it = ui_elements.find(id);
            if(it == ui_elements.end())
                continue;
            UIElementItem& item  = it->second;
            auto           wname = item.ui_element->name.str();
            i32            sidx  = -1;
            for(auto const& [bname, bidx] : kButtonStringMap)
                if(bname == wname)
                {
                    sidx = bidx;
                    break;
                }
            if(sidx < 0 || static_cast<size_t>(sidx) >= pause_strings.size())
                continue;
            item.text_strings.push_back(
                pause_strings[static_cast<size_t>(sidx)]);
            item.font_id = large_ui_font;
        }
        cDebug("  {} text_boxes found", entries.size());
    }

    u32 player_count = 0;
    for(auto ent : e.select<PlayerCamera>())
    {
        auto* cam = e.get<PlayerCamera>(ent.id());
        if(cam && cam->is_active())
            ++player_count;
    }
    if(player_count == 0)
        player_count = 1;

    struct PauseVariant
    {
        u32              players;
        generation_idx_t id;
    };

    std::vector<PauseVariant> pause_variants;
    for(auto const& id : root_widgets)
    {
        auto it = ui_elements.find(id);
        if(it == ui_elements.end())
            continue;
        auto wname = it->second.ui_element->name.str();
        if(wname.size() >= 12 && wname.substr(1) == "p_pause_game" &&
           std::isdigit(static_cast<unsigned char>(wname[0])))
            pause_variants.push_back({u32(wname[0] - '0'), id});
    }
    std::sort(
        pause_variants.begin(),
        pause_variants.end(),
        [](PauseVariant const& a, PauseVariant const& b) {
            return a.players < b.players;
        });

    generation_idx_t selected_id{};
    for(auto const& v : pause_variants)
    {
        selected_id = v.id;
        if(v.players >= player_count)
            break;
    }
    if(!selected_id.valid() && !root_widgets.empty())
        selected_id = root_widgets[0];

    compo::EntityRecipe rec;
    rec.tags       = ObjectGC;
    rec.components = {compo::type_hash_v<UIScreen>()};
    /* The UI map is the main menu, so it starts open; a game starts with
     * any menu closed, also one a server sent us to */
    bool const menu = data.container.map->map_type == blam::maptype_t::ui;
    e.subsystem_cast<RenderingParameters>().render_ui = menu && selected_id.valid();
    if(selected_id.valid())
    {
        auto  ref    = e.create_entity(rec);
        auto& screen = ref.get<UIScreen>();
        screen.home  = selected_id;
        for(auto const& v : pause_variants)
            screen.variants.emplace_back(v.players, v.id);
        if(menu)
            screen.stack.push_back({.widget = selected_id});
    }

    auto& bitmaps = e.subsystem_cast<BitmapCache<halo_version>>();

    /* A map ships one vcky, which the engine uses for all text entry */
    VirtualKeyboardData keyboard;
    for(blam::tag_t const& tag : tag_view)
    {
        if(!tag.matches(blam::tag_class_t::vcky))
            continue;
        auto vk_opt =
            tag.template data<blam::virtual_keyboard>(data.container.magic);
        if(!vk_opt.has_value())
            break;
        auto const* vk    = vk_opt.value();
        auto        first = [&bitmaps](auto const& ref) {
            generation_idx_t out;
            if(ref.valid())
                if(auto all = bitmaps.resolve_all(ref); !all.empty())
                    out = all.front();
            return out;
        };

        if(vk->display_font.valid())
            keyboard.font_id = fonts.predict(vk->display_font);
        keyboard.background = first(vk->background);
        if(auto labels = tag_view.template data<blam::ui::unicode_string_list>(
               vk->special_key_labels_string_list);
           labels.has_value())
            if(auto subs = labels.value()->data.data(data.container.magic);
               subs.has_value())
                for(auto const& ref : subs.value())
                {
                    auto s = ref.str(data.container.magic);
                    if(s.has_error())
                        keyboard.labels.emplace_back();
                    else
                        keyboard.labels.emplace_back(s.value());
                }
        if(auto keys = vk->virtual_keys.data(data.container.magic);
           keys.has_value())
            for(auto const& key : keys.value())
            {
                if(key.key >= keyboard.keys.size())
                    keyboard.keys.resize(key.key + 1u);
                keyboard.keys[key.key] = {
                    .key      = &key,
                    .selected = first(key.selected_bg),
                    .active   = first(key.active_bg),
                    .sticky   = first(key.sticky_bg),
                };
            }
        break;
    }

    /* Button icons from the HUD globals, for "%a-button" in menu text */
    std::vector<UIRenderer::button_icon_t> button_icons;
    generation_idx_t                       hud_font;
    for(blam::tag_t const& tag : tag_view)
    {
        if(!tag.matches(blam::tag_class_t::hudg))
            continue;
        auto hg_opt = tag.template data<blam::hud_globals>(data.container.magic);
        if(!hg_opt.has_value())
            break;
        auto const* hg    = hg_opt.value();
        auto const  magic = data.container.magic;
        using flags_t     = blam::hud_globals::button_icon_t::flags_t;

        hud_font = fonts.predict(
            data.container.map->map_type == blam::maptype_t::multiplayer ? hg->multi_player_font
                                                                          : hg->single_player_font);
std::vector<std::u16string> texts;
        if(auto list = tag_view.template data<blam::ui::unicode_string_list>(
               hg->alternate_icon_text);
           list.has_value())
            if(auto subs = list.value()->data.data(magic); subs.has_value())
                for(auto const& ref : subs.value())
                {
                    auto s = ref.str(magic);
                    texts.emplace_back(
                        s.has_error() ? std::u16string{}
                                      : std::u16string(s.value()));
                }

        /* Menus use the small sheet, which shares the HUD sheet's sequence
         * order; the sprite sheet's header holds the sequences */
        blam::tagref_t icon_sheet = hg->icon_bitmap;
        for(blam::tag_t const& bitm_tag : tag_view)
            if(bitm_tag.matches(blam::tag_class_t::bitm) &&
               bitm_tag.to_name().to_string(data.container.magic) ==
                   "ui\\hud\\bitmaps\\hud_msg_icons_sm")
            {
                icon_sheet = bitm_tag.as_ref();
                break;
            }
        blam::bitm::header_t const* sheet = nullptr;
        if(icon_sheet.valid())
            if(auto first = bitmaps.resolve(icon_sheet, 0); first.valid())
                sheet = bitmaps.find(first)->second.header;

        auto const entries = hg->button_icons.data(magic);
        if(!entries.has_value())
            break;
        for(auto const& entry : entries.value())
        {
            auto const flags = static_cast<u8>(entry.flags);
            auto has = [flags](flags_t f) { return (flags & static_cast<u8>(f)) != 0; };
            UIRenderer::button_icon_t icon;
            if(has(flags_t::use_text_from_string_list))
            {
                if(entry.text_index >= 0 &&
                   static_cast<size_t>(entry.text_index) < texts.size())
                    icon.text = texts[static_cast<size_t>(entry.text_index)];
                button_icons.push_back(std::move(icon));
                continue;
            }
            if(sheet)
                if(auto const sequences = sheet->sequences.data(magic);
                   sequences.has_value() && entry.sequence_index >= 0 &&
                   static_cast<size_t>(entry.sequence_index) <
                       sequences.value().size())
                {
                    auto const& sequence = sequences.value()[static_cast<size_t>(
                        entry.sequence_index)];
                    auto const sprites = sequence.sprites.data(magic);
                    auto const images  = sheet->images.data(magic);
                    if(sprites.has_value() && !sprites.value().empty() &&
                       images.has_value())
                    {
                        auto const& sprite = sprites.value()[0];
                        auto const& image  = images.value()[sprite.bitmap_index];
                        icon.image =
                            bitmaps.resolve(icon_sheet, sprite.bitmap_index);
                        icon.uv = Vecf4(
                            sprite.left, sprite.top, sprite.right, sprite.bottom);
                        icon.size = Vecf2(
                            (sprite.right - sprite.left) * image.isize.x,
                            (sprite.bottom - sprite.top) * image.isize.y);
                    }
                }
            /* hudg's width and placement offsets are tuned for the HUD's
             * larger sheet; menu text spaces the small icon like a glyph */
            icon.advance = icon.size.x;
            if(has(flags_t::override_default_color))
                icon.color = Vecf4(
                    entry.color.r / 255.f,
                    entry.color.g / 255.f,
                    entry.color.b / 255.f,
                    1.f);
            button_icons.push_back(std::move(icon));
        }
        break;
    }

    fonts.allocate_font_texture();
    if constexpr(std::is_same_v<halo_version, blam::xbox_version_t>)
        for(blam::tag_t const& tag : tag_view)
        {
            if(!tag.matches(blam::tag_class_t::bitm))
                continue;
            if(tag.to_name().to_string(data.container.magic) != "characters\\jackal\\bitmaps\\shield noise")
                continue;
            try
            {
                e.subsystem_cast<UIRenderer>().m_plasma_noise = bitmaps.predict(tag.as_ref(), 0);
            } catch(...)
            {
            }
            break;
        }
    for(blam::tag_t const& tag : tag_view)
    {
        if(!tag.matches(blam::tag_class_t::bitm))
            continue;
        auto const name   = tag.to_name().to_string(data.container.magic);
        bool const cursor = name == "ui\\shell\\bitmaps\\cursor";
        if(!cursor && name != "ui\\shell\\bitmaps\\locked_gametype")
            continue;
        try
        {
            auto& ui    = e.subsystem_cast<UIRenderer>();
            auto  image = bitmaps.predict(tag.as_ref(), 0);
            if(cursor)
                ui.m_cursor_bitmap = image;
            else
                ui.m_padlock = {.image = image, .uv = {0, 0, 1, 1}, .size = {16, 16}, .advance = 20.f};
        } catch(...)
        {
        }
    }
    try
    {
        e.subsystem_cast<UIRenderer>().m_named_images.clear();
        e.subsystem_cast<UIRenderer>().m_default_font = large_ui_font;
        e.subsystem_cast<UIRenderer>().m_keyboard     = std::move(keyboard);
        e.subsystem_cast<UIRenderer>().m_button_icons = std::move(button_icons);
        e.subsystem_cast<UIRenderer>().m_hud_font     = hud_font;
    } catch(...)
    {
    }
}
