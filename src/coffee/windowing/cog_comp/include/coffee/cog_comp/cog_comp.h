#pragma once

#include <coffee/comp_app/services.h>

namespace cog {

struct Windowing
    : comp_app::interfaces::StaticWindowing
    , comp_app::AppService<Windowing, comp_app::Windowing>
{
    virtual comp_app::size_2d_t      size() const final;
    virtual comp_app::window_flags_t state() const final;
    virtual void                     setState(comp_app::window_flags_t) final;
};

struct GraphicsFramebuffer
    : comp_app::interfaces::GraphicsFramebuffer
    , comp_app::AppService<GraphicsFramebuffer, comp_app::GraphicsFramebuffer>
{
    virtual comp_app::size_2d_t size() const final;
    virtual void                swapBuffers(comp_app::app_error& ec) final;

    virtual void end_frame(
        comp_app::detail::ContainerProxy&   c,
        comp_app::detail::time_point const& t) final;
};

/* The four pads. Z is the right bumper; there is no left one, and no sticks to
 * press or back button */
struct ControllerInput
    : comp_app::interfaces::ControllerInput
    , comp_app::AppService<ControllerInput, comp_app::ControllerInput>
    , comp_app::AppLoadableService
{
    using readable_services = type_safety::empty_list_t;
    using proxy_type        = comp_app::detail::restricted::proxy_t<ControllerInput>;

    ControllerInput()
    {
        priority = 514;
    }

    virtual void load(entity_container&, comp_app::app_error& ec) final;
    void         start_restricted(proxy_type& p, time_point const&);

    virtual libc_types::u32       count() const final;
    virtual controller_map        state(libc_types::u32 idx) const final;
    virtual comp_app::text_type_t name(libc_types::u32 idx) const final;

  private:
    libc_types::u32 m_connected{0}; /*!< Bit per port */
    int             m_port{0};      /*!< Last touched; there is one player */
};

using Services =
    type_safety::type_list_t<Windowing, GraphicsFramebuffer, ControllerInput>;

} // namespace cog
