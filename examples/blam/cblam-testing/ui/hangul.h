#pragma once

#include <array>
#include <optional>
#include <string>

/* Two-set (dubeolsik) Hangul typing: jamo by QWERTY letter, composed into
 * syllables as they are typed */
namespace hangul {

/* Compatibility jamo for a letter, shifted or not; nullopt for non-letters */
inline std::optional<char16_t> jamo_of(char16_t letter, bool shift)
{
    static constexpr std::array<char16_t, 26> plain = {
        u'ㅁ', u'ㅠ', u'ㅊ', u'ㅇ', u'ㄷ', u'ㄹ', u'ㅎ', u'ㅗ', u'ㅑ', u'ㅓ', u'ㅏ', u'ㅣ', u'ㅡ',
        u'ㅜ', u'ㅐ', u'ㅔ', u'ㅂ', u'ㄱ', u'ㄴ', u'ㅅ', u'ㅕ', u'ㅍ', u'ㅈ', u'ㅌ', u'ㅛ', u'ㅋ',
    };
    if(letter >= u'A' && letter <= u'Z')
        letter = static_cast<char16_t>(letter - u'A' + u'a');
    if(letter < u'a' || letter > u'z')
        return std::nullopt;
    if(shift)
        switch(letter)
        {
        case u'q':
            return u'ㅃ';
        case u'w':
            return u'ㅉ';
        case u'e':
            return u'ㄸ';
        case u'r':
            return u'ㄲ';
        case u't':
            return u'ㅆ';
        case u'o':
            return u'ㅒ';
        case u'p':
            return u'ㅖ';
        default:
            break;
        }
    return plain[letter - u'a'];
}

namespace detail {

/* Compatibility jamo in syllable order */
constexpr std::u16string_view initials = u"ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ";
constexpr std::u16string_view medials  = u"ㅏㅐㅑㅒㅓㅔㅕㅖㅗㅘㅙㅚㅛㅜㅝㅞㅟㅠㅡㅢㅣ";
/* Index 0 is "no final" */
constexpr std::u16string_view finals = u" ㄱㄲㄳㄴㄵㄶㄷㄹㄺㄻㄼㄽㄾㄿㅀㅁㅂㅄㅅㅆㅇㅈㅊㅋㅌㅍㅎ";

inline int index_in(std::u16string_view set, char16_t c)
{
    auto const at = set.find(c);
    return at == std::u16string_view::npos ? -1 : static_cast<int>(at);
}

struct pair_t
{
    char16_t a, b, both;
};
constexpr std::array<pair_t, 7> vowel_pairs = {{
    {u'ㅗ', u'ㅏ', u'ㅘ'},
    {u'ㅗ', u'ㅐ', u'ㅙ'},
    {u'ㅗ', u'ㅣ', u'ㅚ'},
    {u'ㅜ', u'ㅓ', u'ㅝ'},
    {u'ㅜ', u'ㅔ', u'ㅞ'},
    {u'ㅜ', u'ㅣ', u'ㅟ'},
    {u'ㅡ', u'ㅣ', u'ㅢ'},
}};
constexpr std::array<pair_t, 11> final_pairs = {{
    {u'ㄱ', u'ㅅ', u'ㄳ'},
    {u'ㄴ', u'ㅈ', u'ㄵ'},
    {u'ㄴ', u'ㅎ', u'ㄶ'},
    {u'ㄹ', u'ㄱ', u'ㄺ'},
    {u'ㄹ', u'ㅁ', u'ㄻ'},
    {u'ㄹ', u'ㅂ', u'ㄼ'},
    {u'ㄹ', u'ㅅ', u'ㄽ'},
    {u'ㄹ', u'ㅌ', u'ㄾ'},
    {u'ㄹ', u'ㅍ', u'ㄿ'},
    {u'ㄹ', u'ㅎ', u'ㅀ'},
    {u'ㅂ', u'ㅅ', u'ㅄ'},
}};

template<size_t N>
inline char16_t join(std::array<pair_t, N> const& pairs, char16_t a, char16_t b)
{
    for(auto const& p : pairs)
        if(p.a == a && p.b == b)
            return p.both;
    return 0;
}

template<size_t N>
inline std::optional<pair_t> split(std::array<pair_t, N> const& pairs, char16_t both)
{
    for(auto const& p : pairs)
        if(p.both == both)
            return p;
    return std::nullopt;
}

} // namespace detail

/* The syllable being typed; whatever it can no longer change is handed back
 * as committed text */
struct composer
{
    char16_t initial{0}, medial{0}, final{0};

    bool empty() const
    {
        return !initial && !medial;
    }

    /* The syllable as it stands, or a lone jamo */
    std::u16string preedit() const
    {
        using namespace detail;
        if(initial && medial)
        {
            int const l = index_in(initials, initial);
            int const v = index_in(medials, medial);
            int const t = final ? index_in(finals, final) : 0;
            return std::u16string(1, static_cast<char16_t>(0xAC00 + (l * 21 + v) * 28 + t));
        }
        if(initial)
            return std::u16string(1, initial);
        if(medial)
            return std::u16string(1, medial);
        return {};
    }

    /* Ends the syllable */
    std::u16string flush()
    {
        auto out = preedit();
        initial = medial = final = 0;
        return out;
    }

    /* Returns what the jamo pushed out of the syllable */
    std::u16string feed(char16_t jamo)
    {
        using namespace detail;
        bool const vowel = index_in(medials, jamo) >= 0;
        std::u16string out;
        if(!vowel)
        {
            if(initial && medial && !final && index_in(finals, jamo) > 0)
                final = jamo;
            else if(initial && medial && final && join(final_pairs, final, jamo))
                final = join(final_pairs, final, jamo);
            else
            {
                out     = flush();
                initial = jamo;
            }
            return out;
        }
        if(final)
        {
            /* A final followed by a vowel starts the next syllable */
            char16_t moved = final;
            if(auto pair = split(final_pairs, final))
            {
                final = pair->a;
                moved = pair->b;
            } else
                final = 0;
            out     = flush();
            initial = index_in(initials, moved) >= 0 ? moved : 0;
            medial  = jamo;
            if(!initial)
                out += std::u16string(1, moved);
            return out;
        }
        if(medial && join(vowel_pairs, medial, jamo))
            medial = join(vowel_pairs, medial, jamo);
        else if(initial && !medial)
            medial = jamo;
        else
        {
            out    = flush();
            medial = jamo;
        }
        return out;
    }

    /* Takes back the last jamo; false when there was none */
    bool backspace()
    {
        using namespace detail;
        if(final)
            final = split(final_pairs, final) ? split(final_pairs, final)->a : 0;
        else if(medial && initial)
            medial = split(vowel_pairs, medial) ? split(vowel_pairs, medial)->a : 0;
        else if(medial)
            medial = split(vowel_pairs, medial) ? split(vowel_pairs, medial)->a : 0;
        else if(initial)
            initial = 0;
        else
            return false;
        return true;
    }
};

} // namespace hangul
