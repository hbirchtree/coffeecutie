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
#include <array>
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

/* The card on the bus by itself: the library takes twice as long a word as the
 * bus does, and adds the checksum up afterwards */
struct bus_t
{
    bus_t()
        : regs(reinterpret_cast<u32 volatile*>(0xCC006800) + g_channel * 5)
    {
        m_held = EXI_LockSync(g_channel, EXI_DEVICE_0);
        m_open = m_held && EXI_Select(
                               g_channel, EXI_DEVICE_0,
                               g_mhz == 32 ? EXI_SPEED32MHZ : EXI_SPEED16MHZ);
    }
    ~bus_t()
    {
        if(m_open)
            EXI_Deselect(g_channel);
        if(m_held)
            EXI_Unlock(g_channel);
    }

    explicit operator bool() const
    {
        return m_open;
    }

    void start(u32 out, u32 bytes)
    {
        regs[4] = out;
        regs[3] = (bytes - 1) << 4 | EXI_READWRITE << 2 | 1;
    }
    u32 finish()
    {
        while(regs[3] & 1)
            ;
        return regs[4];
    }
    u8 byte(u8 out = 0xff)
    {
        start(out << 24 | 0xffffff, 1);
        return finish() >> 24;
    }

    /* Its answer, or 0xff for none. Reads stop with a byte that isn't one */
    u8 command(u8 index, u32 argument, bool stuffed = false)
    {
        byte();
        u8 const bytes[5]{
            static_cast<u8>(0x40 | index), static_cast<u8>(argument >> 24),
            static_cast<u8>(argument >> 16), static_cast<u8>(argument >> 8),
            static_cast<u8>(argument)};
        u8 sum = 0;
        for(u8 const b : bytes)
        {
            byte(b);
            for(u32 bit = 0; bit < 8; bit++)
                sum = sum << 1 ^ (((b << bit ^ sum) & 0x80) ? 0x12 : 0);
        }
        byte(sum | 1);
        if(stuffed)
            byte();
        u8 answer = 0xff;
        for(u32 i = 0; i < 16 && answer & 0x80; i++)
            answer = byte();
        return answer;
    }

    /* Waits while the card sends `idle` */
    u8 after(u8 idle)
    {
        u64 const began = gettime();
        u8        got;
        while((got = byte()) == idle && ticks_to_millisecs(gettime() - began) < 1000)
            ;
        return got;
    }

    bool sector(u8* into)
    {
        if(after(0xff) != 0xfe)
            return false;
        u16 sum = 0;
        u32 got;
        start(~0u, 4);
        for(u32 i = 0; i < kSector / 4; i++)
        {
            got = finish();
            start(~0u, i + 1 < kSector / 4 ? 4 : 2);
            memcpy(into + i * 4, &got, 4);
            sum = sum << 8 ^ kSums[sum >> 8 ^ got >> 24];
            sum = sum << 8 ^ kSums[sum >> 8 ^ (got >> 16 & 0xff)];
            sum = sum << 8 ^ kSums[sum >> 8 ^ (got >> 8 & 0xff)];
            sum = sum << 8 ^ kSums[sum >> 8 ^ (got & 0xff)];
        }
        return finish() >> 16 == sum;
    }

    bool read(u32 sector_no, u32 count, u8* into)
    {
        bool const bytes = sdgecko_getAddressingType(g_channel) == CARD_IO_BYTE_ADDRESSING;
        if(command(18, bytes ? sector_no * kSector : sector_no) != 0)
            return false;
        bool good = true;
        for(u32 i = 0; i < count && good; i++)
            good = sector(into + i * kSector);
        return !(command(12, 0, true) & 0x80) && after(0) == 0xff && good;
    }

  private:
    static constexpr auto kSums = [] {
        std::array<u16, 256> out{};
        for(u32 i = 0; i < 256; i++)
        {
            u16 sum = i << 8;
            for(u32 bit = 0; bit < 8; bit++)
                sum = sum << 1 ^ (sum & 0x8000 ? 0x1021 : 0);
            out[i] = sum;
        }
        return out;
    }();

    u32 volatile* const regs;
    bool                m_held{false}, m_open{false};
};

/* Each sector has a checksum, so bad ones are known and read again */
inline bool read_card(u32 sector, u32 count, u8* into)
{
    constexpr u32 tries = 8, tries_fast = 3;
    for(u32 i = 0; i < tries; i++)
    {
        if(i == 0 ? bus_t().read(sector, count, into)
                  : g_device->readSectors(sector, count, into))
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
