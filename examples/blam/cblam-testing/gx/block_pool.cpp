#include "gx/block_pool.h"

#include <algorithm>
#include <iterator>

#include <malloc.h>

namespace gx {

block_pool_t::block_pool_t(u32 size)
    : m_base(static_cast<u8*>(memalign(32, size)))
    , m_size(m_base ? size : 0)
{
    if(m_size)
        m_holes[0] = m_size;
}

block_pool_t::~block_pool_t()
{
    ::free(m_base);
}

u8* block_pool_t::alloc(u32 bytes)
{
    bytes = round(bytes);
    for(auto it = m_holes.begin(); it != m_holes.end(); ++it)
    {
        auto const [at, size] = *it;
        if(size < bytes)
            continue;
        m_holes.erase(it);
        if(size > bytes)
            m_holes[at + bytes] = size - bytes;
        return m_base + at;
    }
    return nullptr;
}

void block_pool_t::free(u8* block, u32 bytes)
{
    if(!block)
        return;
    auto it = m_holes.emplace(static_cast<u32>(block - m_base), round(bytes)).first;
    if(auto next = std::next(it); next != m_holes.end() && it->first + it->second == next->first)
    {
        it->second += next->second;
        m_holes.erase(next);
    }
    if(it != m_holes.begin())
        if(auto last = std::prev(it); last->first + last->second == it->first)
        {
            last->second += it->second;
            m_holes.erase(it);
        }
}

block_pools_t::block_pools_t(u32 size, u32 least_block)
{
    for(u32 want = size; want >= least_block && m_size + least_block <= size;)
    {
        want = std::min(want, size - m_size);
        if(u32 const got = m_blocks.emplace_back(want).size())
        {
            m_size += got;
            continue;
        }
        m_blocks.pop_back();
        want -= least_block;
    }
}

u8* block_pools_t::alloc(u32 bytes)
{
    for(auto& block : m_blocks)
        if(auto* out = block.alloc(bytes))
            return out;
    return nullptr;
}

void block_pools_t::free(u8* block, u32 bytes)
{
    for(auto& from : m_blocks)
        if(from.holds(block))
            return from.free(block, bytes);
}

} // namespace gx
