#ifndef ARRECONSTRUCTOR_SPAWNONTAPBEHAVIOUR_H
#define ARRECONSTRUCTOR_SPAWNONTAPBEHAVIOUR_H

#include "BaseBehaviour.h"
#include "input/Tap.h"
#include "physics/LayerMask.h"

#include <glm/glm.hpp>

#include <vector>

namespace putorana::graphics {
    class Material;
    class Mesh;
    class World;
}

namespace putorana::behaviours {

    //Turns a tap into an object standing on whatever the tap hit.
    //
    //The first consumer of physics::Raycast, and it exists to prove the chain
    //end to end: a finger on the glass, a ray through the AR projection, the
    //reconstruction's TSDF, and a world position solid enough to put something
    //on. Everything it does is what a real spawner would do, minus the choice
    //of what to spawn.
    //
    //It lives on a node but is not ABOUT that node: it reads the world and adds
    //children to its root. Any node will do and the camera's is as good as any,
    //which is a smell the behaviour system has and this is not the place to fix
    //it. Unity would call this a manager and put it on an empty GameObject.
    //
    //## This is what needs a prefab system, and it needs one soon
    //
    //What can be spawned here is ONE node with ONE mesh and ONE material, fixed
    //when the world was built. Anything with two nodes (a ship with a mast) or
    //two materials (a rock with moss on it) cannot be spawned at all, because
    //nothing instantiates a subtree: Node is deliberately non-copyable and
    //cloning one, in its own words, "belongs to whatever implements prefabs".
    //LoadGltf already hands back DETACHED roots so they can be kept as
    //templates, and nothing yet keeps one.
    //
    //Two smaller symptoms of the same gap are in Spawn below: the placement
    //arithmetic is world space and only correct because ROOT has no transform,
    //and a spawned node has nowhere to put a behaviour's owning unique_ptr
    //except the concrete world's own vector.
    //
    //## Why the work is in the late update
    //
    //A raycast reads cached world matrices, and World::Visit runs a node's
    //behaviours BEFORE closing that node's matrix. During update the tree is
    //therefore a mix of this frame's matrices and the last one's, split at
    //wherever this behaviour happens to sit, and the camera's own matrix may or
    //may not have closed yet depending on tree order. By the late update all of
    //them have.
    class SpawnOnTapBehaviour : public BaseBehaviour {
    public:
        //`mesh` and `material` are the world's, and must outlive this. `world`
        //is where the spawned nodes go and what the ray is cast against.
        SpawnOnTapBehaviour(putorana::graphics::Node* node, putorana::graphics::World& world,
                            putorana::graphics::Mesh& mesh, putorana::graphics::Material* material);

        //Nothing. Everything happens in the late update; see the class comment.
        void update(float dt) override {}

        //How far a tap reaches, in metres. 5 is a room, and past a few metres
        //ARCore's depth is too coarse for a tap to mean a particular spot
        //anyway.
        float maxDistance = 5.0f;

        //Which colliders a tap can hit.
        physics::LayerMask layers = physics::kAllLayers;

        //Edge of the spawned cube, in metres.
        float size = 0.08f;

    private:
        void LateUpdate();

        //Places one object at a hit.
        void Spawn(const glm::vec3& point, const glm::vec3& normal);

        putorana::graphics::World& world_;
        putorana::graphics::Mesh& mesh_;
        putorana::graphics::Material* material_;

        //Reused so a frame with no taps allocates nothing, which is most of them.
        std::vector<putorana::input::Tap> taps_;

        //Only for the name given to each spawned node, so two of them can be
        //told apart in a log or a debugger.
        uint32_t spawned_ = 0;
    };

}

#endif //ARRECONSTRUCTOR_SPAWNONTAPBEHAVIOUR_H
