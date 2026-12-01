#pragma once

/* Log lines also go out as UDP datagrams to a host fixed at build time
 * (BLAMGX_NETLOG="address:port"), for hardware where OSReport goes nowhere.
 * Hooks the logger framework; lines before the network is up are kept and
 * sent first. */

#if defined(BLAMGX_NETLOG)

#include <coffee/core/debug/logging.h>
#include <coffee/core/printing/log_interface.h>

#include <network.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace netlog {

namespace detail {

using Coffee::DebugFun::LogInterface;

constexpr size_t kBacklog = 32 * 1024;
constexpr size_t kChunk   = 1024; // per datagram, under the MTU

inline LogInterface               g_next{};
inline s32                        g_socket = -1;
inline sockaddr_in                g_target{};
inline std::array<char, kBacklog> g_backlog{};
inline size_t                     g_backlog_size = 0;
inline bool                       g_sending      = false;

inline void send(char const* ptr, size_t len)
{
    while(len)
    {
        size_t const n = std::min(len, kChunk);
        net_sendto(
            g_socket,
            const_cast<char*>(ptr),
            n,
            0,
            reinterpret_cast<sockaddr*>(&g_target),
            sizeof(g_target));
        ptr += n;
        len -= n;
    }
}

inline void keep(std::string_view text)
{
    size_t const n = std::min(text.size(), kBacklog - g_backlog_size);
    std::memcpy(g_backlog.data() + g_backlog_size, text.data(), n);
    g_backlog_size += n;
}

inline void log(
    libc::io::output_fd       fd,
    std::string_view          tag,
    std::string_view          line,
    semantic::debug::Severity sev,
    libc_types::u32           level,
    libc_types::u32           flags)
{
    g_next.tag(fd, tag, line, sev, level, flags);
    // The network stack may log too; that only goes to the next logger
    if(g_sending)
        return;
    g_sending          = true;
    bool const newline = flags & Coffee::Logging::print_newline;
    if(g_socket < 0)
    {
        keep(line);
        if(newline)
            keep("\n");
    } else
    {
        send(line.data(), line.size());
        if(newline)
            send("\n", 1);
    }
    g_sending = false;
}

} // namespace detail

/* Hook the logger, bring the network up and open the socket. Blocks while
 * DHCP runs */
inline void begin()
{
    using namespace detail;
    if(g_next.tag)
        return;
    g_next = Coffee::DebugFun::GetLogInterface();
    Coffee::DebugFun::SetLogInterface({log});

    std::string_view const target = BLAMGX_NETLOG;
    auto const             colon  = target.find(':');
    if(colon == std::string_view::npos)
        return;
    char host[32] = {};
    std::memcpy(host, target.data(), std::min<size_t>(colon, sizeof(host) - 1));
    g_target.sin_family      = AF_INET;
    g_target.sin_len         = sizeof(g_target);
    g_target.sin_port        = htons(std::atoi(target.data() + colon + 1));
    g_target.sin_addr.s_addr = inet_addr(host);

    char ip[16] = {}, mask[16] = {}, gw[16] = {};
    if(if_config(ip, mask, gw, true, 20) < 0)
        return;
    s32 const sock = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(sock < 0)
        return;
    g_sending = true;
    g_socket  = sock;
    send(g_backlog.data(), g_backlog_size);
    g_backlog_size = 0;
    g_sending      = false;
}

} // namespace netlog

#else

namespace netlog {
inline void begin()
{
}
} // namespace netlog

#endif
