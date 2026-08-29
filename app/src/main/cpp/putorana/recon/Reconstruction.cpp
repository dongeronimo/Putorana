#include "Reconstruction.h"

#include "Internal.h"

#include <open_chisel/Chisel.h>
#include <open_chisel/ProjectionIntegrator.h>
#include <open_chisel/camera/DepthImage.h>
#include <open_chisel/camera/PinholeCamera.h>
#include <open_chisel/camera/YuvColorImage.h>

#include <android/log.h>

// glm::angle and glm::axis for quaternions live here rather than in
// gtc/quaternion.hpp, and naming the header is cheaper than finding that out
// again from a link error.
#include <glm/ext/quaternion_trigonometric.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace putorana::recon {

namespace {

constexpr const char* kLogTag = "ARReconstructor";

chisel::ChunkID ToChunkId(const ChunkKey& key) {
    return {key.x, key.y, key.z};
}

ChunkKey ToChunkKey(const chisel::ChunkID& id) {
    return ChunkKey{id.x(), id.y(), id.z()};
}

/** A [0, 1] float to a colour byte, rounded and clamped. */
uint8_t ToByte(float value) {
    return static_cast<uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

/**
 * ARCore's camera-to-world pose, as the extrinsic OpenChisel wants.
 *
 * Two conventions meet here and they disagree on two axes. The intrinsics --
 * and therefore everything ProjectionIntegrator does with them -- are computer
 * vision convention: +X right, +Y DOWN, +Z FORWARD out of the lens. That is why
 * the integrator rejects points with `voxelCenterInCamera.z() < 0` and reads
 * depth off `.z()` directly. ARCore's pose is OpenGL convention: +Y UP, camera
 * looking down its own -Z.
 *
 * So the transform is the pose composed with a flip of Y and Z. This is exactly
 * the same pair of sign flips Unproject.cpp applies per point, written once as a
 * matrix -- and if the two ever disagree, the point cloud and the reconstruction
 * will land in different places, which is the cheapest possible way to notice.
 * */
chisel::Transform ToExtrinsic(const ar::CameraPose& pose) {
    // glm's quat constructor takes w FIRST; ARCore's raw array has it LAST.
    const Eigen::Quaternionf rotation(pose.rotation[3], pose.rotation[0], pose.rotation[1],
                                      pose.rotation[2]);

    chisel::Transform transform = chisel::Transform::Identity();
    transform.linear() = rotation.toRotationMatrix() *
                         Eigen::DiagonalMatrix<float, 3>(1.0f, -1.0f, -1.0f);
    transform.translation() =
            Eigen::Vector3f(pose.translation[0], pose.translation[1], pose.translation[2]);
    return transform;
}

/**
 * `pose`, which is in ARCore world space, expressed relative to `anchor`.
 *
 * This is the one line that makes the voxel grid immune to ARCore moving its own
 * world frame. Everything downstream keeps working in whatever space it is
 * handed, so applying the change here means the grid, the chunk origins and the
 * raycast all move together by construction rather than by three agreeing edits.
 *
 * Composing inverse(anchor) with pose, for rigid transforms:
 *
 *     q = conj(qa) * qp
 *     t = conj(qa) * (tp - ta)
 *
 * The full quaternion inverse, and not just the translation difference, even
 * though Subsystem places the anchor with identity rotation. ARCore's correction
 * to an anchor is free to include rotation, and that correction is precisely the
 * event this exists to absorb, so assuming the rotation stays identity would
 * break it exactly when it matters.
 * */
ar::CameraPose RelativeTo(const ar::CameraPose& anchor, const ar::CameraPose& pose) {
    // w FIRST for Eigen, LAST in ARCore's raw array. Same swap as ToExtrinsic.
    const Eigen::Quaternionf anchorRotation(anchor.rotation[3], anchor.rotation[0],
                                            anchor.rotation[1], anchor.rotation[2]);
    const Eigen::Quaternionf poseRotation(pose.rotation[3], pose.rotation[0], pose.rotation[1],
                                          pose.rotation[2]);
    const Eigen::Quaternionf inverseAnchor = anchorRotation.conjugate();

    const Eigen::Vector3f anchorTranslation(anchor.translation[0], anchor.translation[1],
                                            anchor.translation[2]);
    const Eigen::Vector3f poseTranslation(pose.translation[0], pose.translation[1],
                                          pose.translation[2]);

    const Eigen::Quaternionf rotation = inverseAnchor * poseRotation;
    const Eigen::Vector3f translation = inverseAnchor * (poseTranslation - anchorTranslation);

    ar::CameraPose out;
    out.rotation[0] = rotation.x();
    out.rotation[1] = rotation.y();
    out.rotation[2] = rotation.z();
    out.rotation[3] = rotation.w();
    out.translation[0] = translation.x();
    out.translation[1] = translation.y();
    out.translation[2] = translation.z();
    return out;
}

/**
 * `pose`, which is camera-to-anchor, expressed camera-to-map.
 *
 * The whole of relocalisation's effect on integration is this one line of
 * composition. New observations then land in the stored map's frame, in register
 * with what is already there, instead of forming a second copy of the room at
 * whatever angle this session's anchor happens to sit.
 *
 * Left-composed onto the pose's rotation, which is the side that matters:
 * ToExtrinsic applies the vision/OpenGL axis flip on the RIGHT, so a frame change
 * belongs on the left and the two cannot be confused for one another.
 * */
ar::CameraPose InMapFrame(const Rigid& mapFromAnchor, const ar::CameraPose& pose) {
    // w FIRST for glm, LAST in ARCore's raw array. Same swap as everywhere else.
    const glm::quat poseRotation(pose.rotation[3], pose.rotation[0], pose.rotation[1],
                                 pose.rotation[2]);
    const glm::vec3 poseTranslation(pose.translation[0], pose.translation[1],
                                    pose.translation[2]);

    const glm::quat rotation = mapFromAnchor.rotation * poseRotation;
    const glm::vec3 translation = mapFromAnchor.Apply(poseTranslation);

    ar::CameraPose out;
    out.rotation[0] = rotation.x;
    out.rotation[1] = rotation.y;
    out.rotation[2] = rotation.z;
    out.rotation[3] = rotation.w;
    out.translation[0] = translation.x;
    out.translation[1] = translation.y;
    out.translation[2] = translation.z;
    return out;
}

/**
 * This frame's camera image, plus the map from a depth pixel to a pixel of it.
 *
 * Returns a default-constructed (invalid) image when there is nothing usable, and
 * the integrator then fuses geometry without colour.
 *
 * ## The map, and why there is no second camera
 *
 * OpenChisel's colour path assumes a rig: a separate colour camera with its own
 * extrinsic, projected against separately per voxel. A phone is not that. The
 * depth map is a centre crop of THIS camera image followed by a uniform resample
 * (see ar::Subsystem::ReadDepthImage, which derives the crop from the two aspect
 * ratios), so the two share a pose exactly and differ only in intrinsics.
 *
 * Two pinholes at the same pose relate by an affine map on pixels, because the
 * (X/Z, Y/Z) they both project cancels between them:
 *
 *     u_colour = a * u_depth + b,   a = fx_c / fx_d,   b = cx_c - a * cx_d
 *
 * That is two multiplies and two adds per voxel, applied to a projection the
 * depth path has already paid for. The alternative is a second 3x3 transform and
 * a second projection per voxel, for the same answer.
 * */
chisel::YuvColorImage BuildColorImage(const ar::CameraFrame& frame) {
    chisel::YuvColorImage image;

    const ar::CameraImage& source = frame.image;
    const ar::Intrinsics& colorK = frame.imageIntrinsics;
    const ar::Intrinsics& depthK = frame.depth.intrinsics;
    if (source.y == nullptr || source.uv == nullptr || source.width <= 0 || source.height <= 0 ||
        source.yRowStride <= 0 || source.uvRowStride <= 0) {
        return image;
    }
    // Both denominators. A zero here would produce infinities that silently
    // clamp to the image edge, painting every voxel with one corner pixel.
    if (depthK.fx <= 0.0f || depthK.fy <= 0.0f || colorK.fx <= 0.0f || colorK.fy <= 0.0f) {
        return image;
    }

    image.luma = source.y;
    image.lumaRowStride = source.yRowStride;
    image.chroma = source.uv;
    image.chromaRowStride = source.uvRowStride;
    image.vFirst = source.vFirst;
    image.width = source.width;
    image.height = source.height;

    image.scaleX = colorK.fx / depthK.fx;
    image.offsetX = colorK.cx - image.scaleX * depthK.cx;
    image.scaleY = colorK.fy / depthK.fy;
    image.offsetY = colorK.cy - image.scaleY * depthK.cy;
    return image;
}

} // namespace

struct Reconstruction::Impl {
    Config config;

    /** See Reconstruction::SetMapFromAnchor. Identity until a load relocalises. */
    Rigid mapFromAnchor;

    std::unique_ptr<chisel::Chisel> chisel;
    chisel::ProjectionIntegrator integrator;
    chisel::PinholeCamera camera;

    /**
     * Reused across frames. chisel::DepthImage OWNS its buffer -- its destructor
     * does `delete[] data` -- so pointing it at ARCore's memory with SetData
     * would be a double free the moment the frame is released. Allocated once at
     * the depth map's size and written into instead.
     * */
    std::shared_ptr<chisel::DepthImage<float>> depth;

    /**
     * One integration weight per depth sample, derived from ARCore's confidence
     * map and handed to the integrator alongside the depth.
     *
     * A DepthImage rather than a bare float array purely so the integrator can
     * index it with the same row/column it already computed for the depth --
     * see ProjectionIntegrator::SetWeights. It holds weights, not distances.
     * */
    std::shared_ptr<chisel::DepthImage<float>> weights;

    std::mutex meshMutex;

    /**
     * The current remesh cycle: chunks taken from Chisel's dirty set, drained a
     * budget at a time. Refilled only when empty. See Remesh for what goes wrong
     * without it.
     * */
    std::deque<chisel::ChunkID> remeshQueue;

    std::vector<ChunkUpdate> changed;
    std::vector<ChunkKey> removed;

    /** Chunk IDs whose mesh was non-empty last time we looked, so removals can
     *  be reported even though OpenChisel garbage-collects silently. */
    std::unordered_map<chisel::ChunkID, bool, chisel::ChunkHasher> live;

    bool loggedFirstIntegration = false;

    /**
     * Whether the "how sparse is raw depth" line has been printed.
     *
     * Separate from loggedFirstIntegration, and the reason is a lesson: the
     * first integrated frame is the WORST possible moment to characterise the
     * depth stream. Raw depth is built from motion, so a phone that has not been
     * moved yet reports zero valid samples out of the whole image, and a probe
     * that fires once on frame one reports 0% and then never speaks again.
     * This one waits for a frame that actually has data.
     * */
    bool loggedSparsity = false;

    /** Frames where every sample was rejected, so Chisel never saw them. */
    uint32_t emptyFrames = 0;

    /**
     * Chunks that held a surface and then lost it. Cumulative.
     *
     * Kept, but it answers a coarser question than it looks like it does. A
     * chunk is 64 cm and an object sitting on a table shares its chunk with the
     * table, so removing the object can never empty it. This going nowhere is
     * NOT evidence that carving is idle, which is exactly the mistake it caused
     * the first time it was read. The voxel counters below are the ones that
     * answer that.
     * */
    uint32_t chunksEmptied = 0;

    /** Per-voxel carving outcomes, accumulated over the timing window. */
    uint64_t carvedVoxels = 0;
    uint64_t clearedVoxels = 0;
    uint64_t nearFrontVoxels = 0;

    /** Voxels that received a colour sample, over the same window. */
    uint64_t coloredVoxels = 0;

    /** So the depth-to-colour mapping is printed once, on the first frame that
     *  actually has an image to map onto. */
    bool loggedColorMapping = false;

    /**
     * Frames integrated with geometry but no colour image. Cumulative.
     *
     * Normal in small numbers: the CPU image and the depth map are separate
     * acquisitions that fail independently, and the first frames after a resume
     * routinely have one without the other. A number that keeps climbing means
     * the camera image is never arriving, and the reconstruction is being built
     * colourless without anything else saying so.
     * */
    uint32_t framesWithoutColor = 0;

    /**
     * Where a frame's depth samples went, and how confident the ones that
     * existed were. Both accumulate over the timing window below.
     *
     * ## The question this exists to answer
     *
     * The floor comes back in ragged patches: grout lines, skirting boards and
     * furniture edges mesh, while the clean faces of the tiles between them do
     * not, at every distance and every viewing angle. Two explanations fit that
     * equally well from the outside, and they have opposite fixes.
     *
     * Either those pixels carry a depth that we are discarding or under-weighting
     * -- in which case the gate and the weight curve are the thing to change --
     * or ARCore never produced a depth there at all. Raw depth is motion stereo
     * and a blank tile face has nothing to match, so a whole tile can come back
     * as literal zeros: not an uncertain measurement, an absent one. No weighting
     * scheme reaches an absent measurement.
     *
     * `noEstimate` separates them in one number. The histogram then says whether
     * the confidences we DO get are distributed in a way that makes any threshold
     * meaningful, or whether they pile up at one end.
     * */
    uint32_t noEstimateSamples = 0;
    uint32_t histogramSamples = 0;
    std::array<uint32_t, 8> confidenceHistogram{};

    /**
     * Where the samples that WERE fused came from, over the same window.
     *
     * Two numbers rather than one because they answer different halves of
     * whether hole fill is working. `windowFusedSamples` against
     * `windowFilledSamples` says how much of the reconstruction is now standing
     * on a guess, which is the risk. `windowFilledSamples` against
     * `noEstimateSamples` says what fraction of the holes were actually reached,
     * which is the benefit -- and it is not automatically high, because the
     * smoothed stream can report zero in the same places raw does, and because
     * a filled sample still has to survive the range clamp.
     * */
    uint32_t windowFusedSamples = 0;
    uint32_t windowFilledSamples = 0;

    /**
     * Samples walked in this window. Accumulated rather than derived from the
     * frame count, because frames that reject everything return before the
     * integration counter advances and would otherwise not appear in the
     * denominator -- which is precisely the case this probe is about.
     * */
    uint32_t windowSamples = 0;

    /** Integration cost, accumulated and reported once per window. */
    static constexpr uint32_t kTimingWindow = 60;
    uint64_t integrateNanosTotal = 0;
    uint32_t integrationsInWindow = 0;

    /**
     * What integration actually walked, over the same window.
     *
     * The cost of Integrate is chunks-touched times 4096 voxels, each projected
     * and bounds-tested, so this is the quantity the milliseconds are a function
     * of. Chunk count of the MAP is not: the frustum reaches chunks that hold
     * nothing and allocates them, and a small map viewed from far away can touch
     * more of them than a large map viewed up close.
     *
     * Kept separately from the map's own counters precisely so the two can be
     * compared, since assuming they moved together is what made a whole
     * afternoon of measurements unreadable.
     * */
    uint64_t chunksTouchedTotal = 0;
    uint64_t chunksDiscardedTotal = 0;
    float lastFrustumNear = 0.0f;
    float lastFrustumFar = 0.0f;

    /**
     * Marching cubes cost, per chunk, over a window of chunks rather than frames.
     *
     * Separate from the integration timer above because the two are budgeted
     * separately and move for different reasons: integration tracks the VOLUME of
     * the frustum, meshing tracks how many chunks were dirtied.
     *
     * It exists because colour made this the expensive half. RecomputeMesh now
     * runs ColorizeMesh as well as ComputeNormalsFromGradients, and both walk
     * every vertex doing chunk-hash lookups that each copy a shared_ptr and touch
     * an atomic refcount -- eight per vertex for colour on top of the six the
     * normals already did. The prediction is that this stays the same order as
     * before, which is a prediction and not a measurement, and the number that
     * settles it is this one. If it grew, kRemeshBudgetPerFrame in
     * worlds::openChisel is the immediate lever.
     * */
    static constexpr uint32_t kMeshTimingWindow = 200;
    uint64_t meshNanosTotal = 0;
    uint32_t meshesInWindow = 0;

    /** Chunk origin from its key alone: numVoxels * ID * resolution, which is
     *  what Chunk's constructor computes. Deterministic, so it needs no lookup
     *  and works for a chunk that has already been collected. */
    glm::vec3 OriginOf(const chisel::ChunkID& id) const {
        const float edge = static_cast<float>(config.chunkVoxels) * config.voxelMetres;
        return glm::vec3(static_cast<float>(id.x()) * edge, static_cast<float>(id.y()) * edge,
                         static_cast<float>(id.z()) * edge);
    }
};

Reconstruction::Reconstruction() : impl_(std::make_unique<Impl>()) {}
Reconstruction::~Reconstruction() = default;

std::unique_ptr<Reconstruction> Reconstruction::Create(const Config& config, std::string& error) {
    if (config.chunkVoxels <= 0 || config.voxelMetres <= 0.0f) {
        error = "Reconstruction: chunkVoxels and voxelMetres must both be positive";
        return nullptr;
    }

    auto reconstruction = std::unique_ptr<Reconstruction>(new Reconstruction());
    Impl& impl = *reconstruction->impl_;
    impl.config = config;

    const Eigen::Vector3i chunkSize(config.chunkVoxels, config.chunkVoxels, config.chunkVoxels);
    // Colour costs 4 bytes per voxel on top of DistVoxel's 8, so the TSDF grows
    // by half. Fixed here and not changeable afterwards: Chunk allocates its
    // colour array in its constructor, so a chunk created while this was false
    // has an empty one and GetColorVoxelMutable would throw on it.
    //
    // Setting it also makes ChunkManager::RecomputeMesh call ColorizeMesh, which
    // is what puts a colour on every mesh vertex.
    impl.chisel = std::make_unique<chisel::Chisel>(chunkSize, config.voxelMetres,
                                                   config.colorEnabled);

    // Centroids are the per-voxel offsets within a chunk, precomputed once by
    // ChunkManager. The integrator walks them for every chunk in the frustum, so
    // it needs its own copy rather than reaching for the manager per frame.
    impl.integrator.SetCentroids(impl.chisel->GetChunkManager().GetCentroids());
    impl.integrator.SetTruncator(chisel::Truncator(config.truncationQuadratic,
                                                   config.truncationLinear,
                                                   config.truncationConstant,
                                                   config.truncationScale));
    impl.integrator.SetWeighter(chisel::Weighter(config.weight));
    impl.integrator.SetCarvingDist(config.carvingDistance);
    impl.integrator.SetCarvingEnabled(config.carvingEnabled);
    impl.integrator.SetCarvingDecay(config.carvingDecay, config.carvingMinWeight);
    impl.integrator.SetMaxWeight(config.maxWeight);
    impl.integrator.SetColorMinWeight(config.colorMinWeight);
    impl.integrator.SetColorMaxWeight(config.colorMaxWeight);
    // Deliberately NOT colorMaxWeight, which is what this was at first and which
    // made every newly meshed triangle draw as flat fallback colour for a second.
    // The integrator's ceiling is about keeping the average correctable; this is
    // about whether there is a colour worth showing, which is true far sooner.
    impl.chisel->GetMutableChunkManager().SetColorFullConfidenceWeight(
            config.colorFullConfidenceWeight);

    impl.camera.SetNearPlane(config.nearPlane);
    impl.camera.SetFarPlane(config.farPlane);

    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "RECONPROBE reconstruction ready: %d^3 voxels per chunk at %.3f m "
                        "(%.2f m chunks), truncation |%.3g d^2 + %.3g d + %.3g| * %.3g, "
                        "carving %s (decay %.2f per observation, floor %.2f), max weight %.0f, "
                        "depth [%.2f, %.2f] m, confidence gate %u/255 then weight "
                        "%.2f..1.00 to the power %.1f, colour %s (min weight %.2f, "
                        "max weight %u so one observation is worth 1/%u, fully trusted "
                        "by the renderer at %u observations), hole fill %s at weight %.2f",
                        config.chunkVoxels, config.voxelMetres,
                        config.chunkVoxels * config.voxelMetres, config.truncationQuadratic,
                        config.truncationLinear, config.truncationConstant, config.truncationScale,
                        config.carvingEnabled ? "on" : "off", config.carvingDecay,
                        config.carvingMinWeight, config.maxWeight, config.nearPlane,
                        config.farPlane, static_cast<unsigned>(config.confidenceThreshold),
                        config.confidenceWeightFloor, config.confidenceWeightExponent,
                        config.colorEnabled ? "on" : "off", config.colorMinWeight,
                        static_cast<unsigned>(config.colorMaxWeight),
                        static_cast<unsigned>(config.colorMaxWeight) + 1u,
                        static_cast<unsigned>(config.colorFullConfidenceWeight),
                        config.holeFillEnabled ? "on" : "off", config.holeFillWeight);
    return reconstruction;
}

void Reconstruction::Integrate(const ar::CameraFrame& frame) {
    Impl& impl = *impl_;
    const ar::DepthImage& depth = frame.depth;
    // The SENSOR pose, never the display one. See ToExtrinsic, and the note on
    // CameraFrame::sensorPose: the two differ by a multiple of 90 degrees about
    // the view axis, and the display one lays the reconstructed room on its side.
    //
    // Expressed relative to the anchor, which is what puts the whole voxel grid
    // in ANCHOR SPACE rather than in ARCore's world space. Every coordinate this
    // class hands out afterwards is in that space too: chunk origins, and the
    // hits from RaycastSurface. Whoever draws or picks owes the anchor transform
    // on the way back out; OpenChiselWorld does it by parenting the chunk nodes.
    //
    // Then into the MAP's frame, which is the same frame for a scan that was
    // never loaded (mapFromAnchor is identity) and a different one for a scan
    // that was relocalised into a stored map. See SetMapFromAnchor.
    const ar::CameraPose pose =
            InMapFrame(impl.mapFromAnchor, RelativeTo(frame.anchorPose, frame.sensorPose));

    // Dropped on ENTRY, before any of the early returns below, and this is the
    // half of the colour lifetime that has to be unconditional.
    //
    // The image the integrator holds is a set of borrowed pointers into an
    // ArImage the next Update releases. It is set again a few dozen lines down,
    // just before the only call that reads it, so today no early return can
    // expose a stale one. That is an argument about the current order of two
    // statements, which is not the kind of thing to rest a dangling pointer on.
    // Clearing here costs one struct assignment a frame and makes it true by
    // construction instead.
    impl.integrator.ClearColorImage();

    if (depth.millimetres == nullptr || depth.width <= 0 || depth.height <= 0) {
        return;
    }
    const ar::Intrinsics& k = depth.intrinsics;
    if (k.fx <= 0.0f || k.fy <= 0.0f) {
        return;
    }

    if (impl.depth == nullptr || impl.depth->GetWidth() != depth.width ||
        impl.depth->GetHeight() != depth.height) {
        impl.depth = std::make_shared<chisel::DepthImage<float>>(depth.width, depth.height);
        impl.weights = std::make_shared<chisel::DepthImage<float>>(depth.width, depth.height);
        impl.integrator.SetWeights(impl.weights);
    }

    // --- millimetres to metres, and zero to NaN ---
    //
    // The second half is not cosmetic. ARCore writes 0 where it has no estimate,
    // and ProjectionIntegrator's only guard is `if (std::isnan(depth)) continue`.
    // Passing 0.0f straight through would tell it there is a surface at zero
    // distance for every pixel it could not measure -- which on a typical indoor
    // frame is a real fraction of the image, and would carve a hole through the
    // reconstruction wherever the sensor was uncertain.
    float* out = impl.depth->GetMutableData();
    const auto* base = reinterpret_cast<const uint8_t*>(depth.millimetres);
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

    // A missing confidence map means "no opinion", NOT "no confidence". A device
    // that hands over depth but refuses confidence still gets a reconstruction,
    // unfiltered, exactly as this did before the gate existed -- treating the
    // absent map as zeros everywhere would reconstruct nothing at all, which is
    // a far worse way to fail than reconstructing noisily.
    const bool useConfidence = depth.confidence != nullptr &&
                               depth.confidenceRowStrideBytes > 0 &&
                               impl.config.confidenceThreshold > 0;

    // Counted while we are walking every pixel anyway, so it costs an increment.
    // It is the cheapest possible check that the RAW stream is really what we
    // are being handed: the automatic one fills in every pixel and would read
    // ~100% valid, while raw is documented as sparse. If this comes back at 100%
    // the acquire call is still the smoothed one.
    // Confidence 0-255 to an integration weight in [floor, 1], over the range
    // that SURVIVES the threshold rather than over the whole 0-255 span. That is
    // what makes confidenceWeightFloor mean what its name says: the weakest
    // sample actually fused gets exactly it.
    //
    // The curve is t^exponent, and the exponent is there because the confidence
    // distribution is bimodal. See Config::confidenceWeightExponent.
    float* weightOut = impl.weights->GetMutableData();
    const float weightFloor = std::clamp(impl.config.confidenceWeightFloor, 0.0f, 1.0f);
    const float weightRange = 1.0f - weightFloor;
    const float confidenceBase = static_cast<float>(impl.config.confidenceThreshold);
    const float confidenceSpan = std::max(255.0f - confidenceBase, 1.0f);
    // Squaring is the configured default and std::pow for it would be 14400
    // libm calls a frame for a multiply. The branch is uniform across the whole
    // image, so it predicts perfectly.
    const float weightExponent = impl.config.confidenceWeightExponent;
    const bool squaredCurve = weightExponent == 2.0f;
    const bool linearCurve = weightExponent == 1.0f;

    // Hole fill from the smoothed stream. See Config::holeFillEnabled for why
    // this does not contradict the decision to integrate raw depth.
    const auto* smoothedBase = reinterpret_cast<const uint8_t*>(depth.smoothedMillimetres);
    const bool useHoleFill = impl.config.holeFillEnabled && smoothedBase != nullptr &&
                             depth.smoothedRowStrideBytes > 0 &&
                             impl.config.holeFillWeight > 0.0f;
    const float holeFillWeight = impl.config.holeFillWeight;

    uint32_t validSamples = 0;
    uint32_t rejectedSamples = 0;
    uint32_t lowConfidenceSamples = 0;
    uint32_t filledSamples = 0;
    float observedMax = 0.0f;
    double weightSum = 0.0;
    for (int32_t row = 0; row < depth.height; ++row) {
        // Through the byte stride, not the width: they are equal on the device
        // this was written against and nothing promises they stay that way.
        const auto* source = reinterpret_cast<const uint16_t*>(base + row * depth.rowStrideBytes);
        // Its own stride, because it is an 8-bit plane and that one is 16-bit.
        const uint8_t* confidenceRow =
                useConfidence ? depth.confidence + static_cast<size_t>(row) *
                                                           depth.confidenceRowStrideBytes
                              : nullptr;
        // Its own stride again. Same dimensions as the raw map, which
        // ar::Subsystem checks rather than assumes before handing it over.
        const auto* smoothedRow =
                useHoleFill ? reinterpret_cast<const uint16_t*>(
                                      smoothedBase + static_cast<size_t>(row) *
                                                             depth.smoothedRowStrideBytes)
                            : nullptr;
        float* destination = out + static_cast<size_t>(row) * depth.width;
        float* weightDestination = weightOut + static_cast<size_t>(row) * depth.width;
        for (int32_t column = 0; column < depth.width; ++column) {
            // Cleared on every path that rejects. The integrator never reads a
            // weight whose depth is NaN, so this is belt and braces -- but a
            // stale weight from the previous frame is the kind of bug that only
            // shows up as a faint bias, so it is not left to that guarantee.
            weightDestination[column] = 0.0f;

            const uint16_t millimetres = source[column];
            if (millimetres == 0) {
                // --- the only place the smoothed stream is allowed to speak ---
                //
                // Inside the `millimetres == 0` branch and nowhere else, which is
                // what enforces "never both for the same pixel". That restriction
                // is the whole safety of this feature: the smoothed stream is
                // temporally fused and inpainted, so using it where raw already
                // has a value reintroduces the rounded lumps and phantom slabs
                // that got it rejected for integration. Written as a branch rather
                // than as a preference between two candidate values so that there
                // is no arrangement of the code in which both can contribute.
                //
                // Counted as "no estimate" regardless. This counter describes what
                // ARCore's stereo could MEASURE, and filling a hole does not turn
                // it into a measurement. Conflating the two would quietly retire
                // the one number that says how much of the frame is guesswork.
                ++impl.noEstimateSamples;

                if (smoothedRow != nullptr) {
                    const uint16_t filled = smoothedRow[column];
                    if (filled != 0) {
                        const float metres = static_cast<float>(filled) * 0.001f;
                        // The same range clamp the raw path applies, and for the
                        // same reason: the far plane Chisel integrates against
                        // comes from the furthest surviving sample, and the
                        // smoothed stream inpaints regions raw never reached, so
                        // it is if anything MORE able to push a stray value out
                        // to 65 metres.
                        if (metres >= impl.config.nearPlane &&
                            metres <= impl.config.farPlane) {
                            destination[column] = metres;
                            // Fixed and low. There is no confidence map for this
                            // stream, and there could not be a useful one: its
                            // error is systematic rather than uncertain. See
                            // Config::holeFillWeight for why the number is the
                            // confidence floor.
                            weightDestination[column] = holeFillWeight;
                            observedMax = std::max(observedMax, metres);
                            weightSum += holeFillWeight;
                            ++filledSamples;
                            ++validSamples;
                            continue;
                        }
                    }
                }

                destination[column] = kNaN;
                continue;
            }

            // Counted for every sample that HAS a depth, before any threshold,
            // so the histogram describes the sensor rather than our filtering.
            if (confidenceRow != nullptr) {
                ++impl.confidenceHistogram[confidenceRow[column] / 32];
                ++impl.histogramSamples;
            }

            // The confidence gate, and it is deliberately BEFORE observedMax.
            //
            // A rejected sample must not reach the frustum either. The wildest
            // readings in a raw frame -- the 13 metre one in a one metre room
            // that put the process past 1.1 GB -- are exactly the ones ARCore
            // has least confidence in, because they come from a disparity search
            // that found nothing to match. Letting them set the far plane and
            // only then discarding their depth would pay the whole cost of the
            // outlier while getting none of its geometry.
            if (confidenceRow != nullptr &&
                confidenceRow[column] < impl.config.confidenceThreshold) {
                destination[column] = kNaN;
                ++lowConfidenceSamples;
                continue;
            }

            const float metres = static_cast<float>(millimetres) * 0.001f;
            observedMax = std::max(observedMax, metres);

            // Out of range becomes NaN, exactly like "no estimate", and this is
            // the guard that keeps the app alive rather than a refinement.
            //
            // Chisel::IntegrateDepthScan does NOT use the camera's configured
            // far plane. It takes the MAXIMUM VALUE IN THE IMAGE and builds the
            // frustum from it (Chisel.h, GetStats then SetFarPlane), then
            // allocates a chunk for every chunk that frustum intersects.
            //
            // Depth is uint16 millimetres, so a single stray pixel can say
            // 65.5 metres. Frustum volume grows with the CUBE of its depth, so
            // that one pixel turns a 5-metre view worth ~190 chunks into
            // hundreds of thousands. At 32 KiB of voxels each the process was
            // past 1.1 GB and died inside Chunk::AllocateDistVoxels.
            //
            // Raw depth made it worse than the smoothed stream did, and for a
            // reason worth remembering: smoothing bounds outliers, sparsity
            // does not.
            if (metres < impl.config.nearPlane || metres > impl.config.farPlane) {
                destination[column] = kNaN;
                ++rejectedSamples;
                continue;
            }
            destination[column] = metres;
            // A frame with no confidence map fuses at full weight, which is
            // upstream's behaviour and the right fallback: absent is "no
            // opinion", and a device that will not tell us has not told us the
            // samples are bad.
            float weight = 1.0f;
            if (confidenceRow != nullptr) {
                const float t =
                        (static_cast<float>(confidenceRow[column]) - confidenceBase) /
                        confidenceSpan;
                const float shaped = squaredCurve ? t * t
                                     : linearCurve ? t
                                                   : std::pow(t, weightExponent);
                weight = weightFloor + weightRange * shaped;
            }
            weightDestination[column] = weight;
            weightSum += weight;
            ++validSamples;
        }
    }

    // Nothing survived. Bail out BEFORE Chisel sees the frame, and this is a
    // safety guard rather than an optimisation.
    //
    // IntegrateDepthScan opens with depthImage->GetStats, which skips NaN. On an
    // all-NaN image it therefore leaves its outputs at their initial values --
    // minimum = FLT_MAX, maximum = -FLT_MAX -- and hands those straight to
    // SetNearPlane and SetFarPlane. The frustum built from an inverted, infinite
    // pair of planes has a bounding box to match, and GetChunkIDsIntersecting
    // then loops over the chunk indices between two saturated integers.
    //
    // Rare before the confidence gate, because a frame with no readings at all
    // is rare. Not rare after it: a dark room, a phone still on a desk, or the
    // first seconds after a resume all produce frames where every sample is
    // below threshold.
    impl.windowSamples +=
            static_cast<uint32_t>(depth.width) * static_cast<uint32_t>(depth.height);
    impl.windowFusedSamples += validSamples;
    impl.windowFilledSamples += filledSamples;

    if (validSamples == 0) {
        ++impl.emptyFrames;
        return;
    }

    // Re-read every frame: the header says intrinsics may change per frame, and
    // autofocus moves the focal length.
    chisel::Intrinsics intrinsics;
    intrinsics.SetFx(k.fx);
    intrinsics.SetFy(k.fy);
    intrinsics.SetCx(k.cx);
    intrinsics.SetCy(k.cy);
    impl.camera.SetIntrinsics(intrinsics);
    impl.camera.SetWidth(depth.width);
    impl.camera.SetHeight(depth.height);

    // --- colour, for as long as this one call lasts ---
    //
    // Set per frame rather than held; already cleared on entry, above. A frame
    // that has depth but no camera image gets a default-constructed one back
    // from BuildColorImage and fuses geometry without colour, which is the
    // ordinary state for the first frames after a resume.
    const chisel::YuvColorImage colorImage =
            impl.config.colorEnabled ? BuildColorImage(frame) : chisel::YuvColorImage();
    impl.integrator.SetColorImage(colorImage);

    if (impl.config.colorEnabled && !impl.loggedColorMapping && colorImage.IsValid()) {
        impl.loggedColorMapping = true;
        // The self-check for the whole colour path, and it is worth reading
        // before anything else when the colour comes out misregistered.
        //
        // The two scales are the ratio of the two focal lengths, and the crop
        // model in ar::Subsystem says they must be EQUAL, because a centred crop
        // restores the aspect ratio before the resample. If they differ, the
        // depth map is not a centred crop of this image and the affine map above
        // is the wrong model -- which would show as colour sliding across the
        // geometry toward the edges of the frame while looking right at the
        // centre. The offsets are the crop, in colour pixels.
        //
        // The image dimensions are printed twice on purpose. The affine map is
        // built from intrinsics that ARCore expresses against the CPU image, and
        // sampled from an ArImage whose size is read separately; the two are
        // meant to be the same picture. If they disagree the map is scaled wrong
        // by exactly their ratio, and nothing else in the system would say so.
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE colour mapping: depth %dx%d -> image %dx%d "
                            "(intrinsics describe %dx%d, which must match), "
                            "scale (%.3f, %.3f), offset (%.1f, %.1f), chroma %s. "
                            "The two scales must be equal (a centred crop) and about %.2f; "
                            "if they are not, the crop model is wrong and colour will slide "
                            "toward the edges of frame.",
                            depth.width, depth.height, colorImage.width, colorImage.height,
                            frame.imageIntrinsics.width, frame.imageIntrinsics.height,
                            colorImage.scaleX, colorImage.scaleY, colorImage.offsetX,
                            colorImage.offsetY, colorImage.vFirst ? "NV21" : "NV12",
                            static_cast<double>(colorImage.width) / std::max(depth.width, 1));
    }
    if (impl.config.colorEnabled && !colorImage.IsValid()) {
        ++impl.framesWithoutColor;
    }

    impl.integrator.ResetVoxelCounters();
    const auto integrateBegan = std::chrono::steady_clock::now();
    impl.chisel->IntegrateDepthScan<float>(impl.integrator, impl.depth, ToExtrinsic(pose),
                                           impl.camera);
    const auto integrateEnded = std::chrono::steady_clock::now();
    impl.chunksTouchedTotal += impl.chisel->GetLastChunksTouched();
    impl.chunksDiscardedTotal += impl.chisel->GetLastChunksDiscarded();
    impl.lastFrustumNear = impl.chisel->GetLastFrustumNear();
    impl.lastFrustumFar = impl.chisel->GetLastFrustumFar();
    impl.carvedVoxels += impl.integrator.GetCarvedVoxels();
    impl.clearedVoxels += impl.integrator.GetClearedVoxels();
    impl.nearFrontVoxels += impl.integrator.GetNearFrontVoxels();
    impl.coloredVoxels += impl.integrator.GetColoredVoxels();

    // --- the one number that says where the frame went ---
    //
    // The frame loop already reports its own rate and the GPU already reports
    // its own milliseconds; between them sat an unattributed ~114 ms that was
    // known to be CPU and assumed to be here. Assumed is the word that made this
    // worth adding: the far plane below was chosen on the strength of that
    // assumption, and if it is wrong the number will say so instead of the
    // change quietly doing nothing.
    //
    // Reported as a mean over a window rather than per frame. Per frame it is
    // sixty lines a second in a log that is already unreadable, and the quantity
    // that matters is the steady state, not one sample of it.
    impl.integrateNanosTotal +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(integrateEnded - integrateBegan)
                    .count();
    ++impl.integrationsInWindow;
    if (impl.integrationsInWindow >= Impl::kTimingWindow) {
        const double meanMillis =
                static_cast<double>(impl.integrateNanosTotal) / impl.integrationsInWindow / 1e6;
        // The cost model, on its own line, because it is the one that predicts.
        //
        // us per chunk touched is the figure to compare ACROSS scenes: it takes
        // the scene's size out of the number and leaves the per-chunk cost of
        // the integrator, which is what a code change moves and what a bigger
        // room does not. Comparing raw milliseconds between two different scans
        // is what made every earlier comparison here unreadable.
        const double meanChunksTouched =
                static_cast<double>(impl.chunksTouchedTotal) / impl.integrationsInWindow;
        __android_log_print(
                ANDROID_LOG_INFO, kLogTag,
                "RECONPROBE integrate cost: %.1f chunks touched per frame (%.0f%% of them empty "
                "and thrown away), frustum [%.2f, %.2f] m, %.0f us per chunk touched. Integration "
                "walks every voxel of every chunk the frustum reaches, so this, not the map's "
                "chunk count, is what the milliseconds are a function of.",
                meanChunksTouched,
                impl.chunksTouchedTotal > 0
                        ? 100.0 * static_cast<double>(impl.chunksDiscardedTotal) /
                                  static_cast<double>(impl.chunksTouchedTotal)
                        : 0.0,
                impl.lastFrustumNear, impl.lastFrustumFar,
                meanChunksTouched > 0.0 ? meanMillis * 1000.0 / meanChunksTouched : 0.0);

        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE integrate %.1f ms mean over %u frames; %u chunks held, "
                            "%u awaiting remesh; last frame %u fused (%u of them hole fill) at "
                            "mean weight %.2f / "
                            "%u below confidence %u / %u out of [%.1f, %.1f] m, "
                            "furthest accepted %.2f m; %u frames skipped as empty; "
                            "%u chunks emptied by carving so far",
                            meanMillis, impl.integrationsInWindow,
                            static_cast<uint32_t>(
                                    impl.chisel->GetChunkManager().GetChunks().size()),
                            pendingRemeshCount(),
                            validSamples, filledSamples,
                            validSamples > 0 ? weightSum / validSamples : 0.0,
                            lowConfidenceSamples,
                            static_cast<unsigned>(impl.config.confidenceThreshold),
                            rejectedSamples,
                            impl.config.nearPlane, impl.config.farPlane, observedMax,
                            impl.emptyFrames, impl.chunksEmptied);
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE depth budget over the window: %.0f%% of samples had NO "
                            "estimate at all (%u of %u). Those are pixels ARCore's stereo could "
                            "not match -- untextured surfaces -- and no weighting reaches them.",
                            100.0 * impl.noEstimateSamples / std::max(impl.windowSamples, 1u),
                            impl.noEstimateSamples, impl.windowSamples);

        if (impl.config.holeFillEnabled) {
            // The two ratios that decide whether this feature is earning its
            // risk, and they move in opposite directions.
            //
            //   reached    of the holes raw left, how many the smoothed stream
            //              covered. This is the benefit. Low means the smoothed
            //              stream is blank in the same places raw is, and the
            //              feature is doing nothing.
            //   standing   of everything fused, how much came from a guess. This
            //              is the exposure. High means the reconstruction is
            //              mostly inpainting, and holeFillWeight is the lever --
            //              the smoothed stream's error is systematic, so it does
            //              not average away with more views.
            __android_log_print(
                    ANDROID_LOG_INFO, kLogTag,
                    "RECONPROBE hole fill over the window: reached %.0f%% of the holes "
                    "(%u filled of %u with no estimate); %.0f%% of everything fused is now "
                    "smoothed rather than measured (%u of %u), each at weight %.2f against "
                    "up to 1.00 for a confident raw sample",
                    100.0 * impl.windowFilledSamples / std::max(impl.noEstimateSamples, 1u),
                    impl.windowFilledSamples, impl.noEstimateSamples,
                    100.0 * impl.windowFilledSamples / std::max(impl.windowFusedSamples, 1u),
                    impl.windowFilledSamples, impl.windowFusedSamples,
                    impl.config.holeFillWeight);
        }

        if (impl.histogramSamples > 0) {
            __android_log_print(
                    ANDROID_LOG_INFO, kLogTag,
                    "RECONPROBE confidence of the samples that DID exist, 32 wide: "
                    "%.0f%% %.0f%% %.0f%% %.0f%% %.0f%% %.0f%% %.0f%% %.0f%% "
                    "(gate is at %u)",
                    100.0 * impl.confidenceHistogram[0] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[1] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[2] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[3] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[4] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[5] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[6] / impl.histogramSamples,
                    100.0 * impl.confidenceHistogram[7] / impl.histogramSamples,
                    static_cast<unsigned>(impl.config.confidenceThreshold));
        }

        // The carving verdict, per voxel rather than per chunk.
        //
        //   carved 0            the branch is not being reached at all
        //   carved high,        it is reaching voxels but not finishing them,
        //     cleared 0         so the decay or the weight ceiling is the issue
        //   nearFront high      the voxels in front of the surface are inside
        //     with carved low   the truncation band and are being integrated
        //                       instead, which no carving parameter can fix
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE carving over the window: %llu voxels decayed, %llu of "
                            "them cleared to unobserved; %llu more were in front of a surface "
                            "but inside the truncation band (%.3f m) and were integrated "
                            "instead of carved",
                            static_cast<unsigned long long>(impl.carvedVoxels),
                            static_cast<unsigned long long>(impl.clearedVoxels),
                            static_cast<unsigned long long>(impl.nearFrontVoxels),
                            impl.config.truncationConstant +
                                    2.0f * 1.7320508f * impl.config.voxelMetres);

        if (impl.config.colorEnabled) {
            // Colour is fused inside the same test that fuses distance, so this
            // count and the integration band are the same population. It reads
            // zero for exactly two reasons and they are worth telling apart: no
            // colour image is arriving (framesWithoutColor climbs with it), or
            // colorMinWeight is rejecting every sample (it does not).
            __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                "RECONPROBE colour over the window: %llu voxels took a sample; "
                                "%u frames integrated with no colour image at all",
                                static_cast<unsigned long long>(impl.coloredVoxels),
                                impl.framesWithoutColor);
        }

        impl.integrateNanosTotal = 0;
        impl.chunksTouchedTotal = 0;
        impl.chunksDiscardedTotal = 0;
        impl.integrationsInWindow = 0;
        impl.carvedVoxels = 0;
        impl.clearedVoxels = 0;
        impl.nearFrontVoxels = 0;
        impl.coloredVoxels = 0;
        impl.noEstimateSamples = 0;
        impl.histogramSamples = 0;
        impl.windowSamples = 0;
        impl.windowFusedSamples = 0;
        impl.windowFilledSamples = 0;
        impl.confidenceHistogram.fill(0);
    }

    if (!impl.loggedFirstIntegration) {
        impl.loggedFirstIntegration = true;
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE first integration done: %zu chunks, %zu awaiting remesh",
                            impl.chisel->GetChunkManager().GetChunks().size(),
                            impl.chisel->GetMeshesToUpdate().size());
    }

    if (!impl.loggedSparsity && validSamples > 0) {
        impl.loggedSparsity = true;
        const uint32_t totalSamples =
                static_cast<uint32_t>(depth.width) * static_cast<uint32_t>(depth.height);
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE first frame with data: %u of %u samples valid (%.0f%%), "
                            "%u of those from hole fill (smoothed stream %s), "
                            "%u below confidence %u/255 (map %s), "
                            "%u rejected as out of [%.2f, %.2f] m, furthest accepted %.2f m. "
                            "The frustum -- and so the number of chunks allocated -- is built "
                            "from the FURTHEST accepted sample, and grows with its cube, so "
                            "filling holes at distance costs chunks as well as buying coverage.",
                            validSamples, totalSamples, 100.0 * validSamples / totalSamples,
                            filledSamples, useHoleFill ? "present" : "ABSENT",
                            lowConfidenceSamples,
                            static_cast<unsigned>(impl.config.confidenceThreshold),
                            useConfidence ? "present" : "ABSENT",
                            rejectedSamples, impl.config.nearPlane, impl.config.farPlane,
                            observedMax);
    }
}

uint32_t Reconstruction::Remesh(uint32_t maxChunks) {
    Impl& impl = *impl_;
    if (maxChunks == 0) {
        return 0;
    }

    chisel::ChunkSet& pending = impl.chisel->GetMutableMeshesToUpdate();
    chisel::ChunkManager& chunks = impl.chisel->GetMutableChunkManager();

    // --- fair draining, and why the obvious loop starves ---
    //
    // This used to walk `pending` from begin() every frame, taking the first
    // maxChunks it found and erasing them. That is a starvation bug, and it was
    // visible on the device as a reconstruction that meshed some regions
    // perfectly and never meshed others, with no geometric pattern to it -- an
    // object cut cleanly in half at a chunk boundary, the missing half never
    // arriving no matter how long the sensor looked at it.
    //
    // ChunkSet is an unordered_map, so begin() is the first non-empty HASH
    // BUCKET, which is a fixed and arbitrary function of the chunk coordinates.
    // Meanwhile integration re-marks the 3x3x3 neighbourhood of every chunk it
    // touched, so with the camera held still the same set is re-inserted every
    // frame, into the same buckets. The loop therefore drained the same
    // low-bucket chunks over and over and never reached the high-bucket ones.
    // The backlog sat pinned at 129 while 240 chunks a second were being
    // remeshed -- the budget was never the constraint, the ordering was.
    //
    // The fix is a cycle. Take EVERYTHING pending into a queue, drain the queue
    // at the budget over as many frames as it takes, and only refill once it is
    // empty. Chunks dirtied mid-cycle collect in `pending` and are picked up by
    // the next refill, so every dirty chunk is meshed within one cycle --
    // queueSize / maxChunks frames -- rather than never.
    if (impl.remeshQueue.empty() && !pending.empty()) {
        for (const auto& entry : pending) {
            impl.remeshQueue.push_back(entry.first);
        }
        pending.clear();
    }

    uint32_t done = 0;
    // A chunk that no longer exists is dropped rather than meshed: integration
    // marks a 3x3x3 neighbourhood, which reaches chunks that were never
    // allocated.
    while (!impl.remeshQueue.empty() && done < maxChunks) {
        const chisel::ChunkID id = impl.remeshQueue.front();
        impl.remeshQueue.pop_front();

        if (!chunks.HasChunk(id)) {
            continue;
        }
        const auto meshBegan = std::chrono::steady_clock::now();
        chunks.RecomputeMesh(id, impl.meshMutex);
        impl.meshNanosTotal += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - meshBegan)
                                       .count();
        ++impl.meshesInWindow;
        ++done;

        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
        const chisel::MeshMap& meshes = chunks.GetAllMeshes();
        const auto found = meshes.find(id);
        if (found != meshes.end() && found->second != nullptr) {
            vertexCount = static_cast<uint32_t>(found->second->vertices.size());
            indexCount = static_cast<uint32_t>(found->second->indices.size());
        }

        if (vertexCount == 0) {
            // Nothing to draw here. Reported as a removal only if it USED to
            // have something, so the renderer is not told to delete a node that
            // never existed.
            if (impl.live.erase(id) > 0) {
                impl.removed.push_back(ToChunkKey(id));
                // The one direct measurement that carving is working. A chunk
                // only lands here by having held a surface and then losing it,
                // which is exactly what should happen when the sensor looks at
                // where something used to be. It stayed at zero for as long as
                // Carve could not remove anything.
                ++impl.chunksEmptied;
            }
            continue;
        }

        impl.live[id] = true;
        impl.changed.push_back(ChunkUpdate{ToChunkKey(id), impl.OriginOf(id), vertexCount,
                                           indexCount});
    }

    if (impl.meshesInWindow >= Impl::kMeshTimingWindow) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE remesh %.2f ms mean per chunk over %u chunks, colour %s. "
                            "This covers marching cubes, ColorizeMesh and "
                            "ComputeNormalsFromGradients together; the last two are per-vertex "
                            "chunk lookups and are what colour made more expensive.",
                            static_cast<double>(impl.meshNanosTotal) / impl.meshesInWindow / 1e6,
                            impl.meshesInWindow, impl.config.colorEnabled ? "on" : "off");
        impl.meshNanosTotal = 0;
        impl.meshesInWindow = 0;
    }
    return done;
}

void Reconstruction::CollectUpdates(std::vector<ChunkUpdate>& changed,
                                    std::vector<ChunkKey>& removed) {
    changed.clear();
    removed.clear();
    changed.swap(impl_->changed);
    removed.swap(impl_->removed);
}

bool Reconstruction::WriteChunk(const ChunkKey& key, Vertex* vertices, uint32_t vertexCapacity,
                                uint32_t* indices, uint32_t indexCapacity) const {
    const Impl& impl = *impl_;
    if (vertices == nullptr || indices == nullptr) {
        return false;
    }

    const chisel::MeshMap& meshes = impl.chisel->GetChunkManager().GetAllMeshes();
    const auto found = meshes.find(ToChunkId(key));
    if (found == meshes.end() || found->second == nullptr) {
        return false;
    }
    const chisel::Mesh& mesh = *found->second;

    const auto vertexCount = static_cast<uint32_t>(mesh.vertices.size());
    const auto indexCount = static_cast<uint32_t>(mesh.indices.size());
    if (vertexCount > vertexCapacity || indexCount > indexCapacity) {
        return false;
    }
    // Upstream asserts this rather than checking it, and our build defines
    // NDEBUG, so the assert is gone. Reading normals past their end would be a
    // silent out-of-bounds read into whatever follows the vector.
    if (mesh.normals.size() != mesh.vertices.size()) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "RECONPROBE chunk %d,%d,%d has %zu vertices but %zu normals",
                            key.x, key.y, key.z, mesh.vertices.size(), mesh.normals.size());
        return false;
    }

    // Colour is OPTIONAL, and the difference from the check above is deliberate.
    // A mesh with no colours is the legitimate state of a build with
    // colorEnabled off, and of any chunk meshed before colour was switched on;
    // those get a zero confidence byte and the shader draws them flat. A mesh
    // with SOME colours is a bug, and reading past the end of a short vector is
    // exactly the silent kind.
    const bool hasColor = !mesh.colors.empty();
    if (hasColor &&
        (mesh.colors.size() != mesh.vertices.size() ||
         mesh.colorWeights.size() != mesh.vertices.size())) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "RECONPROBE chunk %d,%d,%d has %zu vertices but %zu colours and %zu "
                            "colour weights",
                            key.x, key.y, key.z, mesh.vertices.size(), mesh.colors.size(),
                            mesh.colorWeights.size());
        return false;
    }

    // The one place SoA becomes AoS, world becomes chunk-local, and size_t
    // becomes uint32. Writing straight into the caller's memory -- which may be
    // a mapped VkBuffer -- is why this takes a destination instead of returning
    // a span: it makes this the only pass over the data.
    const glm::vec3 origin = impl.OriginOf(ToChunkId(key));
    for (uint32_t i = 0; i < vertexCount; ++i) {
        const chisel::Vec3& position = mesh.vertices[i];
        const chisel::Vec3& normal = mesh.normals[i];
        vertices[i].position =
                glm::vec3(position.x(), position.y(), position.z()) - origin;
        vertices[i].normal = glm::vec3(normal.x(), normal.y(), normal.z());

        if (hasColor) {
            // ColorizeMesh works in floats because it interpolates; the buffer
            // is bytes because that is all the information there is. Rounding
            // rather than truncating, so a channel that interpolated to exactly
            // 1.0 lands on 255 instead of 254.
            const chisel::Vec3& color = mesh.colors[i];
            vertices[i].color[0] = ToByte(color.x());
            vertices[i].color[1] = ToByte(color.y());
            vertices[i].color[2] = ToByte(color.z());
            vertices[i].color[3] = ToByte(mesh.colorWeights[i]);
        } else {
            vertices[i].color[0] = 0;
            vertices[i].color[1] = 0;
            vertices[i].color[2] = 0;
            // Zero confidence, which is what tells the shader to ignore the
            // three bytes above and draw the material's flat colour instead.
            vertices[i].color[3] = 0;
        }
    }
    for (uint32_t i = 0; i < indexCount; ++i) {
        indices[i] = static_cast<uint32_t>(mesh.indices[i]);
    }
    return true;
}

void Reconstruction::MarkAllDirty() {
    Impl& impl = *impl_;
    impl.changed.clear();
    impl.removed.clear();
    impl.live.clear();
    // The cycle belongs to the old device's node tree. Everything is about to be
    // re-reported anyway, so carrying it over would only re-mesh chunks whose
    // geometry is already being handed back below.
    impl.remeshQueue.clear();

    for (const auto& entry : impl.chisel->GetChunkManager().GetAllMeshes()) {
        if (entry.second == nullptr || entry.second->vertices.empty()) {
            continue;
        }
        impl.live[entry.first] = true;
        impl.changed.push_back(ChunkUpdate{
                ToChunkKey(entry.first), impl.OriginOf(entry.first),
                static_cast<uint32_t>(entry.second->vertices.size()),
                static_cast<uint32_t>(entry.second->indices.size())});
    }
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "RECONPROBE re-reporting %zu chunk meshes after a device rebuild",
                        impl.changed.size());
}

namespace {

/**
 * Integer division that rounds toward negative infinity, which C++'s does not.
 *
 * Chunk coordinates go negative the moment the user walks behind where ARCore
 * put the origin, and -1 / 16 is 0 in C++ while the chunk containing voxel -1 is
 * chunk -1. Truncating instead of flooring puts a band of voxels either side of
 * every axis into the wrong chunk, which reads as collision that works in three
 * octants and not in the fourth.
 * */
int FloorDiv(int value, int divisor) {
    const int quotient = value / divisor;
    const int remainder = value % divisor;
    return (remainder != 0 && ((remainder < 0) != (divisor < 0))) ? quotient - 1 : quotient;
}

/**
 * Reads the TSDF at arbitrary positions, with the one thing that makes the
 * march cheap: a one-entry chunk cache.
 *
 * A chunk is 16 voxels on a side, so consecutive samples along a ray almost
 * always land in the chunk the last one did, and the eight corners of a
 * trilinear sample nearly always share one too. Without the cache a 5 m ray is
 * ~1000 hash lookups; with it, ~10 plus a pointer compare each time. The cached
 * ChunkPtr is a shared_ptr copy, so the chunk cannot be collected underneath it,
 * though on the render thread nothing is collecting anyway.
 * */
class TsdfSampler {
public:
    TsdfSampler(const chisel::ChunkManager& chunks, float voxelMetres)
            : chunks_(chunks), chunkSize_(chunks.GetChunkSize()), voxelMetres_(voxelMetres) {}

    /**
     * One voxel by its GLOBAL index. False when its chunk was never allocated,
     * or when the voxel is in an allocated chunk but carries no weight, which is
     * the state that means "nobody has looked here". Telling those two apart is
     * not useful to a caller: both are absence of evidence.
     *
     * The chunk size comes from the ChunkManager rather than from Config, so the
     * two cannot drift: a mismatch here would not fail, it would read a voxel
     * one chunk over and report a surface that is not there.
     * */
    bool Voxel(int gx, int gy, int gz, float& sdf) {
        const int cx = FloorDiv(gx, chunkSize_.x());
        const int cy = FloorDiv(gy, chunkSize_.y());
        const int cz = FloorDiv(gz, chunkSize_.z());
        // Component by component rather than Eigen's operator!=, which is a
        // coefficient-wise expression on some versions and a bool on others.
        if (cached_ == nullptr || cx != cachedId_.x() || cy != cachedId_.y() ||
            cz != cachedId_.z()) {
            const chisel::ChunkID id(cx, cy, cz);
            const auto found = chunks_.GetChunks().find(id);
            if (found == chunks_.GetChunks().end()) {
                // Deliberately not remembering the miss. An empty cache entry
                // would have to be told apart from a filled one on every read,
                // and a ray spends its misses walking through open air where
                // consecutive chunks differ anyway.
                cached_ = nullptr;
                return false;
            }
            cachedId_ = id;
            cached_ = found->second;
        }
        if (!cached_->HasVoxels()) {
            return false;
        }
        const int lx = gx - cx * chunkSize_.x();
        const int ly = gy - cy * chunkSize_.y();
        const int lz = gz - cz * chunkSize_.z();
        // FloorDiv makes these in range by construction. Checked anyway because
        // the alternative to being wrong here is GetDistVoxel's vector::at
        // throwing out of a raycast, which on Android is the process dying with
        // no message worth reading.
        if (!cached_->IsCoordValid(lx, ly, lz)) {
            return false;
        }
        const chisel::DistVoxel& voxel = cached_->GetDistVoxel(lx, ly, lz);
        if (voxel.GetWeight() <= 0.0f) {
            return false;
        }
        sdf = voxel.GetSDF();
        return true;
    }

    /**
     * The field at a position, trilinearly, falling back to the nearest voxel
     * when any of the eight corners is missing.
     *
     * The fallback is the whole reason the collidable surface reaches as far as
     * the drawn one. Requiring all eight would make the outermost voxel layer of
     * every observed region unhittable, and that layer is exactly where a user
     * pointing at the edge of what the phone has scanned is aiming.
     * */
    bool Sample(const glm::vec3& position, float& sdf) {
        // Voxel g has its centre at (g + 0.5) * resolution, so taking half a
        // voxel off puts integer coordinates exactly on centres, which is what
        // the interpolation below assumes.
        const glm::vec3 centred = position / voxelMetres_ - 0.5f;
        const glm::vec3 base = glm::floor(centred);
        const glm::vec3 frac = centred - base;
        const int bx = static_cast<int>(base.x);
        const int by = static_cast<int>(base.y);
        const int bz = static_cast<int>(base.z);

        float corner[8];
        for (int i = 0; i < 8; ++i) {
            if (!Voxel(bx + (i & 1), by + ((i >> 1) & 1), bz + ((i >> 2) & 1), corner[i])) {
                const glm::vec3 nearest = glm::floor(position / voxelMetres_);
                return Voxel(static_cast<int>(nearest.x), static_cast<int>(nearest.y),
                             static_cast<int>(nearest.z), sdf);
            }
        }

        const float x00 = glm::mix(corner[0], corner[1], frac.x);
        const float x10 = glm::mix(corner[2], corner[3], frac.x);
        const float x01 = glm::mix(corner[4], corner[5], frac.x);
        const float x11 = glm::mix(corner[6], corner[7], frac.x);
        sdf = glm::mix(glm::mix(x00, x10, frac.y), glm::mix(x01, x11, frac.y), frac.z);
        return true;
    }

    /**
     * The surface normal at a point on it: the field's gradient, by central
     * differences one voxel either side.
     *
     * Central differences rather than chisel's GetSDFAndGradient, which snaps to
     * voxel centres before differencing and therefore returns the same normal
     * everywhere inside a voxel. That is visible as an object placed on a smooth
     * wall snapping between a handful of orientations as the tap moves.
     * */
    glm::vec3 Normal(const glm::vec3& position, const glm::vec3& rayDirection) {
        const float h = voxelMetres_;
        float xp, xm, yp, ym, zp, zm;
        if (Sample(position + glm::vec3(h, 0.0f, 0.0f), xp) &&
            Sample(position - glm::vec3(h, 0.0f, 0.0f), xm) &&
            Sample(position + glm::vec3(0.0f, h, 0.0f), yp) &&
            Sample(position - glm::vec3(0.0f, h, 0.0f), ym) &&
            Sample(position + glm::vec3(0.0f, 0.0f, h), zp) &&
            Sample(position - glm::vec3(0.0f, 0.0f, h), zm)) {
            // No negation. The field is positive in the empty space in front of
            // a surface and negative behind it, so it grows outwards and this
            // gradient IS the outward normal.
            const glm::vec3 gradient(xp - xm, yp - ym, zp - zm);
            const float magnitude = glm::length(gradient);
            if (magnitude > 1e-9f) {
                return gradient / magnitude;
            }
        }
        return -rayDirection;
    }

private:
    const chisel::ChunkManager& chunks_;
    Eigen::Vector3i chunkSize_;
    float voxelMetres_;

    chisel::ChunkID cachedId_{0, 0, 0};
    chisel::ChunkPtr cached_;
};

} // namespace

bool Reconstruction::RaycastSurface(const glm::vec3& origin, const glm::vec3& direction,
                                    float maxDistance, SurfaceHit& hit) const {
    const float lengthSquared = glm::dot(direction, direction);
    if (maxDistance <= 0.0f || lengthSquared < 1e-12f) {
        return false;
    }
    const glm::vec3 unit = direction / std::sqrt(lengthSquared);

    const chisel::ChunkManager& chunks = impl_->chisel->GetChunkManager();
    if (chunks.GetChunks().empty()) {
        return false;
    }

    const float voxelMetres = impl_->config.voxelMetres;
    TsdfSampler sampler(chunks, voxelMetres);

    // One voxel per step, and the number that justifies it is the truncation
    // distance rather than the voxel size. The band of non-zero field around a
    // surface is +-tau (0.06 m by default, config.truncationConstant), so a step
    // shorter than tau cannot pass through the band without landing in it. At
    // 4 cm voxels that gives three samples inside the band, which is more than
    // the two a sign change needs.
    //
    // If truncation is ever configured BELOW the voxel size this stops being
    // true and thin surfaces start being missed. Stepping at
    // min(voxelMetres, tau) would fix it and cost proportionally more samples;
    // it is not done because nothing configures that today.
    const float step = voxelMetres;

    bool havePrevious = false;
    float previousT = 0.0f;
    float previousSdf = 0.0f;

    for (int i = 0;; ++i) {
        const float t = static_cast<float>(i) * step;
        if (t > maxDistance) {
            break;
        }

        float sdf = 0.0f;
        if (!sampler.Sample(origin + unit * t, sdf)) {
            // A gap in the data. Forgetting the previous sample is what stops a
            // crossing from being interpolated over unobserved space; see the
            // header.
            havePrevious = false;
            continue;
        }

        if (havePrevious && previousSdf >= 0.0f && sdf < 0.0f) {
            // Linear interpolation of the zero crossing between the two samples.
            // This is where the sub-voxel accuracy comes from: without it the
            // answer would be quantised to the step.
            const float span = previousSdf - sdf; // > 0 by the test above
            const float crossing = span > 1e-9f ? previousSdf / span : 0.0f;
            const float distance = previousT + (t - previousT) * crossing;

            hit.distance = distance;
            hit.point = origin + unit * distance;
            hit.normal = sampler.Normal(hit.point, unit);
            hit.chunk = ToChunkKey(chunks.GetIDAt(
                    chisel::Vec3(hit.point.x, hit.point.y, hit.point.z)));
            return true;
        }

        havePrevious = true;
        previousT = t;
        previousSdf = sdf;
    }

    return false;
}

uint32_t Reconstruction::chunkCount() const {
    return static_cast<uint32_t>(impl_->chisel->GetChunkManager().GetChunks().size());
}

uint32_t Reconstruction::pendingRemeshCount() const {
    // Both halves: the cycle still draining and the marks that arrived while it
    // drained. Reporting only Chisel's set would read as zero at the exact
    // moment a full cycle has just been taken out of it.
    return static_cast<uint32_t>(impl_->chisel->GetMeshesToUpdate().size() +
                                 impl_->remeshQueue.size());
}

const Config& Reconstruction::config() const {
    return impl_->config;
}

void Reconstruction::SetMapFromAnchor(const Rigid& mapFromAnchor) {
    impl_->mapFromAnchor = mapFromAnchor;

    // Yaw is the component that carries the meaning here, so it is what the log
    // reports rather than four quaternion components nobody can read. Both frames
    // are gravity aligned by construction, so a well-formed transform between
    // them is a rotation about Y and nothing else; a pitch or roll that is not
    // zero means something upstream produced a transform it should not have, and
    // printing the axis is what would say so.
    const glm::vec3 axis = glm::axis(mapFromAnchor.rotation);
    const float degrees = glm::degrees(glm::angle(mapFromAnchor.rotation));
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "RECONPROBE map frame set: %.1f deg about (%.2f, %.2f, %.2f), offset "
                        "(%.2f, %.2f, %.2f) m. The axis should be (0, +-1, 0): both frames are "
                        "gravity aligned, so anything else means a transform with pitch or roll "
                        "in it reached this, and the room will land tilted.",
                        degrees, axis.x, axis.y, axis.z, mapFromAnchor.translation.x,
                        mapFromAnchor.translation.y, mapFromAnchor.translation.z);
}

const Rigid& Reconstruction::mapFromAnchor() const {
    return impl_->mapFromAnchor;
}

namespace detail {

chisel::Chisel& Access::ChiselOf(Reconstruction& reconstruction) {
    return *reconstruction.impl_->chisel;
}

const chisel::Chisel& Access::ChiselOf(const Reconstruction& reconstruction) {
    return *reconstruction.impl_->chisel;
}

void Access::ForgetDerivedState(Reconstruction& reconstruction) {
    Reconstruction::Impl& impl = *reconstruction.impl_;
    // The same four lines MarkAllDirty opens with, and for the same reason: all
    // of it describes chunks that are about to stop existing. Not shared with it
    // because MarkAllDirty then REFILLS from the meshes, which is the opposite of
    // what a load wants -- there are no meshes yet, and the world rebuild that
    // follows a load is what calls MarkAllDirty afterwards.
    impl.changed.clear();
    impl.removed.clear();
    impl.live.clear();
    impl.remeshQueue.clear();
}

} // namespace detail

namespace reconstruction_holder {

namespace {
std::unique_ptr<Reconstruction> g_reconstruction;
} // namespace

Reconstruction* Get() {
    return g_reconstruction.get();
}

Reconstruction* Create(const Config& config, std::string& error) {
    if (g_reconstruction == nullptr) {
        g_reconstruction = Reconstruction::Create(config, error);
    }
    return g_reconstruction.get();
}

void Destroy() {
    g_reconstruction.reset();
}

} // namespace reconstruction_holder

namespace capture {

namespace {
/**
 * On by default: a fresh app is here to scan, and the read-only state is
 * something a LOAD puts it into rather than the state it starts in.
 * */
std::atomic<bool> g_enabled{true};
} // namespace

bool Enabled() {
    // Relaxed on both sides. This gates one call per frame and orders nothing:
    // there is no other memory whose visibility depends on it, so the only
    // question is whether a flip is seen this frame or the next, and neither
    // answer is wrong.
    return g_enabled.load(std::memory_order_relaxed);
}

void SetEnabled(bool enabled) {
    const bool was = g_enabled.exchange(enabled, std::memory_order_relaxed);
    if (was != enabled) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "capture %s",
                            enabled ? "resumed: depth frames are being fused again"
                                    : "paused: the map is read-only, only meshing continues");
    }
}

} // namespace capture

} // namespace putorana::recon
