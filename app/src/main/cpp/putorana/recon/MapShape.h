#ifndef PUTORANA_RECON_MAPSHAPE_H
#define PUTORANA_RECON_MAPSHAPE_H

#include <cstdint>
#include <vector>

namespace putorana::recon {

class Reconstruction;

/**
 * A room reduced to the few quantities relocalisation can match on.
 *
 * ## Why a room becomes this and not a point cloud
 *
 * Matching two TSDFs directly is a six-dimensional search over millions of
 * voxels. Almost all of that is wasted, because indoors almost all of it is
 * already known:
 *
 *   - pitch and roll are fixed by GRAVITY. ARCore's world frame is gravity
 *     aligned and the anchor is placed with identity rotation, so both the stored
 *     map and the live scan are already level. Two frames that are both level
 *     differ by a yaw and a translation, and by nothing else;
 *   - yaw is fixed up to 90 degrees by the fact that interiors are MANHATTAN.
 *     The walls of a room run in two perpendicular directions, so a histogram of
 *     wall normals folded into a quarter turn has one peak, and the difference
 *     between two rooms' peaks is the yaw between them modulo 90 degrees. Four
 *     candidates remain and they are cheap to try;
 *   - the vertical translation is fixed by the FLOOR. Both maps have one, and it
 *     is the largest horizontal surface in either.
 *
 * What is left is a translation in the horizontal plane, which is small enough to
 * brute force against a 2D occupancy grid. That is what [MapShape] carries: the
 * floor height, the Manhattan yaw, and the floor plan.
 *
 * ## What this deliberately throws away
 *
 * Colour, and everything else about how the room LOOKS. That is the whole point
 * of the approach: the reason to come back to a construction site is that the
 * site changed, so the wall that was bare is tiled now. Tiling moves a wall by
 * the thickness of the finish and changes its appearance completely. Shape is
 * what a renovation preserves, which is why this matches on shape and why
 * ARCore's Cloud Anchors, which match on visual feature points, degrade exactly
 * when they are most needed.
 * */
struct MapShape {

    /** False when there was not enough observed surface to describe anything. */
    bool valid = false;

    /** Surface voxels this was built from. The denominator for everything below. */
    uint32_t surfaceVoxels = 0;

    // --- the floor ---------------------------------------------------------

    /**
     * Height of the dominant horizontal surface, in the map's own frame.
     *
     * Not necessarily y = 0: the anchor is placed at the CAMERA's position on the
     * first well-tracked frame, so the origin sits at however high the phone was
     * being held. Two visits to the same room by two different people have
     * different origin heights, which is exactly why this has to be measured in
     * each map rather than assumed in either.
     * */
    float floorHeight = 0.0f;

    /**
     * Share of surface voxels in the floor's height bin, 0 to 1.
     *
     * Low means no dominant horizontal surface was found, which happens on a scan
     * that only ever looked at a wall. The floor plan below is then measured from
     * a height that means nothing, and the match should not be trusted.
     * */
    float floorConfidence = 0.0f;

    // --- the walls ---------------------------------------------------------

    /**
     * The Manhattan orientation, in DEGREES within [0, 90).
     *
     * Modulo a quarter turn on purpose: a rectangular room's walls run in two
     * perpendicular directions and there is no way to tell which is which from
     * geometry alone. Two maps' values subtract to a yaw with four candidate
     * resolutions, 90 degrees apart, and trying all four is cheaper than any
     * scheme for choosing between them would be.
     * */
    float manhattanDegrees = 0.0f;

    /**
     * Share of wall AREA within +-5 degrees of that orientation, 0 to 1.
     *
     * The measure of how Manhattan the room actually is. Uniform noise reads
     * 11/90 = 0.12, so that, and not zero, is the number this has to beat before
     * a yaw candidate derived from it means anything.
     *
     * By AREA, and the difference from counting is the whole reason this number
     * can be trusted at all. A wall is a handful of large triangles and clutter
     * is thousands of small ones, so counting normals lets a room's contents
     * outvote its walls by an order of magnitude while describing far less
     * surface. See [manhattanConfidenceByCount], which is kept precisely so the
     * two can be compared rather than argued about.
     * */
    float manhattanConfidence = 0.0f;

    /**
     * The same figure computed by counting triangles instead of weighting them.
     *
     * Kept as a control. If the two are close, clutter and walls are aligned the
     * same way and the weighting changes nothing; if the area figure is much
     * higher, the room IS Manhattan and it was the instrument that said otherwise.
     * */
    float manhattanConfidenceByCount = 0.0f;

    /** Triangles considered, and their total area. 0 means no meshes yet. */
    uint32_t wallSamples = 0;
    float wallArea = 0.0f;

    // --- the floor plan ----------------------------------------------------

    /** Metres per cell of [occupancy]. */
    float cellMetres = 0.0f;

    /** Grid size, and the map-frame position of cell (0, 0)'s corner. */
    int32_t width = 0;
    int32_t depth = 0;
    float originX = 0.0f;
    float originZ = 0.0f;

    /**
     * Row-major, `width` by `depth`, 1 where a surface stands and 0 elsewhere.
     *
     * Built from the band between waist and shoulder height above the floor
     * rather than from everything. Excluding the floor is what makes it a floor
     * PLAN instead of a silhouette of the whole scan, and the floor is the one
     * surface guaranteed to be present everywhere the phone looked, so leaving it
     * in would fill the grid solid and match everything equally well. Excluding
     * the ceiling costs nothing and drops light fittings.
     * */
    std::vector<uint8_t> occupancy;

    /** Cells set. The useful size of the match, and the cost of correlating it. */
    uint32_t occupiedCells = 0;
};

/**
 * Reduces whatever `reconstruction` currently holds to its shape.
 *
 * RENDER THREAD ONLY, like everything that reads the voxels.
 *
 * The floor and the floor plan come from the VOXELS, so they work the instant a
 * map is loaded. The Manhattan orientation comes from mesh normals, so it needs
 * the chunks to have been meshed and reports `wallSamples == 0` until they have.
 * That split is not ideal and it is deliberate for now: the alternative is
 * central differences on the field per surface voxel, which is the same
 * information at several times the cost, and relocalisation is a user-triggered
 * action that happens seconds after a load, by which time the remesh budget has
 * long since caught up.
 * */
MapShape DescribeShape(const Reconstruction& reconstruction);

/** One log line per field, phrased so two maps can be compared by eye. */
void LogShape(const char* what, const MapShape& shape);

} // namespace putorana::recon

#endif // PUTORANA_RECON_MAPSHAPE_H
