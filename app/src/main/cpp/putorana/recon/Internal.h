#ifndef PUTORANA_RECON_INTERNAL_H
#define PUTORANA_RECON_INTERNAL_H

#include "Reconstruction.h"

#include <open_chisel/Chisel.h>

namespace putorana::recon::detail {

/**
 * The inside of recon::Reconstruction, for the other translation units of THIS
 * library.
 *
 * A private header, and the distinction from Reconstruction.h is the whole point
 * of having two. That one is public and may not mention an Eigen type, for
 * reasons that are a build setting and not a style rule (see its comment, and
 * recon/README.md). This one is Eigen all the way down and is includable only by
 * sources inside putorana_recon, which are the ones compiled with the NDEBUG and
 * -O3 that Eigen needs.
 *
 * It exists because serialisation is its own concern and deserves its own file:
 * Reconstruction.cpp is already long, and a file format is the kind of thing
 * that wants to be read on its own. The two alternatives were putting the format
 * in with the integrator, or widening Reconstruction's public interface with
 * chisel:: types -- and the second is the exact mistake the boundary exists to
 * prevent.
 *
 * A struct rather than free functions so the public header can befriend it by
 * name without ever mentioning a chisel type: `struct Access;` is a declaration
 * that drags in nothing at all.
 * */
struct Access {

    /** The library instance behind `reconstruction`. Never null. */
    static chisel::Chisel& ChiselOf(Reconstruction& reconstruction);
    static const chisel::Chisel& ChiselOf(const Reconstruction& reconstruction);

    /**
     * Throws away everything DERIVED from the map that is about to be replaced:
     * the pending change lists, the set of chunks known to hold geometry, and
     * the remesh cycle in progress.
     *
     * For a load, after the chunks are gone and before the new ones arrive.
     * Skipping it would leave the loaded map reporting removals for chunks that
     * belonged to the previous one, and re-meshing coordinates that now mean
     * somewhere else.
     * */
    static void ForgetDerivedState(Reconstruction& reconstruction);
};

} // namespace putorana::recon::detail

#endif // PUTORANA_RECON_INTERNAL_H
