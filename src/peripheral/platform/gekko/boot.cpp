#include <ogc/video.h>
#include <peripherals/identify/system.h>

#include <debug.h>
#include <fat.h>
#include <gccore.h>
#include <platforms/gekko/card.h>
#include <platforms/gekko/dvd.h>
#include <sdcard/gcsd.h>
#include <stdio.h>
#include <stdlib.h>

namespace gekko::console {
static void* xfb = nullptr;

void init()
{
    static GXRModeObj* rmode = nullptr;

    printf("Booting console\n");

    VIDEO_Init();
    rmode = VIDEO_GetPreferredMode(nullptr);
    xfb   = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));

    console_init(
        xfb,
        20,
        20,
        rmode->fbWidth,
        rmode->xfbHeight,
        rmode->fbWidth * VI_DISPLAY_PIX_SZ);

    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if(rmode->viTVMode & VI_NON_INTERLACE)
        VIDEO_WaitVSync();

    // Unbuffered stdout, otherwise output is lost if the program aborts before
    // the buffer flushes (manifests as a blank screen).
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
}

/* Once another framebuffer is shown and written to */
void release()
{
    if(xfb)
        free(MEM_K1_TO_K0(xfb));
    xfb = nullptr;
}

void infinite_loop()
{
    while(true)
        VIDEO_WaitVSync();
}
} // namespace gekko::console

namespace gekko {
void mount_debugger()
{
    DEBUG_Init(GDBSTUB_DEVICE_USB, 0);
    printf("Waiting for debugger to attach...\n");
    _break();
}

/* Whether the card keeps up at 32 MHz */
static void speed_up()
{
    namespace card = platform::file::gekko::card;
    constexpr u32 sectors = 32;
    static u8     data[sectors * card::kSector] __attribute__((aligned(32)));
    card::set_speed(32);
    for(int i = 0; i < 4; i++)
        if(!card::g_device->readSectors(0, sectors, data))
        {
            card::restart(16);
            return;
        }
}

void mount_storage()
{
    setvbuf(stdout, nullptr, _IONBF, 0); // flush each line (debug visibility)
    if(platform::file::gekko::dvd::mount())
    {
        printf("- DVD mounted, assets at dvd:/\n");
    } else
        printf("- DVD mount failed (no disc?)\n");

    // SD2SP2 under the console first, then an adapter in either card slot
    auto& card = platform::file::gekko::card::g_device;
    struct
    {
        DISC_INTERFACE const* device;
        int                   channel;
    } const slots[] = {{&__io_gcsd2, 2}, {&__io_gcsda, 0}, {&__io_gcsdb, 1}};
    for(auto const& slot : slots)
        if(!card && fatMountSimple("sd", slot.device))
        {
            card = slot.device;
            platform::file::gekko::card::g_channel = slot.channel;
        }
    if(card)
    {
        speed_up();
        printf("- SD mounted read/write at sd:/\n");
    } else
        printf("- SD not present (sd:/ unavailable)\n");
}
} // namespace gekko
