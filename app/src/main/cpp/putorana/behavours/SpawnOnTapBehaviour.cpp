#include "SpawnOnTapBehaviour.h"

#include "graphics/Node.h"
#include "graphics/World.h"
#include "physics/Raycast.h"

#include <android/log.h>

#include <string>

namespace putorana::behaviours {

    namespace {
        constexpr const char* kLogTag = "ARReconstructor";
    }

    SpawnOnTapBehaviour::SpawnOnTapBehaviour(putorana::graphics::Node* node,
                                             putorana::graphics::World& world,
                                             putorana::graphics::Mesh& mesh,
                                             putorana::graphics::Material* material)
        : BaseBehaviour(node), world_(world), mesh_(mesh), material_(material) {
        //This is how BaseBehaviour spells "I have a late update": an optional
        //std::function set by the subclass rather than a virtual it overrides.
        //The `self` argument is what makes the cast below legal without
        //capturing `this`, which would break if the behaviour were ever moved.
        lateUpdate = [](float, BaseBehaviour* self) {
            static_cast<SpawnOnTapBehaviour*>(self)->LateUpdate();
        };
    }

    void SpawnOnTapBehaviour::LateUpdate() {
        taps_.clear();
        putorana::input::Drain(taps_);

        for (const putorana::input::Tap& tap : taps_) {
            physics::Ray ray;
            if (!physics::ScreenPointToRay(world_, tap.point, ray)) {
                //No camera or no swapchain. Both are transient states around a
                //surface being rebuilt, so this is not worth a log line every
                //time it happens.
                continue;
            }

            physics::RaycastHit hit;
            if (!physics::Raycast(world_, ray, maxDistance, layers, hit)) {
                //A miss is the ordinary outcome of tapping the sky, or of
                //tapping a wall the phone has not scanned yet. Logged because
                //while this is the only feature using the ray, "nothing
                //happened" and "the raycast is broken" look identical from the
                //outside.
                __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                    "tap at (%.3f, %.3f): no hit within %.2f m",
                                    tap.point.x, tap.point.y, maxDistance);
                continue;
            }

            __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                "tap at (%.3f, %.3f): hit (%.3f, %.3f, %.3f) at %.3f m, "
                                "normal (%.2f, %.2f, %.2f), chunk (%d, %d, %d)",
                                tap.point.x, tap.point.y, hit.point.x, hit.point.y, hit.point.z,
                                hit.distance, hit.normal.x, hit.normal.y, hit.normal.z,
                                hit.chunk.x, hit.chunk.y, hit.chunk.z);

            Spawn(hit.point, hit.normal);
        }
    }

    void SpawnOnTapBehaviour::Spawn(const glm::vec3& point, const glm::vec3& normal) {
        graphics::Node* node = world_.root().AddChild(
                graphics::Node::Create("spawned" + std::to_string(spawned_++)));
        if (node == nullptr) {
            return;
        }

        graphics::Renderable renderable(mesh_);
        renderable.material = material_;
        node->renderable = renderable;

        node->scale = glm::vec3(size);
        //Half an edge out along the normal, so the cube SITS on the surface
        //rather than being buried to its middle in it. Doing it in world space
        //is only correct because the node is a child of ROOT, which has no
        //transform; a real prefab system does this in the parent's space.
        node->position = point + normal * (size * 0.5f);
        //Aims the node's -Z into the surface, so its +Z is the normal. glTF's
        //convention, which is the one Node::LookAt speaks; Unity would aim +Z
        //the other way. For a cube any orientation reads the same, and it is
        //here so that the first thing that is NOT a cube inherits an
        //orientation that means something.
        node->LookAt(point);
        //LookAt read a fresh world matrix by walking the parents, but the node
        //itself was created after World::Update closed this frame's matrices, so
        //its own cache is still identity. Without this it draws at the origin
        //for exactly one frame, which reads as a cube flickering into place.
        node->UpdateWorldMatrices();
    }

}
