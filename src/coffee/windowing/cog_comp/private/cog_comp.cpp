#include <coffee/cog_comp/cog_comp.h>

#include <coffee/gexxo/gexxo_api.h>

#include <algorithm>
#include <cstdlib>

#include <ogc/pad.h>

namespace cog {

comp_app::size_2d_t Windowing::size() const
{
    return gexxo::framebufferSize();
}

comp_app::window_flags_t Windowing::state() const
{
    using F = comp_app::window_flags_t;

    return F::fullscreen_window | F::focused | F::visible;
}

void Windowing::setState(comp_app::window_flags_t)
{
}

comp_app::size_2d_t GraphicsFramebuffer::size() const
{
    return gexxo::framebufferSize();
}

void GraphicsFramebuffer::swapBuffers(comp_app::app_error& ec)
{
    gexxo::swapBuffers();
}

void GraphicsFramebuffer::end_frame(
    comp_app::detail::ContainerProxy&, comp_app::detail::time_point const&)
{
    defaultSwap();
}

using libc_types::i16;
using libc_types::i32;
using libc_types::u32;

/* What the sticks and triggers reach at their gates */
constexpr i32 stick_reach   = 72;
constexpr i32 cstick_reach  = 59;
constexpr i32 trigger_reach = 180;

static i16 axis(i32 value, i32 reach)
{
    return static_cast<i16>(std::clamp(value * 32767 / reach, -32767, 32767));
}

static bool touched(int port)
{
    constexpr int stick = 30, trigger = 60;
    return PAD_ButtonsHeld(port) || std::abs(PAD_StickX(port)) > stick ||
           std::abs(PAD_StickY(port)) > stick ||
           std::abs(PAD_SubStickX(port)) > stick ||
           std::abs(PAD_SubStickY(port)) > stick ||
           PAD_TriggerL(port) > trigger || PAD_TriggerR(port) > trigger;
}

void ControllerInput::load(entity_container&, comp_app::app_error&)
{
    PAD_Init();
}

void ControllerInput::start_restricted(proxy_type&, time_point const&)
{
    m_connected = PAD_ScanPads();
    auto const in_use = [this](int port) {
        return (m_connected & (1u << port)) && touched(port);
    };
    if(!in_use(m_port))
        for(int port = 0; port < PAD_CHANMAX; port++)
            if(in_use(port))
                m_port = port;
}

u32 ControllerInput::count() const
{
    return m_connected ? 1 : 0;
}

ControllerInput::controller_map ControllerInput::state(u32 idx) const
{
    controller_map out{};
    int const      port = m_port;
    if(idx != 0 || !(m_connected & (1u << port)))
        return out;

    /* Down is positive, as with SDL */
    out.axes.e.l_x = axis(PAD_StickX(port), stick_reach);
    out.axes.e.l_y = axis(-PAD_StickY(port), stick_reach);
    out.axes.e.r_x = axis(PAD_SubStickX(port), cstick_reach);
    out.axes.e.r_y = axis(-PAD_SubStickY(port), cstick_reach);
    out.axes.e.t_l = axis(PAD_TriggerL(port), trigger_reach);
    out.axes.e.t_r = axis(PAD_TriggerR(port), trigger_reach);

    u32 const held        = PAD_ButtonsHeld(port);
    out.buttons.e.a       = held & PAD_BUTTON_A;
    out.buttons.e.b       = held & PAD_BUTTON_B;
    out.buttons.e.x       = held & PAD_BUTTON_X;
    out.buttons.e.y       = held & PAD_BUTTON_Y;
    out.buttons.e.start   = held & PAD_BUTTON_START;
    /* No sticks to press: Z is the right one's as well */
    out.buttons.e.b_r     = held & PAD_TRIGGER_Z;
    out.buttons.e.s_r     = held & PAD_TRIGGER_Z;
    out.buttons.e.p_up    = held & PAD_BUTTON_UP;
    out.buttons.e.p_down  = held & PAD_BUTTON_DOWN;
    out.buttons.e.p_left  = held & PAD_BUTTON_LEFT;
    out.buttons.e.p_right = held & PAD_BUTTON_RIGHT;
    return out;
}

comp_app::text_type_t ControllerInput::name(u32) const
{
    return "GameCube Controller";
}

} // namespace cog
