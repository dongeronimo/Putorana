#ifndef ARRECONSTRUCTOR_OPENCHISELWORLD_H
#define ARRECONSTRUCTOR_OPENCHISELWORLD_H

#include "graphics/ArCamera.h"
#include "graphics/CameraFeed.h"
#include "graphics/Device.h"
#include "graphics/FinalPass.h"
#include "graphics/MeshPass.h"
#include "graphics/PerspectiveCamera.h"
#include "graphics/SpaceChunk.h"
#include "graphics/Swapchain.h"
#include "graphics/World.h"

#include "behavours/BaseBehaviour.h"
#include "recon/Reconstruction.h"

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace putorana::worlds::openChisel {

/**
 * The OpenChisel reconstruction, drawn over the camera feed.
 *
 * This was the app's only world for a long time, and it was called HelloWorld
 * for as long: it began as one cube from a .glb, spinning, to exercise the whole
 * chain end to end: asset read, glTF parse, mesh upload, node graph, material,
 * pipeline cache, instanced draw, composite. The cube is gone; it did that job,
 * and then a second one as the marker that proved the unprojection maths. What
 * it proved the reconstruction now proves continuously and much harder. The name
 * went with the cube, to putorana::worlds::hello, which is a hello world again.
 *
 * Structure: ROOT, with one node carrying the camera, and one node per chunk of
 * reconstructed space arriving beneath it as the sensor sees more of the room.
 * The chunk nodes are a CACHE (see chunkNodes) because this world dies with
 * the Device on every trip to background AND on every switch to another world,
 * while the reconstruction does not.
 * */
class OpenChiselWorld : public putorana::graphics::World {
public:
    explicit OpenChiselWorld(putorana::graphics::Device& device) : World(device) {}

    bool CreateRenderPasses(const putorana::graphics::Swapchain& swapchain,
                            std::string& error) override;
    bool CreateWorld(std::string& error) override;
    void Update(float deltaSeconds) override;
    void Render(const putorana::graphics::FrameContext& frame) override;

private:
    /**
     * Fuse this frame's depth, remesh a bounded number of chunks, and bring the
     * node tree into line with the result.
     *
     * Runs in Update rather than Render because it CREATES nodes, and
     * World::Update closes every world matrix: a node added after that would
     * have no transform for a frame. The GPU uploads cannot happen here though:
     * Update runs before FrameRing::BeginFrame, so the region about to be
     * written may still be in flight. They happen in Render instead.
     * */
    void UpdateReconstruction(const ar::CameraFrame& frame);

    /** Uploads whatever UpdateReconstruction marked. Render only: needs the slot. */
    void UploadDirtyChunks(uint32_t frameIndex);

    /**
     * Brings the plane nodes into line with what ARCore published this frame:
     * one node per live plane, its polygon turned into triangles, and the nodes
     * of planes that have died retired to the pool.
     *
     * Separate from UpdateReconstruction rather than folded into it, because the
     * two answer to different things. That one is gated on the reconstruction
     * existing and on capture being on; planes keep arriving whether or not
     * anything is being fused, and looking at them with capture off is the
     * normal way to use them.
     *
     * Like UpdateReconstruction it runs in Update because it CREATES nodes, and
     * like it, the GPU upload has to wait for Render.
     * */
    void UpdatePlanes(const ar::CameraFrame& frame);

    /** Uploads whatever UpdatePlanes built. Render only, same reason as chunks. */
    void UploadPlanes(uint32_t frameIndex);

    /** The three plane materials, one per ARCore plane kind. */
    bool CreatePlaneMaterials(std::string& error);

    /**
     * The marker asset and the behaviour that puts it down. Only reached on the
     * AR path: with no session there is no reconstruction to hit, so a tap would
     * have nothing to spawn onto.
     * */
    bool CreateTapSpawner(std::string& error);

    std::unique_ptr<graphics::MeshPass> meshPass;
    /**
     * The camera's textures, uploaded before the mesh pass and composited by the
     * final pass. Not a pass itself: it opens no rendering scope.
     *
     * Null when it could not be built. The world then draws the chunks on the
     * cornflower clear, which is also what happens on a device with no ARCore
     * and for the first frames while the camera stack comes up.
     * */
    std::unique_ptr<graphics::CameraFeed> cameraFeed;
    std::unique_ptr<graphics::FinalPass> finalPass;

    // --- the reconstruction ------------------------------------------------

    /**
     * One node per chunk of reconstructed space, found by its grid coordinates.
     *
     * A CACHE, not the source of truth. This world belongs to a Device and a
     * Device dies every time the app is backgrounded, so every entry here is
     * destroyed while recon::Reconstruction, at process scope, keeps the
     * voxels. Switching worlds destroys them too, and for the same reason: the
     * world is what the switch replaces. CreateWorld therefore asks the
     * reconstruction to re-report everything rather than assuming an empty scene
     * means an empty world.
     * */
    struct ChunkNode {
        graphics::Node* node = nullptr;
        graphics::Mesh* mesh = nullptr;

        /**
         * How many more frames this chunk's geometry has to be re-uploaded.
         *
         * Not a bool, and this is the subtlety that would otherwise show up as
         * chunks flickering at half the frame rate. Mesh::Update writes ONE
         * region (indexCounts_ is per region) so a chunk uploaded once has
         * data for one frame index and an empty region for the other. It has to
         * be written on kFramesInFlight consecutive frames, one region each,
         * because the region not in use this frame may still be being read by
         * the GPU.
         * */
        uint32_t uploadsRemaining = 0;

        /**
         * What the last ChunkUpdate reported. Carried here because WriteChunk
         * fills only as much of the scratch buffer as the chunk actually has,
         * and uploading the buffer's full size instead would hand the mesh
         * thousands of uninitialised vertices and an index count to match.
         * */
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
    };
    std::unordered_map<graphics::SpaceChunk, ChunkNode, graphics::SpaceChunkHash> chunkNodes;

    /** Non-owning; the world owns it. Shared by every chunk node. */
    graphics::Material* chunkMaterial = nullptr;

    /**
     * Where WriteChunk interleaves before Mesh::Update copies into the mapped
     * buffer.
     *
     * Two copies rather than one, and it was a deliberate reversal. Handing the
     * reconstruction a mapped pointer to write straight into would skip this,
     * but Mesh narrows indices to uint16 whenever the capacity allows, and a
     * caller writing raw uint32 into that buffer would corrupt it. Halving index
     * bandwidth on every chunk, every frame, is worth more than one pass over
     * ~640 KB of CPU memory.
     * */
    std::vector<recon::Vertex> vertexScratch;
    std::vector<uint32_t> indexScratch;

    /** Reused across frames so the per-frame path allocates nothing. */
    std::vector<recon::ChunkUpdate> chunkChanged;
    std::vector<recon::ChunkKey> chunkRemoved;

    /**
     * Vertex counts seen so far, bucketed, logged once. The mesh capacity below
     * is a guess and this is what replaces it with a measurement; see the note
     * on MeshStorage::Mutable in Mesh.h: capacity is fixed at creation, so
     * choosing it badly either truncates dense chunks or wastes most of the
     * largest allocation in the app.
     * */
    std::array<uint32_t, 8> chunkVertexHistogram{};
    uint32_t chunkMeshCount = 0;
    uint32_t chunkOverflowCount = 0;
    bool loggedChunkHistogram = false;

    /**
     * Totals behind the deduplication ratio, indices / vertices.
     *
     * Summed across chunks rather than averaged per chunk, so a few large
     * chunks count for what they are instead of being one sample each.
     * */
    uint64_t totalChunkVertices = 0;
    uint64_t totalChunkIndices = 0;

    /**
     * Node count at the last growth report.
     *
     * The app has now died twice with the graphics allocator out of memory once
     * a room's worth of chunks accumulated, and both times nothing was watching
     * the number that explains it. Chunk meshes are never freed -- a chunk that
     * empties keeps its allocation for when it comes back -- so this only goes
     * up, and its SLOPE is what says whether a fixed capacity per chunk can work
     * at all or whether the meshes have to come from a pool.
     * */
    size_t lastReportedNodeCount = 0;

    /**
     * The camera node, and the AR camera hanging off it. Both non-owning: the
     * tree owns the node and the node owns the camera.
     *
     * arCamera is null when there is no AR session, which is also when the node
     * carries a PerspectiveCamera instead. It is kept as the derived type
     * because feeding it a frame is not something the Camera interface does: a
     * projection is all a render pass needs, and SetFrame is upkeep the world
     * owns.
     * */
    graphics::Node* cameraNode = nullptr;
    graphics::ArCamera* arCamera = nullptr;

    // --- anchoring -----------------------------------------------------------

    /**
     * The node every piece of reconstructed geometry hangs from, carrying the
     * anchor's pose.
     *
     * `recon::Reconstruction` works entirely in ANCHOR space, so chunk origins
     * and raycast hits come out in that space. This node is the one place the
     * anchor transform is applied on the way back to world space, and its
     * children inherit it through Node::ComputeWorldMatrix.
     *
     * That is the whole point of having it rather than writing the transform
     * into each chunk node: when ARCore corrects the anchor, the correction is
     * one assignment here and the entire room follows, instead of every chunk
     * node needing to be rewritten in step.
     * */
    graphics::Node* reconstructionRoot = nullptr;

    /**
     * The node every AR plane hangs from, carrying the anchor's pose and nothing
     * else.
     *
     * ## Why this is not reconstructionRoot, which looks identical today
     *
     * It carries `worldFromAnchor`, while reconstructionRoot carries
     * `worldFromAnchor * mapFromAnchor⁻¹`. Those are the same transform for as
     * long as `mapFromAnchor` is identity, which is every session that has not
     * relocalised, which is currently all of them. They stop being the same the
     * moment issue 14 lands, and the difference is the whole point.
     *
     * A plane is something ARCore found in THIS session, so it belongs in this
     * session's anchor frame. A chunk belongs to the loaded map's frame. When
     * relocalisation is right the two coincide on screen because the map has been
     * placed onto the room the planes were measured in; when it is wrong they
     * pull apart, and watching them pull apart is the readout. Parenting the
     * planes to reconstructionRoot would drag them along with whatever
     * relocalisation decided and destroy exactly that signal.
     * */
    graphics::Node* anchorRoot = nullptr;

    // --- the AR planes --------------------------------------------------------

    /**
     * One node per plane ARCore is tracking, found by the plane's id.
     *
     * A cache like chunkNodes, and dying with the Device the same way, but swept
     * rather than accumulated: ARCore merges planes, and a plane it has subsumed
     * is gone permanently. See graphics::ArPlane.
     * */
    struct PlaneNode {
        graphics::Node* node = nullptr;
        graphics::Mesh* mesh = nullptr;

        /**
         * The triangles, built in Update and uploaded in Render.
         *
         * Held here rather than re-derived at upload time like a chunk's,
         * because the source is gone by then: the polygon belongs to
         * ar::CameraFrame, which is only valid under the subsystem's frame guard,
         * and Update is what holds it.
         *
         * There is deliberately no uploadsRemaining counter here, and the reason
         * is worth stating because chunks need one. A chunk is remeshed rarely,
         * so one write would leave the other frame-in-flight region holding old
         * geometry, and it has to be written on kFramesInFlight consecutive
         * frames. A plane is rebuilt from scratch EVERY frame, so every region
         * gets this frame's geometry within kFramesInFlight frames by
         * construction, with nothing to remember.
         * */
        std::vector<graphics::StaticVertex> vertices;
        std::vector<uint32_t> indices;

        /** Set by each Update; still false at the end means ARCore dropped it. */
        bool seen = false;
    };
    std::unordered_map<uint64_t, PlaneNode> planeNodes;

    /**
     * Retired plane entries, node and mesh together, waiting for the next plane
     * that appears.
     *
     * A pool and not a destruction, and this is the one place the implementation
     * departs from "delete the node and the mesh of a plane that dies". The node
     * could be destroyed (World::DestroyNode exists and is deferred and safe) but
     * the mesh could not: World owns meshes in a vector with no way to remove
     * one, and a Renderable pointing at a mesh that had been removed is the
     * dangling pointer that ownership design exists to prevent.
     *
     * Adding a removal path would buy a VMA free and a VMA allocation every time
     * ARCore merges two planes, which it does constantly during a scan. Reuse
     * costs neither, and it is bounded by the largest number of planes seen at
     * once, which is single digits.
     * */
    std::vector<PlaneNode> planePool;

    /**
     * Four shades for each of the three ar::PlaneKind values, in kind order.
     * Non-owning; the world owns them.
     *
     * Not one per kind, which is what this was first and which did not work: a
     * room's walls are all the same kind, so they were all the same red, and
     * ARCore merging two of them looked like nothing happening. The kind picks
     * the family, the plane's id picks the shade. See CreatePlaneMaterials.
     * */
    static constexpr size_t kPlaneMaterialCount = 12;
    std::array<graphics::Material*, kPlaneMaterialCount> planeMaterials{};

    /**
     * The largest polygon ARCore has produced so far, in vertices, and how many
     * were dropped for exceeding kPlanePolygonCapacity.
     *
     * The same measurement the chunk histogram is: the capacity below is a guess
     * until a real room says otherwise, and a mesh capacity is fixed at creation.
     * */
    uint32_t largestPolygonVertices = 0;
    uint32_t planeOverflowCount = 0;
    uint32_t lastReportedPolygonVertices = 0;

    // --- picking ------------------------------------------------------------

    /**
     * The node carrying the reconstruction's collider. ONE of them, and not one
     * per chunk, which is the choice worth recording because the chunk nodes are
     * right there and look like the obvious home for it.
     *
     * Three things are wrong with putting it on them. The chunk nodes are a
     * cache that dies with the Device while the reconstruction does not, so
     * collision would vanish on every return from background until the tree
     * rebuilt. The TSDF march already walks chunks in order and already returns
     * the nearest crossing, so a per-chunk broadphase would be the same
     * traversal done twice. And a layer mask per chunk means nothing: chunk
     * (3,0,1) is never going to be on a different layer from (3,0,2).
     *
     * Which chunk a ray hit is not lost by this: RaycastHit carries the
     * ChunkKey.
     * */
    graphics::Node* worldCollider = nullptr;

    /**
     * The cube a tap puts down, and its material. Non-owning: both belong to the
     * world, like every other asset.
     * */
    graphics::Mesh* markerMesh = nullptr;
    graphics::Material* markerMaterial = nullptr;

    /**
     * A Node holds its behaviours as RAW pointers and owns none of them, so
     * something has to. The same vector HelloWorld keeps, for the same reason,
     * and the duplication is a sign this belongs on World rather than on each
     * concrete world. Left alone here because moving it is a change to every
     * world and this is not that change.
     * */
    std::vector<std::unique_ptr<putorana::behaviours::BaseBehaviour>> behaviours;
};

} // namespace putorana::worlds::openChisel

#endif //ARRECONSTRUCTOR_OPENCHISELWORLD_H
