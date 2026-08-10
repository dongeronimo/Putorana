#include "Raycast.h"

#include "graphics/Camera.h"
#include "graphics/Device.h"
#include "graphics/Node.h"
#include "graphics/Swapchain.h"
#include "graphics/World.h"

#include <cmath>

namespace putorana::physics {

namespace {

/**
 * The first camera in a pre-order walk, which is the same rule MeshPass::Collect
 * uses to decide what "the camera" means.
 *
 * The same rule on purpose: a raycast that unprojected through a different
 * camera from the one that drew the frame would put the ray somewhere the user
 * is not looking, and it would do it silently.
 * */
const graphics::Node* FindCamera(const graphics::Node& node) {
    if (node.camera != nullptr) {
        return &node;
    }
    for (const std::unique_ptr<graphics::Node>& child : node.children()) {
        if (const graphics::Node* found = FindCamera(*child)) {
            return found;
        }
    }
    return nullptr;
}

/**
 * One collider against the ray. `nearest` is both the input limit and the output
 * on a true return, which is what keeps the search naturally front to back
 * without sorting: every candidate is only asked about the space in front of the
 * best answer so far.
 * */
bool HitCollider(graphics::Node& node, const Collider& collider, const Ray& ray, float& nearest,
                 RaycastHit& hit) {
    switch (collider.shape) {
        case ColliderShape::Tsdf: {
            recon::Reconstruction* reconstruction = recon::reconstruction_holder::Get();
            if (reconstruction == nullptr) {
                return false;
            }
            // The node's transform IS applied, and an earlier version of this
            // comment said the opposite for a good reason that has since stopped
            // being true. The reconstruction used to be in world space; it is now
            // in anchor space, and this node hangs under the one carrying the
            // anchor's pose. So the ray goes down into that space and the hit
            // comes back out of it.
            //
            // Rigid transforms only, which the parent chain here is: the
            // direction is rotated and not translated, and the distance along it
            // survives unchanged, which is what lets `nearest` stay comparable
            // against colliders in other spaces.
            const glm::mat4 toWorld = node.ComputeWorldMatrix();
            const glm::mat4 toLocal = glm::inverse(toWorld);

            const glm::vec3 localOrigin = glm::vec3(toLocal * glm::vec4(ray.origin, 1.0f));
            const glm::vec3 localDirection = glm::vec3(toLocal * glm::vec4(ray.direction, 0.0f));

            recon::SurfaceHit surface;
            if (!reconstruction->RaycastSurface(localOrigin, localDirection, nearest, surface)) {
                return false;
            }
            nearest = surface.distance;
            hit.point = glm::vec3(toWorld * glm::vec4(surface.point, 1.0f));
            hit.normal = glm::normalize(glm::vec3(toWorld * glm::vec4(surface.normal, 0.0f)));
            hit.distance = surface.distance;
            hit.node = &node;
            hit.fromReconstruction = true;
            hit.chunk = surface.chunk;
            return true;
        }
    }
    return false;
}

void VisitColliders(graphics::Node& node, const Ray& ray, LayerMask layers, float& nearest,
                    RaycastHit& hit, bool& found) {
    if (node.collider.has_value() && Overlaps(node.collider->layers, layers)) {
        if (HitCollider(node, *node.collider, ray, nearest, hit)) {
            found = true;
        }
    }
    for (const std::unique_ptr<graphics::Node>& child : node.children()) {
        VisitColliders(*child, ray, layers, nearest, hit, found);
    }
}

} // namespace

bool Raycast(const graphics::World& world, const Ray& ray, float maxDistance, LayerMask layers,
             RaycastHit& hit) {
    if (maxDistance <= 0.0f || layers == kNoLayers) {
        return false;
    }
    const float lengthSquared = glm::dot(ray.direction, ray.direction);
    if (lengthSquared < 1e-12f) {
        return false;
    }

    const Ray unit{ray.origin, ray.direction / std::sqrt(lengthSquared)};

    float nearest = maxDistance;
    RaycastHit candidate;
    bool found = false;
    VisitColliders(world.root(), unit, layers, nearest, candidate, found);

    if (found) {
        hit = candidate;
    }
    return found;
}

bool ScreenPointToRay(const graphics::World& world, const glm::vec2& viewPoint, Ray& ray) {
    const graphics::Node* cameraNode = FindCamera(world.root());
    if (cameraNode == nullptr) {
        return false;
    }

    graphics::Device& device = world.device();
    if (!device.HasSurface() || !device.HasSwapchain()) {
        return false;
    }
    const graphics::Swapchain& swapchain = device.swapchain();

    // The same two matrices MeshPass builds, from the same places, so that a
    // change to how the scene is projected cannot leave picking behind.
    const glm::mat4 view = glm::inverse(cameraNode->worldMatrix());
    const glm::mat4 projection =
            cameraNode->camera->ProjectionMatrix(swapchain.extent(), swapchain.preTransform());

    // View space to its normalised device coordinates. No Y flip: Android's y
    // grows downward and so does Vulkan's, which is exactly why ArCamera negates
    // row 1 of ARCore's OpenGL-shaped projection on the way in.
    const glm::vec4 viewNdc(viewPoint.x * 2.0f - 1.0f, viewPoint.y * 2.0f - 1.0f, 0.0f, 1.0f);

    // And into the swapchain's, which is the space `projection` above lands in.
    // Applying the rotation here and undoing it inside the inverse below means
    // the two cancel, which is the point: the cancellation is a property of
    // using the renderer's own matrix rather than an assumption about it.
    const glm::vec4 clip = graphics::SurfaceRotation(swapchain.preTransform()) * viewNdc;

    const glm::mat4 inverseViewProjection = glm::inverse(projection * view);
    // Z = 0 is the near plane in Vulkan's [0,1] clip range.
    glm::vec4 onNearPlane = inverseViewProjection * glm::vec4(clip.x, clip.y, 0.0f, 1.0f);
    if (std::abs(onNearPlane.w) < 1e-9f) {
        return false;
    }
    onNearPlane /= onNearPlane.w;

    // The eye, and a point the ray is known to pass through. Taken this way
    // rather than by unprojecting the far plane as well: with a far plane at
    // 1000 m, the far point's coordinates are large numbers whose difference is
    // the small quantity we actually want, and that subtraction is where the
    // precision goes.
    const glm::vec3 eye(cameraNode->worldMatrix()[3]);
    const glm::vec3 delta = glm::vec3(onNearPlane) - eye;
    const float lengthSquared = glm::dot(delta, delta);
    if (lengthSquared < 1e-12f) {
        return false;
    }

    ray.origin = eye;
    ray.direction = delta / std::sqrt(lengthSquared);
    return true;
}

} // namespace putorana::physics
