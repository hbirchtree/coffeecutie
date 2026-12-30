#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace compo::alloc {

/*!
 * \brief The part of std::vector component storage uses, in small pieces.
 *
 * Growing takes one more piece and moves nothing, so it needs neither a large
 * hole in the heap nor room for a second copy while it moves.
 */
template<typename T>
struct chunked_vector
{
    using value_type = T;

    static constexpr std::size_t chunk_size =
        std::bit_floor(std::max<std::size_t>(2048 / sizeof(T), 4));

    chunked_vector() = default;

    chunked_vector(chunked_vector const& other)
    {
        *this = other;
    }

    chunked_vector(chunked_vector&& other) noexcept
        : m_chunks(std::move(other.m_chunks))
        , m_size(std::exchange(other.m_size, 0))
    {
        other.m_chunks.clear();
    }

    ~chunked_vector()
    {
        clear();
    }

    chunked_vector& operator=(chunked_vector const& other)
    {
        if(this == &other)
            return *this;
        while(m_size > other.m_size)
            pop_back();
        for(std::size_t i = 0; i < m_size; i++)
            (*this)[i] = other[i];
        while(m_size < other.m_size)
            push_back(other[m_size]);
        return *this;
    }

    chunked_vector& operator=(chunked_vector&& other) noexcept
    {
        std::swap(m_chunks, other.m_chunks);
        std::swap(m_size, other.m_size);
        return *this;
    }

    T& operator[](std::size_t i)
    {
        return *std::launder(
            reinterpret_cast<T*>(m_chunks[i / chunk_size]->bytes) +
            i % chunk_size);
    }

    T const& operator[](std::size_t i) const
    {
        return const_cast<chunked_vector&>(*this)[i];
    }

    std::size_t size() const
    {
        return m_size;
    }

    void reserve(std::size_t count)
    {
        while(m_chunks.size() * chunk_size < count)
            m_chunks.push_back(std::make_unique_for_overwrite<chunk_t>());
    }

    void push_back(T value)
    {
        reserve(m_size + 1);
        std::construct_at(slot(m_size), std::move(value));
        m_size++;
    }

    void pop_back()
    {
        std::destroy_at(&(*this)[--m_size]);
        /* One empty piece stays, for what comes and goes at an edge */
        while(m_chunks.size() * chunk_size >= m_size + 2 * chunk_size)
            m_chunks.pop_back();
    }

    void clear()
    {
        while(m_size)
            pop_back();
    }

  private:
    struct chunk_t
    {
        alignas(T) std::byte bytes[chunk_size * sizeof(T)];
    };

    T* slot(std::size_t i)
    {
        return reinterpret_cast<T*>(m_chunks[i / chunk_size]->bytes) +
               i % chunk_size;
    }

    std::vector<std::unique_ptr<chunk_t>> m_chunks;
    std::size_t                           m_size{0};
};

} // namespace compo::alloc
