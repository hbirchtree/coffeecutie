#pragma once

/* Runs a DOL in place of the running program: its sections are copied by a
 * stub in a reserved area, then it starts with arguments the way libogc's
 * crt0 takes them (the _arg block at entry+4). */

#include <gccore.h>

#include <cstring>
#include <optional>
#include <string>
#include <vector>

extern "C" {
void            dolboot_stub(u32 const* jobs, u32 count, u32 entry);
extern u8 const dolboot_stub_end[];
}

namespace gc_dolboot {

/* Holds the stub, its jobs and the arguments; no job may land in it */
constexpr u32 stub_area   = 4096;
constexpr u32 header_size = 0x100;

struct job_t
{
    u32 dst, src, len;
};

struct section_t
{
    u32 offset, addr, len;
};

inline u32 be32(u8 const* p)
{
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}

/* The text and data sections a DOL header lists, empty ones left out */
inline std::vector<section_t> sections(u8 const* header)
{
    std::vector<section_t> out;
    for(u32 i = 0; i < 18; i++)
        if(u32 const len = be32(header + 0x90 + i * 4))
            out.push_back(
                {be32(header + i * 4), be32(header + 0x48 + i * 4), len});
    return out;
}

inline u32 entry(u8 const* header)
{
    return be32(header + 0xE0);
}

/* Past the last section and the BSS */
inline u32 image_end(u8 const* header)
{
    u32 end = be32(header + 0xD8) + be32(header + 0xDC);
    for(auto const& s : sections(header))
        end = std::max(end, s.addr + s.len);
    return end;
}

/* A whole DOL in memory into jobs; none may land in [reserved_lo, hi) */
inline std::optional<std::vector<job_t>> plan(
    u8 const* dol, u32 size, u32 reserved_lo, u32 reserved_hi)
{
    if(size < header_size)
        return std::nullopt;
    std::vector<job_t> jobs;
    for(auto const& s : sections(dol))
    {
        if(s.offset + s.len > size || s.addr < 0x80000000u ||
           (s.addr < reserved_hi && s.addr + s.len > reserved_lo))
            return std::nullopt;
        jobs.push_back(
            {s.addr, u32(reinterpret_cast<uintptr_t>(dol)) + s.offset, s.len});
    }
    return jobs;
}

namespace detail {

/* The word the new program will have at addr: from the job that writes it,
 * else what is there now (a section left as it is) */
inline u32 word_at(std::vector<job_t> const& jobs, u32 addr)
{
    for(auto const& j : jobs)
        if(addr >= j.dst && addr + 4 <= j.dst + j.len)
            return be32(reinterpret_cast<u8 const*>(j.src + (addr - j.dst)));
    return be32(reinterpret_cast<u8 const*>(addr));
}

} // namespace detail

/* Copies jobs in order, then starts entry with args (argv[0] first) if the
 * DOL takes them. The command line goes right past image_end, where libogc
 * raises the heap above it. area: stub_area bytes, 32-aligned */
[[noreturn]] inline void run(
    std::vector<job_t>              jobs,
    u32                             entry,
    u32                             image_end,
    std::vector<std::string> const& args,
    u8*                             area)
{
    u32 const stub_len =
        u32(dolboot_stub_end - reinterpret_cast<u8 const*>(&dolboot_stub));
    u8* const code     = area;
    u8* const table    = area + ((stub_len + 31) & ~31u);
    u32 const room     = 1024; // jobs
    u8* const args_at  = table + room;
    u32 const args_max = stub_area - u32(args_at - area) - sizeof(__argv);

    std::string cmdline;
    for(auto const& a : args)
        cmdline.append(a).push_back('\0');
    if(cmdline.size() > args_max)
        cmdline.clear();
    // Written even without args, or the last launch's block would be taken
    if(detail::word_at(jobs, entry + 4) == ARGV_MAGIC)
    {
        u32 const cmd_dst = (image_end + 31) & ~31u;
        auto*     block   = reinterpret_cast<__argv*>(args_at);
        u8*       text    = args_at + sizeof(__argv);
        *block            = {};
        if(!cmdline.empty())
        {
            std::memcpy(text, cmdline.data(), cmdline.size());
            block->argvMagic   = ARGV_MAGIC;
            block->commandLine = reinterpret_cast<char*>(cmd_dst);
            block->length      = int(cmdline.size());
            jobs.push_back(
                {cmd_dst,
                 u32(reinterpret_cast<uintptr_t>(text)),
                 u32(cmdline.size())});
        }
        jobs.push_back(
            {entry + 8, u32(reinterpret_cast<uintptr_t>(block)), sizeof(__argv)});
    }
    if(jobs.size() * sizeof(job_t) > room)
        for(;;)
            ;

    std::memcpy(code, reinterpret_cast<void const*>(&dolboot_stub), stub_len);
    std::memcpy(table, jobs.data(), jobs.size() * sizeof(job_t));
    DCFlushRange(area, stub_area);
    ICInvalidateRange(area, stub_area);
    VIDEO_SetBlack(true);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    VIDEO_WaitVSync();
    // Waits out the drive (and a loader's disc emulation), stops the DSP, IRQs off
    SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
    IRQ_Disable();
    reinterpret_cast<void (*)(u32 const*, u32, u32)>(code)(
        reinterpret_cast<u32 const*>(table), u32(jobs.size()), entry);
    for(;;)
        ;
}

} // namespace gc_dolboot
