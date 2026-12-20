#include "gecko.h"

#include <debug.h>
#include <gccore.h>
#include <ogc/machine/processor.h>
#include <ogc/usbgecko.h>
#include <platforms/gekko/paged_mmap.h>

#include <string_view>
#include <utility>

/* libogc's stub asks for its transport through these two. Its own for the
 * Gecko stops reading at a pause in a packet if the Gecko can't tell whether
 * there is anything to read, as pico-gecko can't */
struct dbginterface
{
    s32 handle;
    int (*open)(dbginterface*);
    int (*close)(dbginterface*);
    int (*wait)(dbginterface*);
    int (*read)(dbginterface*, void*, int);
    int (*write)(dbginterface*, void const*, int);
};

extern "C" {
dbginterface* usb_init(s32 channel);
dbginterface* tcpip_init(void*, void*, void*, u16);
u32           uip_ipaddr(u8 const*);
char const*   tcp_localip = "";
char const*   tcp_netmask = "";
char const*   tcp_gateway = "";
}

namespace gexxo::gecko {

namespace {

constexpr s32  slot   = EXI_CHANNEL_1;
constexpr char ctrl_c = 3;

bool g_there    = false;
bool g_attached = false;
char g_unread   = 0; // what poll() saw of gdb's first packet

/* One command and its answer, without libogc's EXI: the stub runs in an
 * exception, maybe while that is locked */
u16 exchange(u16 command)
{
    enum
    {
        status,
        dma_address,
        dma_length,
        control,
        data,
    };

    auto* const   exi = reinterpret_cast<u32 volatile*>(0xCC006800 + slot * 20);
    constexpr u32 busy = 1, read_write = 2 << 2, two_bytes = 1 << 4;
    while(exi[control] & busy)
        ;
    u32 const idle = exi[status] & 0x405; // only the interrupt masks
    exi[status]    = idle;
    for(int i = 0; i < 4; i++) // the Gecko is to see it deselected
        (void)exi[status];
    exi[status]  = idle | EXI_SPEED32MHZ << 4 | 1 << 7;
    exi[data]    = u32(command) << 16;
    exi[control] = two_bytes | read_write | busy;
    while(exi[control] & busy)
        ;
    u16 const answer = exi[data] >> 16;
    exi[status]      = idle;
    return answer;
}

int stub_read(dbginterface*, void* to, int size)
{
    auto* out = static_cast<char*>(to);
    for(int i = 0; i < size; i++)
    {
        if(g_unread)
        {
            out[i]   = g_unread;
            g_unread = 0;
            continue;
        }
        u16 got;
        do
            got = exchange(0xA000);
        while(!(got & 0x0800));
        out[i] = static_cast<char>(got);
    }
    return size;
}

int stub_write(dbginterface*, void const* from, int size)
{
    auto const* in = static_cast<u8 const*>(from);
    for(int i = 0; i < size; i++)
        while(!(exchange(0xB000 | in[i] << 4) & 0x0400))
            ;
    return size;
}

/* From here on what would be a crash stops in gdb */
void start_stub()
{
    static bool started = false;
    if(std::exchange(started, true))
        return;
    DEBUG_Init(GDBSTUB_DEVICE_USB, slot);
    platform::file::gekko::vmem::keep_faults();
}

int nothing(dbginterface*)
{
    return 0;
}

int detached(dbginterface*)
{
    g_attached = false;
    return 0;
}

dbginterface g_stub{slot, nothing, detached, nothing, stub_read, stub_write};

} // namespace

bool find()
{
    // Busy for 300 ms after something is first seen in the slot
    while(EXI_ProbeEx(slot) == 0)
        ;
    g_there = usb_isgeckoalive(slot);
    return g_there;
}

static void send_log(char const* ptr, std::size_t len)
{
    if(!g_attached)
    {
        usb_sendbuffer(slot, ptr, len);
        return;
    }
    // $O<hex>#<sum>: text for gdb's console
    constexpr std::string_view digits = "0123456789abcdef";
    while(len)
    {
        char        packet[256];
        std::size_t n    = 0;
        u8          sum  = 0;
        auto const  push = [&](char c) {
            packet[n++] = c;
            sum += c;
        };
        packet[n++] = '$';
        push('O');
        for(; len && n < sizeof(packet) - 5; len--, ptr++)
        {
            push(digits[u8(*ptr) >> 4]);
            push(digits[u8(*ptr) & 15]);
        }
        packet[n]     = '#';
        packet[n + 1] = digits[sum >> 4];
        packet[n + 2] = digits[sum & 15];
        usb_sendbuffer(slot, packet, n + 3);
    }
}

void write(char const* ptr, std::size_t len)
{
    send_log(ptr, len);
    // Lets gdb in between frames too, as while loading; not from within an
    // exception or interrupt, such as the crash dump
    if(mfmsr() & MSR_EE)
        poll();
}

void poll()
{
    char ch;
    while(g_there && usb_recvbuffer(slot, &ch, 1) == 1)
    {
        // Between stops gdb only sends its Ctrl-C and what it acknowledges
        if(ch == '$' && !g_attached)
            g_unread = ch;
        else if(ch != ctrl_c)
            continue;
        start_stub();
        g_attached = true;
        _break();
    }
}

} // namespace gexxo::gecko

dbginterface* usb_init(s32)
{
    return &gexxo::gecko::g_stub;
}

/* For gdb over the network, which isn't used: left to the stub, these take
 * 60 KiB for a network stack of its own */
dbginterface* tcpip_init(void*, void*, void*, u16)
{
    return nullptr;
}

u32 uip_ipaddr(u8 const*)
{
    return 0;
}
