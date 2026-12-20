#pragma once

#include <blam/volta/blam_ui.h>
#include <coffee/components/types.h>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* What a provider's function did with a handler's run_function */
enum class ui_result_t
{
    ok,
    failed,  /*!< takes the tag's try_to_branch_on_failure path */
    pending, /*!< finish later with UIFunctionDone{token} on the UIEventBus */
    password, /*!< ask for one on the keyboard, then call again with it as the text */
};

/*! Gets the password typed for a join made outside the menus; no tag has it */
constexpr auto join_password_function = static_cast<blam::ui_element::function_t>(0xFFFF);

struct UIFunctionCall
{
    using event_t = blam::ui_element::event_handler_t::type_t;

    blam::ui_element::function_t function{};
    event_t                      event{};
    libc_types::u32              seat{};
    blam::ui_element const*      widget{nullptr}; /*!< whose handler ran */
    /* Focused item of the nearest list, e.g. the selected map or difficulty */
    std::optional<libc_types::u16> selected;
    /* Keyboard input, for the name-change functions */
    std::u16string_view text;
    libc_types::u64     token{};
};

/* Where the UI gets game data from. Providers (profiles, settings, maps)
 * register against the hooks the tags already have: run_function ids, and
 * widget tag names (the path's last part) for spinners and engine text. */
struct UIDataSource : compo::SubsystemBase
{
    using type = UIDataSource;

    using function_t = std::function<ui_result_t(UIFunctionCall const&)>;
    using getter_t   = std::function<libc_types::u16()>;
    using setter_t   = std::function<void(libc_types::u16)>;
    /* Gets the tag's text, returns what to show */
    using text_t = std::function<std::u16string(std::u16string_view)>;
    /* The same, told the seat whose screen shows it (a split screen quadrant's) */
    using seat_text_t = std::function<std::u16string(std::u16string_view, libc_types::u32 seat)>;
    /* Which of a text box's own strings shows, for one whose game data input picks it */
    using index_t = std::function<std::optional<libc_types::i32>()>;
    /* Told the seat whose split screen panel a widget left by going back */
    using back_t = std::function<void(libc_types::u32 seat)>;

    static constexpr libc_types::u32 any_seat = ~0u;

    struct value_t
    {
        getter_t get;
        setter_t set;
    };

    /* A list whose items the engine generates. Each visible item is a
     * template of name, picture and description widgets; the template's
     * text boxes are told apart only by their tag names. */
    struct list_t
    {
        std::function<libc_types::u16()> count;
        getter_t                         get; /*!< selected item */
        setter_t                         set;
        std::function<std::u16string(std::string_view widget, libc_types::u16 item)>
                                                          text;
        std::function<libc_types::u16(libc_types::u16 item)> image;
        /* Widgets that keep the tag's own text, e.g. labels in the template */
        std::function<bool(std::string_view widget, libc_types::u16 item)> keeps;
        /* A widget's picture told by its name: an image of its bitmap,
         * no_picture or padlock; nullopt for the tag's own look */
        std::function<std::optional<libc_types::i32>(std::string_view widget, libc_types::u16 item)> picture;
        /* Which of the rows a widget repeats are there; all by default */
        std::function<bool(std::string_view widget, libc_types::u16 item)> has;
    };
    static constexpr libc_types::i32 no_picture = -1;
    static constexpr libc_types::i32 padlock    = -2; /*!< What locked game types have */
    static constexpr char16_t padlock_char = 0xE0FF;  /*!< The same, within a line of text */
    using data_function_t = blam::ui_element::data_function_t;

    /* A row the map has no widgets for, drawn below a column list's own
     * rows in the look of its last one: a label and a spinner's values */
    struct extra_row_t
    {
        std::u16string              label;
        std::vector<std::u16string> values;
        getter_t                    get;
        setter_t                    set;
        std::string                 page{}; /*!< Accepting it opens this page */
        std::function<void()>       press{}; /*!< Accepting it does this instead */
    };

    /* Rows of their own on a screen the map has: its list's own rows give
     * way to them and its header reads `title` */
    struct page_t
    {
        std::u16string           title;
        std::string              screen; /*!< The screen widget's tag path */
        std::string              list;   /*!< Its column list's tag name */
        std::vector<extra_row_t> rows;
        std::function<void(libc_types::u16)> focus{}; /*!< Told the focused row while shown */
        std::function<bool(std::string_view)> hidden{}; /*!< Widgets of the screen it hides, by tag name */
    };

    /* A screen the map lacks, put together from its bitmaps and text in the
     * UI's 640x480; its buttons take the focus in their order */
    struct canvas_t
    {
        struct element_t
        {
            std::array<libc_types::f32, 4> box; /*!< x, y, width, height */
            std::string                    bitmap{};
            libc_types::u16                image{0}; /*!< The next one while focused */
            /* The image's used part, stretched to the box; else as much as fits */
            std::array<libc_types::f32, 2> content{};
            std::u16string                 text{};
            bool                           bright{false}; /*!< White text, else the menu's blue */
            bool                           marquee{false}; /*!< One line, scrolling when too wide */
            bool                           centred{false};
            bool                           button{false};
            /* A solid colour under the rest, drawn when its alpha is above 0 */
            std::array<libc_types::f32, 4> fill{};
        };
        std::function<std::vector<element_t>()>    elements;
        std::function<void(libc_types::u16 button)> press;
        std::function<void()>                      leave; /*!< Back was pressed */
        std::function<void(libc_types::u16 button)> focus; /*!< The focus moved, for lists that scroll */
        std::function<libc_types::u16()>            start{}; /*!< The button focused on opening */
    };

    /* Elements drawn over a screen of the map's, by its tag name */
    using overlay_t = std::function<std::vector<canvas_t::element_t>()>;
    void bind_overlay(std::string_view screen, overlay_t&& overlay)
    {
        m_overlays[std::string(screen)] = std::move(overlay);
    }

    overlay_t const* overlay(std::string_view screen) const
    {
        auto it = m_overlays.find(std::string(screen));
        return it != m_overlays.end() ? &it->second : nullptr;
    }

    /* A text box shown as one line that scrolls when it is too wide */
    void bind_marquee(std::string_view widget)
    {
        m_marquees.insert(std::string(widget));
    }

    bool marquee(std::string_view widget) const
    {
        return m_marquees.contains(std::string(widget));
    }

    /* Opened by its name, as a widget by its path */
    void bind_canvas(std::string name, canvas_t&& canvas)
    {
        m_canvases[std::move(name)] = std::move(canvas);
    }

    canvas_t const* canvas(std::string const& name) const
    {
        auto it = m_canvases.find(name);
        return it != m_canvases.end() ? &it->second : nullptr;
    }

    void bind_page(std::string name, page_t&& page)
    {
        m_pages[std::move(name)] = std::move(page);
    }

    page_t const* page(std::string_view name) const
    {
        auto it = m_pages.find(std::string(name));
        return it != m_pages.end() ? &it->second : nullptr;
    }

    void on_function(blam::ui_element::function_t function, function_t&& handler)
    {
        m_functions[function] = std::move(handler);
    }

    void bind_value(std::string_view widget, getter_t&& get, setter_t&& set)
    {
        m_values[std::string(widget)] = {std::move(get), std::move(set)};
    }

    /* Values a spinner offers past its own string list */
    void bind_extra_items(std::string_view widget, std::vector<std::u16string> items)
    {
        m_extra_items[std::string(widget)] = std::move(items);
    }

    std::vector<std::u16string> const* extra_items(std::string_view widget) const
    {
        auto it = m_extra_items.find(std::string(widget));
        return it != m_extra_items.end() ? &it->second : nullptr;
    }

    void bind_text(std::string_view widget, text_t&& text)
    {
        m_texts[std::string(widget)] = std::move(text);
    }

    void bind_seat_text(std::string_view widget, seat_text_t&& text)
    {
        m_seat_texts[std::string(widget)] = std::move(text);
    }

    /* Keyed by the text box's game data input */
    void bind_index(data_function_t input, index_t&& pick)
    {
        m_indices[input] = std::move(pick);
    }

    /* What an indexed text box shows instead of its string; none if empty */
    using index_text_t = std::function<std::u16string(libc_types::i32)>;
    void bind_index_text(data_function_t input, index_text_t&& text)
    {
        m_index_texts[input] = std::move(text);
    }

    index_text_t const* index_text(data_function_t input) const
    {
        auto it = m_index_texts.find(input);
        return it != m_index_texts.end() ? &it->second : nullptr;
    }

    /* The image a widget, by tag name, shows of its background */
    void bind_image(std::string_view widget, index_t&& pick)
    {
        m_images[std::string(widget)] = std::move(pick);
    }

    index_t const* image(std::string_view widget) const
    {
        auto it = m_images.find(std::string(widget));
        return it != m_images.end() ? &it->second : nullptr;
    }

    /* A button the map's handlers leave alone on a screen, by the screen's
     * tag name and UINavigation::action_t; true when it was taken */
    using button_t = std::function<bool(libc_types::u32 seat)>;
    void bind_button(std::string_view screen, libc_types::u32 action, button_t&& pressed)
    {
        m_buttons[std::string(screen) + '#' + std::to_string(action)] = std::move(pressed);
    }

    bool pressed(std::string_view screen, libc_types::u32 action, libc_types::u32 seat) const
    {
        auto it = m_buttons.find(std::string(screen) + '#' + std::to_string(action));
        return it != m_buttons.end() && it->second(seat);
    }

    /* Asked of every press on a screen or canvas before it is, by name; true
     * keeps it from them */
    using grab_t = std::function<bool(libc_types::u32 action)>;
    void bind_grab(std::string_view screen, grab_t&& grab)
    {
        m_grabs[std::string(screen)] = std::move(grab);
    }

    bool grabbed(std::string_view screen, libc_types::u32 action) const
    {
        auto it = m_grabs.find(std::string(screen));
        return it != m_grabs.end() && it->second(action);
    }

    /* Called when back takes a split screen panel off a widget, by tag name */
    void bind_back(std::string_view widget, back_t&& left)
    {
        m_backs[std::string(widget)] = std::move(left);
    }

    void went_back(std::string_view widget, libc_types::u32 seat) const
    {
        if(auto it = m_backs.find(std::string(widget)); it != m_backs.end())
            it->second(seat);
    }

    /* The seat whose split screen panel is drawn or given input now, for
     * providers keeping a value per seat; any_seat elsewhere */
    libc_types::u32 seat() const
    {
        return m_panel_seat;
    }

    void set_seat(libc_types::u32 seat)
    {
        m_panel_seat = seat;
    }

    /* Whether a widget, by tag name, is drawn and takes focus; the engine
     * hides some sub-screens until its functions open them */
    void bind_shown(std::string_view widget, std::function<bool()>&& shown)
    {
        m_shown[std::string(widget)] = std::move(shown);
    }

    /* Which child a widget, by tag name, first focuses, e.g. a saved pick */
    void bind_focus_start(std::string_view widget, getter_t&& start)
    {
        m_focus_starts[std::string(widget)] = std::move(start);
    }

    getter_t const* focus_start(std::string_view widget) const
    {
        auto it = m_focus_starts.find(std::string(widget));
        return it != m_focus_starts.end() ? &it->second : nullptr;
    }

    bool shown(std::string_view widget) const
    {
        auto it = m_shown.find(std::string(widget));
        return it == m_shown.end() || it->second();
    }

    /* Keyed by the column list's tag name; `in_place` rows stand where the
     * list's own were, which are hidden */
    void bind_extra_rows(std::string_view widget, std::vector<extra_row_t>&& rows, bool in_place = false)
    {
        m_extra_rows[std::string(widget)] = std::move(rows);
        if(in_place)
            m_in_place.insert(std::string(widget));
    }

    bool rows_in_place(std::string_view widget) const
    {
        return m_in_place.contains(std::string(widget));
    }

    std::vector<extra_row_t> const* extra_rows(std::string_view widget) const
    {
        auto it = m_extra_rows.find(std::string(widget));
        return it != m_extra_rows.end() ? &it->second : nullptr;
    }

    /* Keyed by the list widget's game data input */
    void bind_list(data_function_t input, list_t&& list)
    {
        m_lists[input] = std::move(list);
    }

    /* nullopt when no provider handles the function */
    std::optional<ui_result_t> call(UIFunctionCall const& call) const
    {
        auto it = m_functions.find(call.function);
        if(it == m_functions.end())
            return std::nullopt;
        return it->second(call);
    }

    value_t const* value(std::string_view widget) const
    {
        auto it = m_values.find(std::string(widget));
        return it != m_values.end() ? &it->second : nullptr;
    }

    text_t const* text(std::string_view widget) const
    {
        auto it = m_texts.find(std::string(widget));
        return it != m_texts.end() ? &it->second : nullptr;
    }

    seat_text_t const* seat_text(std::string_view widget) const
    {
        auto it = m_seat_texts.find(std::string(widget));
        return it != m_seat_texts.end() ? &it->second : nullptr;
    }

    index_t const* index(data_function_t input) const
    {
        auto it = m_indices.find(input);
        return it != m_indices.end() ? &it->second : nullptr;
    }

    list_t const* list(data_function_t input) const
    {
        auto it = m_lists.find(input);
        return it != m_lists.end() ? &it->second : nullptr;
    }

    libc_types::u64 next_token()
    {
        return ++m_token;
    }

  private:
    std::unordered_map<blam::ui_element::function_t, function_t> m_functions;
    std::unordered_map<std::string, value_t>        m_values;
    std::unordered_map<std::string, std::vector<std::u16string>> m_extra_items;
    std::unordered_map<std::string, text_t>         m_texts;
    std::unordered_map<std::string, seat_text_t>    m_seat_texts;
    std::unordered_map<data_function_t, index_t>    m_indices;
    std::unordered_map<data_function_t, index_text_t> m_index_texts;
    std::unordered_map<std::string, index_t>        m_images;
    std::unordered_map<std::string, back_t>         m_backs;
    std::unordered_map<std::string, button_t>       m_buttons;
    std::unordered_map<std::string, grab_t> m_grabs;
    libc_types::u32                                 m_panel_seat{any_seat};
    std::unordered_map<data_function_t, list_t>     m_lists;
    std::unordered_map<std::string, std::function<bool()>> m_shown;
    std::unordered_map<std::string, getter_t>        m_focus_starts;
    std::unordered_map<std::string, std::vector<extra_row_t>> m_extra_rows;
    std::unordered_map<std::string, page_t>         m_pages;
    std::unordered_map<std::string, canvas_t>       m_canvases;
    std::unordered_map<std::string, overlay_t>      m_overlays;
    std::unordered_set<std::string>                 m_marquees;
    std::unordered_set<std::string>                 m_in_place;
    libc_types::u64                                 m_token{0};
};
