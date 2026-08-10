#ifndef PUTORANA_PHYSICS_LAYERMASK_H
#define PUTORANA_PHYSICS_LAYERMASK_H

#include <cstdint>

namespace putorana::physics {

/**
 * What a collider IS, one bit each, so a query can ask for some of them and
 * ignore the rest.
 *
 * Deliberately the same shape as graphics::RenderPassBit, and deliberately NOT
 * the same type. That one answers "which pass draws this", a question about
 * rendering; this one answers "what kind of thing is this", a question about the
 * world. They have to be able to disagree: the reconstructed surface is
 * clickable and not navigable, a trigger volume is collidable and not drawn at
 * all, and a decorative mesh is drawn and touched by nothing. Sharing one mask
 * between them would mean inventing render-pass bits for objects nobody renders,
 * and would make changing an object's shader change whether it can be clicked.
 *
 * 32 layers, because the mask is a uint32_t, which is also where Unity's limit
 * of 32 comes from. If that ever binds, the fix is a wider integer and not a
 * second mask.
 *
 * Two bits, because two kinds of thing exist. New ones get added when something
 * reads them, not before, which is the rule RenderPassBit already states.
 * */
enum class Layer : uint32_t {
    /** Anything spawned into the scene. The layer an ordinary object wants. */
    Default = 1u << 0,

    /**
     * The surface the reconstruction has found. Its own layer from the start,
     * because the first thing anybody will want is to hit the room WITHOUT
     * hitting the objects already standing on it, or the reverse.
     * */
    ReconstructedWorld = 1u << 1,
};

/**
 * An OR of Layer values.
 *
 * Plain uint32_t and not Layer, for the reason RenderPassMask gives: the OR of
 * two enumerators is not itself an enumerator, and typing it as the enum would
 * be a lie the compiler happens to accept.
 * */
using LayerMask = uint32_t;

constexpr LayerMask kNoLayers = 0u;
constexpr LayerMask kAllLayers = 0xFFFFFFFFu;

constexpr LayerMask operator|(Layer a, Layer b) {
    return static_cast<LayerMask>(a) | static_cast<LayerMask>(b);
}

constexpr LayerMask operator|(LayerMask a, Layer b) {
    return a | static_cast<LayerMask>(b);
}

/** Does a collider on `layers` answer a query asking for `query`? */
constexpr bool Overlaps(LayerMask layers, LayerMask query) {
    return (layers & query) != 0;
}

} // namespace putorana::physics

#endif //PUTORANA_PHYSICS_LAYERMASK_H
