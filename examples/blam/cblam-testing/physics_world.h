#pragma once

#include <BulletCollision/BroadphaseCollision/btDbvtBroadphase.h>
#include <BulletCollision/CollisionShapes/btBvhTriangleMeshShape.h>
#include <BulletCollision/NarrowPhaseCollision/btRaycastCallback.h>
#include <BulletDynamics/Dynamics/btDiscreteDynamicsWorld.h>
#include <BulletDynamics/Dynamics/btRigidBody.h>

#include <algorithm>
#include <array>
#include <utility>

/* Bullet's world, with rays that stop at the nearest thing: the level is
 * traced first, and what lies behind it is never looked at */
class PhysicsWorld : public btDiscreteDynamicsWorld
{
  public:
    PhysicsWorld(
        btDispatcher*             dispatcher,
        btBroadphaseInterface*    broadphase,
        btConstraintSolver*       solver,
        btCollisionConfiguration* config) :
        btDiscreteDynamicsWorld(dispatcher, broadphase, solver, config)
    {
        /* What sleeps keeps its bounds; see place() */
        setForceUpdateAllAabbs(false);
    }

    btCollisionObject const* level{nullptr};

    /* Moves a body that may be asleep or static, bounds and all */
    void place(btRigidBody& body, btTransform const& at)
    {
        body.setWorldTransform(at);
        if(!body.isActive() && body.getBroadphaseHandle())
            updateSingleAabb(&body);
    }

    void rayTest(btVector3 const& from, btVector3 const& to, RayResultCallback& result) const override
    {
        if(level && result.needsCollision(const_cast<btBroadphaseProxy*>(level->getBroadphaseHandle())))
            trace(*level, from, to, result);
        others_t others(*this, from, to, result);
        m_broadphasePairCache->rayTest(from, to, others);
    }

    /* The ray through this one body */
    void trace(
        btCollisionObject const& object, btVector3 const& from, btVector3 const& to, RayResultCallback& result) const
    {
        auto const* shape = object.getCollisionShape();
        auto const& at    = object.getWorldTransform();
        if(shape->getShapeType() == TRIANGLE_MESH_SHAPE_PROXYTYPE)
        {
            auto const& mesh = *static_cast<btBvhTriangleMeshShape const*>(shape);
            mesh_hit_t  hit(at.invXform(from), at.invXform(to), result, object);
            if(trace_mesh(mesh, hit))
                return;
        }
        btTransform from_at, to_at;
        from_at.setIdentity();
        to_at.setIdentity();
        from_at.setOrigin(from);
        to_at.setOrigin(to);
        rayTestSingle(from_at, to_at, const_cast<btCollisionObject*>(&object), shape, at, result);
    }

  private:
    struct others_t : btBroadphaseRayCallback
    {
        PhysicsWorld const& world;
        btVector3 const     from, to;
        RayResultCallback&  result;

        others_t(PhysicsWorld const& world, btVector3 const& from, btVector3 const& to, RayResultCallback& result) :
            world(world), from(from), to(to), result(result)
        {
            btVector3 const span = to - from;
            btScalar const  far  = span.length();
            btVector3 const dir  = span / far;
            for(int i = 0; i < 3; i++)
            {
                m_rayDirectionInverse[i] = dir[i] == 0.f ? btScalar(BT_LARGE_FLOAT) : 1.f / dir[i];
                m_signs[i]               = m_rayDirectionInverse[i] < 0.f;
            }
            m_lambda_max = far * std::min(result.m_closestHitFraction, btScalar(1));
        }

        bool process(btBroadphaseProxy const* proxy) override
        {
            auto const* object = static_cast<btCollisionObject const*>(proxy->m_clientObject);
            if(result.m_closestHitFraction == 0.f)
                return false;
            if(object != world.level && result.needsCollision(const_cast<btBroadphaseProxy*>(proxy)))
                world.trace(*object, from, to, result);
            return true;
        }
    };

    struct mesh_hit_t : btTriangleRaycastCallback
    {
        RayResultCallback&       result;
        btCollisionObject const& object;

        mesh_hit_t(
            btVector3 const& from, btVector3 const& to, RayResultCallback& result, btCollisionObject const& object) :
            btTriangleRaycastCallback(from, to, result.m_flags),
            result(result), object(object)
        {
            m_hitFraction = result.m_closestHitFraction;
        }

        btScalar reportHit(btVector3 const& normal, btScalar fraction, int part, int triangle) override
        {
            LocalShapeInfo info;
            info.m_shapePart     = part;
            info.m_triangleIndex = triangle;
            LocalRayResult hit(&object, &info, object.getWorldTransform().getBasis() * normal, fraction);
            return result.addSingleResult(hit, true);
        }
    };

    /* A ray in a tree's own units, against the boxes of its nodes */
    struct box_test_t
    {
        std::array<btScalar, 3> scale, least, most;

#if defined(COFFEE_GEKKO)
        /* As pairs: least x and y, least z and most x, most y and z */
        alignas(8) std::array<float, 2> scales[3], offsets[3];

        void prepare()
        {
            scales[0]  = {scale[0], scale[1]};
            scales[1]  = {scale[2], scale[0]};
            scales[2]  = {scale[1], scale[2]};
            offsets[0] = {least[0], least[1]};
            offsets[1] = {least[2], most[0]};
            offsets[2] = {most[1], most[2]};
            /* GQR6 reads pairs of u16; nothing else uses it */
            asm volatile("mtspr 918, %0" : : "r"(0x00050005));
        }

        bool meets(btQuantizedBvhNode const& node, float leave) const
        {
            float a, b, c, sx, sz, xy, ab, gap;
            asm("psq_l %[a], 0(%[node]), 0, 6\n"
                "psq_l %[sx], 0(%[scales]), 0, 0\n"
                "psq_l %[ab], 0(%[offsets]), 0, 0\n"
                "psq_l %[b], 4(%[node]), 0, 6\n"
                "ps_madd %[a], %[a], %[sx], %[ab]\n"
                "psq_l %[sz], 8(%[scales]), 0, 0\n"
                "psq_l %[ab], 8(%[offsets]), 0, 0\n"
                "psq_l %[c], 8(%[node]), 0, 6\n"
                "ps_madd %[b], %[b], %[sz], %[ab]\n"
                "psq_l %[xy], 16(%[scales]), 0, 0\n"
                "psq_l %[ab], 16(%[offsets]), 0, 0\n"
                "ps_madd %[c], %[c], %[xy], %[ab]\n"
                /* most x and y; then near and far, by the ray's direction */
                "ps_merge10 %[xy], %[b], %[c]\n"
                "ps_merge11 %[c], %[c], %[c]\n"
                "ps_sel %[ab], %[sx], %[a], %[xy]\n"
                "ps_sel %[xy], %[sx], %[xy], %[a]\n"
                "fsel %[a], %[sz], %[b], %[c]\n"
                "fsel %[c], %[sz], %[c], %[b]\n"
                /* The last way in, and at least 0; the first way out */
                "ps_merge11 %[b], %[ab], %[ab]\n"
                "ps_merge11 %[sx], %[xy], %[xy]\n"
                "fsubs %[gap], %[ab], %[b]\n"
                "fsubs %[sz], %[sx], %[xy]\n"
                "fsel %[ab], %[gap], %[ab], %[b]\n"
                "fsel %[xy], %[sz], %[xy], %[sx]\n"
                "fsubs %[gap], %[ab], %[a]\n"
                "fsubs %[sz], %[c], %[xy]\n"
                "fsel %[ab], %[gap], %[ab], %[a]\n"
                "fsel %[xy], %[sz], %[xy], %[c]\n"
                : [a] "=&f"(a), [b] "=&f"(b), [c] "=&f"(c), [sx] "=&f"(sx), [sz] "=&f"(sz), [xy] "=&f"(xy),
                  [ab] "=&f"(ab), [gap] "=&f"(gap)
                : [node] "b"(&node), [scales] "b"(scales), [offsets] "b"(offsets), "m"(node), "m"(*this));
            return std::max(ab, 0.f) <= std::min(xy, leave);
        }
#else
        std::array<int, 3> near_side, far_side;

        void prepare()
        {
            for(int i = 0; i < 3; i++)
            {
                near_side[i] = scale[i] < 0.f ? i + 3 : i;
                far_side[i]  = scale[i] < 0.f ? i : i + 3;
                if(scale[i] < 0.f)
                    std::swap(least[i], most[i]);
            }
        }

        bool meets(btQuantizedBvhNode const& node, btScalar leave) const
        {
            /* The least corner and the greatest, one after the other */
            auto const* const corner = reinterpret_cast<unsigned short const*>(&node);
            btScalar          enter  = 0.f;
            for(int i = 0; i < 3 && enter <= leave; i++)
            {
                enter = std::max(enter, btScalar(corner[near_side[i]]) * scale[i] + least[i]);
                leave = std::min(leave, btScalar(corner[far_side[i]]) * scale[i] + most[i]);
            }
            return enter <= leave;
        }
#endif
    };

    /* Bullet's own walk divides six times a node and goes on past the hit.
     * This one brings the ray to the nodes' integers instead */
    static bool trace_mesh(btBvhTriangleMeshShape const& shape, mesh_hit_t& hit)
    {
        auto&       mesh_shape = const_cast<btBvhTriangleMeshShape&>(shape);
        auto*       tree       = mesh_shape.getOptimizedBvh();
        auto const* mesh       = shape.getMeshInterface();
        if(!tree || !tree->isQuantized() || mesh->getNumSubParts() != 1)
            return false;

        unsigned char const *vertices, *indices;
        int                  vertex_count, vertex_stride, index_stride, faces;
        PHY_ScalarType       vertex_type, index_type;
        mesh->getLockedReadOnlyVertexIndexBase(
            &vertices, vertex_count, vertex_type, vertex_stride, &indices, index_stride, faces, index_type);
        if(vertex_type != PHY_FLOAT || (index_type != PHY_SHORT && index_type != PHY_INTEGER))
            return false;

        constexpr unsigned short zero[3]{0, 0, 0}, most[3]{65535, 65535, 65535};
        btVector3 const          low    = tree->unQuantize(zero);
        btVector3 const          unit   = (tree->unQuantize(most) - low) / 65535.f;
        btVector3 const          span   = hit.m_to - hit.m_from;
        btVector3 const&         scale  = mesh->getScaling();
        /* The ray against a box corner, per axis: where it is along the ray.
         * Rounding may not lose a box, so each is half a unit wider */
        box_test_t box;
        for(int i = 0; i < 3; i++)
        {
            btScalar const inverse = span[i] == 0.f ? btScalar(BT_LARGE_FLOAT) : unit[i] / span[i];
            btScalar const origin  = (hit.m_from[i] - low[i]) / unit[i];
            box.scale[i]           = inverse;
            box.least[i]           = -(origin + .5f) * inverse;
            box.most[i]            = -(origin - .5f) * inverse;
        }
        box.prepare();

        auto const&               nodes = tree->getQuantizedNodeArray();
        btQuantizedBvhNode const* node  = &nodes[0];
        /* The root skips over all of them */
        btQuantizedBvhNode const* const end = node + (node->isLeafNode() ? 1 : node->getEscapeIndex());
        while(node < end)
        {
            bool const leaf = node->isLeafNode();
            if(!box.meets(*node, std::min(hit.m_hitFraction, btScalar(1))))
            {
                node += leaf ? 1 : node->getEscapeIndex();
                continue;
            }
            if(leaf)
            {
                int const            index  = node->getTriangleIndex();
                unsigned char const* corner = indices + index * index_stride;
                btVector3            triangle[3];
                for(int i = 0; i < 3; i++)
                {
                    unsigned const at = index_type == PHY_SHORT
                                            ? reinterpret_cast<unsigned short const*>(corner)[i]
                                            : reinterpret_cast<unsigned int const*>(corner)[i];
                    auto const*    v  = reinterpret_cast<float const*>(vertices + at * vertex_stride);
                    triangle[i]       = btVector3(v[0], v[1], v[2]) * scale;
                }
                hit.processTriangle(triangle, node->getPartId(), index);
            }
            node++;
        }
        return true;
    }
};
