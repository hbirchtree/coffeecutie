#pragma once

#include "components.h"
#include "peripherals/semantic/enum/data_types.h"

#include <chrono>
#include <memory>
#include <optional>

#if defined(FEATURE_ENABLE_BULLET3)
class btTriangleIndexVertexArray;
class btBvhTriangleMeshShape;
#endif

namespace Physics {
struct Event
{
    enum type_t
    {
        None,
        BodyCreationU32,   /*!< Request creating a physics body */
        BodyCreationU16,   /*!< Request creating a physics body */
        BodyCreationShape, /*!< Request physics body based on standard shape */
        BodyCreationPrebuilt, /*!< Adopt a shape built off-thread */
        BodyRemoval,          /*!< Remove a body created by any BodyCreation* */

        Impulse,   /*!< Apply impulse to a body */
        Velocity,  /*!< Apply linear velocity to body, for bipeds */
        Translate, /*!< Apply translation to body, for teleport */

        Overlap, /*!< Collision event between two bodies */

        ProbeHere, /*!< Put debug probe at camera position, for testing */

        Grab,    /*!< Forge-style carrying of an object in front of a camera */
        Drive,   /*!< A driver's throttle and aim for a vehicle */
        GroundProbe, /*!< What is underfoot: answered with GroundHit */
        GroundHit,
        Grabbed, /*!< A holder picked an object up */
        Dropped, /*!< A holder let go, or its object went away */
        Impact,  /*!< A body struck the world or another body, audibly */
        Raycast, /*!< First thing along a segment, answered in place */

        Reset, /*!< Tear down all bodies + the world mesh ahead of a map
                * change. Mesh-based bodies reference their source
                * geometry zero-copy (the world BVH reads straight out of
                * the mapped map file), so everything must be out of the
                * simulation before the old map's memory goes away. */
        UnitStruck, /*!< A moving vehicle ran into a unit */
        Blast,      /*!< An explosion throws what is near */
        OpenBounds, /*!< Bounds stop at the section's box, for worlds beyond it */
        OutOfWorld, /*!< Whether a point fell out of the level, answered in place */
    } type{};
};

template<typename IType, Event::type_t Type>
struct BodyCreation
{
    static constexpr auto event_type = Type;
    u64                   entity_id{0}; /*!< Target entity,
                                         * reference is put into PhysicsData */
    gsl::span<IType>      indices{};
    gsl::span<const char> vertices{};
    u32                   vertex_stride{12};
    semantic::type_t      vertex_type{semantic::type_t::f32};

    Vecf3 position{};
    f32   mass{0.f};

    bool static_body{true};
};

using BodyCreationU32 = BodyCreation<u32, Event::BodyCreationU32>;
using BodyCreationU16 = BodyCreation<u16, Event::BodyCreationU16>;

#if defined(FEATURE_ENABLE_BULLET3)
/* A collision shape constructed on a worker thread (BVH build is the
 * expensive part) and handed over ready-made — the receiving side only
 * wraps it in a rigid body and inserts it into the world. keep_alive
 * owns whatever memory mesh_iface points into (zero-copy meshes). */
struct BodyCreationPrebuilt
{
    static constexpr auto event_type = Event::BodyCreationPrebuilt;
    u64                   entity_id{0};
    std::unique_ptr<btTriangleIndexVertexArray> mesh_iface;
    std::unique_ptr<btBvhTriangleMeshShape>     shape;
    std::shared_ptr<void>                       keep_alive;
    bool                                        static_body{true};
    /*! A game's own material per triangle, handed back by Raycast */
    std::vector<libc_types::u16>                triangle_materials;
};
#endif

struct BodyCreationShape
{
    static constexpr auto event_type = Event::BodyCreationShape;
    u64                   entity_id{0};
    Vecf3                 scale{1, 1, 1};
    Vecf3                 position{};
    f32 mass{0.f}; /*!< 0 = static/immovable (Bullet convention); >0 makes
                    * the body dynamic and simulated. */

    enum shape_t
    {
        Capsule,
        Sphere,
        Box,
        Hulls, /*!< One convex hull per node, from `hulls` */
        Mesh,  /*!< Exact triangles from `hulls`, static only */
    } shape{Capsule};

    /*! Who touches whom: items only meet the world and each other */
    enum group_t
    {
        AnyGroup, /*!< Bullet's default for the body type */
        Character,
        Vehicle,
        Grounded, /*!< A vehicle meeting the world through `mass_points` */
        Item,
        Swarm, /*!< A character other characters go through */
    } group{AnyGroup};

    static bool is_biped(group_t group)
    {
        return group == Character || group == Swarm;
    }

    /*!< Overlap sensor: detected but never collided with
     * (CF_NO_CONTACT_RESPONSE); pairs touching a sensor emit
     * Physics::Overlap events. For trigger volumes (map links). */
    bool sensor{false};

    bool kinematic{false}; /*!< Moved by its owner, not simulated */

    struct
    {
        bool rotation{false};
    } lock{};

    /*! Geometry is moved by `offset` (body space, +Z up). Hull bodies
     * face +X turned by `yaw` about +Z unless `rotation` is given. */
    std::shared_ptr<CollisionGeometry const> hulls;
    Vecf3                                    offset{};
    f32                                      yaw{0.f};
    std::optional<Quatf>                     rotation;
    /*! Body mass, inertia and ground contact from a phys tag; the body
     * origin is its centre of mass */
    std::shared_ptr<MassPoints const> mass_points;
    std::optional<VehicleDrive>       drive;
    /*! Hull children follow the entity's AnimationPlayback::pose */
    bool posed{false};
    /*! Upright bodies: steepest ground they walk up, radians; 0 = any */
    f32 max_slope{0.f};
    /*! Hz of a spring turning the body's +X up, 0 = none */
    f32 tip_up{0.f};
    /*! Set down at rest: one under a floor with nothing below goes onto it */
    bool set_down{false};
    /*! An actor's radius and height: it meets other actors as an upright
     *  pill instead of its hulls; 0 = by its hulls */
    Vecf2 pill{};
    /*! Overrides the defaults below when set */
};

struct BodyRemoval
{
    static constexpr auto event_type = Event::BodyRemoval;
    u64                   entity_id{0};
};

struct Impulse
{
    static constexpr auto event_type = Event::Impulse;
    u64                   entity_id{0};
    Vecf3                 impulse{}; /*!< Force + direction */
};

struct Velocity
{
    static constexpr auto event_type = Event::Velocity;
    u64                   entity_id{0};
    Vecf3                 velocity{}; /*!< Force + direction */
    bool preserve_z{false};           /*!< Keep the body's current Z velocity so
                                       * gravity/falling integrates normally;
                                       * velocity.z is ignored */
    f32 jump{0.f}; /*!< If non-zero, set Z velocity to this value — but only
                    * with ground just under the body. Applied on top of
                    * preserve_z. */
    libc_types::u32 tick{0}; /*!< Of the frame's ticks, the one it takes effect at */
    bool rest{false}; /*!< Standing on ground, it sleeps until touched */
};

struct Translate
{
    static constexpr auto event_type = Event::Translate;
    u64                   entity_id{0};
    Vecf3                 position{}; /*!< Force + direction */
    bool                  preserve_momentum{false};
};

struct Overlap
{
    static constexpr auto event_type = Event::Overlap;
    u64                   entity_id_1{}, entity_id_2{};
};

/*! Sent every frame per local camera. While `held`, the first moving
 * object along the view is carried kinematically, keeping where it sat
 * relative to the camera; let go, it is simulated again */
struct Grab
{
    static constexpr auto event_type = Event::Grab;
    u64                   entity_id{0}; /*!< Holder */
    Vecf3                 origin{};
    Quatf to_world{}; /*!< Camera to world; the view is its -Z */
    bool                  held{false};
    Vecf2                 turn{}; /*!< -1..1: about world up (right +), the view's right (up +) */
    f32                   grow{0.f}; /*!< -1..1: up grows */
};

/*! Sent every frame while a driver sits in `vehicle`. The vehicle heads
 * where `aim` points (the driver's view), at `throttle` of its top speed
 * forward, or backward when negative. */
struct Drive
{
    static constexpr auto event_type = Event::Drive;
    u64                   vehicle{0};
    f32                   throttle{0.f};
    f32                   steer{0.f}; /*!< Stick right, -1..1 */
    Vecf3                 aim{1, 0, 0}; /*!< Where the driver looks */
    f32                   lift{0.f}; /*!< A plane's: 1 climbs (jump), -1 sinks (crouch) */
    bool                  brake{false}; /*!< Handbrake: the wheels lock */
    /*! A recording's input, applied as Halo does: wheels turn by the look's
     *  own angle */
    bool recorded{false};
};

/*! Asks what the world is made of along from -> to; answered at once with
 * a GroundHit when it hits the structure BSP */
struct GroundProbe
{
    static constexpr auto event_type = Event::GroundProbe;
    u64                   entity_id{0};
    Vecf3                 from{};
    Vecf3                 to{};
    u32                   user{0}; /*!< Handed back in the hit */
};

struct GroundHit
{
    static constexpr auto event_type = Event::GroundHit;
    u64                   entity_id{0};
    u32                   user{0};
    Vecf3                 point{};
    /*! The surface's collision material, a shader with its physics material */
    blam::tagref_t const* shader{nullptr};
};

/*! The first solid thing from -> to: the structure or any body. The
 * answer is written back into the request before process() returns */
struct Raycast
{
    static constexpr auto event_type = Event::Raycast;
    Vecf3                 from{};
    Vecf3                 to{};
    u64                   ignore{0}; /*!< Entity the ray passes through */
    u64                   ignore_also{0}; /*!< And another, e.g. a vehicle's shooter */
    /*! Only the level's own surfaces, for what nothing else stops (particles) */
    bool                  structure_only{false};
    /*! Trace bipeds where they were at this tick */
    std::optional<libc_types::u64> rewind{};
    /*! And this one where it was at its own tick */
    u64                            rewind_unit{0};
    std::optional<libc_types::u64> unit_rewind{};

    bool                  hit{false};
    f32                   fraction{1.f};
    Vecf3                 point{};
    Vecf3                 normal{};
    u64                   entity_id{0}; /*!< 0 for the structure */
    /*! The structure's collision material, when it hit the structure */
    blam::tagref_t const* shader{nullptr};
    /*! A structure surface that collides but is never drawn, e.g. a ceiling */
    bool invisible{false};
    /*! The collision node of a hull body, and whether it is a head */
    i16  part{-1};
    bool head{false};
    /*! The struck triangle's material kind, on an exact-surface body */
    libc_types::u16 material_type{0xFFFF};

    /*! Report the corpses passed on the way; they never stop a ray */
    bool through_corpses{false};
    struct corpse_t
    {
        u64   entity_id{0};
        Vecf3 point{};
        Vecf3 normal{};
        i16   part{-1};
        bool  head{false};
    };
    std::vector<corpse_t> corpses;
};

struct Grabbed
{
    static constexpr auto event_type = Event::Grabbed;
    u64                   holder{0};
    u64                   object{0};
};

struct Dropped
{
    static constexpr auto event_type = Event::Dropped;
    u64                   holder{0};
    u64                   object{0};
    Vecf3                 velocity{}; /*!< It was let go with */
};

/*! A dynamic body hit something hard enough to be heard */
struct Impact
{
    static constexpr auto event_type = Event::Impact;
    u64                   entity_id{0};
    u64                   other{0}; /*!< Body it hit, 0 for the world */
    Vecf3                 point{};
    f32                   speed{0.f}; /*!< Closing speed taken out, wu/s */
    /*! The world surface's collision material, when it hit the world */
    blam::tagref_t const* shader{nullptr};
};

struct UnitStruck
{
    static constexpr auto event_type = Event::UnitStruck;
    u64                   vehicle{0};
    u64                   unit{0};
    Vecf3                 point{};
    f32                   speed{0.f}; /*!< How fast it came at the unit, wu/s */
};

/*! What it reaches is thrown away from it, whatever its mass; drawn in
 *  when the speed is negative */
struct Blast
{
    static constexpr auto event_type = Event::Blast;
    Vecf3                 position{};
    Vecf2                 radius{};   /*!< Full strength inside x, none past y, wu */
    f32                   speed{0.f}; /*!< Change in speed at full strength, wu/s */
    u64                   target{0};  /*!< A direct hit: only this, along `direction` */
    Vecf3                 direction{};
};

struct ProbeHere
{
    static constexpr auto event_type = Event::ProbeHere;
};

struct Reset
{
    static constexpr auto event_type = Event::Reset;
};

struct OpenBounds
{
    static constexpr auto event_type = Event::OpenBounds;
};

/*! Down at the active section's bounds floor and in no cluster: fallen out */
struct OutOfWorld
{
    static constexpr auto event_type = Event::OutOfWorld;
    Vecf3                 position{};
    bool                  out{false};
};

} // namespace Physics

using PhysicsBus = comp_app::BasicEventBus<Physics::Event>;

void alloc_physics(compo::EntityContainer& container);
