#include <coffee/gexxo/gexxo_api.h>

#include <gccore.h>
#include <malloc.h>
#include <ogc/lwp.h>
#include <ogc/lwp_watchdog.h> // gettime / millisecs_to_ticks (GP-stall watchdog)
#include <sys/iosupport.h>

#include <array>
#include <cstdio>
#include <cstring>

#include "gecko.h"

/* GameCube VI + GX bring-up. This is the low-level video plumbing the RHI api
 * (gexxo::api::load), the application bootstrap (coffee.cpp) and the comp_app
 * windowing bridge (cog_comp) build on. Reused largely unchanged from the
 * previous Gexxo implementation. */

namespace gekko::console {
void release();
}

namespace gexxo {

namespace {

struct Context
{
    libc_types::u32      currentFb = 0;
    std::array<void*, 2> framebuffer{{nullptr, nullptr}};
    GXRModeObj*          rmode   = nullptr;
    void*                gxFifo  = nullptr;
    bool                 gxReady = false;
    void*                shown   = nullptr; // given to the video last
    bool                 console = false; // framebuffer[0] held for the log
    bool                 ahead   = false;
    void* volatile       drawing = nullptr; // what the GP is still to fill
    u64                  deadline = 0;
};

Context* g_context = nullptr;

/* stdout goes to each of these there is */
devoptab_t const* g_screen_out = nullptr;
devoptab_t const* g_report_out = nullptr;
bool              g_gecko_out  = false;
devoptab_t        g_tee_out;

ssize_t tee_write(_reent* r, void* fd, char const* ptr, size_t len)
{
    if(g_gecko_out) // first: OSReport turns the newlines into \r where they are
        gecko::write(ptr, len);
    g_report_out->write_r(r, fd, ptr, len);
    if(g_screen_out)
        g_screen_out->write_r(r, fd, ptr, len);
    return len;
}

} // namespace

void initialize()
{
    if(g_context)
        return;

    g_context = new Context();

    VIDEO_Init();

    g_context->rmode = VIDEO_GetPreferredMode(nullptr);

    for(int i = 0; i < 2; i++)
        g_context->framebuffer[i] =
            MEM_K0_TO_K1(SYS_AllocateFramebuffer(g_context->rmode));

    VIDEO_Configure(g_context->rmode);
    VIDEO_SetNextFramebuffer(g_context->framebuffer[0]);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();

    if(g_context->rmode->viTVMode & VI_NON_INTERLACE)
        VIDEO_WaitVSync();

    console_init(
        g_context->framebuffer[0],
        20,
        20,
        g_context->rmode->fbWidth,
        g_context->rmode->xfbHeight,
        g_context->rmode->fbWidth * 2);
    gekko::console::release();

    /* stdout and stderr go to Dolphin's OSReport UART, nowhere on hardware,
     * and to a USB Gecko if there is one; only with GEXXO_SCREEN_LOG also to
     * the console, as it would flash over the GX framebuffer */
#if defined(GEXXO_SCREEN_LOG)
    g_screen_out         = devoptab_list[STD_OUT];
    g_context->console   = true;
    g_context->currentFb = 1;
#endif
    SYS_STDIO_Report(true);
    g_gecko_out            = gecko::find();
    g_report_out           = devoptab_list[STD_OUT];
    g_tee_out              = *g_report_out;
    g_tee_out.write_r      = tee_write;
    devoptab_list[STD_OUT] = &g_tee_out;
    devoptab_list[STD_ERR] = &g_tee_out;
    if(g_gecko_out)
        printf("log: to the USB Gecko in slot B\n");
}

void showConsole(bool show)
{
#if defined(GEXXO_SCREEN_LOG)
    if(g_context)
        g_context->console = show;
#else
    (void)show;
#endif
}

void gxInitialize()
{
    static constexpr libc_types::u32 default_fifo_size = 128 * 1024;

    if(!g_context)
        initialize();
    if(g_context->gxReady)
        return;

    g_context->gxFifo = memalign(32, default_fifo_size);
    std::memset(g_context->gxFifo, 0, default_fifo_size);

    GX_Init(g_context->gxFifo, default_fifo_size);

    GXColor clearColor = {0x00, 0x00, 0x00, 0xff};
    GX_SetCopyClear(clearColor, 0x00ffffff);

    auto* rmode = g_context->rmode;

    GX_SetViewport(0, 0, rmode->fbWidth, rmode->efbHeight, 0.f, 1.f);
    auto yscale    = GX_GetYScaleFactor(rmode->efbHeight, rmode->xfbHeight);
    auto xfbHeight = GX_SetDispCopyYScale(yscale);
    GX_SetDispCopySrc(0, 0, rmode->fbWidth, rmode->efbHeight);
    GX_SetDispCopyDst(rmode->fbWidth, xfbHeight);
    GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
    GX_SetFieldMode(
        rmode->field_rendering,
        (rmode->viHeight == rmode->xfbHeight * 2) ? GX_ENABLE : GX_DISABLE);
    GX_SetPixelFmt(GX_PF_RGB8_Z24, GX_ZC_LINEAR);
    GX_SetCullMode(GX_CULL_NONE);

    g_context->gxReady = true;
}

void infiniteLoop()
{
    while(true)
        VIDEO_WaitVSync();
}

/* In the interrupt: the copy is done, so it can be shown */
static void frame_drawn()
{
    void* const drawn = g_context->drawing;
    if(!drawn)
        return;
    g_context->shown = drawn;
    VIDEO_SetNextFramebuffer(drawn);
    VIDEO_Flush();
    g_context->drawing = nullptr;
}

void drawAhead(bool on)
{
    finishFrame();
    g_context->ahead = on;
    GX_SetDrawDoneCallback(on ? frame_drawn : nullptr);
}

void finishFrame()
{
    if(!g_context || !g_context->drawing)
        return;
    while(g_context->drawing && gettime() < g_context->deadline)
        LWP_YieldThread();
    if(!g_context->drawing)
        return;
    printf("gexxo: GP stall, frame not drawn in 2s. Aborting it.\n");
    g_context->drawing = nullptr;
    GX_AbortFrame();
}

void swapBuffers()
{
    if(!g_context)
        return;

    gecko::poll();

    if(g_context->gxReady && g_context->ahead && !g_context->console)
    {
        finishFrame();
        while(g_context->shown &&
              VIDEO_GetCurrentFramebuffer() != g_context->shown)
            VIDEO_WaitVSync();
        void* const into    = g_context->framebuffer[g_context->currentFb];
        g_context->deadline = gettime() + millisecs_to_ticks(2000);
        g_context->drawing  = into;
        GX_CopyDisp(into, GX_TRUE);
        GX_SetDrawDone();
        (++g_context->currentFb) %= 2;
        return;
    }

    if(g_context->gxReady)
    {
        /* GP-stall watchdog: a malformed vertex stream (e.g. a vertex
         * descriptor/format that disagrees with the emitted vertices) leaves
         * the graphics processor waiting for FIFO bytes that never arrive. The
         * blocking GX_DrawDone() would then hang forever with no notification.
         * Wait for the command processor to drain with a deadline instead; on a
         * stall, report it and abort the frame rather than freezing silently.
         */
        GX_Flush();
        u64 const deadline = gettime() + millisecs_to_ticks(2000);
        u8        ov_hi, ov_lo, rd_idle, cmd_idle = 0, brkpt;
        do
        {
            GX_GetGPStatus(&ov_hi, &ov_lo, &rd_idle, &cmd_idle, &brkpt);
        } while(!(cmd_idle && rd_idle) && gettime() < deadline);

        if(!cmd_idle || !rd_idle)
        {
            printf(
                "gexxo: GP stall at swap -- FIFO not drained in 2s. Likely a "
                "vertex descriptor/format that disagrees with the emitted "
                "vertices. Aborting frame.\n");
            GX_AbortFrame();
        }
        /* What was given last must be on screen before the other framebuffer
         * is free; a slow frame finds it there and goes on */
        while(!g_context->console && g_context->shown &&
              VIDEO_GetCurrentFramebuffer() != g_context->shown)
            VIDEO_WaitVSync();
        GX_CopyDisp(g_context->framebuffer[g_context->currentFb], GX_TRUE);
        GX_DrawDone(); // the copy too, or it lands in what is on screen
    }

    if(g_context->console)
    {
        // Rendering goes on in the other framebuffer, out of sight
        VIDEO_WaitVSync();
        g_context->currentFb = 1;
        return;
    }
    g_context->shown = g_context->framebuffer[g_context->currentFb];
    VIDEO_SetNextFramebuffer(g_context->shown);
    VIDEO_Flush();

    (++g_context->currentFb) %= 2;
}

typing::geometry::size_2d<libc_types::i32> framebufferSize()
{
    if(!g_context)
        initialize();
    return {g_context->rmode->fbWidth, g_context->rmode->efbHeight};
}

} // namespace gexxo
