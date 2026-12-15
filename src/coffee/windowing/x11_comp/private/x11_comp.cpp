#include <coffee/x11/x11_comp.h>

#include <coffee/comp_app/subsystems.h>
#include <coffee/core/types/display/event.h>
#include <coffee/core/types/input/event_types.h>
#include <coffee/core/types/input/keymap.h>

#include <algorithm>
#include <cmath>

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#if defined(COFFEE_MAEMO)
#include <dbus/dbus.h>
#endif

/* Xlib's macros collide with ours */
#undef None
#undef Bool
#undef Status
#undef Success

namespace x11 {

using comp_app::AppError;
using comp_app::window_flags_t;
using typing::vector_types::Vecf2;

namespace {

constexpr long key_mask   = KeyPressMask | KeyReleaseMask;
constexpr long mouse_mask = ButtonPressMask | ButtonReleaseMask |
                            PointerMotionMask | ButtonMotionMask;
constexpr long window_mask = StructureNotifyMask | FocusChangeMask;

Display* display_of(Windowing const& w)
{
    return static_cast<Display*>(w.m_display);
}

template<typename Bus, typename Event>
void emit(Bus& bus, Event data)
{
    Coffee::Input::CIEvent ev;
    ev.type = data.event_type;
    bus->process(ev, &data);
}

libc_types::u32 translate_key(KeySym sym)
{
    using namespace Coffee::Input;

    if(sym >= XK_space && sym < 0x100)
        return static_cast<libc_types::u32>(sym);
    if(sym >= XK_F1 && sym <= XK_F12)
        return CK_F1 + (sym - XK_F1);

    switch(sym)
    {
    case XK_Return:
    case XK_KP_Enter:
        return CK_EnterCR;
    case XK_BackSpace:
        return CK_BackSpace;
    case XK_Tab:
        return CK_HTab;
    case XK_Escape:
        return CK_Escape;
    case XK_Shift_L:
        return CK_LShift;
    case XK_Shift_R:
        return CK_RShift;
    case XK_Control_L:
        return CK_LCtrl;
    case XK_Control_R:
        return CK_RCtrl;
    case XK_Alt_L:
        return CK_LAlt;
    case XK_Alt_R:
    case XK_ISO_Level3_Shift: /* Fn on the N900 */
        return CK_AltGr;
    case XK_Left:
        return CK_Left;
    case XK_Right:
        return CK_Right;
    case XK_Up:
        return CK_Up;
    case XK_Down:
        return CK_Down;
    default:
        return CK_Null;
    }
}

} // namespace

void Windowing::load(entity_container& e, comp_app::app_error& ec)
{
    auto display = XOpenDisplay(nullptr);
    m_display    = display;

    if(!display)
    {
        ec = AppError::NoDisplay;
        return;
    }

    auto& windowConf = comp_app::AppLoader::config<comp_app::WindowConfig>(e);
    auto& x11Conf    = comp_app::AppLoader::config<X11Config>(e);

    int const screen = DefaultScreen(display);

    /* Hildon gives an application the whole screen, or all but a top bar */
    if(x11Conf.hildon)
        windowConf.size = {
            DisplayWidth(display, screen), DisplayHeight(display, screen)};

    XSetWindowAttributes attributes{};
    attributes.background_pixmap = 0;
    attributes.event_mask        = key_mask | mouse_mask | window_mask;

    m_window = XCreateWindow(
        display,
        RootWindow(display, screen),
        0,
        0,
        static_cast<unsigned>(windowConf.size.w),
        static_cast<unsigned>(windowConf.size.h),
        0,
        CopyFromParent,
        InputOutput,
        CopyFromParent,
        CWBackPixmap | CWEventMask,
        &attributes);

    if(!m_window)
    {
        ec = AppError::NoWindow;
        return;
    }

    m_deleteWindow = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, m_window, &m_deleteWindow, 1);

    XWMHints hints{};
    hints.flags = InputHint;
    hints.input = True;
    XSetWMHints(display, m_window, &hints);

    /* Held keys repeat as presses only */
    XkbSetDetectableAutoRepeat(display, True, nullptr);

    if(x11Conf.hildon)
    {
        /* Skips the compositor, which would cost a copy of each frame */
        unsigned long one = 1;
        XChangeProperty(
            display,
            m_window,
            XInternAtom(display, "_HILDON_NON_COMPOSITED_WINDOW", False),
            XA_INTEGER,
            32,
            PropModeReplace,
            reinterpret_cast<unsigned char*>(&one),
            1);

        Atom fullscreen =
            XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
        XChangeProperty(
            display,
            m_window,
            XInternAtom(display, "_NET_WM_STATE", False),
            XA_ATOM,
            32,
            PropModeReplace,
            reinterpret_cast<unsigned char*>(&fullscreen),
            1);
        m_state = window_flags_t::fullscreen | window_flags_t::focused;
    } else
        m_state = window_flags_t::windowed | window_flags_t::focused;

    XMapWindow(display, m_window);

    /* The surface needs a mapped window at its final size */
    XEvent event;
    XIfEvent(
        display,
        &event,
        [](Display*, XEvent* ev, XPointer window) -> int {
            return ev->type == MapNotify &&
                   ev->xmap.window == *reinterpret_cast<Window*>(window);
        },
        reinterpret_cast<XPointer>(&m_window));
    XSync(display, False);

    auto info           = e.service<comp_app::PtrNativeWindowInfo>();
    info->window_system = comp_app::interfaces::PtrNativeWindowInfo::x11;
    info->display       = m_display;
    info->window        = reinterpret_cast<void*>(m_window);
    info->visual        = XVisualIDFromVisual(DefaultVisual(display, screen));
}

/* Maemo blanks the screen after a while without input, and X has no say in
 * it: the daemon in charge, MCE, takes requests that hold for a minute */
void Windowing::keep_display_on()
{
#if defined(COFFEE_MAEMO)
    using namespace std::chrono_literals;

    auto const now = std::chrono::steady_clock::now();
    if(now < m_next_wake ||
       !enum_helpers::feval(m_state, window_flags_t::focused))
        return;
    m_next_wake = now + 30s;

    if(!m_dbus)
    {
        auto bus = dbus_bus_get(DBUS_BUS_SYSTEM, nullptr);
        if(!bus)
            return;
        dbus_connection_set_exit_on_disconnect(bus, false);
        m_dbus = bus;
    }

    auto bus     = static_cast<DBusConnection*>(m_dbus);
    auto message = dbus_message_new_method_call(
        "com.nokia.mce",
        "/com/nokia/mce/request",
        "com.nokia.mce.request",
        "req_display_blanking_pause");
    if(!message)
        return;
    dbus_message_set_no_reply(message, true);
    dbus_connection_send(bus, message, nullptr);
    dbus_connection_flush(bus);
    dbus_message_unref(message);
#endif
}

void Windowing::unload(entity_container&, comp_app::app_error&)
{
    if(!m_display)
        return;
    XDestroyWindow(display_of(*this), m_window);
    XCloseDisplay(display_of(*this));
    m_display = nullptr;
}

void Windowing::start_restricted(proxy_type& p, time_point const&)
{
    using namespace Coffee::Display;

    keep_display_on();

    auto bus  = p.service<comp_app::BasicEventBus<Event>>();
    auto send = [&bus](auto data) {
        Event ev;
        ev.type = data.event_type;
        bus->process(ev, &data);
    };

    XEvent event;
    while(XCheckTypedEvent(display_of(*this), ClientMessage, &event))
        if(static_cast<Atom>(event.xclient.data.l[0]) == m_deleteWindow)
            m_shouldClose = true;

    while(XCheckWindowEvent(display_of(*this), m_window, window_mask, &event))
    {
        switch(event.type)
        {
        case ConfigureNotify:
            send(ResizeEvent(
                event.xconfigure.width, event.xconfigure.height));
            break;
        case FocusIn:
            m_state |= window_flags_t::focused;
            send(FocusEvent{FocusEvent::Enter});
            break;
        case FocusOut:
            m_state = static_cast<window_flags_t>(
                static_cast<libc_types::u32>(m_state) &
                ~static_cast<libc_types::u32>(window_flags_t::focused));
            send(FocusEvent{FocusEvent::Leave});
            break;
        default:
            break;
        }
    }
}

void Windowing::show()
{
    XMapRaised(display_of(*this), m_window);
}

void Windowing::close()
{
    m_shouldClose = true;
}

size_2d_t Windowing::size() const
{
    XWindowAttributes attributes{};
    XGetWindowAttributes(display_of(*this), m_window, &attributes);
    return {attributes.width, attributes.height};
}

void Windowing::resize(size_2d_t const& newSize)
{
    XResizeWindow(
        display_of(*this),
        m_window,
        static_cast<unsigned>(newSize.w),
        static_cast<unsigned>(newSize.h));
}

position_t Windowing::position() const
{
    return {};
}

void Windowing::move(position_t const& newPos)
{
    XMoveWindow(display_of(*this), m_window, newPos.x, newPos.y);
}

window_flags_t Windowing::state() const
{
    return m_state;
}

void Windowing::setState(window_flags_t)
{
}

bool Windowing::notifiedClose() const
{
    return m_shouldClose;
}

void WindowInfo::load(entity_container& e, comp_app::app_error&)
{
    m_container = &e;
    setName(comp_app::AppLoader::config<comp_app::WindowConfig>(e).title);
}

comp_app::text_type_t WindowInfo::name() const
{
    auto  windowing = m_container->service<Windowing>();
    char* name      = nullptr;
    XFetchName(display_of(*windowing), windowing->m_window, &name);

    comp_app::text_type_t out = name ? name : "";
    if(name)
        XFree(name);
    return out;
}

void WindowInfo::setName(comp_app::text_type newName)
{
    auto windowing = m_container->service<Windowing>();
    XStoreName(
        display_of(*windowing),
        windowing->m_window,
        std::string(newName).c_str());
}

void DisplayInfo::load(entity_container& e, comp_app::app_error&)
{
    m_container = &e;
}

size_2d_t DisplayInfo::virtualSize() const
{
    auto display = display_of(*m_container->service<Windowing>());
    int  screen  = DefaultScreen(display);
    return {DisplayWidth(display, screen), DisplayHeight(display, screen)};
}

size_2d_t DisplayInfo::physicalSize(libc_types::u32) const
{
    auto display = display_of(*m_container->service<Windowing>());
    int  screen  = DefaultScreen(display);
    return {DisplayWidthMM(display, screen), DisplayHeightMM(display, screen)};
}

libc_types::f32 DisplayInfo::dpi(libc_types::u32) const
{
    /* Used as pixels per logical pixel */
    return 1.f;
}

libc_types::f32 DisplayInfo::diagonal(libc_types::u32) const
{
    auto size = physicalSize(0);
    return std::hypot(size.w, size.h) / 25.4f;
}

void KeyboardInput::load(entity_container& e, comp_app::app_error&)
{
    m_container = &e;
}

void KeyboardInput::start_restricted(proxy_type& p, time_point const&)
{
    using namespace Coffee::Input;

    auto windowing = m_container->service<Windowing>();
    auto bus       = p.service<comp_app::BasicEventBus<CIEvent>>();

    XEvent event;
    while(XCheckWindowEvent(
        display_of(*windowing), windowing->m_window, key_mask, &event))
    {
        bool const down = event.type == KeyPress;

        CIKeyEvent key;
        key.key  = translate_key(XLookupKeysym(&event.xkey, 0));
        key.scan = event.xkey.keycode;

        auto held = m_register.find(key.key);
        if(down)
            key.mod |= CIKeyEvent::PressedModifier;
        if(down && held != m_register.end() &&
           (held->second & CIKeyEvent::PressedModifier))
            key.mod |= CIKeyEvent::RepeatedModifier;

        if(key.key != CK_Null)
        {
            m_register[key.key] = key.mod;
            emit(bus, key);
        }

        if(down && m_writing)
        {
            char   text[8];
            KeySym sym;
            int    len =
                XLookupString(&event.xkey, text, sizeof(text), &sym, nullptr);
            if(len == 1 && static_cast<unsigned char>(text[0]) >= ' ' &&
               text[0] != 0x7f)
            {
                /* XLookupString gives Latin-1 */
                CIWriteEvent write;
                auto const   c = static_cast<unsigned char>(text[0]);
                if(c < 0x80)
                    write.text = std::string(1, static_cast<char>(c));
                else
                    write.text = {
                        static_cast<char>(0xc0 | (c >> 6)),
                        static_cast<char>(0x80 | (c & 0x3f))};
                emit(bus, write);
            }
        }
    }
}

void KeyboardInput::startWriting() const
{
    m_writing = true;
}

void KeyboardInput::stopWriting() const
{
    m_writing = false;
}

void MouseInput::load(entity_container& e, comp_app::app_error&)
{
    m_container = &e;
    m_touch     = comp_app::AppLoader::config<X11Config>(e).hildon;
}

void MouseInput::start_restricted(proxy_type& p, time_point const&)
{
    using namespace Coffee::Input;
    using BTN = CIMouseButtonEvent;

    /* Same limits as the other platforms' tap detectors */
    constexpr unsigned long   tap_timeout_ms = 180;
    constexpr libc_types::f32 tap_slop       = 12.f;

    auto windowing = m_container->service<Windowing>();
    auto bus       = p.service<comp_app::BasicEventBus<CIEvent>>();

    auto touch = [&](Vecf2 const& pos, bool end) {
        CITouchMotionEvent motion{};
        motion.origin   = m_origin;
        motion.previous = m_previous;
        motion.current  = pos;
        motion.pressure = 1.f;
        motion.end      = end;
        emit(bus, motion);
    };

    XEvent event;
    while(XCheckWindowEvent(
        display_of(*windowing), windowing->m_window, mouse_mask, &event))
    {
        if(event.type == MotionNotify)
        {
            Vecf2 const pos(event.xmotion.x, event.xmotion.y);

            CIMouseMoveEvent move(pos, pos - m_previous);
            move.btn   = m_buttons;
            move.touch = m_touch;
            emit(bus, move);

            if(m_touch && m_buttons != MouseButton::NoneBtn)
                touch(pos, false);
            m_previous = pos;
            continue;
        }

        bool const  down = event.type == ButtonPress;
        Vecf2 const pos(event.xbutton.x, event.xbutton.y);

        if(event.xbutton.button == Button4 || event.xbutton.button == Button5)
        {
            if(down)
                emit(
                    bus,
                    CIScrollEvent{
                        Vecf2(0, event.xbutton.button == Button4 ? 1 : -1), 0});
            continue;
        }

        BTN button;
        button.pos = pos;
        button.btn = event.xbutton.button == Button1   ? BTN::LeftButton
                     : event.xbutton.button == Button2 ? BTN::MiddleButton
                                                       : BTN::RightButton;
        button.mod = static_cast<BTN::ButtonModifier>(
            (down ? BTN::Pressed : BTN::NoneModifier) |
            (m_touch ? BTN::Touch : BTN::NoneModifier));

        if(down)
        {
            m_buttons  = static_cast<MouseButton>(m_buttons | button.btn);
            m_origin   = pos;
            m_previous = pos; /* a new touch is no movement */
            m_downTime = event.xbutton.time;
        } else
            m_buttons = static_cast<MouseButton>(m_buttons & ~button.btn);

        emit(bus, button);

        if(!m_touch)
            continue;

        touch(pos, !down);
        if(!down && event.xbutton.time - m_downTime <= tap_timeout_ms &&
           std::hypot(pos.x - m_origin.x, pos.y - m_origin.y) < tap_slop)
        {
            CITouchTapEvent tap{};
            tap.pos      = pos;
            tap.pressure = 0xffff;
            tap.pressed  = true;
            emit(bus, tap);
        }
    }
}

bool MouseInput::mouseGrabbed() const
{
    return false;
}

void MouseInput::setMouseGrab(bool)
{
}

position_t MouseInput::position() const
{
    return {
        static_cast<libc_types::i32>(m_previous.x),
        static_cast<libc_types::i32>(m_previous.y)};
}

void MouseInput::warp(position_t const&)
{
}

MouseInput::MouseButton MouseInput::buttons() const
{
    return m_buttons;
}

} // namespace x11
