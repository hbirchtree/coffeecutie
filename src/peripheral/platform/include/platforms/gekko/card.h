#pragma once

/* Reads a file on an SD card straight from its sectors. libfat takes every
 * read through a few 32 KB cache pages, and walks the file's clusters from the
 * start for each step back. */

#include <ogc/disc_io.h>
#include <gctypes.h>
#include <ogc/exi.h>
#include <ogc/lwp_watchdog.h>
#include <sdcard/card_cmn.h>
#include <sdcard/card_io.h>
#include <string.h>

#include <algorithm>
#include <vector>

namespace platform::file::gekko::card {

inline DISC_INTERFACE const* g_device = nullptr; // what sd:/ is mounted from

inline int g_channel = 0;
inline u32 g_mhz     = 16;

/* What reading has cost so far */
inline u32 g_sectors_read = 0;
inline u64 g_read_ticks   = 0;
inline u32 g_errors       = 0;

constexpr u32 kSector = 512;

/* Where a file lies: runs of sectors, in order */
struct extent_t
{
    u32 file_sector;
    u32 card_sector;
    u32 count;
};

/* libogc leaves cards at 16 MHz; most take twice that */
inline void set_speed(u32 mhz)
{
    sdgecko_setSpeed(g_channel, mhz == 32 ? EXI_SPEED32MHZ : EXI_SPEED16MHZ);
    g_mhz = mhz;
}

/* A read that fails halfway leaves the card sending, deaf to the next one */
inline void restart(u32 mhz)
{
    g_device->shutdown();
    g_device->startup();
    set_speed(mhz);
}

/* Each sector has a checksum, so bad ones are known and read again */
inline bool read_card(u32 sector, u32 count, u8* into)
{
    constexpr u32 tries = 8, tries_fast = 3;
    for(u32 i = 0; i < tries; i++)
    {
        if(g_device->readSectors(sector, count, into))
            return true;
        g_errors++;
        restart(i + 1 < tries_fast ? g_mhz : 16);
    }
    return false;
}

namespace detail {

inline u8 g_sector[kSector] __attribute__((aligned(32)));

inline u32 le16(u8 const* p)
{
    return p[0] | p[1] << 8;
}

inline u32 le32(u8 const* p)
{
    return le16(p) | le16(p + 2) << 16;
}

} // namespace detail

/* `start_cluster` is st_ino, as libfat gives it. Empty if this isn't FAT32 */
inline std::vector<extent_t> locate(u32 start_cluster, u32 size)
{
    using namespace detail;
    u8* const s    = g_sector;
    auto      load = [s](u32 sector) {
        return read_card(sector, 1, s);
    };
    if(!g_device || !load(0))
        return {};
    u32 volume = 0;
    if(memcmp(s + 0x52, "FAT32", 5) != 0)
    {
        volume = le32(s + 0x1BE + 8);
        if(le16(s + 510) != 0xAA55 || !load(volume) ||
           memcmp(s + 0x52, "FAT32", 5) != 0)
            return {};
    }
    u32 const per_cluster = s[13];
    u32 const table       = volume + le16(s + 14);
    u32 const data        = table + s[16] * le32(s + 36);
    if(le16(s + 11) != kSector || !per_cluster)
        return {};

    std::vector<extent_t> out;
    u32 const             total  = (size + kSector - 1) / kSector;
    u32                   loaded = 0, cluster = start_cluster;
    for(u32 at = 0; at < total; at += per_cluster)
    {
        if(cluster < 2 || cluster >= 0x0FFFFFF7)
            return {};
        u32 const card  = data + (cluster - 2) * per_cluster;
        u32 const count = std::min(per_cluster, total - at);
        if(!out.empty() && out.back().card_sector + out.back().count == card)
            out.back().count += count;
        else
            out.push_back({at, card, count});
        u32 const sector = table + cluster / (kSector / 4);
        if(sector != loaded && !load(sector))
            return {};
        loaded  = sector;
        cluster = le32(s + cluster % (kSector / 4) * 4) & 0x0FFFFFFF;
    }
    return out;
}

/* Whole sectors */
inline bool read_sectors(
    std::vector<extent_t> const& file, u32 sector, u32 count, u8* into)
{
    auto it = std::upper_bound(
        file.begin(), file.end(), sector, [](u32 at, extent_t const& e) {
            return at < e.file_sector;
        });
    if(it == file.begin())
        return false;
    for(--it; count && it != file.end(); ++it)
    {
        u32 const skip = sector - it->file_sector;
        if(skip >= it->count)
            return false;
        u32 const n = std::min(count, it->count - skip);
        u64 const start = gettime();
        if(!read_card(it->card_sector + skip, n, into))
            return false;
        g_read_ticks += gettime() - start;
        g_sectors_read += n;
        into += n * kSector;
        sector += n;
        count -= n;
    }
    return !count;
}

/* Any range. No locks and no interrupts, so a fault handler can use it; one at
 * a time */
inline bool read(
    std::vector<extent_t> const& file, u32 off, u32 len, u8* into)
{
    using detail::g_sector;
    auto part = [&](u32 skip, u32 n) {
        if(!read_sectors(file, off / kSector, 1, g_sector))
            return false;
        memcpy(into, g_sector + skip, n);
        off += n;
        into += n;
        len -= n;
        return true;
    };
    if(u32 const skip = off % kSector; skip && len)
        if(!part(skip, std::min(len, kSector - skip)))
            return false;
    if(u32 const whole = len / kSector)
    {
        if(!read_sectors(file, off / kSector, whole, into))
            return false;
        off += whole * kSector;
        into += whole * kSector;
        len -= whole * kSector;
    }
    return !len || part(0, len);
}

} // namespace platform::file::gekko::card
