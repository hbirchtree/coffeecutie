#pragma once

#include "caching/data_cache.h"
#include "ui/hangul.h"

#include <blam/volta/blam_ui.h>

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/* Everything the renderer needs from the map's vcky tag */
struct VirtualKeyboardData
{
    struct key_t
    {
        blam::virtual_keyboard::virtual_key_t const* key{nullptr};
        generation_idx_t                             selected; /*!< highlight */
        generation_idx_t                             active;   /*!< pressed */
        generation_idx_t                             sticky;   /*!< mode on */
    };

    generation_idx_t            font_id;
    generation_idx_t            background;
    std::vector<std::u16string> labels; /*!< 0-7 special keys, 8+ prompts */
    std::vector<key_t>          keys;   /*!< indexed by virtual_key_t::key */

    bool valid() const
    {
        return font_id.valid() && !keys.empty();
    }
};

/* The engine draws the keys over the background's empty key panel; the tag
 * has no positions. Centres in UI space, read off the keyboard preview on the
 * profile settings screen. */
struct VirtualKeyboardLayout
{
    struct slot_t
    {
        libc_types::u16 key;
        libc_types::f32 x, y;
    };

    static constexpr libc_types::f32 panel_x  = 106.f;
    static constexpr libc_types::f32 panel_y  = 160.f;
    static constexpr libc_types::f32 column_0 = panel_x + 120.f;
    static constexpr libc_types::f32 row_0    = panel_y + 21.f;
    static constexpr libc_types::f32 pitch    = 31.f;
    /* The Symbols slot, which no shipped keyboard shows */
    static constexpr libc_types::u16 hangul_key = 39;

    /* Text field inside the background */
    static constexpr libc_types::f32 field_x = 118.f;
    static constexpr libc_types::f32 field_y = 112.f;
    static constexpr libc_types::f32 field_h = 36.f;
    /* Content of the 1024x512 background image */
    static constexpr libc_types::f32 background_w = 640.f;
    static constexpr libc_types::f32 background_h = 444.f;

    static std::vector<slot_t> const& slots()
    {
        static std::vector<slot_t> const out = [] {
            std::vector<slot_t> s;
            auto row = [](libc_types::u32 r) { return row_0 + pitch * r; };
            auto col = [](libc_types::u32 c) { return column_0 + pitch * c; };
            constexpr libc_types::f32 special_x = panel_x + 56.f;

            s.push_back({36, special_x, row(0)}); /* Done */
            s.push_back({37, special_x, row(1)}); /* Shift */
            s.push_back({38, special_x, row(2)}); /* Caps Lock */
            for(libc_types::u16 i = 0; i < 10; ++i)
            {
                s.push_back({i, col(i), row(0)});                         /* 1-0 */
                s.push_back({static_cast<libc_types::u16>(10 + i), col(i), row(1)}); /* a-j */
                s.push_back({static_cast<libc_types::u16>(20 + i), col(i), row(2)}); /* k-t */
                if(i < 6)
                    s.push_back(
                        {static_cast<libc_types::u16>(30 + i), col(i), row(3)}); /* u-z */
            }
            s.push_back({40, panel_x + 353.f, row(3)}); /* Backspace */
            s.push_back({43, panel_x + 198.f, row(4)}); /* Space */
            s.push_back({41, panel_x + 321.f, row(4)}); /* <- */
            s.push_back({42, panel_x + 383.f, row(4)}); /* -> */
            /* Under Caps Lock, where the panel is empty: the Hangul toggle,
             * last so the keyboards without it can leave it out */
            s.push_back({hangul_key, special_x, row(3)});
            return s;
        }();
        return out;
    }

    /* The same keys, letters where the 2-set Hangul layout has their jamo:
     * QWERTY rows */
    static std::vector<slot_t> const& hangul_slots()
    {
        static std::vector<slot_t> const out = [] {
            std::vector<slot_t> s = slots();
            constexpr std::string_view rows[] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
            for(auto& slot : s)
            {
                if(slot.key < 10 || slot.key > 35)
                    continue;
                char const letter = static_cast<char>('a' + slot.key - 10);
                for(libc_types::u32 r = 0; r < 3; ++r)
                    if(auto c = rows[r].find(letter); c != std::string_view::npos)
                    {
                        slot.x = column_0 + pitch * static_cast<libc_types::f32>(c);
                        slot.y = row_0 + pitch * static_cast<libc_types::f32>(r + 1);
                    }
            }
            return s;
        }();
        return out;
    }
};

/* One text entry in progress */
struct VirtualKeyboard
{
    using key_t  = blam::virtual_keyboard::virtual_key_t;
    using mode_t = key_t::input_mode_t;

    static constexpr libc_types::u16 first_special = 36;

    blam::ui_element::function_t function{}; /*!< run_function that opened it, gets the text */
    libc_types::u16 prompt{8};   /*!< index into the special key labels */
    std::u16string  text;
    size_t          cursor{0};
    mode_t          mode{};
    size_t          selected{0}; /*!< index into VirtualKeyboardLayout::slots() */
    size_t          max_length{11};
    bool            secret{false}; /*!< A password: asked for as one, and not shown */
    std::u16string  title;         /*!< Over the field, in place of the prompt label */
    bool            hangul_allowed{false}; /*!< the font has Hangul: the toggle shows */
    bool            hangul{false};
    hangul::composer composing;

    size_t slot_count() const
    {
        return VirtualKeyboardLayout::slots().size() - (hangul_allowed ? 0 : 1);
    }

    /* In the same order either way, so the selection stays on its key */
    std::vector<VirtualKeyboardLayout::slot_t> const& slots() const
    {
        return hangul ? VirtualKeyboardLayout::hangul_slots() : VirtualKeyboardLayout::slots();
    }

    libc_types::u16 selected_key() const
    {
        return slots()[selected].key;
    }

    /* The text with the syllable being typed at the cursor */
    std::u16string shown() const
    {
        auto out = text;
        out.insert(cursor, composing.preedit());
        if(secret)
            out.assign(std::min(out.size(), max_shown), u'*');
        return out;
    }

    size_t shown_cursor() const
    {
        size_t const at = cursor + composing.preedit().size();
        return secret ? std::min(at, max_shown) : at;
    }

    static constexpr size_t max_shown = 32; /*!< Of a password's stars, as the field fits */

    /* Text from a real keyboard */
    void type(std::u16string_view typed)
    {
        commit();
        for(char16_t c : typed)
            if(c >= u' ' && text.size() < max_length)
                text.insert(cursor++, 1, c);
    }

    void erase()
    {
        if(!composing.backspace() && cursor > 0)
            text.erase(--cursor, 1);
    }

    /* Nearest key in the direction, preferring the same row or column */
    void move(libc_types::i32 dx, libc_types::i32 dy)
    {
        auto const& slots = this->slots();
        auto const& from  = slots[selected];

        std::optional<size_t> best;
        libc_types::f32       best_cost = 0.f;
        for(size_t i = 0; i < slot_count(); ++i)
        {
            libc_types::f32 const along =
                dx != 0 ? (slots[i].x - from.x) * static_cast<libc_types::f32>(dx)
                        : (slots[i].y - from.y) * static_cast<libc_types::f32>(dy);
            libc_types::f32 const across =
                dx != 0 ? std::abs(slots[i].y - from.y)
                        : std::abs(slots[i].x - from.x);
            if(along < 4.f)
                continue;
            libc_types::f32 const cost = along + across * 3.f;
            if(!best || cost < best_cost)
            {
                best      = i;
                best_cost = cost;
            }
        }
        if(best)
            selected = *best;
    }

    /* Returns true when Done was pressed */
    bool press(VirtualKeyboardData const& data)
    {
        auto const index = selected_key();
        if(index == VirtualKeyboardLayout::hangul_key && hangul_allowed)
        {
            commit();
            hangul = !hangul;
            return false;
        }
        if(index >= data.keys.size() || !data.keys[index].key)
            return false;
        if(auto jamo = jamo_at(data, index))
        {
            auto       next = composing;
            auto const done = next.feed(*jamo);
            if(text.size() + done.size() + next.preedit().size() <= max_length)
            {
                composing = next;
                text.insert(cursor, done);
                cursor += done.size();
            }
            mode.shift = false;
            return false;
        }
        auto token = data.keys[index].key->tokenize(mode);
        if(token && std::get<1>(*token) == key_t::action_t::backspace && composing.backspace())
            return false;
        /* Shift and the like leave the syllable open */
        if(token && (std::get<0>(*token) != 0 || std::get<1>(*token) != key_t::action_t::none))
            commit();
        if(!token)
            return false;

        auto const [character, action, next_mode] = *token;
        using action_t = key_t::action_t;
        switch(action)
        {
        case action_t::done:
            return true;
        case action_t::backspace:
            if(cursor > 0)
                text.erase(--cursor, 1);
            break;
        case action_t::left:
            if(cursor > 0)
                --cursor;
            break;
        case action_t::right:
            if(cursor < text.size())
                ++cursor;
            break;
        case action_t::none:
            if(character != 0)
            {
                if(text.size() < max_length)
                    text.insert(cursor++, 1, character);
                /* Shift applies to one character */
                mode       = next_mode;
                mode.shift = false;
                return false;
            }
            break;
        }
        mode = next_mode;
        return false;
    }

    /* What a key shows in the current mode */
    std::u16string_view label(
        VirtualKeyboardData const& data, libc_types::u16 index) const
    {
        if(index >= first_special && index != VirtualKeyboardLayout::hangul_key)
        {
            auto const label_idx = index - first_special;
            return label_idx < data.labels.size() ? data.labels[label_idx]
                                                  : std::u16string_view{};
        }
        if(index == VirtualKeyboardLayout::hangul_key)
            return u"한/영";
        if(index >= data.keys.size() || !data.keys[index].key)
            return {};
        if(auto jamo = jamo_at(data, index))
        {
            m_label = *jamo;
            return m_label;
        }
        auto token = data.keys[index].key->tokenize(mode);
        if(!token || std::get<0>(*token) == 0)
            return {};
        m_label = std::get<0>(*token);
        return m_label;
    }

    /* Sticky keys show their engaged look while the mode is on */
    bool engaged(libc_types::u16 index) const
    {
        return (index == 37 && mode.shift) || (index == 38 && mode.caps) ||
               (index == VirtualKeyboardLayout::hangul_key && hangul);
    }

  private:
    /* A letter key's jamo while typing Hangul */
    std::optional<char16_t> jamo_at(VirtualKeyboardData const& data, libc_types::u16 index) const
    {
        if(!hangul || index < 10 || index > 35 || !data.keys[index].key)
            return std::nullopt;
        return hangul::jamo_of(data.keys[index].key->lowercase_character, mode.shift);
    }

    void commit()
    {
        auto const done = composing.flush();
        text.insert(cursor, done);
        cursor += done.size();
    }

    mutable std::u16string m_label;
};
