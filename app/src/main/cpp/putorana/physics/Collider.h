#ifndef PUTORANA_PHYSICS_COLLIDER_H
#define PUTORANA_PHYSICS_COLLIDER_H

#include "LayerMask.h"

namespace putorana::physics {

/**
 * What a collider's geometry is. One entry today.
 *
 * The switch that reads this exists in Raycast.cpp with a single case, which
 * looks like ceremony and is not. Everything a collision system will ever need
 * is a shape whose signed distance is cheap to evaluate: a sphere is
 * |p - c| - r, a box is a few maxes, a capsule is the distance to a segment
 * minus a radius. The one below is the same kind of object arrived at from the
 * other direction, a distance field that was SAMPLED rather than derived. Adding
 * the analytic ones is adding cases here, not rewriting the query.
 *
 * What is NOT here is a mesh collider, and that absence is a position. A mesh
 * needs a BVH, a BVH has to be built and refitted, and a deforming mesh has to
 * refit it every frame. Static props are the case where it pays, and there are
 * none yet.
 * */
enum class ColliderShape : uint32_t {
    /**
     * The reconstruction's own surface, queried by marching its TSDF.
     *
     * The odd one out in two ways worth knowing before using it. It IGNORES the
     * owning node's transform: the reconstruction is already in world space, so
     * moving the node moves nothing. And it does not belong to the node the way
     * a sphere would; the node is a handle to ask through, which is why there is
     * exactly one of these in a scene rather than one per chunk. See
     * OpenChiselWorld::CreateWorld for why that is not the obvious choice.
     * */
    Tsdf,
};

/**
 * Present on a node means the node can be hit by a query. Absent means it cannot,
 * whatever it draws.
 *
 * That separation is the whole point of the component existing at all, rather
 * than the raycast reading Renderable: clickable, navigable and visible are
 * three different properties of an object, and an engine that ties them together
 * is one that cannot express an invisible wall or a decoration you walk through.
 *
 * A small, concrete, copyable value type, so Node holds it in an optional
 * inline, with no allocation, for the same reasons Renderable gives. When the
 * analytic shapes arrive their parameters (a radius, half extents) go in here
 * next to `shape`, and the struct is still small enough that a union would be
 * optimising the wrong thing.
 * */
struct Collider {
    ColliderShape shape;
    LayerMask layers;

    /**
     * Named rather than aggregate-initialised, because there is no sensible
     * default shape to fall back on: a Collider with no shape decided is not a
     * thing that should be constructible. Each shape gets one of these as it is
     * written.
     * */
    static Collider Tsdf(LayerMask layers) {
        return Collider{ColliderShape::Tsdf, layers};
    }
};

} // namespace putorana::physics

#endif //PUTORANA_PHYSICS_COLLIDER_H
