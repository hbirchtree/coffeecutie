#pragma once

#include <peripherals/libc/types.h>

#include <map>

namespace gx {

using libc_types::u32;
using libc_types::u8;

/* One block for what comes and goes a lot, so that the rest of memory stays
 * whole. Aligned as the GP reads */
struct block_pool_t
{
    explicit block_pool_t(u32 size);
    ~block_pool_t();
    block_pool_t(block_pool_t const&) = delete;

    u8*  alloc(u32 bytes);
    void free(u8* block, u32 bytes);
    bool holds(u8 const* block) const
    {
        return block >= m_base && block < m_base + m_size;
    }
    u32  size() const
    {
        return m_size;
    }

  private:
    static u32 round(u32 bytes)
    {
        return (bytes + 31) & ~31u;
    }

    u8*                m_base;
    u32                m_size;
    std::map<u32, u32> m_holes; /*!< Size by offset */
};

} // namespace gx
