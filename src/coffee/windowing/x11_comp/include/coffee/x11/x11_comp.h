#pragma once

#include <coffee/comp_app/app_events.h>
#include <coffee/comp_app/services.h>
#include <coffee/core/types/display/event.h>

#include <chrono>

namespace x11 {

using comp_app::position_t;
using comp_app::size_2d_t;

struct X11Config : comp_app::Config<X11Config>
{
    bool hildon = false;
};

struct Windowing
    : comp_app::interfaces::Windowing
    , comp_app::AppService<Windowing, comp_app::Windowing>
    , comp_app::AppLoadableService
{
    using type = Windowing;
    using readable_services = comp_app::detail::subsystem_list<
        comp_app::BasicEventBus<Coffee::Display::Event>>;
    using proxy_type = comp_app::detail::restricted::proxy_t<Windowing>;

    Windowing()
    {
        priority = 513;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) final;
    virtual void unload(entity_container&, comp_app::app_error&) final;

    void start_restricted(proxy_type&, time_point const&);

    virtual void show() final;
    virtual void close() final;

    virtual size_2d_t size() const final;
    virtual void      resize(size_2d_t const& newSize) final;

    virtual position_t position() const final;
    virtual void       move(position_t const& newPos) final;

    virtual comp_app::window_flags_t state() const final;
    virtual void setState(comp_app::window_flags_t state) final;

    virtual bool notifiedClose() const final;

    void*         m_display      = nullptr;
    unsigned long m_window       = 0;
    unsigned long m_deleteWindow = 0;
    bool          m_shouldClose  = false;

    comp_app::window_flags_t m_state{comp_app::window_flags_t::none};

  private:
    void keep_display_on();

    void* m_dbus = nullptr; /*!< System bus, Maemo only */
    std::chrono::steady_clock::time_point m_next_wake{};
};

struct WindowInfo
    : comp_app::interfaces::WindowInfo
    , comp_app::AppService<WindowInfo, comp_app::WindowInfo>
    , comp_app::AppLoadableService
{
    WindowInfo()
    {
        priority = 514;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) final;

    virtual comp_app::text_type_t name() const final;
    virtual void                  setName(comp_app::text_type newName) final;

    entity_container* m_container = nullptr;
};

struct DisplayInfo
    : comp_app::interfaces::SingleDisplayInfo
    , comp_app::AppService<DisplayInfo, comp_app::DisplayInfo>
    , comp_app::AppLoadableService
{
    DisplayInfo()
    {
        priority = 514;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) final;

    virtual size_2d_t       virtualSize() const final;
    virtual size_2d_t       physicalSize(libc_types::u32 idx) const final;
    virtual libc_types::f32 dpi(libc_types::u32 idx) const final;
    virtual libc_types::f32 diagonal(libc_types::u32 idx) const final;

    entity_container* m_container = nullptr;
};

struct KeyboardInput
    : comp_app::interfaces::BasicKeyboardInput
    , comp_app::AppService<KeyboardInput, comp_app::KeyboardInput>
    , comp_app::AppLoadableService
{
    using readable_services = comp_app::subsystem_list<
        comp_app::BasicEventBus<Coffee::Input::CIEvent>>;
    using proxy_type = comp_app::detail::restricted::proxy_t<KeyboardInput>;

    KeyboardInput()
    {
        priority = 514;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) final;
    void         start_restricted(proxy_type& p, time_point const&);

    virtual void startWriting() const final;
    virtual void stopWriting() const final;

  private:
    mutable bool      m_writing   = false;
    entity_container* m_container = nullptr;
};

/* The N900's touch screen is the X pointer: one finger, reported both as a
 * mouse for menus and as a touch for games */
struct MouseInput
    : comp_app::interfaces::MouseInput
    , comp_app::AppService<MouseInput, comp_app::MouseInput>
    , comp_app::AppLoadableService
{
    using readable_services = comp_app::subsystem_list<
        comp_app::BasicEventBus<Coffee::Input::CIEvent>>;
    using proxy_type = comp_app::detail::restricted::proxy_t<MouseInput>;

    MouseInput()
    {
        priority = 514;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) final;
    void         start_restricted(proxy_type& p, time_point const&);

    virtual bool        mouseGrabbed() const final;
    virtual void        setMouseGrab(bool enabled) final;
    virtual position_t  position() const final;
    virtual void        warp(position_t const& newPos) final;
    virtual MouseButton buttons() const final;

  private:
    typing::vector_types::Vecf2 m_origin{}, m_previous{};
    unsigned long               m_downTime  = 0;
    MouseButton                 m_buttons   = MouseButton::NoneBtn;
    bool                        m_touch     = false;
    entity_container*           m_container = nullptr;
};

using Services = comp_app::subsystem_list<
    comp_app::PtrNativeWindowInfoService,
    Windowing,
    WindowInfo,
    DisplayInfo,
    KeyboardInput,
    MouseInput>;

} // namespace x11
