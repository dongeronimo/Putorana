#include "OpenChiselWorld.h"

#include "Visibility.h"
#include "behavours/SpawnOnTapBehaviour.h"
#include "graphics/ChunkMaterial.h"
#include "graphics/Device.h"
#include "graphics/FlatColorMaterial.h"
#include "graphics/FrameRing.h"
#include "graphics/GltfLoader.h"
#include "graphics/Swapchain.h"
#include "physics/Collider.h"

#include <algorithm>

#include <android/log.h>

#include <cstddef>
#include <utility>

using namespace putorana::graphics;

namespace putorana::worlds::openChisel {

namespace {

constexpr const char* kLogTag = "ARReconstructor";
constexpr const char* kChunkMaterialName = "ReconChunk";

// --- the seam between recon and graphics ---
//
// recon::Vertex and graphics::ReconstructedVertex describe the same 28 bytes and
// are declared twice on purpose: graphics/Mesh.h includes volk.h and
// putorana::recon may not, so neither namespace can use the other's struct. This
// is the one translation unit that sees both, which makes it the only place the
// duplication can be checked.
//
// It was checked nowhere at all until colour arrived, and the header comment
// claiming otherwise was aspirational. Two members that were both "position then
// normal" made a drift unlikely; three, one of them a packed byte quad, do not.
// A mismatched offset here is colour read from the normal's bytes, silently.
static_assert(sizeof(recon::Vertex) == sizeof(ReconstructedVertex),
              "recon::Vertex and graphics::ReconstructedVertex must be the same size");
static_assert(alignof(recon::Vertex) == alignof(ReconstructedVertex),
              "recon::Vertex and graphics::ReconstructedVertex must have the same alignment");
static_assert(offsetof(recon::Vertex, position) == offsetof(ReconstructedVertex, position),
              "position must sit at the same offset in both vertex structs");
static_assert(offsetof(recon::Vertex, normal) == offsetof(ReconstructedVertex, normal),
              "normal must sit at the same offset in both vertex structs");
static_assert(offsetof(recon::Vertex, color) == offsetof(ReconstructedVertex, color),
              "colour must sit at the same offset in both vertex structs");

/**
 * Chunks remeshed per frame. Integration marks the whole 3x3x3 neighbourhood of
 * every chunk it touches, so a sweep of a room dirties hundreds at once and
 * marching cubes on all of them inside one frame is a dropped frame. What is not
 * done stays marked.
 * */
constexpr uint32_t kRemeshBudgetPerFrame = 8;

/**
 * Vertices a chunk mesh RESERVES. Measured, and the distinction between reserved
 * and used is the whole point of this comment.
 *
 * MeshStorage::Mutable fixes capacity at creation and reserves
 * kFramesInFlight copies of it, so a chunk costs the same whether it holds forty
 * vertices or four thousand. At 4096 that was 240 KiB per chunk, and a room's
 * worth of chunks took the process out of memory -- the symptom being ARCore's
 * camera ImageReader failing to allocate, because by then nothing could.
 *
 * The histogram below measures what is USED, and after deduplication every one
 * of 203 remeshes came in under 512 vertices. Deduplication cut usage 4.48x and
 * cut reservation by nothing at all, which is exactly how "there is plenty of
 * headroom" and "we are out of memory" were true at the same time.
 *
 * 1024 leaves twice the measured maximum.
 * */
constexpr uint32_t kChunkVertexCapacity = 1024;

/**
 * FIVE times the vertex capacity, and this ratio inverted when deduplication
 * landed. It is worth stating why, because both the old value and the obvious
 * correction are wrong now.
 *
 * Upstream emitted a triangle soup: three fresh vertices per triangle, so
 * indexCount == vertexCount exactly, and 3x was three times too much. Sharing
 * vertices does not change the number of indices -- still three per triangle --
 * it only shrinks the vertex count, so the ratio between them became the
 * deduplication ratio itself. That measured 4.48x on a real scan.
 *
 * So a chunk needs roughly 4.5 indices per vertex now, and sizing them equal
 * (which was correct for a soup) would make every chunk overflow and be dropped.
 * */
constexpr uint32_t kChunkIndexCapacity = kChunkVertexCapacity * 5;

/**
 * How far to trust the camera colour the reconstruction puts on each vertex.
 *
 * 1 is the point of all this. **Set it to 0 when the reconstruction looks wrong**
 * and you need to know whether the fault is the geometry or the colour on it.
 *
 * That is not a general-purpose brightness knob, it is a diagnostic, and the
 * reason it earns a constant here rather than living inside ChunkMaterial is that
 * camera colour is drawn nearly unlit -- it already contains the room's real
 * lighting -- and unlit shading hides exactly what the hardcoded directional
 * light was chosen to expose. A surface that is noisy, inside out, or facing the
 * wrong way is obvious under that light and invisible under a photograph of
 * itself. Zero here puts the light back.
 * */
constexpr float kChunkColorMix = 1.0f;

// --- the AR planes --------------------------------------------------------

/**
 * The most boundary vertices one plane may have, and the mesh capacities that
 * follow from it.
 *
 * ARCore documents no upper bound on the polygon it returns, so this is a guess
 * with a measurement behind it: OpenChiselWorld::largestPolygonVertices reports
 * the largest actually seen, and the value here is meant to be revised down or
 * up once a real room has spoken. A mesh capacity is fixed at creation (see
 * MeshStorage::Mutable) so a plane over the limit is DROPPED for the frame
 * rather than drawn truncated, which for a convex boundary would be a wedge cut
 * out of the middle of a wall.
 *
 * Twice the polygon in vertices because the mesh is double sided and each side
 * needs its own normal; six indices per fan step for the same reason.
 *
 * The cost is per plane, all of it reserved up front and kFramesInFlight times
 * over: about 19 KiB each here, against a room's worth of planes, which is
 * single digits. That is three orders of magnitude below what the chunk meshes
 * cost and is why this is sized generously and the chunk capacity is not.
 * */
constexpr uint32_t kPlanePolygonCapacity = 128;
constexpr uint32_t kPlaneVertexCapacity = (kPlanePolygonCapacity + 1) * 2;
constexpr uint32_t kPlaneIndexCapacity = kPlanePolygonCapacity * 6;

/**
 * How far the boundary normals are bent away from the plane's own, as the cosine
 * and sine of the angle. About 52 degrees.
 *
 * ## Why a flat surface is given normals it does not have
 *
 * A plane's real normal is constant over the whole polygon, so a diffuse term
 * computed from it is one number for the entire surface: it draws as a single
 * flat tone, which is indistinguishable from no lighting at all, and two
 * overlapping planes of the same kind become one shape with no seam. Worse, every
 * wall facing away from mesh_flat.frag's baked light direction lands on the
 * ambient floor together, so half the walls in a room come out the same dark
 * grey.
 *
 * Bending the boundary normals outward, leaving the centre's alone, makes the
 * interpolated normal sweep across the polygon and the existing Lambert term
 * produce a dome: bright in the middle, falling off to a dark rim. That gives
 * each plane a visible EDGE, which is the thing that was missing, and it also
 * means a wall facing away from the light still catches it along part of its rim
 * instead of going uniformly flat.
 *
 * ## What this is lying about
 *
 * Worth saying plainly, because the reconstruction next to it must never do
 * this: these normals are a shading cue, not geometry. The surface really is
 * flat and its true normal is the node's local +Y. Nothing reads these normals
 * except the fragment shader, and nothing may: the plane's orientation for any
 * measurement comes from ar::Plane::pose.
 *
 * The alternative that does not fake anything is a per-vertex colour lane
 * carrying the rim falloff, which VertexFormat::Static does not have and which
 * would cost a fourth vertex format, a new material and a new pair of shaders to
 * add. This is one line of vertex maths.
 * */
constexpr float kPlaneRimLift = 0.62f;
constexpr float kPlaneRimTilt = 0.78f;

/**
 * How many colours each plane kind gets. Four is enough that adjacent patches
 * of the same kind rarely collide and few enough that all twelve stay
 * distinguishable at a glance.
 * */
constexpr size_t kPlaneShadesPerKind = 4;

/**
 * A plane's colour slot, from its id.
 *
 * The KIND picks the family and the id picks one of four within it, so a floor
 * is always greenish and a wall always warm while two separate walls are still
 * two colours. That second half is the point: ARCore merges planes constantly,
 * and a merge is only observable if the thing that disappeared had its own
 * colour.
 *
 * Murmur3's finaliser rather than the id itself, because the id is an allocation
 * address: its low bits are alignment zeroes and taking them modulo four would
 * hand most planes the same slot.
 * */
size_t PlaneColorSlot(uint64_t id, size_t kind) {
    uint64_t mixed = id;
    mixed ^= mixed >> 33;
    mixed *= 0xff51afd7ed558ccdULL;
    mixed ^= mixed >> 33;
    return kind * kPlaneShadesPerKind + static_cast<size_t>(mixed % kPlaneShadesPerKind);
}

/**
 * ARCore's world-to-anchor conversion, as this app's rigid transform.
 *
 * One place rather than two: both the reconstruction root and the anchor root
 * need it every frame, and the quaternion component order is the kind of detail
 * that goes wrong once and then goes wrong again in the copy.
 * */
recon::Rigid WorldFromAnchor(const ar::CameraPose& pose) {
    recon::Rigid rigid;
    // glm's quat constructor takes w FIRST; ARCore's raw array has it LAST.
    rigid.rotation = glm::quat(pose.rotation[3], pose.rotation[0], pose.rotation[1],
                               pose.rotation[2]);
    rigid.translation = glm::vec3(pose.translation[0], pose.translation[1], pose.translation[2]);
    return rigid;
}

/**
 * Turns one plane's boundary into a double-sided triangle fan, in the plane's
 * own local space. False, having emptied both buffers, when there is nothing
 * drawable: fewer than three vertices, or more than the mesh can hold.
 *
 * ## Why a fan is enough, and why it starts at the CENTROID
 *
 * ARCore's polygon is documented convex, so every triangle of a fan lies inside
 * it wherever the fan starts; a general polygon would need an ear clip. Starting
 * at the average of the boundary rather than at vertex 0 costs one extra vertex
 * and buys the thing that makes these readable: a point in the MIDDLE, which is
 * where the normals are left alone while the boundary's are bent outward. See
 * kPlaneRimLift. Fanning from a corner has no interior vertex to shade from.
 *
 * ## Why double sided, and why the winding is computed rather than assumed
 *
 * FlatColorMaterial culls back faces, so a plane built with the wrong winding is
 * not merely dark, it is INVISIBLE, and invisible from the side you happen to be
 * standing on reads as "ARCore did not find that wall". ARCore documents no
 * order for these vertices, and its own sample renderer avoids the question by
 * disabling culling.
 *
 * So both sides are emitted, which is what a plane you are inspecting wants
 * anyway: you walk around a wall and see it from both faces. And which side gets
 * the +Y normal is decided from the data, by the shoelace sum. Only the winding
 * decides which triangles survive culling; the NORMALS decide which side is lit,
 * and those two agreeing is what this computes rather than guesses.
 *
 * The sign: for points laid out as (x, 0, z), the right-hand normal of the fan
 * 0, i, i+1 works out to -2 times the 2D signed area over (x, z). A POSITIVE
 * shoelace therefore means that order draws the UNDERSIDE, and the up-facing set
 * has to run the other way round.
 * */
bool BuildPlaneMesh(const std::vector<float>& polygon, std::vector<StaticVertex>& vertices,
                    std::vector<uint32_t>& indices) {
    vertices.clear();
    indices.clear();

    const size_t count = polygon.size() / 2;
    if (count < 3 || count > kPlanePolygonCapacity) {
        return false;
    }

    double twiceArea = 0.0;
    glm::vec2 centroid(0.0f);
    for (size_t i = 0; i < count; ++i) {
        const size_t next = (i + 1) % count;
        twiceArea += static_cast<double>(polygon[i * 2]) * polygon[next * 2 + 1] -
                     static_cast<double>(polygon[next * 2]) * polygon[i * 2 + 1];
        centroid += glm::vec2(polygon[i * 2], polygon[i * 2 + 1]);
    }
    centroid /= static_cast<float>(count);
    const bool reversed = twiceArea > 0.0;

    // The first block faces up, the second faces down, same positions, each
    // starting with its centroid. A shared block with two index orders would be
    // smaller and would light one of the two sides from behind, which on a
    // hardcoded directional light is the difference between a wall and a black
    // rectangle.
    const auto ring = static_cast<uint32_t>(count + 1);
    vertices.resize((count + 1) * 2);

    const glm::vec3 middle(centroid.x, 0.0f, centroid.y);
    vertices[0] = StaticVertex{middle, glm::vec3(0.0f, 1.0f, 0.0f), glm::vec2(0.0f)};
    vertices[ring] = StaticVertex{middle, glm::vec3(0.0f, -1.0f, 0.0f), glm::vec2(0.0f)};

    for (size_t i = 0; i < count; ++i) {
        const glm::vec2 planar(polygon[i * 2], polygon[i * 2 + 1]);
        const glm::vec2 offset = planar - centroid;
        const float distance = glm::length(offset);
        // A boundary vertex sitting on the centroid has no outward direction, so
        // it keeps the plane's own normal. Only a degenerate polygon does this.
        const glm::vec2 outward = distance > 1e-4f ? offset / distance : glm::vec2(0.0f);
        const glm::vec3 normal = glm::normalize(glm::vec3(
                outward.x * kPlaneRimTilt, kPlaneRimLift, outward.y * kPlaneRimTilt));

        const glm::vec3 position(planar.x, 0.0f, planar.y);
        vertices[1 + i] = StaticVertex{position, normal, glm::vec2(0.0f)};
        vertices[ring + 1 + i] = StaticVertex{
                position, glm::vec3(normal.x, -normal.y, normal.z), glm::vec2(0.0f)};
    }

    // One triangle per boundary EDGE now, wrapping, rather than one per interior
    // diagonal: a fan from the centroid closes the loop.
    indices.reserve(count * 6);
    for (size_t i = 0; i < count; ++i) {
        const auto a = static_cast<uint32_t>(1 + i);
        const auto b = static_cast<uint32_t>(1 + (i + 1) % count);
        if (reversed) {
            indices.insert(indices.end(), {0u, b, a});
            indices.insert(indices.end(), {ring, ring + a, ring + b});
        } else {
            indices.insert(indices.end(), {0u, a, b});
            indices.insert(indices.end(), {ring, ring + b, ring + a});
        }
    }
    return true;
}

} // namespace

bool OpenChiselWorld::CreateRenderPasses(const Swapchain& swapchain, std::string& error) {
    // The mesh pass draws into its OWN target, in the swapchain's format so the
    // composite is a straight copy. The day tone mapping matters this becomes a
    // float format and only the final pass has to know.
    meshPass = MeshPass::Create(device(), swapchain.format(), error);
    if (meshPass == nullptr) {
        return false;
    }

    // Not a pass: it draws nothing. It only owns the camera's two textures, for
    // the final pass to composite. Its failure is not the world's: no background
    // still leaves the reconstruction drawn on the clear colour, which is worth
    // having. So the error is logged and swallowed here rather than returned.
    std::string cameraError;
    cameraFeed = CameraFeed::Create(device(), cameraError);
    if (cameraFeed == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "no camera background: %s",
                            cameraError.c_str());
    }

    finalPass = FinalPass::Create(device(), swapchain.format(), error);
    return finalPass != nullptr;
}

bool OpenChiselWorld::CreateWorld(std::string& error) {
    // No cube any more.
    //
    // It was scaffolding and it did its job twice: first as the thing that
    // proved geometry was arriving with the right winding, normals and depth
    // order, then as the marker that proved the unprojection maths: the frozen
    // marker staying nailed to a wall while the phone moved is what ruled out
    // both axis flips, the quaternion order and the choice of pose. The
    // reconstruction now tests all of that continuously and far harder, so a
    // spinning cube in the middle of it is just something in the way.

    // The camera is the only node this world builds. Everything else in the
    // scene arrives from the reconstruction, one node per chunk.
    Node* eye = root().AddChild(Node::Create("camera"));
    cameraNode = eye;

    // Which KIND of camera is the one decision this world makes about AR. With a
    // session, ARCore owns both the projection and the pose, and the node's
    // transform becomes an output rather than something set here.
    if (ar::Subsystem* subsystem = ar::subsystem_holder::Get()) {
        // The reconstruction, and the material its chunks are drawn with.
        //
        // reconstruction_holder, not a member: this world dies with the Device
        // every time the app is backgrounded and again on every switch to
        // another world, and the reconstruction must survive both. Create is a
        // no-op when one already exists, which is exactly what coming back looks
        // like either way.
        auto material = ChunkMaterial::Create(
                device(), glm::vec4(0.45f, 0.72f, 0.95f, 1.0f), error);
        if (material == nullptr) {
            return false;
        }
        // The flat blue above is no longer what the reconstruction looks like.
        // It is the fallback, drawn only where a vertex has geometry but no
        // camera colour behind it yet, which is every vertex on the frame it
        // first appears and fewer of them every second after.
        material->SetColorMix(kChunkColorMix);
        // What encoding the mesh pass's attachment wants. CreateRenderPasses has
        // already run, so the format is settled by now, and it has to come from
        // the pass rather than be assumed, because the swapchain's _SRGB
        // preference has _UNORM fallbacks behind it.
        material->SetSrgbTarget(IsSrgbFormat(meshPass->colorFormat()));
        chunkMaterial = AddMaterial(kChunkMaterialName, std::move(material));

        recon::Config reconConfig;
        if (recon::reconstruction_holder::Create(reconConfig, error) == nullptr) {
            __android_log_print(ANDROID_LOG_ERROR, kLogTag, "reconstruction: %s", error.c_str());
        } else if (recon::Reconstruction* reconstruction =
                           recon::reconstruction_holder::Get()) {
            // Everything it already has, as if it had just changed. On a first
            // run this is empty; after a trip to background or a round trip
            // through another world it is the whole map, because every node
            // holding it was destroyed with this world.
            reconstruction->MarkAllDirty();
        }

        auto camera = ArCamera::Create();
        // ARCore is the one that builds the projection, so it is the one that
        // needs the clip planes. Setting them on the camera alone would change
        // nothing at all.
        subsystem->SetClipPlanes(camera->nearPlane, camera->farPlane);
        arCamera = camera.get();
        eye->camera = std::move(camera);

        // Anchor space to world space, in one node. Its transform is set every
        // frame from the anchor's pose; everything reconstructed hangs off it.
        // See the comment on `reconstructionRoot`.
        reconstructionRoot = root().AddChild(Node::Create("ReconstructionRoot"));

        // Anchor space to world space, for the AR planes, and deliberately a
        // SECOND node carrying what looks like the same transform. See the
        // comment on `anchorRoot`: they diverge the day relocalisation lands,
        // and watching them diverge is the point.
        anchorRoot = root().AddChild(Node::Create("AnchorRoot"));
        if (!CreatePlaneMaterials(error)) {
            return false;
        }

        // The room, as something a ray can hit. One node for the whole
        // reconstruction; see the comment on `worldCollider` for why not one per
        // chunk. It draws nothing, and it is a pure handle: what the query
        // actually reaches through it is recon::reconstruction_holder, which is
        // what makes it survive the world being rebuilt around it.
        //
        // A child of reconstructionRoot rather than of the world root, and that
        // is load-bearing now: the TSDF answers in anchor space, so the ray has
        // to be taken into this node's local space before the march and the hit
        // brought back out. Parenting is what makes that transform exist. See
        // physics::HitCollider.
        worldCollider = reconstructionRoot->AddChild(Node::Create("WorldSurface"));
        worldCollider->collider = physics::Collider::Tsdf(
                static_cast<physics::LayerMask>(physics::Layer::ReconstructedWorld));

        if (!CreateTapSpawner(error)) {
            return false;
        }

        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "OpenChiselWorld ready: AR camera, reconstruction on, tap to spawn");
    } else {
        // No ARCore means no depth, so nothing will ever be reconstructed and
        // this scene stays empty: the camera feed is gone too, so the screen is
        // the clear colour and nothing else. That is the honest picture of what
        // this world can do on such a device; the hello world is the one with
        // something to look at there.
        eye->camera = PerspectiveCamera::Create();
        eye->position = glm::vec3(2.0f, 3.0f, 5.0f);
        // LookAt reads the node's world matrix, and it is fresh here because
        // ComputeWorldMatrix walks the parent chain rather than trusting the
        // cache, which has not been filled yet, since no frame has run.
        eye->LookAt(glm::vec3(0.0f, 0.0f, 0.0f));
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "OpenChiselWorld ready: no ARCore, so nothing to reconstruct and "
                            "nothing to draw");
    }
    return true;
}

bool OpenChiselWorld::CreatePlaneMaterials(std::string& error) {
    static_assert(3 * kPlaneShadesPerKind == kPlaneMaterialCount,
                  "one family of shades per ar::PlaneKind, and there are three kinds");

    // FlatColorMaterial and not a new material: it is already what the tap marker
    // uses, so the (FlatColorMaterial, Static) pipeline exists whether or not
    // planes are drawn, and twelve instances of it are twelve descriptor sets
    // against that one pipeline. The "coloured phong" this needed was already in
    // the project.
    //
    // ## Why twelve and not three
    //
    // Three, one per kind, was the first attempt and it failed on the thing the
    // planes are drawn FOR. Every wall in a room is the same kind, so every wall
    // was the same red, and two patches ARCore was about to merge looked like one
    // patch before the merge and one patch after it. A merge that cannot be seen
    // cannot be checked.
    //
    // So the kind picks the family and the plane's id picks one of four inside
    // it: kinds stay readable, individuals stay separable. See PlaneColorSlot.
    //
    // ## Why these colours
    //
    // Picked against what is already on screen rather than for taste: the
    // reconstruction falls back to blue, the tap marker is orange, and the camera
    // feed behind everything is a room. Greens for up, violets and blues for
    // down, warm for vertical, and nothing in any family close enough to a member
    // of another to be misread as it.
    //
    // A fixed palette rather than a colour per plane, because a Material is owned
    // by the World, keyed by name and never removed. One per plane would leak a
    // descriptor set and a uniform buffer every time ARCore invents a plane,
    // which during a scan is constantly.
    struct Entry {
        const char* name;
        glm::vec4 color;
    };
    const Entry entries[kPlaneMaterialCount] = {
            // Horizontal, facing up: floors, table tops, the top of a cabinet.
            {"PlaneUp0", glm::vec4(0.25f, 0.85f, 0.40f, 1.0f)},
            {"PlaneUp1", glm::vec4(0.60f, 0.90f, 0.20f, 1.0f)},
            {"PlaneUp2", glm::vec4(0.10f, 0.78f, 0.68f, 1.0f)},
            {"PlaneUp3", glm::vec4(0.45f, 0.70f, 0.35f, 1.0f)},
            // Horizontal, facing down: ceilings and the underside of things.
            {"PlaneDown0", glm::vec4(0.62f, 0.42f, 0.95f, 1.0f)},
            {"PlaneDown1", glm::vec4(0.35f, 0.55f, 0.95f, 1.0f)},
            {"PlaneDown2", glm::vec4(0.80f, 0.50f, 0.88f, 1.0f)},
            {"PlaneDown3", glm::vec4(0.45f, 0.35f, 0.75f, 1.0f)},
            // Vertical: walls, doors, cupboard fronts, a glass shower screen.
            {"PlaneWall0", glm::vec4(0.95f, 0.32f, 0.32f, 1.0f)},
            {"PlaneWall1", glm::vec4(0.92f, 0.28f, 0.58f, 1.0f)},
            {"PlaneWall2", glm::vec4(0.98f, 0.62f, 0.28f, 1.0f)},
            {"PlaneWall3", glm::vec4(0.78f, 0.24f, 0.20f, 1.0f)},
    };

    for (size_t index = 0; index < planeMaterials.size(); ++index) {
        auto material = FlatColorMaterial::Create(device(), entries[index].color, error);
        if (material == nullptr) {
            return false;
        }
        planeMaterials[index] = AddMaterial(entries[index].name, std::move(material));
        if (planeMaterials[index] == nullptr) {
            error = std::string("OpenChiselWorld: material name '") + entries[index].name +
                    "' is already taken";
            return false;
        }
    }
    return true;
}

bool OpenChiselWorld::CreateTapSpawner(std::string& error) {
    // The cube is back, and not as the scaffolding the comment at the top of
    // CreateWorld buried. That one was there to prove geometry arrived; this one
    // is what a tap PUTS somewhere, and the thing under test is the ray, not the
    // cube.
    //
    // Only the mesh is wanted from the file. LoadGltf hands its meshes to the
    // world on the way through, so they outlive `loaded`; the node tree it also
    // built is dropped when `loaded` goes out of scope, which is exactly what
    // handing back DETACHED roots is for.
    GltfLoadResult loaded;
    if (!LoadGltf(*this, "unitary_cube.glb", loaded, error)) {
        return false;
    }
    if (loaded.meshes.empty()) {
        error = "OpenChiselWorld: 'unitary_cube.glb' produced no geometry";
        return false;
    }
    markerMesh = loaded.meshes[0];

    auto material = FlatColorMaterial::Create(device(), glm::vec4(0.95f, 0.55f, 0.15f, 1.0f),
                                              error);
    if (material == nullptr) {
        return false;
    }
    // Orange, which is the one colour neither the reconstruction's blue fallback
    // nor a typical camera feed is likely to be. A marker that blends in cannot
    // tell you whether it landed where you pointed.
    markerMaterial = AddMaterial("FlatOrange", std::move(material));
    if (markerMaterial == nullptr) {
        error = "OpenChiselWorld: material name already taken";
        return false;
    }

    // On the camera's node, which is arbitrary: the behaviour reads the world
    // and adds to its ROOT, so it is about the scene rather than about any one
    // node. See the class comment.
    auto spawner = std::make_unique<behaviours::SpawnOnTapBehaviour>(
            cameraNode, *this, *markerMesh, markerMaterial);
    // The reconstruction only. Tapping a cube already standing there does
    // nothing rather than stacking a second one on it, which is the first thing
    // the layer mask buys and the reason it exists before there is a long list
    // of layers to choose from.
    spawner->layers = static_cast<physics::LayerMask>(physics::Layer::ReconstructedWorld);
    cameraNode->behaviours.push_back(spawner.get());
    behaviours.push_back(std::move(spawner));
    return true;
}

void OpenChiselWorld::Update(float deltaSeconds) {
    // The AR camera first, because everything else this frame is measured
    // against where the device is. Frame.cpp already ticked the session before
    // calling this, so the frame here is the current one.
    //
    // Under the lock, for the same reason the upload is: Pause arrives on the UI
    // thread and can invalidate the frame mid-read.
    if (arCamera != nullptr && cameraNode != nullptr) {
        if (const ar::Subsystem* subsystem = ar::subsystem_holder::Get()) {
            const ar::Subsystem::FrameGuard guard = subsystem->AcquireFrame();
            if (const ar::CameraFrame* arFrame = guard.get()) {
                arCamera->SetFrame(*arFrame, *cameraNode);

                // Under the same guard, and it has to be: the depth pointer
                // belongs to an ArImage the next Update releases, and the pose
                // has to be this frame's or the geometry lands where the phone
                // used to be.
                UpdateReconstruction(*arFrame);

                // The planes are borrowed for the length of this call too, for a
                // milder reason: the polygons are owned rather than borrowed, but
                // the vector holding them is rebuilt in place by the next
                // Subsystem::Update, so a reference taken out of the guard would
                // be pointing at another plane's boundary a frame later.
                UpdatePlanes(*arFrame);
            }
        }
    }

    // Last, and it must be: the base closes every world matrix, so anything
    // moved after this call would land a frame late. That is also why the
    // reconstruction runs above rather than in Render: it creates nodes.
    World::Update(deltaSeconds);
}

void OpenChiselWorld::UpdateReconstruction(const ar::CameraFrame& frame) {
    // First, and above every early return below, because whether the room is on
    // screen is not a question about tracking. One assignment on the node the
    // whole reconstruction hangs from; see Node::visible for why this is a flag
    // rather than the subtree being taken out of the tree.
    //
    // The collider is a child of this node and is NOT affected: hiding the
    // reconstruction still leaves tap-to-spawn hitting the real surface, which is
    // most of the reason the flag stops at the mesh pass.
    if (reconstructionRoot != nullptr) {
        reconstructionRoot->visible = visibility::Visible(visibility::Layer::Reconstruction);
    }

    recon::Reconstruction* reconstruction = recon::reconstruction_holder::Get();
    if (reconstruction == nullptr || chunkMaterial == nullptr || !frame.tracking) {
        return;
    }

    // The gate that fixes the resume bug, and it is deliberately NOT
    // frame.tracking.
    //
    // tracking goes true within a frame or two of a resume, while ARCore is
    // still reconciling where it is now with where it was before. Integrating in
    // that window writes the room in at an offset, and when the poses snap back
    // on relocalisation the offset copy stays: geometry in the wrong place,
    // then in the right place, with a ghost left behind. anchorTracking is false
    // for exactly that window. See ar::CameraFrame::anchorTracking.
    //
    // Placed before the anchor transform below rather than after, because a
    // false here means anchorPose is meaningless, not merely stale.
    if (!frame.anchorTracking) {
        return;
    }

    // MAP space to world space, for everything hanging below. One assignment, and
    // the whole room follows both ARCore's correction and any relocalisation; see
    // `reconstructionRoot`.
    //
    // Two transforms composed, and they answer different questions. The anchor
    // pose is world-from-ANCHOR and absorbs ARCore's corrections to its own
    // estimate within this session. `mapFromAnchor` is where this session's
    // anchor sits inside the loaded map's frame, and it is what relocalisation
    // sets; its INVERSE is the anchor-from-map half needed here. For a scan that
    // was never loaded it is identity and this is exactly what it always was.
    if (reconstructionRoot != nullptr) {
        const recon::Rigid worldFromAnchor = WorldFromAnchor(frame.anchorPose);
        const recon::Rigid worldFromMap =
                worldFromAnchor.Compose(reconstruction->mapFromAnchor().Inverse());
        reconstructionRoot->position = worldFromMap.translation;
        reconstructionRoot->SetRotation(worldFromMap.rotation);
    }

    // The whole frame, not its pieces. Depth, colour and pose have to come from
    // one frame or the colour lands on geometry the phone has already moved away
    // from, and Reconstruction is where the choice of sensor pose over display
    // pose belongs. See Reconstruction::Integrate.
    //
    // Gated, and ONLY this call is. A loaded map is read-only until the user says
    // otherwise (recon::capture), but it still has to be meshed and it still has
    // to follow the anchor -- so the remesh below and the transform above both
    // run regardless. Skipping the remesh with this false would mean a loaded map
    // never appeared at all, since a load marks every one of its chunks dirty and
    // meshes none of them.
    if (recon::capture::Enabled()) {
        reconstruction->Integrate(frame);
    }
    reconstruction->Remesh(kRemeshBudgetPerFrame);
    reconstruction->CollectUpdates(chunkChanged, chunkRemoved);

    for (const recon::ChunkKey& key : chunkRemoved) {
        const auto found = chunkNodes.find(SpaceChunk{key.x, key.y, key.z});
        if (found == chunkNodes.end()) {
            continue;
        }
        // The node stays. Node has no RemoveChild, and it would be the wrong
        // thing anyway: a chunk that empties out is usually one the sensor has
        // not seen enough of yet, and it comes back. Clearing the renderable
        // hides it and leaves the mesh allocated for when it does.
        if (found->second.node != nullptr) {
            found->second.node->renderable.reset();
        }
        found->second.uploadsRemaining = 0;
    }

    for (const recon::ChunkUpdate& update : chunkChanged) {
        const SpaceChunk key{update.key.x, update.key.y, update.key.z};
        ChunkNode& entry = chunkNodes[key];

        if (entry.node == nullptr) {
            // Under reconstructionRoot, not the world root: update.origin is in
            // anchor space, like everything else the reconstruction reports, and
            // the parent is what carries it back to world space.
            Node* node = reconstructionRoot->AddChild(Node::Create("chunk"));
            node->position = update.origin;
            node->spaceChunk = key;
            entry.node = node;
        }

        if (entry.mesh == nullptr) {
            MeshDesc desc;
            desc.name = "chunk";
            desc.format = VertexFormat::Reconstructed;
            // Mutable: written again every time the chunk is remeshed, which
            // happens for as long as the sensor keeps seeing it.
            desc.storage = MeshStorage::Mutable;
            desc.vertexCapacity = kChunkVertexCapacity;
            desc.indexCapacity = kChunkIndexCapacity;

            std::string error;
            std::unique_ptr<Mesh> mesh =
                    Mesh::Create(device().allocator().handle(), desc, error);
            if (mesh == nullptr) {
                __android_log_print(ANDROID_LOG_ERROR, kLogTag, "chunk mesh: %s", error.c_str());
                continue;
            }
            entry.mesh = AddMesh(std::move(mesh));
        }

        // --- the measurement that settles kChunkVertexCapacity ---
        const size_t bucket = std::min<size_t>(chunkVertexHistogram.size() - 1,
                                               update.vertexCount / 512);
        ++chunkVertexHistogram[bucket];
        ++chunkMeshCount;

        // indices / vertices IS the deduplication ratio, and it needs no extra
        // plumbing to measure. Marching cubes emits three indices per triangle
        // whether or not vertices are shared, so the index count is 3F either
        // way; only the vertex count moves. A triangle soup therefore reads
        // exactly 1.00, and a fully shared manifold surface should read around
        // 6, since V is about F/2 there.
        //
        // Worth having as a number rather than a belief: if it comes back near
        // 1 the edge keys are not matching and the sharing is not happening,
        // and that would look identical on screen.
        totalChunkVertices += update.vertexCount;
        totalChunkIndices += update.indexCount;
        if (update.vertexCount > kChunkVertexCapacity ||
            update.indexCount > kChunkIndexCapacity) {
            ++chunkOverflowCount;
            // Skipped rather than truncated: half a chunk of geometry is a hole
            // with a torn edge, which reads as a reconstruction bug rather than
            // as the capacity problem it is.
            continue;
        }

        entry.vertexCount = update.vertexCount;
        entry.indexCount = update.indexCount;
        entry.uploadsRemaining = FrameRing::kFramesInFlight;
    }

    // Every 64 nodes. The failure this watches for is unbounded growth, so the
    // interesting quantity is how fast it climbs, not where it is.
    if (chunkNodes.size() >= lastReportedNodeCount + 64) {
        lastReportedNodeCount = chunkNodes.size();
        // What MeshStorage::Mutable actually reserves: kFramesInFlight regions
        // of (vertices + indices), whatever the chunk ends up using.
        const size_t bytesPerMesh =
                static_cast<size_t>(FrameRing::kFramesInFlight) *
                (kChunkVertexCapacity * sizeof(recon::Vertex) + kChunkIndexCapacity * 2);
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE %zu chunk nodes reserving %zu MiB of mesh (%zu KiB each), "
                            "%u voxel chunks, %u awaiting remesh",
                            chunkNodes.size(), (chunkNodes.size() * bytesPerMesh) / (1024 * 1024),
                            bytesPerMesh / 1024, reconstruction->chunkCount(),
                            reconstruction->pendingRemeshCount());
    }

    if (!loggedChunkHistogram && chunkMeshCount >= 200) {
        loggedChunkHistogram = true;
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE chunk vertex counts over %u remeshes, in buckets of 512: "
                            "%u %u %u %u %u %u %u %u (last bucket is 3584+); "
                            "%u exceeded the %u capacity",
                            chunkMeshCount, chunkVertexHistogram[0], chunkVertexHistogram[1],
                            chunkVertexHistogram[2], chunkVertexHistogram[3],
                            chunkVertexHistogram[4], chunkVertexHistogram[5],
                            chunkVertexHistogram[6], chunkVertexHistogram[7],
                            chunkOverflowCount, kChunkVertexCapacity);
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE dedup ratio %.2fx (%llu indices over %llu vertices); "
                            "a soup reads 1.00, a fully shared surface about 6",
                            totalChunkVertices > 0
                                    ? static_cast<double>(totalChunkIndices) /
                                              static_cast<double>(totalChunkVertices)
                                    : 0.0,
                            static_cast<unsigned long long>(totalChunkIndices),
                            static_cast<unsigned long long>(totalChunkVertices));
    }
}

void OpenChiselWorld::UpdatePlanes(const ar::CameraFrame& frame) {
    if (anchorRoot == nullptr) {
        return;
    }
    anchorRoot->visible = visibility::Visible(visibility::Layer::Planes);

    // frame.planes is EMPTY while the anchor cannot be believed, by design, and
    // the sweep below would read that as ARCore having dropped every plane at
    // once and retire the lot. It has not: this is the second after a resume,
    // and the same planes come back with the same ids. Leaving the nodes where
    // they are and simply not moving them is the honest answer for that window.
    if (!frame.anchorTracking) {
        return;
    }

    const recon::Rigid worldFromAnchor = WorldFromAnchor(frame.anchorPose);
    anchorRoot->position = worldFromAnchor.translation;
    anchorRoot->SetRotation(worldFromAnchor.rotation);

    for (auto& [id, entry] : planeNodes) {
        entry.seen = false;
    }

    for (const ar::Plane& plane : frame.planes) {
        PlaneNode& entry = planeNodes[plane.id];

        if (entry.node == nullptr) {
            if (!planePool.empty()) {
                // A node and a mesh from a plane ARCore merged away. See
                // `planePool` for why this is reuse rather than destruction.
                entry = std::move(planePool.back());
                planePool.pop_back();
            } else {
                // Under anchorRoot, not reconstructionRoot: plane poses are in
                // anchor space and stay there even after a map has been
                // relocalised into a frame of its own.
                entry.node = anchorRoot->AddChild(Node::Create("plane"));
            }
            entry.node->arPlane = graphics::ArPlane{plane.id};
        }
        entry.seen = true;

        if (entry.mesh == nullptr) {
            MeshDesc desc;
            desc.name = "plane";
            // Static, not Reconstructed: this is a flat polygon with one normal
            // per side and no per-vertex colour to carry, and it shares the tap
            // marker's pipeline exactly because of that.
            desc.format = VertexFormat::Static;
            // Mutable, and rewritten every single frame rather than on a change:
            // ARCore grows and re-cuts a plane's boundary continuously for as
            // long as it is looking at it.
            desc.storage = MeshStorage::Mutable;
            desc.vertexCapacity = kPlaneVertexCapacity;
            desc.indexCapacity = kPlaneIndexCapacity;

            std::string error;
            std::unique_ptr<Mesh> mesh =
                    Mesh::Create(device().allocator().handle(), desc, error);
            if (mesh == nullptr) {
                __android_log_print(ANDROID_LOG_ERROR, kLogTag, "plane mesh: %s", error.c_str());
                continue;
            }
            entry.mesh = AddMesh(std::move(mesh));
        }

        // --- the measurement that settles kPlanePolygonCapacity ---
        const auto polygonVertices = static_cast<uint32_t>(plane.polygon.size() / 2);
        largestPolygonVertices = std::max(largestPolygonVertices, polygonVertices);
        if (polygonVertices > kPlanePolygonCapacity) {
            ++planeOverflowCount;
        }

        if (!BuildPlaneMesh(plane.polygon, entry.vertices, entry.indices)) {
            // Too few vertices to be a polygon, or too many for the mesh. The
            // node stays and stops drawing: ARCore re-cuts these constantly, so
            // the next frame may well be fine.
            entry.node->renderable.reset();
            continue;
        }

        entry.node->position = glm::vec3(plane.pose.translation[0], plane.pose.translation[1],
                                         plane.pose.translation[2]);
        // w FIRST for glm, LAST in ARCore's array. Same trap as the anchor pose.
        entry.node->SetRotation(glm::quat(plane.pose.rotation[3], plane.pose.rotation[0],
                                          plane.pose.rotation[1], plane.pose.rotation[2]));

        if (!entry.node->renderable.has_value()) {
            entry.node->renderable = Renderable(*entry.mesh);
        }
        // Assigned every frame rather than once, because the KIND is not fixed:
        // ARCore reclassifies a plane as it sees more of it, and a patch of floor
        // that turns out to be a wall should change colour when it does. The
        // shade within the family does not move, because it comes from the id.
        const auto kind = static_cast<size_t>(plane.kind);
        entry.node->renderable->material =
                planeMaterials[PlaneColorSlot(plane.id, kind < 3 ? kind : 0)];
    }

    // Whatever ARCore stopped publishing. Retired rather than destroyed, and
    // stripped of both the renderable and the id on the way out so that a pooled
    // node cannot draw the wall of a plane that no longer exists.
    for (auto it = planeNodes.begin(); it != planeNodes.end();) {
        if (it->second.seen) {
            ++it;
            continue;
        }
        PlaneNode retired = std::move(it->second);
        it = planeNodes.erase(it);
        if (retired.node != nullptr) {
            retired.node->renderable.reset();
            retired.node->arPlane.reset();
        }
        planePool.push_back(std::move(retired));
    }

    // In steps of 8, so a scan reports the handful of times the boundary gets
    // genuinely more complicated instead of once per vertex ARCore adds.
    if (largestPolygonVertices >= lastReportedPolygonVertices + 8) {
        lastReportedPolygonVertices = largestPolygonVertices;
        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                            "RECONPROBE plane polygons: largest so far %u vertices of the %u a "
                            "plane mesh can hold, %u dropped for exceeding it, %zu planes drawn "
                            "and %zu nodes pooled. This is the number kPlanePolygonCapacity is "
                            "guessing at.",
                            largestPolygonVertices, kPlanePolygonCapacity, planeOverflowCount,
                            planeNodes.size(), planePool.size());
    }
}

void OpenChiselWorld::UploadPlanes(uint32_t frameIndex) {
    for (auto& [id, entry] : planeNodes) {
        if (entry.mesh == nullptr || entry.indices.empty()) {
            continue;
        }
        // Unconditionally, every frame. See PlaneNode::vertices for why there is
        // no dirty flag here when the chunks need one.
        entry.mesh->Update(frameIndex, entry.vertices.data(),
                           static_cast<uint32_t>(entry.vertices.size()), entry.indices.data(),
                           static_cast<uint32_t>(entry.indices.size()));
    }
}

void OpenChiselWorld::UploadDirtyChunks(uint32_t frameIndex) {
    recon::Reconstruction* reconstruction = recon::reconstruction_holder::Get();
    if (reconstruction == nullptr) {
        return;
    }

    for (auto& [key, entry] : chunkNodes) {
        if (entry.uploadsRemaining == 0 || entry.mesh == nullptr || entry.node == nullptr) {
            continue;
        }

        if (entry.vertexCount == 0 || entry.indexCount == 0) {
            entry.uploadsRemaining = 0;
            continue;
        }

        vertexScratch.resize(kChunkVertexCapacity);
        indexScratch.resize(kChunkIndexCapacity);
        if (!reconstruction->WriteChunk(recon::ChunkKey{key.x, key.y, key.z},
                                        vertexScratch.data(), kChunkVertexCapacity,
                                        indexScratch.data(), kChunkIndexCapacity)) {
            // The chunk went away between Update and here, or it outgrew the
            // capacity. Either way there is nothing to upload and retrying next
            // frame would not help.
            entry.uploadsRemaining = 0;
            continue;
        }

        // The COUNTS, not the scratch buffer's size: WriteChunk fills only what
        // the chunk has, and the rest of the buffer is whatever the last chunk
        // left there.
        //
        // One region per call; see ChunkNode::uploadsRemaining.
        entry.mesh->Update(frameIndex, vertexScratch.data(), entry.vertexCount,
                           indexScratch.data(), entry.indexCount);
        --entry.uploadsRemaining;

        if (!entry.node->renderable.has_value()) {
            entry.node->renderable = Renderable(*entry.mesh);
            entry.node->renderable->material = chunkMaterial;
        }
    }
}

void OpenChiselWorld::Render(const FrameContext& frame) {
    // Chunk geometry first, and it has to be HERE rather than in Update.
    //
    // Update runs before FrameRing::BeginFrame, which is the call that blocks
    // until the slot being reused has retired on the GPU. Writing a mesh region
    // before that returns is a write into memory a draw from two frames ago may
    // still be reading. By the time Render is called the slot is ours, and no
    // pass below has recorded a draw against it yet, which is the only window
    // where both are true.
    //
    // No GpuScope: this is CPU work into mapped memory and records no commands,
    // so a GPU timestamp around it would measure nothing.
    UploadDirtyChunks(frame.frameIndex);
    UploadPlanes(frame.frameIndex);

    // Whether the user wants the room behind the geometry at all.
    //
    // The upload is skipped along with the drawing, which is the point: it is a
    // memcpy of half a megabyte and two image copies per frame, and turning the
    // feed off should stop paying for it rather than pay and discard. The cost is
    // that the first frame after turning it back on shows the last image
    // uploaded, one frame stale, which nobody will see.
    const bool wantFeed = visibility::Visible(visibility::Layer::CameraFeed);

    // The camera image goes up first, and outside any rendering scope, because
    // buffer-to-image copies and image barriers are both illegal inside one.
    // It opens no scope of its own: the final pass is what draws it.
    if (cameraFeed != nullptr && wantFeed) {
        if (const ar::Subsystem* subsystem = ar::subsystem_holder::Get()) {
            // The guard holds the subsystem's lock across the upload. Without it,
            // the activity pausing mid-frame releases the ArImage being copied
            // out of; see AcquireFrame.
            const ar::Subsystem::FrameGuard guard = subsystem->AcquireFrame();
            GpuScope scope(frame, "camera upload");
            cameraFeed->Upload(frame, guard.get());
        }
    }

    // Transparent only when there is actually a feed behind it to reveal. With
    // the feed off that has to go back to false or the geometry is composited
    // over a hole rather than over the clear colour.
    const bool hasFeed = wantFeed && cameraFeed != nullptr && cameraFeed->ready();
    {
        GpuScope scope(frame, "mesh");
        meshPass->Render(frame, root(), hasFeed);
    }

    const Image* color = meshPass->colorTarget();
    if (color == nullptr) {
        // The mesh pass gave up on its targets: a window with no area, most
        // likely. Nothing to composite.
        return;
    }
    {
        GpuScope scope(frame, "final");
        // Null is exactly what the pass already handles for a device with no
        // camera at all: it binds a one-texel placeholder and the mix factor is 1
        // everywhere, so nothing of it can show. Toggling this does cost one
        // vkDeviceWaitIdle inside FinalPass::PointAt, because the descriptor set
        // it rewrites may be bound by a frame still in flight. Once per press of
        // a switch, not per frame.
        finalPass->Render(frame, *color, wantFeed ? cameraFeed.get() : nullptr);
    }
}

} // namespace putorana::worlds::openChisel
