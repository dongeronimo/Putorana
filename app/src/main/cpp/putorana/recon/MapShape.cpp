#include "MapShape.h"

#include "Internal.h"
#include "Reconstruction.h"

#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace putorana::recon {

namespace {

constexpr const char* kLogTag = "ARReconstructor";

/** Cells of the floor plan. */
constexpr float kCellMetres = 0.05f;

/**
 * The band of the room the floor plan is taken from, above the detected floor.
 *
 * Waist to shoulder. The lower bound clears the floor itself and the skirting,
 * and it clears most of what is loose on the floor of a building site; the upper
 * bound drops the ceiling and its fittings. What is left is walls, doorways,
 * window reveals and furniture, which is exactly the set of things that is both
 * distinctive and unlikely to have moved between visits.
 * */
constexpr float kPlanFloorClearance = 0.35f;
constexpr float kPlanCeilingClearance = 1.80f;

/** Height bins for finding the floor. One voxel tall, so the peak is one surface. */
constexpr float kFloorBinMetres = 0.05f;

/**
 * How level a normal has to be to count as a wall, as |n.y|.
 *
 * 0.3 is about 17 degrees off vertical. Generous on purpose: reconstructed wall
 * normals come from the gradient of a noisy field, and a threshold tight enough
 * to admit only true verticals throws away most of a real wall. What it has to
 * exclude is the FLOOR, whose normal is straight up, and that it does easily.
 * */
constexpr float kWallNormalMaxY = 0.3f;

/** A surface voxel: one the field crosses zero near, and that somebody observed. */
bool IsSurface(const chisel::DistVoxel& voxel, float band) {
    return voxel.GetWeight() > 0.0f && std::fabs(voxel.GetSDF()) <= band;
}

} // namespace

MapShape DescribeShape(const Reconstruction& reconstruction) {
    MapShape shape;

    const Config& config = reconstruction.config();
    const chisel::ChunkManager& chunks =
            detail::Access::ChiselOf(reconstruction).GetChunkManager();
    if (chunks.GetChunks().empty()) {
        return shape;
    }

    const auto edge = static_cast<size_t>(config.chunkVoxels);
    const size_t voxelsPerChunk = edge * edge * edge;
    const float voxelMetres = config.voxelMetres;

    // --- pass one: every surface voxel, as a point ------------------------
    //
    // Kept rather than streamed twice, because the floor has to be found before
    // the plan's height band is known, and walking the whole TSDF a second time
    // costs far more than holding a few tens of thousands of points. A room's
    // surface band is on the order of 40k voxels at 4 cm, which is under half a
    // megabyte here.
    struct Point {
        float x, y, z;
    };
    std::vector<Point> surface;
    surface.reserve(1 << 14);

    for (const auto& entry : chunks.GetChunks()) {
        const chisel::ChunkPtr& chunk = entry.second;
        if (chunk == nullptr || !chunk->HasVoxels()) {
            continue;
        }
        const std::vector<chisel::DistVoxel>& voxels = chunk->GetVoxels();
        const chisel::ChunkID& id = entry.first;

        for (size_t i = 0; i < voxelsPerChunk; ++i) {
            if (!IsSurface(voxels[i], voxelMetres)) {
                continue;
            }
            // Linear index back to local coordinates, the same decomposition
            // Chunk::GetVoxelID performs: id = (z * ny + y) * nx + x.
            const size_t lx = i % edge;
            const size_t ly = (i / edge) % edge;
            const size_t lz = i / (edge * edge);
            surface.push_back(Point{
                    (static_cast<float>(id.x()) * edge + lx + 0.5f) * voxelMetres,
                    (static_cast<float>(id.y()) * edge + ly + 0.5f) * voxelMetres,
                    (static_cast<float>(id.z()) * edge + lz + 0.5f) * voxelMetres,
            });
        }
    }

    shape.surfaceVoxels = static_cast<uint32_t>(surface.size());
    if (surface.size() < 200) {
        // Not a room yet. The threshold is low on purpose: this reports invalid
        // rather than guessing, and the caller says so rather than matching
        // against noise.
        return shape;
    }

    // --- the floor ---------------------------------------------------------
    //
    // The tallest bin of a height histogram, preferring the LOWEST bin that comes
    // close to the tallest. Preferring low is what keeps a ceiling from being
    // taken for a floor: a ceiling is just as flat, just as large, and in a scan
    // that spent longer looking up it can have more voxels. Nothing else in the
    // room is a broad horizontal plane, so the competition is only between those
    // two and a rule as blunt as "the lower one" settles it.
    float minY = surface.front().y;
    float maxY = surface.front().y;
    for (const Point& point : surface) {
        minY = std::min(minY, point.y);
        maxY = std::max(maxY, point.y);
    }

    const auto bins = static_cast<size_t>((maxY - minY) / kFloorBinMetres) + 1;
    std::vector<uint32_t> heights(bins, 0);
    for (const Point& point : surface) {
        ++heights[static_cast<size_t>((point.y - minY) / kFloorBinMetres)];
    }

    uint32_t tallest = 0;
    for (const uint32_t count : heights) {
        tallest = std::max(tallest, count);
    }
    // 0.6 of the tallest: near enough to be the same kind of surface, far enough
    // that a wall's slice through one bin does not qualify.
    const auto qualifies = static_cast<uint32_t>(0.6f * static_cast<float>(tallest));
    size_t floorBin = 0;
    for (size_t bin = 0; bin < bins; ++bin) {
        if (heights[bin] >= qualifies) {
            floorBin = bin;
            break;
        }
    }
    shape.floorHeight = minY + (static_cast<float>(floorBin) + 0.5f) * kFloorBinMetres;
    shape.floorConfidence =
            static_cast<float>(heights[floorBin]) / static_cast<float>(surface.size());

    // --- the floor plan ----------------------------------------------------

    const float bandLow = shape.floorHeight + kPlanFloorClearance;
    const float bandHigh = shape.floorHeight + kPlanCeilingClearance;

    float minX = 0.0f;
    float maxX = 0.0f;
    float minZ = 0.0f;
    float maxZ = 0.0f;
    bool anyInBand = false;
    for (const Point& point : surface) {
        if (point.y < bandLow || point.y > bandHigh) {
            continue;
        }
        if (!anyInBand) {
            minX = maxX = point.x;
            minZ = maxZ = point.z;
            anyInBand = true;
            continue;
        }
        minX = std::min(minX, point.x);
        maxX = std::max(maxX, point.x);
        minZ = std::min(minZ, point.z);
        maxZ = std::max(maxZ, point.z);
    }
    if (!anyInBand) {
        // A scan that only ever saw the floor. Everything above is still true and
        // worth reporting; there is simply no plan to correlate.
        shape.valid = true;
        return shape;
    }

    shape.cellMetres = kCellMetres;
    shape.originX = minX;
    shape.originZ = minZ;
    shape.width = static_cast<int32_t>((maxX - minX) / kCellMetres) + 1;
    shape.depth = static_cast<int32_t>((maxZ - minZ) / kCellMetres) + 1;
    shape.occupancy.assign(static_cast<size_t>(shape.width) * shape.depth, 0);

    for (const Point& point : surface) {
        if (point.y < bandLow || point.y > bandHigh) {
            continue;
        }
        const auto cx = static_cast<int32_t>((point.x - minX) / kCellMetres);
        const auto cz = static_cast<int32_t>((point.z - minZ) / kCellMetres);
        uint8_t& cell = shape.occupancy[static_cast<size_t>(cz) * shape.width + cx];
        if (cell == 0) {
            cell = 1;
            ++shape.occupiedCells;
        }
    }

    // --- the Manhattan orientation ----------------------------------------
    //
    // From MESH normals rather than from the field's gradient, and the trade is
    // written down in MapShape.h: same information, several times cheaper,
    // available a second later than the rest. Zero samples is a legitimate
    // answer, not a failure, and it is what a freshly loaded map reports until
    // the remesh budget has worked through it.
    //
    // Folded into a quarter turn, because a rectangular room's two wall
    // directions are indistinguishable from each other by geometry alone. The
    // histogram of a Manhattan room then has ONE peak instead of two, which is
    // both easier to find and honest about what was actually determined.
    constexpr size_t kAngleBins = 90; // one degree each, over 90 degrees
    std::vector<float> areaBins(kAngleBins, 0.0f);
    std::vector<uint32_t> countBins(kAngleBins, 0);
    uint32_t wallSamples = 0;
    float wallArea = 0.0f;

    for (const auto& entry : chunks.GetAllMeshes()) {
        const chisel::MeshPtr& mesh = entry.second;
        if (mesh == nullptr || mesh->vertices.empty() || mesh->indices.size() < 3) {
            continue;
        }
        // FACE normals from the triangle, not the per-vertex ones the mesh
        // carries. Those come from the field's gradient and are smoothed across
        // the surface, which is what you want for shading and the opposite of
        // what you want here: the question is which way a flat piece of wall
        // faces, and a gradient at a 4 cm voxel answers it with the noise of the
        // whole neighbourhood mixed in.
        // `auto`, because chisel::Vec3List carries Eigen's aligned allocator and
        // spelling the type out as a plain std::vector does not convert.
        const auto& vertices = mesh->vertices;
        for (size_t i = 0; i + 2 < mesh->indices.size(); i += 3) {
            const size_t ia = mesh->indices[i];
            const size_t ib = mesh->indices[i + 1];
            const size_t ic = mesh->indices[i + 2];
            if (ia >= vertices.size() || ib >= vertices.size() || ic >= vertices.size()) {
                continue;
            }
            const chisel::Vec3 cross =
                    (vertices[ib] - vertices[ia]).cross(vertices[ic] - vertices[ia]);
            // Twice the triangle's area, and the length that normalises it. One
            // square root serves as both.
            const float doubleArea = cross.norm();
            if (doubleArea <= 1e-12f) {
                continue;
            }
            const chisel::Vec3 normal = cross / doubleArea;
            if (std::fabs(normal.y()) > kWallNormalMaxY) {
                continue;
            }

            float degrees = std::atan2(normal.z(), normal.x()) * 180.0f / 3.14159265f;
            // Into [0, 90). fmod of a negative stays negative in C++, hence the
            // second step rather than a bare fmod.
            degrees = std::fmod(degrees, 90.0f);
            if (degrees < 0.0f) {
                degrees += 90.0f;
            }
            auto bin = static_cast<size_t>(degrees);
            if (bin >= kAngleBins) {
                bin = kAngleBins - 1;
            }
            areaBins[bin] += doubleArea;
            ++countBins[bin];
            wallArea += doubleArea;
            ++wallSamples;
        }
    }

    shape.wallSamples = wallSamples;
    // Halved once, here, rather than per triangle. Only the ratios matter above.
    shape.wallArea = 0.5f * wallArea;

    if (wallSamples > 0 && wallArea > 0.0f) {
        // Smoothed before the peak is taken. One-degree bins on normals recovered
        // from a 4 cm field scatter across several bins, so the tallest single bin
        // is a sample of the noise rather than of the wall; a 5-bin box puts the
        // peak where the mass actually is. Wrapped, because the axis is circular:
        // 89 degrees and 0 degrees are neighbours.
        std::vector<float> smoothed(kAngleBins, 0.0f);
        for (size_t bin = 0; bin < kAngleBins; ++bin) {
            for (int offset = -2; offset <= 2; ++offset) {
                const auto source = static_cast<size_t>(
                        (static_cast<int>(bin) + offset + static_cast<int>(kAngleBins)) %
                        static_cast<int>(kAngleBins));
                smoothed[bin] += areaBins[source];
            }
        }

        size_t peak = 0;
        for (size_t bin = 1; bin < kAngleBins; ++bin) {
            if (smoothed[bin] > smoothed[peak]) {
                peak = bin;
            }
        }
        shape.manhattanDegrees = static_cast<float>(peak) + 0.5f;

        // The mass within +-5 bins of the peak, wrapped for the same reason.
        // Uniform noise scores 11/90 = 0.12, which is the bar this has to clear.
        float nearPeakArea = 0.0f;
        uint32_t nearPeakCount = 0;
        for (int offset = -5; offset <= 5; ++offset) {
            const auto bin = static_cast<size_t>(
                    (static_cast<int>(peak) + offset + static_cast<int>(kAngleBins)) %
                    static_cast<int>(kAngleBins));
            nearPeakArea += areaBins[bin];
            nearPeakCount += countBins[bin];
        }
        shape.manhattanConfidence = nearPeakArea / wallArea;
        shape.manhattanConfidenceByCount =
                static_cast<float>(nearPeakCount) / static_cast<float>(wallSamples);
    }

    shape.valid = true;
    return shape;
}

void LogShape(const char* what, const MapShape& shape) {
    if (!shape.valid) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE shape %s: too little surface to describe (%u voxels). "
                            "Nothing to relocalise with or against.",
                            what, shape.surfaceVoxels);
        return;
    }

    __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "RECONPROBE shape %s: %u surface voxels; floor at y = %.2f m holding %.0f%% of "
            "them; floor plan %d x %d cells of %.0f cm (%.1f x %.1f m) from origin "
            "(%.2f, %.2f), %u cells occupied (%.0f%% fill).",
            what, shape.surfaceVoxels, shape.floorHeight, 100.0f * shape.floorConfidence,
            shape.width, shape.depth, shape.cellMetres * 100.0f,
            shape.width * shape.cellMetres, shape.depth * shape.cellMetres, shape.originX,
            shape.originZ, shape.occupiedCells,
            shape.width * shape.depth > 0
                    ? 100.0f * static_cast<float>(shape.occupiedCells) /
                              static_cast<float>(shape.width * shape.depth)
                    : 0.0f);

    // Its own line, because it is the number the whole yaw stage rests on and it
    // is the one under suspicion. UNIFORM NOISE SCORES 12%: an 11-bin window over
    // 90 bins. That is the bar, not zero, and printing it beside the result is
    // what stops a weak peak from reading as a strong one.
    __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "RECONPROBE shape %s Manhattan: %.1f deg, %.0f%% of %.1f m2 of wall within 5 deg "
            "(by triangle COUNT instead: %.0f%% of %u triangles). Uniform noise scores 12%%. "
            "By area is the one to believe: a wall is a few large triangles and clutter is "
            "thousands of small ones, so counting lets the contents of a room outvote its "
            "walls. If both readings sit near 12%%, the room is genuinely not Manhattan and "
            "yaw cannot be derived from wall directions at all.",
            what, shape.manhattanDegrees, 100.0f * shape.manhattanConfidence, shape.wallArea,
            100.0f * shape.manhattanConfidenceByCount, shape.wallSamples);
}

} // namespace putorana::recon
