#include "gx/textures.h"

#include <coffee/core/CDebug>
#include <malloc.h>
#include <ogc/cache.h>

namespace gx {
namespace {

namespace vmem = platform::file::gekko::vmem;

using blam::bitm::format_t;

constexpr u32 most        = 5 * 1024 * 1024; /*!< Held at once */
constexpr u32 least       = 5 * 1024 * 1024 / 4;
constexpr u32 max_side    = 256; /*!< Larger levels are left in the map */
constexpr u32 max_raw     = 128; /*!< The same, when they weren't compressed */
constexpr u32 most_smaller = 3; /*!< Halvings of the largest level that is read */
constexpr u32 retry_after = 120; /*!< Frames */
constexpr u32 spare       = 96;  /*!< Bytes past an image, as its read starts and ends on whole lines */
constexpr u32 card_bytes  = 16 * 1024; /*!< At a time off a card, which is waited for */

struct gx_format_t
{
    u8  format;
    u32 tile_w, tile_h, tile_bytes;
};

std::optional<gx_format_t> gx_format(format_t fmt)
{
    switch(fmt)
    {
    case format_t::BC1_GX_TILED:
        return gx_format_t{GX_TF_CMPR, 8, 8, 32};
    case format_t::RGB565_GX_TILED:
        return gx_format_t{GX_TF_RGB565, 4, 4, 32};
    case format_t::RGB5A3_GX_TILED:
        return gx_format_t{GX_TF_RGB5A3, 4, 4, 32};
    case format_t::IA8_GX_TILED:
        return gx_format_t{GX_TF_IA8, 4, 4, 32};
    case format_t::I8_GX_TILED:
        return gx_format_t{GX_TF_I8, 8, 4, 32};
    default:
        return std::nullopt;
    }
}

/* Of the formats MapTranscode leaves alone; 0 for the others */
u32 raw_texel_bytes(format_t fmt)
{
    switch(fmt)
    {
    case format_t::ARGB8:
    case format_t::XRGB8:
        return 4;
    case format_t::A1RGB5:
    case format_t::ARGB4:
        return 2;
    default:
        return 0;
    }
}

u32 level_bytes(gx_format_t const& f, u32 w, u32 h)
{
    return ((w + f.tile_w - 1) / f.tile_w) * ((h + f.tile_h - 1) / f.tile_h) * f.tile_bytes;
}

/* An image MapTranscode left as it was, in GX's 4x4 tiles. 32 bits: alpha and
 * red of its texels, then green and blue. 16 bits: RGB5A3, whose top bit says
 * whether the rest is RGB5 or A3RGB4 */
void tile_raw(u8 const* texels, format_t format, u32 w, u32 h, u8* out)
{
    bool const deep = format == format_t::ARGB8 || format == format_t::XRGB8;
    for(u32 ty = 0; ty < h; ty += 4)
        for(u32 tx = 0; tx < w; tx += 4, out += deep ? 64 : 32)
            for(u32 i = 0; i < 16; i++)
            {
                u32 const   x = std::min(tx + i % 4, w - 1), y = std::min(ty + i / 4, h - 1);
                auto const* t = texels + (y * w + x) * (deep ? 4 : 2);
                if(deep)
                {
                    out[i * 2]      = format == format_t::ARGB8 ? t[3] : 255;
                    out[i * 2 + 1]  = t[2];
                    out[i * 2 + 32] = t[1];
                    out[i * 2 + 33] = t[0];
                    continue;
                }
                u32 const v = t[0] | t[1] << 8;
                u32       packed;
                if(format == format_t::ARGB4)
                    packed = (v >> 13) << 12 | (v & 0xFFF);
                else if(v & 0x8000)
                    packed = v;
                else
                    packed = (v >> 11 & 15) << 8 | (v >> 6 & 15) << 4 | (v >> 1 & 15);
                out[i * 2]     = static_cast<u8>(packed >> 8);
                out[i * 2 + 1] = static_cast<u8>(packed);
            }
}

} // namespace

bool texture_store::evict()
{
    /* The GP may still be reading what the last frame drew with */
    auto oldest = m_entries.end();
    for(auto it = m_entries.begin(); it != m_entries.end(); ++it)
        if(it->second.texture && it->second.used + 2 < m_frame &&
           (oldest == m_entries.end() || it->second.used < oldest->second.used))
            oldest = it;
    if(oldest == m_entries.end())
        return false;
    m_bytes -= oldest->second.bytes;
    m_entries.erase(oldest);
    return true;
}

bool texture_store::make_room(u32 bytes)
{
    while(m_bytes + bytes > m_pool->size())
        if(!evict())
            return false;
    return true;
}

texel_pool_t::texel_pool_t(u32 size)
    : m_base(static_cast<u8*>(memalign(32, size)))
    , m_size(m_base ? size : 0)
{
    if(m_size)
        m_holes[0] = m_size;
}

texel_pool_t::~texel_pool_t()
{
    ::free(m_base);
}

u8* texel_pool_t::alloc(u32 bytes)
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

void texel_pool_t::free(u8* block, u32 bytes)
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

void texture_store::hold(u32 have, u32 game)
{
    if(!m_pool)
        m_pool = std::make_shared<texel_pool_t>(std::clamp(have > game ? have - game : 0, least, most));
}

/* The longest unused make way; none are left to if this fails */
u8* texture_store::alloc(u32 bytes)
{
    for(;;)
    {
        if(auto* block = m_pool->alloc(bytes))
            return block;
        if(!evict())
            return nullptr;
    }
}

bool texture_store::short_of_room() const
{
    return m_short && m_smaller < most_smaller;
}

void texture_store::shrink()
{
    clear();
    m_short = false;
    m_smaller++;
    cDebug("gx: textures at 1/{} size from here, within {} KiB", 1 << m_smaller, m_pool->size() / 1024);
}

std::optional<texture_store::plan_t> texture_store::plan(blam::bitm::image_t const& img, u32 smaller)
{
    if(img.isize.x <= 0 || img.isize.y <= 0)
        return std::nullopt;
    auto const stored = blam::from_le(img.format);
    u32 const  total = blam::from_le(img.size), deep = raw_texel_bytes(stored);
    auto const fmt = gx_format(stored);
    if(!fmt && !deep)
        return std::nullopt;
    /* RGB5A3 is stored from half the image's size down */
    u32 const halved = fmt && fmt->format == GX_TF_RGB5A3 ? 1 : 0;
    u32       w      = std::max<u32>(img.isize.x >> halved, 1);
    u32       h      = std::max<u32>(img.isize.y >> halved, 1);
    u32       lod    = blam::from_le(img.mipmaps);
    plan_t    out;
    for(; lod && std::max(w, h) > (fmt ? max_side : max_raw) >> smaller; lod--)
    {
        out.skip += fmt ? level_bytes(*fmt, w, h) : w * h * deep;
        w = std::max(w / 2, 1u);
        h = std::max(h / 2, 1u);
    }
    if(out.skip >= total)
        return std::nullopt;
    out.w = static_cast<u16>(w);
    out.h = static_cast<u16>(h);
    if(!fmt)
    {
        out.raw      = stored;
        out.tiled    = false;
        out.swizzled = static_cast<u16>(img.flags) & static_cast<u16>(blam::bitm::flags_t::swizzled);
        out.format   = deep == 4 ? GX_TF_RGBA8 : GX_TF_RGB5A3;
        out.size     = w * h * deep;
        out.bytes    = ((w + 3) / 4) * ((h + 3) / 4) * 16 * deep;
        if(std::max(w, h) > max_side || out.skip + out.size > total)
            return std::nullopt;
        return out;
    }
    /* Transcoded Xbox levels under one 8x8 CMPR tile come out wrong */
    while(lod && std::min(w >> lod, h >> lod) < 8)
        lod--;
    out.format = fmt->format;
    out.levels = static_cast<u8>(lod);
    out.size   = total - out.skip;
    out.bytes  = (out.size + spare + 31) & ~31u;
    return out;
}

/* What its read takes */
u32 texture_store::plan_bytes(plan_t const& plan)
{
    return plan.size + spare;
}

void texture_store::enqueue(bitmaps_t& bitmaps, BitmapItem const& item, key_t const& key, entry_t& out)
{
    auto const& img = *item.image.mip;
    out.retry_at    = ~0u;
    auto const wanted = plan(img, m_smaller);
    if(!wanted)
    {
        cWarning("gx: no GX texels in {}, format {}", item.tag->to_name().to_string(bitmaps.magic),
                 static_cast<u32>(blam::from_le(img.format)));
        return;
    }
    auto const texels = blam::reference<u8>{img.size, img.offset}.data(bitmaps.bitm_magic);
    if(texels.has_error())
        return;
    if(!make_room(wanted->bytes))
    {
        m_short      = true;
        out.retry_at = m_frame + retry_after;
        return;
    }
    out.bytes = wanted->bytes;
    m_bytes += out.bytes;
    auto const* from = texels.value().data() + wanted->skip;
    m_queue.emplace(from, job_t{.key = key, .plan = *wanted, .from = from});
}

/* The next one along the disc, or the first again */
bool texture_store::next_job()
{
    if(m_queue.empty())
        return false;
    auto it = m_queue.lower_bound(m_last);
    if(it == m_queue.end())
        it = m_queue.begin();
    m_job  = std::move(it->second);
    m_last = m_job->from;
    m_queue.erase(it);
    m_job->into = alloc(m_job->plan.size + spare);
    return true;
}

void texture_store::read_more(u32 micros)
{
    using state_t    = vmem::read_state_t;
    auto const start = SYS_Time();
    for(;;)
    {
        vmem::poll();
        if(m_state == state_t::reading)
            return;
        auto const last = m_state;
        m_state         = state_t::idle;
        if(m_job && last == state_t::failed)
            finish_job(false);
        else if(m_job && last == state_t::done)
            m_job->got += m_job->asked;
        if(m_job && m_job->got >= m_job->plan.size)
            finish_job(true);
        if(ticks_to_microsecs(SYS_Time() - start) > micros)
            return;
        if(!m_job && !next_job())
            return;
        auto& job = *m_job;
        if(!job.into)
        {
            finish_job(false);
            continue;
        }
        auto const at = vmem::mapping_of(job.from);
        if(!at || (!job.got && !vmem::first_missing(at->first, at->second, job.plan.size)))
        {
            std::memcpy(job.into, job.from, job.plan.size);
            job.got = job.plan.size;
            continue;
        }
        u32 const left = job.plan.size - job.got;
        /* Whole lines, so the next part starts on one */
        u32 const part = vmem::reads_in_background(at->first)
                             ? left
                             : std::min(left, card_bytes - (job.got ? 0 : (at->second & 31)));
        u32       pad  = 0;
        job.asked      = part;
        if(!vmem::read(at->first, at->second + job.got, part, job.into + job.pad + job.got, pad, &m_state))
        {
            vmem::want_drive(); /* The sound has it */
            return;
        }
        if(!job.got)
            job.pad = pad;
    }
}

void texture_store::finish_job(bool ok)
{
    job_t job = *m_job;
    m_job.reset();
    auto const it = m_entries.find(job.key);
    u32 const read = plan_bytes(job.plan);
    if(it == m_entries.end())
    {
        m_pool->free(job.into, read);
        return;
    }
    entry_t&      out  = it->second;
    plan_t const& plan = job.plan;
    u8*           tiled{nullptr};
    u32           held{plan.tiled ? read : plan.bytes};
    if(ok && plan.tiled)
    {
        if(job.pad)
            std::memmove(job.into, job.into + job.pad, plan.size);
        tiled = std::exchange(job.into, nullptr);
    } else if(ok)
    {
        u8 const*       source = job.into + job.pad;
        std::vector<u8> linear;
        if(plan.swizzled)
        {
            linear.resize(plan.size);
            if(blam::swizzle::deswizzle_bytes(
                   Span<u8 const>(source, plan.size), Span<u8>(linear.data(), linear.size()), plan.w, plan.h,
                   raw_texel_bytes(plan.raw)))
                source = linear.data();
        }
        if((tiled = alloc(plan.bytes)))
            tile_raw(source, plan.raw, plan.w, plan.h, tiled);
    }
    m_pool->free(job.into, read);
    if(!tiled)
    {
        m_short |= !job.into || ok;
        m_bytes -= std::exchange(out.bytes, 0);
        out.retry_at = m_frame + retry_after;
        return;
    }
    DCFlushRange(tiled, plan.tiled ? plan.size : plan.bytes);
    out.texture = texture_ptr(
        new gexxo::texture_t(gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1),
        [pool = m_pool, tiled, held](gexxo::texture_t* texture) {
            delete texture;
            pool->free(tiled, held);
        });
    out.texture->init_raw(tiled, plan.w, plan.h, plan.format, job.key.second, job.key.second, plan.levels);
}

texture_ptr const& texture_store::get(bitmaps_t& bitmaps, BitmapItem const& item, u8 wrap)
{
    static texture_ptr const none;
    if(!item.image.mip || !m_pool)
        return none;
    auto const key = std::make_pair(item.image.mip, wrap);
    auto       it  = m_entries.find(key);
    if(it == m_entries.end() || (!it->second.texture && m_frame >= it->second.retry_at))
    {
        it = m_entries.insert_or_assign(key, entry_t{}).first;
        enqueue(bitmaps, item, key, it->second);
    }
    it->second.used = m_frame;
    return it->second.texture;
}

texture_ptr const& texture_store::get(bitmaps_t& bitmaps, generation_idx_t id, u8 wrap)
{
    static texture_ptr const none;
    if(!id.valid() || id.gen != bitmaps.generation)
        return none;
    auto it = bitmaps.find(id);
    return it == bitmaps.end() ? none : get(bitmaps, it->second, wrap);
}

void texture_store::clear()
{
    while(m_state == vmem::read_state_t::reading)
        vmem::poll();
    m_state = {};
    if(m_job)
        m_pool->free(m_job->into, plan_bytes(m_job->plan));
    m_job.reset();
    m_queue.clear();
    m_entries.clear();
    m_bytes = 0;
}

} // namespace gx
