#ifndef PUTORANA_GRAPHICS_ARPLANE_H
#define PUTORANA_GRAPHICS_ARPLANE_H

#include <cstdint>

namespace putorana::graphics {

/**
 * Present on a node means the node draws one of ARCore's detected planes, and
 * this is WHICH one.
 *
 * ## Why a plane needs an identity at all, when a chunk does not
 *
 * A chunk of reconstructed space is a coordinate: chunk (3, 0, 1) is the same
 * piece of the world for as long as the app runs, and a chunk that empties out
 * is one the sensor has not seen enough of yet, so its node is kept for when it
 * comes back.
 *
 * A plane is the opposite. ARCore invents them, grows them, and MERGES them: the
 * moment it realises two patches are one wall it subsumes one into the other and
 * the subsumed one is gone for good. It is never coming back, its id will never
 * be issued again, and a node left behind for it would draw a wall that ARCore
 * has stopped believing in. So plane nodes have to be swept, and sweeping needs
 * a name to compare against the list ARCore published this frame.
 *
 * ## What this field is and is not doing
 *
 * The sweep itself is a map from id to node, kept by the world, because that is
 * what can be looked up. This field is the REVERSE link, and it is here for the
 * same reason SpaceChunk is: so that a node found by walking the tree, in a
 * debugger or in a pass that wants to treat planes differently from geometry,
 * says what it is instead of being an anonymous transform with a mesh.
 *
 * ## Session scoped, and it must never be stored
 *
 * The value is ARCore's trackable pointer (see ar::Plane::id). It is stable while
 * the plane lives and meaningless once the session ends, so nothing may put it in
 * a file or carry it across a resume. The nodes carrying it die with the Device
 * anyway, which is the same lifetime, so the rule costs nothing to keep.
 * */
struct ArPlane {
    uint64_t id = 0;
};

} // namespace putorana::graphics

#endif //PUTORANA_GRAPHICS_ARPLANE_H
