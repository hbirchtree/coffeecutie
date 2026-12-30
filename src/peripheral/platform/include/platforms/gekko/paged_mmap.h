#pragma once

/* Demand-paged virtual memory on the GameCube (PowerPC 750 / Gekko).
 *
 * See PAGED_MMAP.md for the design and staged plan. A 512MB virtual window at
 * 0x90000000 (segments 9 and 10, no BAT) is translated through a hashed page table we
 * own; the first access to each page raises a DSI, and a pure-C handler fills a
 * frame from backing storage, installs a PTE and returns -- retrying the
 * instruction. Multiple files can be mapped at once: each gets a sub-range of
 * the window, and the fault handler dispatches by address to the owning region.
 *
 * Backing per region: ARAM (file staged there at map time, paged in via polled
 * AR DMA), DVD-direct (polled DI read, when the file doesn't fit ARAM), or an
 * in-RAM buffer (tests). Pages are filled into a shared frame pool with FIFO
 * eviction; unmapping a region frees its frames.
 */

#include <platforms/gekko/card.h>
#include <platforms/gekko/dvd.h>
#include <url/url.h> // FST lookup for DVD-backed regions

#include <tuxedo/ppc/context.h>
#include <tuxedo/ppc/exception.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/ppc/spr.h>

#include <ogc/aram.h>
#include <ogc/cache.h>

#include <fcntl.h>
#include <gctypes.h>
#include <malloc.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <optional>
#include <utility>

namespace platform::file::gekko::vmem {

namespace detail {

constexpr u32 kHtabSize   = 0x10000; // 64KB page table = 1024 PTEGs * 64B
constexpr u32 kPageSize   = 0x1000;
constexpr u32 kSegment    = 0x10000000; // 256MB
constexpr u32 kWindowBase = 0x90000000; // segments 9 and 10: free on GC, no BAT
constexpr u32 kWindowSpan = 2 * kSegment;
#ifndef GEKKO_MMAP_POOL_PAGES
#define GEKKO_MMAP_POOL_PAGES 64
#endif
constexpr u32 kPoolPages  = GEKKO_MMAP_POOL_PAGES; // shared frame pool, 4KB each

// Max files mapped concurrently. Set via CMake (GEKKO_MMAP_MAX_REGIONS); a
// fixed array so the DSI handler can scan it without allocating.
#ifndef GEKKO_MMAP_MAX_REGIONS
#define GEKKO_MMAP_MAX_REGIONS 8
#endif
constexpr u32 kMaxRegions = GEKKO_MMAP_MAX_REGIONS;

// GameCube ARAM is 16MB; skip the bottom 64KB. AR_StartDMA/AR_GetDMAStatus are
// register pokes that work without AR_Init (whose size probe hangs waiting on
// the DSP, which the app never starts).
constexpr u32 kAramSize = 0x1000000;
constexpr u32 kAramBase = 0x10000;

// Sub-ranges of a DVD-paged region promoted to ARAM with stage()
constexpr u32 kMaxSpans = 8;

struct pte_t
{
    u32 hi;
    u32 lo;
};

struct region_t
{
    bool active   = false;
    bool dvd      = false; // true: DVD/ARAM-backed; false: in-RAM alias
    u32  base     = 0;     // window VA assigned to this region
    u32  size     = 0;
    u8*  ram      = nullptr; // in-RAM backing
    u32  disc_off = 0;       // DVD-backed: file's disc byte offset
    bool aram     = false;   // staged in ARAM: page in via DMA, not DVD
    u32  aram_off = 0;       // ARAM offset of the staged file

    struct span_t
    {
        u32 off;      // page-aligned file offset
        u32 size;     // page-rounded
        u32 aram_off; // where it was staged
    };

    span_t spans[kMaxSpans] = {};
    u32    span_count       = 0;
    int    fd               = -1; // a file through the filesystem, not the disc
    std::vector<card::extent_t> on_card; // where it lies, if that is known
};

inline pte_t*          g_htab       = nullptr;
inline u32             g_htab_phys  = 0;
inline PPCExcptPanicFn g_prev_panic = nullptr;
inline bool            g_init       = false;

/* First-fit range allocator with coalescing free, for VA + ARAM. Few regions,
 * so a small fixed hole list is plenty. off 0 is reserved to mean "out of
 * space" (both pools start at a nonzero base). */
struct range_alloc
{
    struct hole
    {
        u32 off;
        u32 size;
    };

    hole h[2 * (kMaxRegions + kMaxSpans)];
    u32  n = 0;

    u32 free_bytes() const
    {
        u32 sum = 0;
        for(u32 i = 0; i < n; i++)
            sum += h[i].size;
        return sum;
    }

    void init(u32 base, u32 size)
    {
        h[0] = {base, size};
        n    = 1;
    }

    u32 alloc(u32 size)
    {
        for(u32 i = 0; i < n; i++)
            if(h[i].size >= size)
            {
                u32 const off = h[i].off;
                h[i].off += size;
                h[i].size -= size;
                if(h[i].size == 0)
                {
                    for(u32 j = i; j + 1 < n; j++)
                        h[j] = h[j + 1];
                    n--;
                }
                return off;
            }
        return 0;
    }

    void free(u32 off, u32 size)
    {
        if(n >= 2 * (kMaxRegions + kMaxSpans))
            return; // give up (leak) -- shouldn't happen with few regions
        h[n++] = {off, size};
        for(u32 i = 1; i < n; i++) // insertion sort by off
        {
            hole k = h[i];
            u32  j = i;
            while(j > 0 && h[j - 1].off > k.off)
            {
                h[j] = h[j - 1];
                j--;
            }
            h[j] = k;
        }
        u32 w = 0; // merge adjacent
        for(u32 i = 1; i < n; i++)
        {
            if(h[w].off + h[w].size == h[i].off)
                h[w].size += h[i].size;
            else
                h[++w] = h[i];
        }
        n = w + 1;
    }
};

inline region_t    g_regions[kMaxRegions];
inline range_alloc g_va;   // window VA allocator
inline range_alloc g_aram; // ARAM allocator

inline u8*    g_pool                  = nullptr;
inline u32    g_pool_next             = 0;
inline u32    g_evict_next            = 0;
inline u32    g_frame_va[kPoolPages]  = {}; // VA each frame holds (0 = free)
inline pte_t* g_frame_pte[kPoolPages] = {}; // its PTE slot

inline u32  g_fault_count = 0;
inline bool g_failed      = false;
inline u32  g_last_page   = 0; // the page of the last fault
inline u32  g_repeats     = 0; // times in a row it was that one

/* How a read() is getting on, for one that isn't waited for with poll() */
enum class read_state_t : u8
{
    idle,
    reading,
    done,
    failed,
};

// One read off the disc in the background, see request()
constexpr u32        kStreamBytes    = 0x4000;
inline dvdcmdblk     g_stream_cmd    = {};
inline u8*           g_stream_buf    = nullptr;
inline u32           g_stream_va     = 0;
inline u32           g_stream_len    = 0;
inline u8*           g_stream_into   = nullptr; // a caller's buffer, not pages
inline volatile read_state_t* g_stream_state = nullptr;
inline volatile bool g_stream_busy   = false;
inline volatile bool g_stream_done   = false;
inline volatile bool g_stream_wanted = false; // see want_drive()
inline volatile s32  g_stream_result = 0;

inline u32 align_up(u32 v)
{
    return (v + kPageSize - 1) & ~(kPageSize - 1);
}

inline u32 virt_to_phys(void const* v)
{
    return reinterpret_cast<u32>(v) & 0x0FFFFFFF;
}

inline void set_sr(u32 seg, u32 value)
{
    u32 ea = seg << 28;
    __asm__ __volatile__("mtsrin %0,%1; isync" ::"r"(value), "r"(ea)
                         : "memory");
}

inline void tlbie(u32 ea)
{
    __asm__ __volatile__("tlbie %0; eieio; tlbsync; sync" ::"r"(ea) : "memory");
}

/* Install a primary-hash PTE: page-aligned va -> page-aligned phys, cached rw.
 * Returns the PTE slot written (so it can be invalidated on eviction). */
inline pte_t* map_page(u32 va, u32 phys)
{
    u32 const vsid = va / kSegment;
    u32 const pi   = (va >> 12) & 0xFFFF;
    u32 const api  = (pi >> 10) & 0x3F;
    u32 const hash = (vsid ^ pi) & 0x7FFFF;

    pte_t* grp = reinterpret_cast<pte_t*>(
        reinterpret_cast<u8*>(g_htab) + ((hash & 0x3FF) << 6));

    u32 const hi = 0x80000000u | (vsid << 7) | api;
    u32 const lo = (phys & 0xFFFFF000u) | 0x0002u; // WIMG=0000, PP=10 (rw)

    for(int i = 0; i < 8; i++)
        if(!(grp[i].hi & 0x80000000u))
        {
            grp[i].lo = lo;
            grp[i].hi = hi;
            DCFlushRange(&grp[i], sizeof(pte_t));
            PPCSyncInner();
            tlbie(va);
            return &grp[i];
        }
    return nullptr;
}

inline void unmap_pte(pte_t* pte, u32 va)
{
    if(!pte)
        return;
    pte->hi = 0; // clear V
    DCFlushRange(pte, sizeof(pte_t));
    PPCSyncInner();
    tlbie(va);
}

/* Polled DVD read through the Drive Interface regs (uncached 0xCC006000). No
 * interrupts -> safe in the DSI handler. offset/len/dst must be 32-byte
 * aligned. */
inline void di_read(u32 dst_phys, u32 len, u32 disc_off)
{
    auto* DI = reinterpret_cast<volatile u32*>(0xCC006000);
    DI[0]    = DI[0];                 // ack pending DI interrupt flags
    DI[2]    = 0xA8000000;            // DICMDBUF0: read
    DI[3]    = disc_off >> 2;         // DICMDBUF1: offset (4-byte units)
    DI[4]    = len;                   // DICMDBUF2: length
    DI[5]    = dst_phys & 0x1FFFFFFF; // DIMAR
    DI[6]    = len;                   // DILENGTH
    DI[7]    = 3;                     // DICR: TSTART | DMA (read)
    while(DI[7] & 1)
        ;
}

constexpr u32 kPteRef =
    0x00000100; // PTE.lo Referenced bit (set by HW on access)

/* Pick a frame: a fresh one, then a freed one, else evict by clock /
 * second-chance (approximate LRU using the hardware-set PTE Referenced bit). */
inline u32 alloc_frame()
{
    if(g_pool_next < kPoolPages)
        return g_pool_next++;
    for(u32 i = 0; i < kPoolPages; i++)
        if(g_frame_va[i] == 0)
            return i;

    // At most two sweeps: the first clears R on recently-used frames, the
    // second is guaranteed to find one with R clear.
    for(u32 scan = 0; scan < 2 * kPoolPages; scan++)
    {
        u32 const idx = g_evict_next;
        g_evict_next  = (g_evict_next + 1) % kPoolPages;
        pte_t* pte    = g_frame_pte[idx];
        if(pte && (pte->lo & kPteRef))
        {
            pte->lo &= ~kPteRef; // give a second chance
            DCFlushRange(pte, sizeof(pte_t));
            tlbie(g_frame_va[idx]); // force a re-walk so the next access
                                    // re-sets R
            continue;
        }
        unmap_pte(pte, g_frame_va[idx]);
        return idx;
    }
    u32 const idx = g_evict_next; // fallback (all referenced): take the cursor
    g_evict_next  = (g_evict_next + 1) % kPoolPages;
    unmap_pte(g_frame_pte[idx], g_frame_va[idx]);
    return idx;
}

/* ARAM as a second page cache for one region: what was read off the disc once
 * is a DMA away until something else needs its place. Sets of four pages */
constexpr u32 kCacheWays  = 4;
constexpr u32 kCacheRead  = 0x4000;     // read together, as the seek is the cost
constexpr u32 kCacheUsed  = 0x00000001; // in an entry: hit since last passed over
struct cache_t
{
    u32* pages    = nullptr; // the window page each holds, by way, then by set
    u8*  buf      = nullptr;
    u32  sets     = 0;
    u32  aram_off = 0;
    u32  size     = 0;
    u32  base     = 0; // the region's
    u32  span     = 0;
    u32  next_way = 0;
};
inline cache_t g_cache;

inline u32* cached(u32 va)
{
    if(!g_cache.sets)
        return nullptr;
    va &= ~(kPageSize - 1);
    u32 const set = (va / kPageSize) % g_cache.sets;
    for(u32 way = 0; way < kCacheWays; way++)
        if((g_cache.pages[way * g_cache.sets + set] & ~kCacheUsed) == va)
            return &g_cache.pages[way * g_cache.sets + set];
    return nullptr;
}

inline void cache_dma(u32 direction, void* at, u32 const* entry)
{
    u32 const aram = g_cache.aram_off + (entry - g_cache.pages) * kPageSize;
    AR_StartDMA(direction, virt_to_phys(at), aram, kPageSize);
    while(AR_GetDMAStatus())
        ;
}

/* A page the cache lacks; `page` flushed. With `evict` in another's place */
inline bool cache_put(u32 va, void* page, bool evict)
{
    u32 const set   = (va / kPageSize) % g_cache.sets;
    u32*      entry = nullptr;
    for(u32 n = 0; n < kCacheWays && !entry; n++)
        if(u32& at = g_cache.pages[n * g_cache.sets + set]; !at)
            entry = &at;
    if(!entry && !evict)
        return false;
    for(u32 n = 0; n <= kCacheWays && !entry; n++)
    {
        u32& at = g_cache.pages[(g_cache.next_way++ % kCacheWays) * g_cache.sets + set];
        if(!(at & kCacheUsed))
            entry = &at;
        at &= ~kCacheUsed;
    }
    cache_dma(AR_MRAMTOARAM, page, entry);
    *entry = va;
    return true;
}

/* Does this page of the region only exist on the disc? */
inline bool on_disc(region_t const& r, u32 off)
{
    if(r.aram || (!r.dvd && r.fd < 0) || cached(r.base + off))
        return false;
    for(u32 i = 0; i < r.span_count; i++)
        if(off - r.spans[i].off < r.spans[i].size)
            return false;
    return true;
}

/* A file region's bytes, through the filesystem. Fine from the fault handler
 * too: nothing else uses the card, so its locks are never contended */
inline bool file_read(region_t const& r, void* dst, u32 len, u32 off)
{
    if(!r.on_card.empty())
        return card::read(r.on_card, off, len, static_cast<u8*>(dst));
    return ::lseek(r.fd, static_cast<off_t>(off), SEEK_SET) ==
               static_cast<off_t>(off) &&
           ::read(r.fd, dst, len) >= 0;
}

inline void fill_and_map(region_t const& r, u32 va)
{
    u32 const off   = va - r.base;
    u32 const idx   = alloc_frame();
    u8*       frame = g_pool + idx * kPageSize;

    if(r.aram)
    {
        AR_StartDMA(
            AR_ARAMTOMRAM, virt_to_phys(frame), r.aram_off + off, kPageSize);
        while(AR_GetDMAStatus())
            ;
        DCInvalidateRange(frame, kPageSize);
    } else if(r.dvd || r.fd >= 0)
    {
        for(u32 i = 0; i < r.span_count; i++)
        {
            auto const& sp = r.spans[i];
            if(off - sp.off >= sp.size)
                continue;
            AR_StartDMA(
                AR_ARAMTOMRAM,
                virt_to_phys(frame),
                sp.aram_off + (off - sp.off),
                kPageSize);
            while(AR_GetDMAStatus())
                ;
            DCInvalidateRange(frame, kPageSize);
            g_frame_pte[idx] = map_page(va, virt_to_phys(frame));
            g_frame_va[idx]  = va;
            return;
        }
        if(u32* entry = cached(va))
        {
            cache_dma(AR_ARAMTOMRAM, frame, entry);
            DCInvalidateRange(frame, kPageSize);
            *entry |= kCacheUsed;
        } else if(g_cache.sets && g_cache.base == r.base)
        {
            u32 const from = off & ~(kCacheRead - 1);
            u32 const len  = std::min(kCacheRead, r.size - from);
            if(r.fd >= 0)
            {
                file_read(r, g_cache.buf, len, from);
                DCFlushRange(g_cache.buf, kCacheRead);
            } else
            {
                di_read(virt_to_phys(g_cache.buf), (len + 31) & ~31u, r.disc_off + from);
                PPCSyncInner();
                DCInvalidateRange(g_cache.buf, kCacheRead);
            }
            for(u32 at = 0; at < len; at += kPageSize)
                if(!cached(r.base + from + at))
                    cache_put(r.base + from + at, g_cache.buf + at, true);
            memcpy(frame, g_cache.buf + (off - from), kPageSize);
            DCFlushRange(frame, kPageSize);
        } else if(r.fd >= 0)
        {
            file_read(r, frame, std::min(kPageSize, r.size - off), off);
            DCFlushRange(frame, kPageSize);
        } else
        {
            di_read(virt_to_phys(frame), kPageSize, r.disc_off + off);
            PPCSyncInner();
            DCInvalidateRange(frame, kPageSize);
        }
    } else
    {
        memcpy(frame, r.ram + off, kPageSize);
        DCFlushRange(frame, kPageSize);
    }

    g_frame_pte[idx] = map_page(va, virt_to_phys(frame));
    g_frame_va[idx]  = va;
}

/* The kernel's exception entry saves the FPU's registers to their thread, but
 * loses f0 and leaves the FPU ownerless: with it off, the thread's next use
 * loads them all back */
inline void reload_fpu(PPCContext* ctx)
{
    ctx->msr &= ~MSR_FP;
}

// The thread whose fault waits for the drive, see wait_for_drive()
inline PPCContext g_waiter  = {};
inline bool       g_waiting = false;

/* A background read has the drive until its interrupt, which an exception
 * handler keeps out: a fault that needs it waits here, as the thread it is */
[[gnu::noinline, gnu::used]] inline void wait_for_drive()
{
    while(g_stream_busy && !g_stream_done)
        ;
    __asm__ __volatile__("trap");
}

/* Send the faulting thread to wait. False if it can't be interrupted */
inline bool park(PPCContext* ctx)
{
    if(g_waiting || !(ctx->msr & MSR_EE))
        return false;
    g_waiter  = *ctx;
    g_waiting = true;
    u32 const stack = (ctx->gpr[1] - 64) & ~15u;
    *reinterpret_cast<u32*>(stack) = ctx->gpr[1];
    ctx->gpr[1] = stack;
    ctx->pc     = reinterpret_cast<u32>(&wait_for_drive);
    reload_fpu(ctx);
    return true;
}

/* Done waiting: back to the instruction that faulted */
inline bool unpark(PPCContext* ctx)
{
    if(!g_waiting || *reinterpret_cast<u32*>(ctx->pc) != 0x7FE00008 ||
       g_waiter.gpr[1] - ctx->gpr[1] > 512)
        return false;
    memcpy(ctx, &g_waiter, offsetof(PPCContext, fpscr));
    g_waiting = false;
    reload_fpu(ctx);
    return true;
}

inline void dsi_handler(unsigned exid, PPCContext* ctx)
{
    if(exid == PPC_EXCPT_UNDEF && unpark(ctx))
        return;
    if(exid == PPC_EXCPT_DSI)
    {
        u32 const dar = PPCMfspr(DAR);
        for(u32 i = 0; i < kMaxRegions; i++)
        {
            region_t const& r = g_regions[i];
            if(r.active && dar >= r.base && dar < r.base + r.size)
            {
                if(g_stream_busy && !g_stream_done && on_disc(r, dar - r.base))
                {
                    if(park(ctx))
                        return;
                    break;
                }
                g_fault_count++;
                u32 const page = dar & ~(kPageSize - 1);
                g_repeats      = page == g_last_page ? g_repeats + 1 : 0;
                g_last_page    = page;
                if(g_repeats > 0x1000) // it won't map: never hang headless
                {
                    g_failed = true;
                    ctx->pc += 4;
                    reload_fpu(ctx);
                    return;
                }
                fill_and_map(r, dar & ~(kPageSize - 1));
                reload_fpu(ctx);
                return;
            }
        }
    }
    g_prev_panic(exid, ctx);
}

/* Ahead of whoever handles exceptions now, who gets what isn't the pager's */
inline void hook_panic()
{
    g_prev_panic       = PPCExcptCurPanicFn;
    PPCExcptCurPanicFn = dsi_handler;
    PPCSyncInner();
}

inline void ensure_init()
{
    if(g_init)
        return;

    g_htab = static_cast<pte_t*>(memalign(kHtabSize, kHtabSize));
    memset(g_htab, 0, kHtabSize);
    DCFlushRange(g_htab, kHtabSize);
    g_htab_phys = virt_to_phys(g_htab);

    g_pool = static_cast<u8*>(memalign(kPageSize, kPoolPages * kPageSize));

    g_va.init(kWindowBase, kWindowSpan);
    g_aram.init(kAramBase, kAramSize - kAramBase);

    PPCMtspr(SDR1, g_htab_phys & 0xFFFF0000u);
    PPCIsync();
    for(u32 va = kWindowBase; va < kWindowBase + kWindowSpan; va += kSegment)
        set_sr(va / kSegment, va / kSegment);
    // A reset keeps the TLB, and with it the last program's pages; 64 sets
    for(u32 set = 0; set < 64; set++)
        tlbie(set * kPageSize);

    hook_panic();
    g_init = true;
}

/* Stage a disc file into ARAM at aram_off (caller-reserved). DVD -> RAM bounce
 * -> ARAM via polled DMA, at map time (normal context). */
/* Told how far staging has come, from map()/stage(), never from the fault
 * handler: e.g. to draw a loading screen */
using progress_fn                   = void (*)(u32 done, u32 total);
inline progress_fn g_stage_progress = nullptr;

inline bool stage_to_aram(
    u32 disc_off, u32 size, u32 aram_off, region_t const* file = nullptr)
{
    u32 const need = (size + 31) & ~31u;

    constexpr u32 kChunk = 0x8000; // 32KB DVD->RAM->ARAM staging chunk
    u8* const     bounce = static_cast<u8*>(memalign(32, kChunk));
    if(!bounce)
        return false;
    for(u32 pos = 0; pos < need; pos += kChunk)
    {
        u32 const n = (need - pos < kChunk) ? (need - pos) : kChunk;
        if(file)
            file_read(*file, bounce, n, disc_off + pos);
        else
            dvd::detail::read_at(bounce, n, disc_off + pos);
        DCFlushRange(bounce, n);
        AR_StartDMA(AR_MRAMTOARAM, virt_to_phys(bounce), aram_off + pos, n);
        while(AR_GetDMAStatus())
            ;
        if(g_stage_progress)
            g_stage_progress(pos + n, need);
    }
    free(bounce);
    return true;
}

/* Free the pool frames + PTEs belonging to a window range (on unmap). */
inline void free_region_frames(u32 base, u32 size)
{
    for(u32 i = 0; i < kPoolPages; i++)
        if(g_frame_va[i] >= base && g_frame_va[i] < base + size)
        {
            unmap_pte(g_frame_pte[i], g_frame_va[i]);
            g_frame_va[i]  = 0;
            g_frame_pte[i] = nullptr;
        }
}

inline int find_free_region()
{
    for(u32 i = 0; i < kMaxRegions; i++)
        if(!g_regions[i].active)
            return static_cast<int>(i);
    return -1;
}

/* A contiguous, pinned-resident lock over a window range (for GX/DMA). */
struct lock_t
{
    bool active = false;
    u32  base   = 0;       // window VA start (page-aligned)
    u32  size   = 0;       // page-rounded length
    u8*  buf    = nullptr; // contiguous backing buffer
};

inline lock_t g_locks[kMaxRegions];

inline int find_free_lock()
{
    for(u32 i = 0; i < kMaxRegions; i++)
        if(!g_locks[i].active)
            return static_cast<int>(i);
    return -1;
}

/* Clear the PTE for a single window VA (used to drop a lock's 1:1 mapping). */
inline void clear_pte(u32 va)
{
    u32 const vsid = va / kSegment;
    u32 const pi   = (va >> 12) & 0xFFFF;
    u32 const api  = (pi >> 10) & 0x3F;
    u32 const hash = (vsid ^ pi) & 0x7FFFF;
    pte_t*    grp  = reinterpret_cast<pte_t*>(
        reinterpret_cast<u8*>(g_htab) + ((hash & 0x3FF) << 6));
    u32 const want = 0x80000000u | (vsid << 7) | api;
    for(int i = 0; i < 8; i++)
        if(grp[i].hi == want)
        {
            unmap_pte(&grp[i], va);
            return;
        }
}

} // namespace detail

/* After another has taken over the exceptions, as libogc's debugger does: page
 * faults stay ours, and it gets the rest */
inline void keep_faults()
{
    if(detail::g_init)
        detail::hook_panic();
}

/* ------------------------------------------------------------------ public API
 * A mapped view: `base` points into the demand-paged window; read base[0..size)
 * and pages fault in on demand. Multiple mappings coexist. */
struct mapping
{
    u8* base = nullptr;
    u32 size = 0;

    explicit operator bool() const
    {
        return base != nullptr;
    }
};

/* Map a DVD file by name into the paged window. The file is staged into ARAM if
 * it fits (paged in by fast DMA), else paged directly off the disc. Returns
 * {nullptr,0} if the file is missing or the window/region table is full. */
inline mapping map(char const* name)
{
    auto const* e = dvd::detail::find(name);
    if(!e)
        return {};
    detail::ensure_init();

    int const slot = detail::find_free_region();
    if(slot < 0)
        return {};
    u32 const rounded = detail::align_up(e->size);
    u32 const base    = detail::g_va.alloc(rounded);
    if(!base)
        return {};

    bool aram = false;
    u32  aoff = detail::g_aram.alloc(rounded);
    if(aoff)
    {
        if(detail::stage_to_aram(e->off, e->size, aoff))
            aram = true;
        else
            detail::g_aram.free(
                aoff, rounded); // staging failed -> give it back
    }

    detail::g_regions[slot] = {
        true, true, base, e->size, nullptr, e->off, aram, aoff};
    return {reinterpret_cast<u8*>(static_cast<uintptr_t>(base)), e->size};
}

/* Map a file through the filesystem (e.g. "sd:/..."): staged into ARAM if it
 * fits, else paged off the card */
inline mapping map_file(char const* path)
{
    int const fd = ::open(path, O_RDONLY);
    if(fd < 0)
        return {};
    struct stat st{};
    if(::fstat(fd, &st) != 0 || st.st_size <= 0)
    {
        ::close(fd);
        return {};
    }
    detail::ensure_init();
    int const slot    = detail::find_free_region();
    u32 const size    = static_cast<u32>(st.st_size);
    u32 const rounded = detail::align_up(size);
    u32 const base    = slot < 0 ? 0 : detail::g_va.alloc(rounded);
    if(!base)
    {
        ::close(fd);
        return {};
    }
    auto& r  = detail::g_regions[slot];
    r        = {};
    r.active = true;
    r.base   = base;
    r.size   = size;
    r.fd     = fd;
    if(std::string_view(path).starts_with("sd:"))
        r.on_card = card::locate(static_cast<u32>(st.st_ino), size);
    if(u32 const aoff = detail::g_aram.alloc(rounded))
    {
        if(detail::stage_to_aram(0, size, aoff, &r))
        {
            r.aram     = true;
            r.aram_off = aoff;
        } else
            detail::g_aram.free(aoff, rounded);
    }
    return {reinterpret_cast<u8*>(static_cast<uintptr_t>(base)), size};
}

/* Map an asset by URL: off the disc for dvd:/ paths, else through the
 * filesystem. Where assets resolve to (disc or SD card) is the URL's say */
inline mapping map(url::Url const& file)
{
    std::string const          path = *file;
    constexpr std::string_view disc = "dvd:/";
    if(path.starts_with(disc))
        return map(
            path.substr(path.find_first_not_of('/', disc.size())).c_str());
    return map_file(path.c_str());
}

/* Drop a mapping: free its frames/PTEs, region slot, and VA/ARAM ranges. */
namespace detail {

inline region_t const* region_of(mapping const& m)
{
    for(u32 i = 0; i < kMaxRegions; i++)
        if(g_regions[i].active &&
           g_regions[i].base == reinterpret_cast<u32>(m.base))
            return &g_regions[i];
    return nullptr;
}

inline bool page_mapped(u32 va)
{
    for(u32 i = 0; i < kPoolPages; i++)
        if(g_frame_va[i] == va)
            return true;
    return false;
}

/* More than one thread asks for reads. False while one is already out */
inline bool claim_drive()
{
    PPCIrqState const irqs = PPCIrqLockByMsr();
    bool const        free = !g_stream_busy;
    if(free)
    {
        g_stream_done   = false;
        g_stream_busy   = true;
        g_stream_wanted = false;
    }
    PPCIrqUnlockByMsr(irqs);
    return free;
}

inline void stream_done(s32 result, dvdcmdblk*)
{
    g_stream_result = result;
    g_stream_done   = true;
}

} // namespace detail

/* The mapping `at` lies in, and how far into it; none outside the window */
inline std::optional<std::pair<mapping, u32>> mapping_of(void const* at)
{
    u32 const va = reinterpret_cast<u32>(at);
    for(u32 i = 0; i < detail::kMaxRegions; i++)
    {
        auto const& r = detail::g_regions[i];
        if(r.active && va >= r.base && va < r.base + r.size)
            return std::pair{
                mapping{
                    reinterpret_cast<u8*>(static_cast<uintptr_t>(r.base)),
                    r.size},
                va - r.base};
    }
    return std::nullopt;
}

/* Streaming a mapping without stopping the game for the disc: ask with
 * first_missing() what isn't in the page cache, request() it, and poll() until
 * it is. While a request is out, reading a page first_missing() names waits for
 * it to finish, as the drive can't be shared. */
inline std::optional<u32> first_missing(mapping const& m, u32 off, u32 size)
{
    auto const* r = detail::region_of(m);
    if(!r)
        return std::nullopt;
    for(u32 page = off & ~(detail::kPageSize - 1); page < off + size;
        page += detail::kPageSize)
        if(detail::on_disc(*r, page) && !detail::page_mapped(r->base + page))
            return page;
    return std::nullopt;
}

/* Whether reads happen behind the caller's back: a card's are over by the time
 * read() returns */
inline bool reads_in_background(mapping const& m)
{
    auto const* r = detail::region_of(m);
    return r && r->fd < 0;
}

/* Whether a request() or read() is out */
inline bool reading()
{
    return detail::g_stream_busy;
}

/* For who was refused a read: the next is theirs, if those who only read ahead
 * look at drive_wanted() first */
inline void want_drive()
{
    detail::g_stream_wanted = true;
}

inline bool drive_wanted()
{
    return detail::g_stream_wanted;
}

/* Start reading the pages from `off` on; false while one is already out */
inline bool request(mapping const& m, u32 off)
{
    auto const* r = detail::region_of(m);
    if(!r)
        return false;
    if(!detail::g_stream_buf)
        detail::g_stream_buf =
            static_cast<u8*>(memalign(32, detail::kStreamBytes));
    if(!detail::g_stream_buf || !detail::claim_drive())
        return false;
    u32 const page = off & ~(detail::kPageSize - 1);
    u32 const len =
        std::min(detail::kStreamBytes, detail::align_up(r->size) - page);
    DCInvalidateRange(detail::g_stream_buf, len);
    detail::g_stream_va   = r->base + page;
    detail::g_stream_len  = len;
    // A card barely seeks: read it now, picked up by poll() all the same
    if(r->fd >= 0)
    {
        u32 const  have = std::min(len, r->size - page);
        bool const ok = detail::file_read(*r, detail::g_stream_buf, have, page);
        DCFlushRange(detail::g_stream_buf, len);
        detail::stream_done(ok ? static_cast<s32>(have) : -1, nullptr);
        return true;
    }
    if(!DVD_ReadAbsAsyncPrio(
           &detail::g_stream_cmd,
           detail::g_stream_buf,
           len,
           static_cast<s64>(r->disc_off + page),
           detail::stream_done,
           2))
    {
        detail::g_stream_busy = false;
        return false;
    }
    return true;
}

using read_state_t = detail::read_state_t;

/* Read straight into `into` (32-byte aligned, len + 64 bytes), leaving the
 * page cache be. The data starts `skip` bytes in. Same one-at-a-time rule.
 * With `state` it is set by whoever calls poll() next, in place of poll()
 * handing the read back */
inline bool read(
    mapping const& m, u32 off, u32 len, u8* into, u32& skip,
    volatile read_state_t* state = nullptr)
{
    auto const* r = detail::region_of(m);
    if(!r || !into || !detail::claim_drive())
        return false;
    if(state)
        *state = read_state_t::reading;
    u32 const at   = (r->fd >= 0 ? 0 : r->disc_off) + off;
    u32 const from = at & ~31u;
    skip           = at - from;
    u32 const size = (skip + len + 31) & ~31u;
    DCInvalidateRange(into, size);
    detail::g_stream_into  = into;
    detail::g_stream_len   = size;
    detail::g_stream_state = state;
    if(r->fd >= 0)
    {
        bool const ok = detail::file_read(*r, into + skip, len, off);
        DCFlushRange(into, size);
        detail::stream_done(ok ? static_cast<s32>(len) : -1, nullptr);
        return true;
    }
    if(!DVD_ReadAbsAsyncPrio(
           &detail::g_stream_cmd,
           into,
           size,
           static_cast<s64>(from),
           detail::stream_done,
           2))
    {
        detail::g_stream_busy = false;
        return false;
    }
    return true;
}

struct finished_t
{
    u8*  into{nullptr}; // a read() that finished, if one did
    bool ok{false};
};

/* A finished read goes into the page cache, or is handed back */
inline finished_t poll()
{
    using namespace detail;
    if(!g_stream_done)
        return {};
    g_stream_done = false;
    if(u8* into = std::exchange(g_stream_into, nullptr))
    {
        DCInvalidateRange(into, g_stream_len);
        bool const ok    = g_stream_result >= 0;
        auto*      state = std::exchange(g_stream_state, nullptr);
        g_stream_busy    = false;
        if(!state)
            return {into, ok};
        *state = ok ? read_state_t::done : read_state_t::failed;
        return {};
    }
    if(g_stream_result >= 0)
    {
        DCInvalidateRange(g_stream_buf, g_stream_len);
        for(u32 at = 0; at < g_stream_len; at += kPageSize)
        {
            u32 const va = g_stream_va + at;
            {
                PPCIrqState const irqs = PPCIrqLockByMsr();
                if(g_cache.sets && va - g_cache.base < g_cache.span && !cached(va))
                    cache_put(va, g_stream_buf + at, true);
                PPCIrqUnlockByMsr(irqs);
            }
            if(page_mapped(va))
                continue;
            u32 const idx   = alloc_frame();
            u8*       frame = g_pool + idx * kPageSize;
            memcpy(frame, g_stream_buf + at, kPageSize);
            g_frame_pte[idx] = map_page(va, virt_to_phys(frame));
            g_frame_va[idx]  = va;
        }
    }
    g_stream_busy = false;
    return {};
}

inline void unmap(mapping const& m)
{
    if(!m)
        return;
    u32 const base = reinterpret_cast<u32>(m.base);
    for(u32 i = 0; i < detail::kMaxRegions; i++)
    {
        auto& r = detail::g_regions[i];
        if(!r.active || r.base != base)
            continue;
        u32 const rounded = detail::align_up(r.size);
        detail::free_region_frames(r.base, r.size);
        detail::g_va.free(r.base, rounded);
        if(r.aram)
            detail::g_aram.free(r.aram_off, rounded);
        if(detail::g_cache.sets && detail::g_cache.base == r.base)
        {
            auto const gone = std::exchange(detail::g_cache, {});
            detail::g_aram.free(gone.aram_off, gone.size);
            ::free(gone.pages);
            ::free(gone.buf);
        }
        for(u32 s = 0; s < r.span_count; s++)
            detail::g_aram.free(r.spans[s].aram_off, r.spans[s].size);
        if(r.fd >= 0)
            ::close(r.fd);
        r = {};
        break;
    }
}

/* Promote [off, off+size) of a disc-paged mapping into ARAM, so its pages
 * fault in by DMA instead of a DVD seek. For files too large to stage whole:
 * stage what the CPU keeps walking, let the rest page off the disc. False if
 * ARAM or the span table is full. */
inline bool stage(mapping const& m, u32 off, u32 size)
{
    if(!m || !size || off >= m.size)
        return false;
    u32 const base = reinterpret_cast<u32>(m.base);
    for(u32 i = 0; i < detail::kMaxRegions; i++)
    {
        auto& r = detail::g_regions[i];
        if(!r.active || r.base != base)
            continue;
        if(r.aram)
            return true; // the whole file is in ARAM already
        if((!r.dvd && r.fd < 0) || r.span_count == detail::kMaxSpans)
            return false;
        u32 const start = off & ~(detail::kPageSize - 1);
        u32 const end =
            detail::align_up((off + size < r.size) ? off + size : r.size);
        u32 const len  = end - start;
        u32 const aoff = detail::g_aram.alloc(len);
        if(!aoff)
            return false;
        // The disc image ends 32B-aligned, not page-aligned
        u32 const avail = r.size - start;
        if(!detail::stage_to_aram(
               r.fd >= 0 ? start : r.disc_off + start,
               len < avail ? len : avail,
               aoff,
               r.fd >= 0 ? &r : nullptr))
        {
            detail::g_aram.free(aoff, len);
            return false;
        }
        r.spans[r.span_count++] = {start, len, aoff};
        return true;
    }
    return false;
}

/* The rest of ARAM as a cache for a mapping's pages, until it is unmapped */
inline bool cache(mapping const& m)
{
    using namespace detail;
    auto const* r = region_of(m);
    if(!r || r->aram || g_cache.sets)
        return false;
    u32 largest = 0;
    for(u32 i = 0; i < g_aram.n; i++)
        largest = std::max(largest, g_aram.h[i].size);
    cache_t   out;
    u32 const sets = largest / kPageSize / kCacheWays;
    if(!sets)
        return false;
    out.size  = sets * kCacheWays * kPageSize;
    out.base  = r->base;
    out.span  = align_up(r->size);
    out.pages = static_cast<u32*>(calloc(sets * kCacheWays, sizeof(u32)));
    out.buf   = static_cast<u8*>(memalign(32, kCacheRead));
    if(!out.pages || !out.buf)
    {
        ::free(out.pages);
        ::free(out.buf);
        return false;
    }
    out.aram_off = g_aram.alloc(out.size);
    out.sets     = sets;
    PPCIrqState const irqs = PPCIrqLockByMsr();
    g_cache                = out;
    PPCIrqUnlockByMsr(irqs);
    return true;
}

/* Read a part ahead into cache(), as far as there is room; the bytes that went
 * in */
inline u32 warm(mapping const& m, u32 off, u32 size)
{
    using namespace detail;
    auto const* r = region_of(m);
    if(!r || g_cache.base != r->base || !g_cache.sets)
        return 0;
    constexpr u32 kChunk = 0x8000;
    u8* const     buf    = static_cast<u8*>(memalign(32, kChunk));
    if(!buf)
        return 0;
    u32 const start = off & ~(kPageSize - 1), end = std::min(off + size, r->size);
    u32       kept  = 0;
    for(u32 at = start; at < end; at += kChunk)
    {
        u32 const len = std::min(kChunk, r->size - at);
        if(r->fd >= 0)
            file_read(*r, buf, len, at);
        else
            dvd::detail::read_at(buf, (len + 31) & ~31u, r->disc_off + at);
        DCFlushRange(buf, kChunk);
        for(u32 page = 0; page < len && at + page < end; page += kPageSize)
        {
            PPCIrqState const irqs = PPCIrqLockByMsr();
            if(!cached(r->base + at + page) && cache_put(r->base + at + page, buf + page, false))
                kept += kPageSize;
            PPCIrqUnlockByMsr(irqs);
        }
        if(g_stage_progress)
            g_stage_progress(std::min(at + kChunk, end) - start, end - start);
    }
    ::free(buf);
    return kept;
}

/* ARAM bytes still free for stage()/map() */
inline void set_stage_progress(detail::progress_fn fn)
{
    detail::g_stage_progress = fn;
}

inline u32 aram_free()
{
    return detail::g_aram.free_bytes();
}

/* A part of ARAM for something other than maps; 0 if there is none so big */
inline u32 aram_take(u32 size)
{
    detail::ensure_init();
    return detail::g_aram.alloc(detail::align_up(size));
}

inline void aram_give_back(u32 at, u32 size)
{
    detail::g_aram.free(at, detail::align_up(size));
}

/* Between RAM and ARAM, 32-byte aligned; the RAM is in no cache. In parts, as
 * the pager uses the same DMA and interrupts have to wait for each */
inline void aram_copy(u32 direction, void* ram, u32 aram, u32 size)
{
    for(u32 at = 0; at < size; at += detail::kPageSize)
    {
        PPCIrqState const irqs = PPCIrqLockByMsr();
        AR_StartDMA(
            direction, detail::virt_to_phys(static_cast<u8*>(ram) + at),
            aram + at, std::min(detail::kPageSize, size - at));
        while(AR_GetDMAStatus())
            ;
        PPCIrqUnlockByMsr(irqs);
    }
}

/* Page faults serviced since the last full unmap -- instrumentation. */
inline u32 fault_count()
{
    return detail::g_fault_count;
}

/* A pinned, physically-contiguous view of a window sub-range, for GX/DMA. */
struct locked_region
{
    u8* ptr = nullptr; // contiguous cached CPU pointer (use for CPU + as a
                       // TPL/GX source: GX's virtual->physical works on this,
                       // unlike the window VA). The original window addresses
                       // also stay valid (now 1:1-backed).
    u32 phys = 0;      // physical base for GX/DMA
    u32 size = 0;      // page-rounded length

    explicit operator bool() const
    {
        return ptr != nullptr;
    }
};

/* Pin only the sub-range [addr, addr+len) that GX/DMA needs: fault it in, copy
 * it into a contiguous 32-byte-aligned resident buffer, and remap those window
 * pages 1:1 to it (existing window pointers stay valid and become contiguous +
 * non-evictable). The rest of the mapping stays demand-paged. Page-rounded.
 * Feed GX with `phys`; access via `ptr`. munlock to release. */
inline locked_region pin(void* addr, u32 len)
{
    u32 const start = reinterpret_cast<u32>(addr) & ~(detail::kPageSize - 1);
    u32 const end   = detail::align_up(reinterpret_cast<u32>(addr) + len);
    u32 const n     = end - start;

    int const slot = detail::find_free_lock();
    if(slot < 0)
        return {};
    // Page-aligned: the 1:1 remap maps whole pages, so buf must start on a
    // page.
    u8* buf = static_cast<u8*>(memalign(detail::kPageSize, n));
    if(!buf)
        return {};

    // Read the range through the window (faults pages in) into the contiguous
    // buf.
    memcpy(
        buf, reinterpret_cast<void const*>(static_cast<uintptr_t>(start)), n);
    // Drop the scattered pool frames, then remap the window 1:1 onto buf.
    detail::free_region_frames(start, n);
    for(u32 i = 0; i < n; i += detail::kPageSize)
        detail::map_page(start + i, detail::virt_to_phys(buf + i));
    DCFlushRange(buf, n); // GX/DMA read physical RAM

    detail::g_locks[slot] = {true, start, n, buf};
    return {buf, detail::virt_to_phys(buf), n};
}

/* Release a lock taken by mlock(): drop the 1:1 mapping (so the range re-pages
 * from its backing on next access) and free the contiguous buffer. */
inline void unpin(void* addr)
{
    u32 const start = reinterpret_cast<u32>(addr) & ~(detail::kPageSize - 1);
    for(u32 i = 0; i < detail::kMaxRegions; i++)
    {
        auto& l = detail::g_locks[i];
        if(!l.active || l.base != start)
            continue;
        for(u32 off = 0; off < l.size; off += detail::kPageSize)
            detail::clear_pte(l.base + off);
        free(l.buf);
        l.active = false;
        return;
    }
}

/* ----------------------------------------------------------- development tests
 * Exercise the VM directly; not part of the asset path. */
namespace test {

/* PTE Referenced bit for a resident window page: 1 if the hardware has set R
 * since the page was mapped, 0 if not, -1 if the page isn't resident. Used to
 * check whether R-bit-driven clock-LRU is effective on this implementation. */
inline int page_referenced(void* va)
{
    u32 const a = reinterpret_cast<u32>(va) & ~(detail::kPageSize - 1);
    for(u32 i = 0; i < detail::kPoolPages; i++)
        if(detail::g_frame_va[i] == a && detail::g_frame_pte[i])
            return (detail::g_frame_pte[i]->lo & detail::kPteRef) ? 1 : 0;
    return -1;
}

/* Behavioural LRU check: fill the pool, then access a wave of new pages while
 * re-touching page 0 ("hot") each round. Clock-LRU keeps page 0 (R freshly set)
 * and evicts the cold pages; plain FIFO would evict page 0 (oldest-loaded).
 * Pass = hot page still resident AND a cold page evicted. */
inline bool lru(char const* name)
{
    auto m = gekko::vmem::map(name);
    if(!m)
        return false;
    u32 const pages = m.size / detail::kPageSize;
    u32 const N     = detail::kPoolPages;
    if(pages < 2 * N)
    {
        gekko::vmem::unmap(m);
        return false; // need more pages than the pool to force eviction
    }
    auto* w  = reinterpret_cast<volatile u8*>(m.base);
    auto  rd = [&](u32 p) { (void)w[p * detail::kPageSize]; };

    for(u32 i = 0; i < N; i++) // fill the pool (page 0 = hot)
        rd(i);
    for(u32 i = 0; i < N;
        i++) // wave of new pages, re-touching page 0 each round
    {
        rd(0);
        rd(N + i);
    }

    bool const hot_resident = page_referenced(m.base) != -1;
    bool const cold_evicted = page_referenced(m.base + detail::kPageSize) == -1;
    gekko::vmem::unmap(m);
    return hot_resident && cold_evicted;
}

inline mapping map_ram(u8* src, u32 size)
{
    detail::ensure_init();
    int const slot = detail::find_free_region();
    if(slot < 0)
        return {};
    u32 const base = detail::g_va.alloc(detail::align_up(size));
    if(!base)
        return {};
    detail::g_regions[slot] = {true, false, base, size, src, 0, false, 0};
    return {reinterpret_cast<u8*>(static_cast<uintptr_t>(base)), size};
}

/* In-RAM backing: prove fault -> fix -> resume. */
inline bool ram(u32* fault_count_out = nullptr)
{
    using namespace detail;
    constexpr u32 N   = 0x4000; // 16KB = 4 pages
    u8*           src = static_cast<u8*>(memalign(kPageSize, N));
    for(u32 i = 0; i < N; i++)
        src[i] = static_cast<u8>(i * 7 + 3);
    DCFlushRange(src, N);

    auto  m  = map_ram(src, N);
    auto* w  = reinterpret_cast<volatile u8*>(m.base);
    bool  ok = m && !g_failed;
    for(u32 i = 0; ok && i < N; i += 0x111)
        if(w[i] != static_cast<u8>(i * 7 + 3))
            ok = false;
    if(fault_count_out)
        *fault_count_out = g_fault_count;
    gekko::vmem::unmap(m);
    return ok;
}

/* DVD-backed: map a disc file and verify windowed reads match its bytes. */
inline bool dvd(char const* name, u32* fault_count_out = nullptr)
{
    std::vector<u8> ref;
    if(!dvd::read_file(name, ref))
        return false;

    auto m = gekko::vmem::map(name);
    if(!m)
        return false;
    auto* w  = reinterpret_cast<volatile u8*>(m.base);
    bool  ok = true;
    for(u32 i = 0; i < ref.size(); i += 0x123)
        if(w[i] != ref[i])
        {
            ok = false;
            break;
        }
    if(fault_count_out)
        *fault_count_out = detail::g_fault_count;
    gekko::vmem::unmap(m);
    return ok && !detail::g_failed;
}

} // namespace test

} // namespace platform::file::gekko::vmem
