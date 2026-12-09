#pragma once

#include <coffee/comp_app/app_events.h>
#include <coffee/comp_app/services.h>

struct android_app;
struct AInputEvent;

namespace ndk_helper {

class TapDetector;
class DoubletapDetector;
class PinchDetector;
class DragDetector;

} // namespace ndk_helper

namespace anative {

struct Windowing
    : comp_app::interfaces::StaticWindowing
    , comp_app::AppService<Windowing, comp_app::Windowing>
    , comp_app::AppLoadableService
{
    using type = Windowing;

    Windowing()
    {
        priority = 511;
    }

    virtual void load(entity_container& e, comp_app::app_error& ec) override;

    virtual comp_app::size_2d_t      size() const override;
    virtual comp_app::window_flags_t state() const override;
    virtual void setState(comp_app::window_flags_t /*state*/) override;

    void close() final;
};

struct DisplayInfo
    : comp_app::interfaces::DisplayInfo
    , comp_app::AppService<DisplayInfo, comp_app::DisplayInfo>
    , comp_app::AppLoadableService
{
    virtual void load(entity_container& e, comp_app::app_error&) override;

    comp_app::size_2d_t virtualSize() const override;
    libc_types::u32     count() const override;
    libc_types::u32     currentDisplay() const override;
    comp_app::size_2d_t size(libc_types::u32 idx) const override;
    comp_app::size_2d_t physicalSize(libc_types::u32 idx) const override;
    libc_types::f32     dpi(libc_types::u32 idx) const override;
    libc_types::f32     diagonal(libc_types::u32 idx) const override;

  private:
    Windowing* m_windowing{nullptr};
};

struct ControllerInput
    : comp_app::interfaces::ControllerInput
    , comp_app::AppService<ControllerInput, comp_app::ControllerInput>
{
    using type = ControllerInput;

    ControllerInput()
    {
    }

    std::vector<controller_map>                m_cache;
    std::map<libc_types::i32, libc_types::u32> m_mapping;

    virtual libc_types::u32       count() const override;
    virtual controller_map        state(libc_types::u32 idx) const override;
    virtual comp_app::text_type_t name(libc_types::u32 idx) const override;
};

struct KeyboardInput
    : comp_app::interfaces::BasicKeyboardInput
    , comp_app::AppService<KeyboardInput, comp_app::KeyboardInput>
{
    using readable_services = comp_app::subsystem_list<
        comp_app::BasicEventBus<Coffee::Input::CIEvent>>;
    using proxy_type = comp_app::detail::restricted::proxy_t<KeyboardInput>;

    void start_restricted(proxy_type& p, time_point const&);

    void startWriting() const;
    void stopWriting() const;

    mutable bool m_writing{false};
    /* Input methods write through the activity's editor view */
    mutable bool m_editor{false};
};

/* Folders from user storage, see android::picked_directory */
struct FilePicker
    : comp_app::interfaces::FilePicker
    , comp_app::AppService<FilePicker, comp_app::FilePicker>
{
    virtual void                       open_directory() final;
    virtual std::optional<std::string> poll() final;
    virtual std::optional<std::string> current() final;
};

struct MouseInput
    : comp_app::interfaces::MouseInput
    , comp_app::AppService<MouseInput, comp_app::MouseInput>
{
    bool                 mouseGrabbed() const;
    void                 setMouseGrab(bool enabled);
    comp_app::position_t position() const;
    void                 warp(const comp_app::position_t& newPos);
    MouseButton          buttons() const;

    comp_app::position_t m_position{};
    MouseButton          m_buttons{MouseButton::NoneBtn};
    MouseButton m_contactButton{MouseButton::NoneBtn};
};

struct AndroidEventBus
    : comp_app::AppService<AndroidEventBus>
    , comp_app::AppLoadableService
{
    virtual void load(entity_container& e, comp_app::app_error&) override;

    bool handleKeyEvent(AInputEvent* event);
    bool handleMotionEvent(AInputEvent* event);

    bool handleMouseEvent(AInputEvent* event);
    bool handleGamepadEvent(AInputEvent* event);
    bool handleTouchEvent(AInputEvent* event);

    bool handleInputEvent(AInputEvent* event);
    bool handleWindowEvent(android_app* app, libc_types::i32 event);

    void emitLifecycleEvent(comp_app::LifecycleEvent event);

    entity_container* m_container;

    ndk_helper::TapDetector*       m_tapDetector;
    ndk_helper::DoubletapDetector* m_doubleDetector;
    ndk_helper::PinchDetector*     m_pinchDetector;
    ndk_helper::DragDetector*      m_dragDetector;

    std::optional<typing::vector_types::Vecf2> m_pinchOrigin;
    std::optional<libc_types::f32>             m_pinchDistance;

    struct drag_data_t
    {
        typing::vector_types::Vecf2 origin;
        typing::vector_types::Vecf2 previous;
    };

    std::map<libc_types::i32, drag_data_t> m_dragData;

    std::optional<typing::vector_types::Vecf2> m_mouseOrigin;

    comp_app::TouchConfig*                           m_touchConfig;
    comp_app::BasicEventBus<Coffee::Input::CIEvent>* m_inputBus;
    comp_app::BasicEventBus<comp_app::AppEvent>*     m_appBus;

    std::optional<Coffee::Input::CIMouseButtonEvent> m_tapButtonEvent;
};

using Services = comp_app::detail::TypeList<
    comp_app::PtrNativeWindowInfoService,
    Windowing,
    DisplayInfo,
    ControllerInput,
    KeyboardInput,
    MouseInput,
    FilePicker,
    AndroidEventBus>;

} // namespace anative
