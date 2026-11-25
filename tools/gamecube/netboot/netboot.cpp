/* GCNetboot: fetches a DOL from the test rig's host over the broadband
 * adapter and runs it, so new builds reach the console without swapping SD
 * cards. Booted from Swiss or similar; the host runs serve.py.
 *
 * The host is named in sd:/netboot.txt as "address:port", else built in with
 * GC_NETBOOT_HOST, else found by a UDP broadcast. Status goes to the screen,
 * for the rig's capture card. */

#include <fat.h>
#include <gccore.h>
#include <network.h>
#include <sdcard/gcsd.h>

#include <fmt/format.h>

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

extern "C" {
void            netboot_stub(u32 const* jobs, u32 count, u32 entry);
extern u8 const netboot_stub_end[];
}

namespace {

constexpr u16  kDiscoveryPort = 27791;
constexpr char kAsk[]         = "BGXNETBOOT?";
constexpr char kAnswer[]      = "BGXNETBOOT!";
// Kept out of the heap: the stub, its jobs, and the DOL as it arrives
constexpr u32 kReserve  = 12u << 20;
constexpr u32 kStubArea = 4096;

/* On screen, and to the debug UART (Dolphin's OSREPORT) */
void say(std::string const& line)
{
    fmt::print("{}\n", line);
    fflush(stdout);
    SYS_Report("netboot: %s\n", line.c_str());
}

void wait_frames(u32 n)
{
    while(n--)
        VIDEO_WaitVSync();
}

void start_video()
{
    VIDEO_Init();
    GXRModeObj* mode = VIDEO_GetPreferredMode(nullptr);
    void*       xfb  = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
    console_init(
        xfb,
        20,
        20,
        mode->fbWidth,
        mode->xfbHeight,
        mode->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(mode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    wait_frames(2);
}

u32 rd_be32(u8 const* p)
{
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}

std::optional<sockaddr_in> parse_host(std::string text)
{
    while(!text.empty() &&
          (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    auto const colon = text.find(':');
    if(colon == std::string::npos)
        return std::nullopt;
    sockaddr_in host{};
    host.sin_family      = AF_INET;
    host.sin_port        = htons(std::stoi(text.substr(colon + 1)));
    host.sin_addr.s_addr = inet_addr(text.substr(0, colon).c_str());
    return host;
}

/* sd:/netboot.txt, off an SD2SP2 or a card-slot adapter */
std::optional<sockaddr_in> configured_host()
{
    if(!fatMountSimple("sd", &__io_gcsd2) &&
       !fatMountSimple("sd", &__io_gcsda) && !fatMountSimple("sd", &__io_gcsdb))
        return std::nullopt;
    FILE* f = fopen("sd:/netboot.txt", "r");
    if(!f)
        return std::nullopt;
    char       line[128]{};
    bool const got = fgets(line, sizeof(line), f) != nullptr;
    fclose(f);
    return got ? parse_host(line) : std::nullopt;
}

/* Ask on the LAN until a host answers with its TCP port */
std::optional<sockaddr_in> discover_host(u32 seconds)
{
    s32 const s = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(s < 0)
        return std::nullopt;
    u32 yes = 1;
    net_setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    // Any port of ours: the host answers whichever asked
    sockaddr_in local{};
    local.sin_family = AF_INET;
    net_bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local));

    sockaddr_in all{};
    all.sin_family      = AF_INET;
    all.sin_port        = htons(kDiscoveryPort);
    all.sin_addr.s_addr = INADDR_BROADCAST;
    for(u32 tick = 0; tick < seconds * 10; tick++)
    {
        if(tick % 10 == 0)
            net_sendto(
                s,
                kAsk,
                sizeof(kAsk) - 1,
                0,
                reinterpret_cast<sockaddr*>(&all),
                sizeof(all));
        char        reply[64]{};
        sockaddr_in from{};
        socklen_t   from_len = sizeof(from);
        s32 const   got      = net_recvfrom(
            s,
            reply,
            sizeof(reply) - 1,
            MSG_DONTWAIT,
            reinterpret_cast<sockaddr*>(&from),
            &from_len);
        if(got > s32(sizeof(kAnswer)) &&
           std::memcmp(reply, kAnswer, sizeof(kAnswer) - 1) == 0)
        {
            net_close(s);
            from.sin_port = htons(std::atoi(reply + sizeof(kAnswer)));
            return from;
        }
        wait_frames(6);
    }
    net_close(s);
    return std::nullopt;
}

void put_be32(u8* p, u32 v)
{
    p[0] = u8(v >> 24);
    p[1] = u8(v >> 16);
    p[2] = u8(v >> 8);
    p[3] = u8(v);
}

/* The DOL into `into`, over UDP: lwIP's TCP here takes a segment per delayed
 * ACK. Windows of blocks are asked for, and what's missing asked again */
std::optional<u32> download(sockaddr_in const& host, u8* into, u32 room)
{
    constexpr u32 kBlock = 1024, kWindow = 16;
    s32 const     s = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(s < 0)
        return std::nullopt;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    net_bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local));
    auto* to  = reinterpret_cast<sockaddr*>(const_cast<sockaddr_in*>(&host));
    auto  ask = [&](char const* what, u32 offset, u32 count) {
        u8 msg[10]{};
        std::memcpy(msg, what, 4);
        put_be32(msg + 4, offset);
        msg[8] = u8(count >> 8);
        msg[9] = u8(count);
        net_sendto(s, msg, sizeof(msg), 0, to, sizeof(host));
    };

    u32                size = 0;
    std::vector<bool>  have;
    u32                next = 0, shown = 0, quiet = 0;
    u8                 packet[8 + kBlock];
    std::optional<u32> out;
    for(u32 tries = 0; tries < 2000;)
    {
        if(!size)
            ask("BGXS", 0, 0);
        else
        {
            // From the first block not here, a window's worth
            while(next < have.size() && have[next])
                next++;
            if(next == have.size())
            {
                ask("BGXK", 0, 0);
                out = size;
                break;
            }
            ask("BGXG", next * kBlock, kWindow);
        }
        tries++;
        // Take what comes until the window is in, or the line goes quiet
        u32 const window_end =
            size ? std::min<u32>(next + kWindow, u32(have.size())) : 0;
        auto window_in = [&] {
            for(u32 i = next; i < window_end; i++)
                if(!have[i])
                    return false;
            return true;
        };
        for(quiet = 0; quiet < 3 && !(size && window_in());)
        {
            s32 const got = net_recvfrom(
                s, packet, sizeof(packet), MSG_DONTWAIT, nullptr, nullptr);
            if(got < 8)
            {
                quiet++;
                VIDEO_WaitVSync();
                continue;
            }
            quiet = 0;
            if(std::memcmp(packet, "BGXZ", 4) == 0 && !size)
            {
                size = rd_be32(packet + 4);
                if(size > room || !size)
                {
                    say(fmt::format(
                        "DOL is {} KiB, room for {}",
                        size / 1024,
                        room / 1024));
                    net_close(s);
                    return std::nullopt;
                }
                have.assign((size + kBlock - 1) / kBlock, false);
                break;
            }
            if(std::memcmp(packet, "BGXD", 4) != 0 || !size)
                continue;
            u32 const offset = rd_be32(packet + 4);
            u32 const index  = offset / kBlock;
            u32 const len    = u32(got) - 8;
            if(offset % kBlock || index >= have.size() || offset + len > size)
                continue;
            std::memcpy(into + offset, packet + 8, len);
            if(!have[index])
                tries = 0;
            have[index] = true;
        }
        if(size && next * kBlock - shown >= (1u << 20))
        {
            shown = next * kBlock;
            say(fmt::format("  {} of {} KiB", shown / 1024, size / 1024));
        }
    }
    net_close(s);
    return out;
}

struct job_t
{
    u32 dst, src, len;
};

/* Sections into jobs for the stub; none may land in the reserved area */
std::optional<std::pair<std::vector<job_t>, u32>> plan(
    u8 const* dol, u32 size, u32 reserved_lo, u32 reserved_hi)
{
    if(size < 0x100)
        return std::nullopt;
    std::vector<job_t> jobs;
    for(u32 i = 0; i < 18; i++)
    {
        u32 const off  = rd_be32(dol + i * 4);
        u32 const addr = rd_be32(dol + 0x48 + i * 4);
        u32 const len  = rd_be32(dol + 0x90 + i * 4);
        if(!len)
            continue;
        if(off + len > size || addr < 0x80000000u ||
           (addr < reserved_hi && addr + len > reserved_lo))
            return std::nullopt;
        jobs.push_back(
            {addr, u32(reinterpret_cast<uintptr_t>(dol)) + off, len});
    }
    return std::pair{jobs, rd_be32(dol + 0xE0)};
}

[[noreturn]] void run(std::vector<job_t> const& jobs, u32 entry, u8* area)
{
    u32 const stub_len =
        u32(netboot_stub_end - reinterpret_cast<u8 const*>(&netboot_stub));
    u8*   code  = area;
    auto* table = reinterpret_cast<job_t*>(area + ((stub_len + 31) & ~31u));
    std::memcpy(code, reinterpret_cast<void const*>(&netboot_stub), stub_len);
    std::memcpy(table, jobs.data(), jobs.size() * sizeof(job_t));
    DCFlushRange(area, kStubArea);
    ICInvalidateRange(area, kStubArea);
    VIDEO_SetBlack(true);
    VIDEO_Flush();
    wait_frames(2);
    IRQ_Disable();
    reinterpret_cast<void (*)(u32 const*, u32, u32)>(code)(
        reinterpret_cast<u32 const*>(table), u32(jobs.size()), entry);
    for(;;)
        ;
}

} // namespace

int main()
{
    // Before anything allocates: the top of memory is ours
    auto* const top  = static_cast<u8*>(SYS_GetArena1Hi());
    auto* const area = reinterpret_cast<u8*>(
        (reinterpret_cast<uintptr_t>(top) - kReserve) & ~uintptr_t(31));
    SYS_SetArena1Hi(area);
    u8* const payload = area + kStubArea;
    u32 const room    = u32(top - payload);

    start_video();
    say("GCNetboot");
    say("Bringing up the broadband adapter...");
    char ip[16]{}, mask[16]{}, gw[16]{};
    while(if_config(ip, mask, gw, true, 20) < 0)
    {
        say("  no network, retrying");
        wait_frames(120);
    }
    say(fmt::format("  {} (gateway {})", ip, gw));

    auto pinned = configured_host();
    if(pinned)
        say("Host from sd:/netboot.txt");
#if defined(GC_NETBOOT_HOST)
    else if((pinned = parse_host(GC_NETBOOT_HOST)))
        say("Host built in");
#endif
    for(;;)
    {
        auto host = pinned;
        if(!host)
        {
            say("Looking for a host...");
            host = discover_host(10);
        }
        if(!host)
            continue;
        say(fmt::format(
            "Fetching from {}:{}",
            inet_ntoa(host->sin_addr),
            ntohs(host->sin_port)));
        auto const size = download(*host, payload, room);
        if(!size)
        {
            say("  failed, trying again");
            wait_frames(120);
            continue;
        }
        auto const jobs = plan(
            payload,
            *size,
            u32(reinterpret_cast<uintptr_t>(area)),
            u32(reinterpret_cast<uintptr_t>(top)));
        if(!jobs)
        {
            say("  not a DOL this can load, trying again");
            wait_frames(120);
            continue;
        }
        say(fmt::format("  {} KiB, starting", *size / 1024));
        run(jobs->first, jobs->second, area);
    }
}
