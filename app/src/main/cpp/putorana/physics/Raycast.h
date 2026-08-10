#ifndef PUTORANA_PHYSICS_RAYCAST_H
#define PUTORANA_PHYSICS_RAYCAST_H

#include "LayerMask.h"
#include "recon/Reconstruction.h"

#include <glm/glm.hpp>

namespace putorana::graphics {
class Node;
class World;
} // namespace putorana::graphics

namespace putorana::physics {

/** A half line in WORLD space. */
struct Ray {
    glm::vec3 origin{0.0f};

    /**
     * Need not be unit: Raycast normalises a copy. It has to, because a caller
     * that built the direction by subtracting two points has no reason to have
     * done it, and a distance measured along an unnormalised direction is in
     * units of nothing.
     * */
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
};

/** Where a ray met a collider. */
struct RaycastHit {
    /** World space, metres. */
    glm::vec3 point{0.0f};

    /** Unit, pointing out of the surface. */
    glm::vec3 normal{0.0f, 1.0f, 0.0f};

    /** Along the ray from its origin, in metres. */
    float distance = 0.0f;

    /**
     * The node carrying the collider that was hit. Never null on a true return.
     *
     * For a Tsdf collider this is the single node that holds the reconstruction's
     * collider, NOT the chunk node whose mesh is drawn there. Which chunk was hit
     * is in `chunk` below. See ColliderShape::Tsdf.
     * */
    graphics::Node* node = nullptr;

    /** True when the collider was ColliderShape::Tsdf, which is when `chunk` means anything. */
    bool fromReconstruction = false;

    /** Only valid while fromReconstruction. */
    recon::ChunkKey chunk;
};

/**
 * The nearest collider a ray meets within `maxDistance`, among those in
 * `layers`. Returns false and leaves `hit` untouched when it meets none.
 *
 * Walks the scene tree, which is the broadphase, and today that is enough: there
 * is exactly one collider in it. The moment there are hundreds this wants the
 * world-space AABB test that Renderable::WorldBounds already computes, and the
 * moment there are thousands it wants a real spatial structure. Neither is here
 * because neither can be tuned against a scene that does not exist.
 *
 * Reads every node's CACHED world matrix, so it is only correct after
 * World::Update has closed them, which means a behaviour must call this from its
 * LATE update and not its update. World::Visit runs a node's behaviours BEFORE
 * closing that node's matrix, so during update the tree is a mix of this frame's
 * matrices and the previous frame's, split at wherever the caller sits.
 *
 * Render thread only.
 * */
bool Raycast(const graphics::World& world, const Ray& ray, float maxDistance, LayerMask layers,
             RaycastHit& hit);

/**
 * The ray through a point on the screen, in world space. False when there is no
 * camera in the world or no swapchain to ask about the viewport.
 *
 * ## The coordinates, and why they are normalised
 *
 * `viewPoint` is normalised in the ANDROID VIEW's own space: (0,0) is the top
 * left corner of the SurfaceView, (1,1) the bottom right. Normalised rather than
 * pixels so that nothing on this side has to know the view's size, which is a
 * number the C++ half does not have a trustworthy copy of: Device is told the
 * window's dimensions while the swapchain's extent comes from the surface's
 * currentExtent, and on a rotated phone those two have their width and height
 * swapped. Dividing on the Kotlin side, where the MotionEvent and the View that
 * produced it are both in hand, removes the chance of dividing by the wrong one.
 *
 * The rotation is still handled here, because it has to be: the point arrives in
 * what the user sees and the projection draws into a swapchain carrying a
 * preTransform, and those differ by exactly graphics::SurfaceRotation. Skipping
 * it does not fail, it puts the ray 90 degrees away from the finger in portrait.
 *
 * ## Where the ray starts
 *
 * At the camera's position, so `distance` is measured from the device. Unity's
 * ScreenPointToRay starts on the near clip plane instead, which for this app
 * would report every distance 0.1 m short.
 * */
bool ScreenPointToRay(const graphics::World& world, const glm::vec2& viewPoint, Ray& ray);

} // namespace putorana::physics

#endif //PUTORANA_PHYSICS_RAYCAST_H
