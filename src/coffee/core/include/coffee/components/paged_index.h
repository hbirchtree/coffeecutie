#pragma once

#include <peripherals/libc/types.h>
#include <peripherals/stl/type_safety.h>

#include <array>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace compo::alloc {

using libc_types::u16;
using libc_types::u32;
using libc_types::u64;

/*!
 * \brief Entity id -> place in a dense array, as one array over every id.
 */
struct flat_index
{
    static constexpr u32 npos = std::numeric_limits<u32>::max();

    u32 find(u64 id) const
    {
        return id < m_places.size() ? m_places[id] : npos;
    }

    void set(u64 id, u32 place)
    {
        if(m_places.size() <= id)
            m_places.resize(id + 1, npos);
        m_places[id] = place;
    }

    void erase(u64 id)
    {
        m_places[id] = npos;
    }

  private:
    std::vector<u32> m_places;
};

/*!
 * \brief The same in pages, held only where ids have a place.
 *
 * Places are 16 bits: for up to 65535 of a component.
 */
struct paged_index
{
    static constexpr u32 npos      = std::numeric_limits<u32>::max();
    static constexpr u32 page_size = 128;

    u32 find(u64 id) const
    {
        u64 const page = id / page_size;
        if(page >= m_pages.size() || !m_pages[page])
            return npos;
        u16 const place = m_pages[page]->places[id % page_size];
        return place == no_place ? npos : place;
    }

    void set(u64 id, u32 place)
    {
        if(place >= no_place)
            Throw(std::length_error("too many of one component"));
        u64 const page = id / page_size;
        if(m_pages.size() <= page)
            m_pages.resize(page + 1);
        if(!m_pages[page])
        {
            m_pages[page] = std::make_unique<page_t>();
            m_pages[page]->places.fill(no_place);
        }
        auto& at = m_pages[page]->places[id % page_size];
        m_pages[page]->used += at == no_place;
        at = static_cast<u16>(place);
    }

    void erase(u64 id)
    {
        auto& page                    = m_pages[id / page_size];
        page->places[id % page_size] = no_place;
        if(--page->used == 0)
            page.reset();
    }

  private:
    static constexpr u16 no_place = std::numeric_limits<u16>::max();

    struct page_t
    {
        std::array<u16, page_size> places;
        u32                        used{0};
    };

    std::vector<std::unique_ptr<page_t>> m_pages;
};

} // namespace compo::alloc
