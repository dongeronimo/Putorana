#ifndef PUTORANA_AR_SUBSYSTEM_H
#define PUTORANA_AR_SUBSYSTEM_H

#include <jni.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * ARCore, and nothing else.
 *
 * ## The rule this namespace exists to enforce
 *
 * Nothing in here includes volk.h, and nothing in here may. The products below
 * are plain memory and plain numbers; turning them into VkImages is the job of
 * putorana::graphics::CameraFeed, on the other side of that line. The
 * separation is not tidiness: the two halves have different lifetimes (see
 * below), so a class that held both would have no correct destructor.
 *
 * Because the rule is structural rather than a matter of discipline, it cannot
 * quietly rot: a VkImage member would not compile.
 *
 * ## Lifetimes, and why they do not match the renderer's
 *
 * A Device dies every time the app is backgrounded and is rebuilt on the way
 * back, taking the whole World with it. An ArSession must NOT follow it:
 * destroying a session throws away tracking, and with it every anchor and
 * everything reconstructed so far. So this object lives at the same level as the
 * VkInstance: created once, paused and resumed with the ACTIVITY, destroyed
 * only when the process is.
 *
 * ## Threads
 *
 * Two touch it. Create/Resume/Pause come from the UI thread, driven by the
 * activity's lifecycle; Update comes from the render thread, once per frame.
 * ARCore's session is not thread-safe across those, so every entry point below
 * takes the same mutex. It is uncontended in the steady state; the only overlap
 * is the moment the activity pauses while a frame is in flight, which is exactly
 * the race worth paying a lock to rule out.
 * */
namespace putorana::ar {

/**
 * One camera frame's CPU image, in the YUV_420_888 family ARCore delivers.
 *
 * ## Pointers, not copies, and what that costs the caller
 *
 * `y` and `uv` point into memory owned by an ArImage that this object holds. It
 * is released on the NEXT Update, so the rule for callers is simple and
 * absolute: consume it before then, and never store the pointers. In practice
 * that means memcpy'ing into a staging buffer inside the same frame, which is
 * what CameraFeed does.
 *
 * ## Strides are not widths
 *
 * yRowStride is >= width and uvRowStride is >= width, both of them padding the
 * driver chose. Copying `width * height` bytes in one go is the bug this field
 * exists to prevent; the rows have to be copied one at a time whenever the
 * stride does not equal the width.
 *
 * ## The chroma plane
 *
 * YUV_420_888 nominally has three planes, but on Android the U and V planes are
 * almost always two interleaved views of ONE block of memory, two bytes apart.
 * That block is what `uv` points at, at half width and half height, and it is
 * uploaded verbatim as a two-channel texture.
 *
 * Which of the two bytes is which is NOT fixed: NV12 puts U first, NV21 puts V
 * first, and both occur in the wild. Rather than guess (the symptom of guessing
 * is a picture with the reds and blues swapped, which reads as a colour-space
 * bug and sends you looking in the wrong place), the order is detected from the
 * plane pointers and reported here.
 * */
struct CameraImage {
    int32_t width = 0;
    int32_t height = 0;

    const uint8_t* y = nullptr;
    int32_t yRowStride = 0;

    /** Half width, half height, two bytes per texel. */
    const uint8_t* uv = nullptr;
    int32_t uvRowStride = 0;

    /** True when the first byte of each pair is V (NV21) rather than U (NV12). */
    bool vFirst = false;
};

/**
 * Where ARCore believes the device is, and how it is held.
 *
 * Both poses ARCore offers have this shape, and WHICH ONE you are holding is
 * the thing to keep straight; see CameraFrame::displayPose and
 * CameraFrame::sensorPose. They differ by a rotation about the view axis of a
 * multiple of 90 degrees, which means picking the wrong one produces a result
 * that is not subtly off but sideways.
 *
 * Only meaningful while tracking. Before the first successful localisation, and
 * whenever tracking is lost, the numbers are stale rather than wrong-but-close,
 * and moving a camera to them would jump the whole scene.
 * */
struct CameraPose {
    /** Unit quaternion in ARCore's raw order: qx, qy, qz, qw. */
    float rotation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float translation[3] = {};
};

/**
 * A pinhole camera's intrinsic parameters, in pixels, for one specific image.
 *
 * ## What the four numbers mean
 *
 * They are the whole of the 3D-to-2D map. A point (X, Y, Z) in camera space,
 * with Z measured ALONG THE PRINCIPAL AXIS (the direction the lens points),
 * lands on the pixel
 *
 *     u = fx * (X / Z) + cx
 *     v = fy * (Y / Z) + cy
 *
 * `fx` and `fy` are the focal length expressed in pixel widths and pixel
 * heights. They differ from each other only when the sensor's pixels are not
 * square, which on a phone they essentially always are, so expect fx ~= fy and
 * treat a large gap between them as a bug rather than as a property of the
 * hardware. `cx`, `cy` are the principal point: where the optical axis actually
 * pierces the sensor, which is NEAR the centre of the image but not exactly at
 * it, and the difference is why ARCore's projection matrix has off-diagonal
 * terms (see ArCamera.cpp).
 *
 * ## Why the resolution is part of it
 *
 * All four numbers are in pixels OF A PARTICULAR IMAGE. The same lens described
 * against a 640x480 image and against a 160x120 one gives fx four times apart.
 * So intrinsics without the dimensions they were measured at are not a
 * description of anything, and `width`/`height` travel with them for that
 * reason: they are what lets a reader (or a rescale) tell the two apart.
 * */
struct Intrinsics {
    /** Focal length in pixels, horizontal and vertical. */
    float fx = 0.0f;
    float fy = 0.0f;

    /** Principal point in pixels, from the top-left of the image. */
    float cx = 0.0f;
    float cy = 0.0f;

    /** The image these are expressed against. Meaningless without it. */
    int32_t width = 0;
    int32_t height = 0;
};

/**
 * One frame's depth map: how far away the world is, per pixel.
 *
 * ## The units, and the one that is not obvious
 *
 * Each sample is an unsigned 16-bit count of MILLIMETRES, 0 to 65535 (about 65
 * metres), and a zero means "no estimate here" rather than "zero distance".
 *
 * The part worth reading twice: it is the distance ALONG THE CAMERA'S PRINCIPAL
 * AXIS, not the length of the ray to the point. It is Z, not range. That is the
 * convenient case, since unprojecting is then two multiplies and no square root (see
 * recon/README.md), but code written for a time-of-flight sensor, which
 * usually reports range, is wrong here in a way that bulges the reconstruction
 * outward at the edges of the frame while looking perfect at the centre.
 *
 * ARCore's own accuracy note: best between 0.5m and 15m, usable to 25m, with
 * error growing QUADRATICALLY with distance. That quadratic is not a footnote:
 * it is the reason a TSDF integrator weights near samples above far ones.
 *
 * ## Borrowed, like the camera image
 *
 * `millimetres` points into an ArImage this object holds and releases on the
 * NEXT Update. Same rule as CameraImage: consume it inside the frame, never
 * store the pointer.
 *
 * ## Two strides, one of which is in the wrong unit for the pointer
 *
 * `rowStrideBytes` is what ARCore reports, and ARCore reports BYTES, while the
 * pointer is uint16. Row y therefore starts at
 *
 *     millimetres + y * (rowStrideBytes / 2)
 *
 * and indexing it as `millimetres[y * width + x]` is only correct when the rows
 * happen not to be padded. The unit is in the name so that the division is hard
 * to forget.
 * */
struct DepthImage {
    int32_t width = 0;
    int32_t height = 0;

    /** Millimetres along the principal axis. 0 means no estimate. */
    const uint16_t* millimetres = nullptr;

    /** Distance between row starts, in BYTES, not in uint16s. */
    int32_t rowStrideBytes = 0;

    /**
     * How much ARCore believes each sample above, 0 to 255. Null when the
     * confidence image could not be acquired.
     *
     * ## Not optional in practice, and the reason is what raw depth IS
     *
     * The raw stream is motion stereo: ARCore matches image patches between
     * successive frames and turns disparity into distance. That works wherever
     * the picture has texture to match. On a plainly painted wall there is
     * nothing to match, the matching cost is flat across the whole search, and
     * the minimum is chosen by sensor noise, compression blocking and lens
     * shading rather than by geometry.
     *
     * The result is not noise in the sense a TSDF is built to eat. Noise cancels
     * because successive errors are INDEPENDENT; these are not. From a similar
     * viewpoint the same flat patch produces the same spurious match, so fusing
     * a hundred frames converges on the artefact instead of averaging it away.
     * That is what the blobs on a featureless wall are, and no amount of
     * truncation or weighting tuning reaches them: the input is confidently
     * wrong rather than uncertain.
     *
     * This image is how ARCore says which is which, and Google's own guidance is
     * explicit that raw depth is to be used WITH it: "removing depth pixels
     * below a confidence threshold of half confidence (128) tends to work well".
     * Using the raw stream without this is using half of the API.
     *
     * Same dimensions as the depth map (ARCore documents all three of its depth
     * outputs as identically sized) but its own stride, because it is an 8-bit
     * Y8 plane and this one is 16-bit.
     * */
    const uint8_t* confidence = nullptr;

    /** Distance between confidence row starts, in bytes. One byte per sample. */
    int32_t confidenceRowStrideBytes = 0;

    /**
     * The SMOOTHED depth stream for the same frame, or null when it could not be
     * acquired. Same units, same dimensions, same borrowing rules as
     * `millimetres`.
     *
     * ## Why both streams, when one of them was rejected outright
     *
     * `millimetres` above is raw depth, and it is raw on purpose: ARCore has
     * already fused the smoothed stream temporally, so integrating it averages
     * correlated data and converges on the smoothing rather than on the surface.
     * Its inpainted regions are worse still, because the mean of a hundred views
     * of the same guess is the guess. That reasoning is in
     * recon/README.md and it has not changed.
     *
     * But it only holds where raw depth EXISTS. Between 40% and 60% of raw
     * samples arrive as zero on this device, because ARCore's depth here is
     * motion stereo on one RGB camera and a blank painted wall has nothing to
     * match. At those pixels the alternative to a smoothed guess is not a better
     * measurement, it is a hole, and no weighting scheme reaches a measurement
     * that was never made.
     *
     * So this exists to fill exactly those pixels, at a low weight, and nowhere
     * else. Whoever consumes it owes that restriction: using it where raw already
     * has a value reintroduces precisely the rounded lumps and phantom slabs that
     * got the smoothed stream rejected. See recon::Config::holeFillWeight.
     *
     * Costs one extra acquisition and no session reconfiguration, because
     * AR_DEPTH_MODE_AUTOMATIC exposes both streams and is the mode Create already
     * sets.
     * */
    const uint16_t* smoothedMillimetres = nullptr;

    /** Distance between smoothed row starts, in BYTES, not in uint16s. */
    int32_t smoothedRowStrideBytes = 0;

    /**
     * Intrinsics expressed against THIS image's dimensions.
     *
     * Not what ARCore handed over: it describes the CPU image, which is several
     * times larger. Rescaled on the way in, because intrinsics belonging to a
     * different resolution than the pixels they are used with is the single
     * easiest way to build a reconstruction that is a consistent, plausible,
     * completely wrong size.
     * */
    Intrinsics intrinsics;
};

/** What a detected plane is a plane OF. ARCore's own three cases. */
enum class PlaneKind : int32_t {
    /** Floors, table tops, the top of a cabinet. Normal points up. */
    HorizontalUpward = 0,
    /** Ceilings and the underside of things. Normal points down. */
    HorizontalDownward = 1,
    /** Walls, doors, cupboard fronts, a glass shower screen. */
    Vertical = 2,
};

/**
 * One plane ARCore has found, in ANCHOR SPACE.
 *
 * ## Why anchor space, and why converted every frame
 *
 * ARCore reports planes in its WORLD frame, and that frame is the one thing in
 * this app that cannot be relied on: its origin and heading come from wherever
 * the phone happened to be at session start, and ARCore repositions it whenever
 * it improves its understanding of the scene. The TSDF escaped that by working
 * relative to a single local anchor, and a plane that is going to be compared
 * with voxels, stored in the same file and matched against a stored map has to
 * live in exactly the same frame or none of those three operations means
 * anything.
 *
 * Converted on every Update rather than captured once. ARCore grows planes,
 * merges them, and re-poses them as it learns, and it corrects the anchor too;
 * doing the conversion each frame keeps the two consistent by construction,
 * where a snapshot would go stale in a way that looks like planes sliding off
 * the walls.
 *
 * ## Why there is no ArAnchor per plane
 *
 * Attaching an anchor to a plane is the idiomatic ARCore move and it is wrong
 * here. The whole reason this app has ONE anchor is that a correction to it
 * moves the entire room together; per-plane anchors would let each plane drift
 * against the voxels independently. That is the precise failure to avoid when
 * the planes are what relocalisation is going to match on.
 * */
struct Plane {
    PlaneKind kind = PlaneKind::HorizontalUpward;

    /**
     * Centre and orientation, anchor space. ARCore's convention: the plane's
     * local +Y IS its normal, and its extent lies in the local XZ plane.
     * */
    CameraPose pose;

    /** Full width and depth in metres along the plane's local X and Z. */
    float extentX = 0.0f;
    float extentZ = 0.0f;

    /**
     * The plane's BOUNDARY: x and z interleaved, {x0, z0, x1, z1, ...}, in the
     * plane's own local frame with y implied zero. Convex, and ARCore's own
     * approximation of the surface it found.
     *
     * ## Why this and not the extents above
     *
     * The extents are the bounding RECTANGLE, and a room is not made of
     * rectangles. A floor plane grown around a bed and a chest of drawers has an
     * L-shaped boundary and a bounding box that includes both pieces of
     * furniture; drawing the box would put a slab through them and would report
     * an area two or three times what ARCore actually believes. For deciding
     * whether a detected plane is worth anything, and for any later match against
     * a stored map, the polygon is the measurement and the extents are a summary
     * of it.
     *
     * The extents stay because they are what the probes count area with, and
     * because they are free.
     *
     * ## Winding is not documented, so do not rely on it
     *
     * ARCore says nothing about whether these run clockwise or counter-clockwise,
     * and its own sample renderer sidesteps the question by disabling backface
     * culling entirely. Anything building triangles from this owes itself a
     * signed-area check rather than an assumption.
     *
     * ## Owned, unlike everything else a frame hands out
     *
     * A real vector with a real copy, not a borrowed pointer: ARCore fills a
     * caller-provided buffer here rather than lending one of its own, so there is
     * no ArImage-style lifetime to respect. It is still rebuilt every Update
     * along with the rest of the plane.
     * */
    std::vector<float> polygon;

    /**
     * Identifies the plane from frame to frame, WITHIN one session only.
     *
     * ARCore's trackable pointer, which is stable while the plane lives. Useful
     * for keeping a node or a colour attached to the same plane across frames,
     * and meaningless the moment the session ends, so nothing may store it.
     * */
    uint64_t id = 0;
};

/**
 * Everything one Update produced. Valid until the next one.
 * */
struct CameraFrame {
    CameraImage image;

    /**
     * The projection ARCore wants virtual content drawn with, column-major.
     *
     * OpenGL conventions, which is what the C API produces everywhere: +Y up and
     * clip Z in [-1,1]. Vulkan wants neither, so whoever renders with it owes
     * both conversions; see ArCamera.
     *
     * Not something to compute instead. It comes from the physical sensor's
     * intrinsics and the display geometry ARCore was told about, and a
     * hand-built frustum that is close but not equal puts the virtual geometry
     * in a slightly different one from the camera image behind it. That does not
     * look like a wrong field of view; it looks like objects sliding against the
     * world whenever the phone moves.
     * */
    float projection[16] = {};

    /**
     * The pose to RENDER with: ARCore's display-oriented pose.
     *
     * +X right, +Y up, -Z into the scene, with "right" and "up" meaning what
     * they mean to someone holding the phone: the display rotation is already
     * folded in. That is what makes it agree with `projection` above, and what
     * makes it the one to write into a scene graph.
     *
     * Read `tracking` before believing it.
     * */
    CameraPose displayPose;

    /**
     * The pose to RECONSTRUCT with: ARCore's physical camera pose.
     *
     * Same origin, same axis convention (+X right, +Y up, -Z forward), but
     * "right" and "up" are relative to the SENSOR's readout order rather than
     * to the display. ARCore's header states the two differ by a local rotation
     * about Z by a multiple of 90 degrees.
     *
     * This is the one that belongs with `depth` and `imageIntrinsics`, and the
     * reason is that those two describe UNROTATED images. ARCore says so
     * outright: ArCamera_getImageIntrinsics returns "the unrotated and uncropped
     * intrinsics for the image (CPU) stream", and the AR_COORDINATES_2D_IMAGE_*
     * spaces are documented as the CPU image while the VIEW ones are explicitly
     * "display-rotated". Pixels that were never rotated must be unprojected with
     * a pose that was never rotated either.
     *
     * Using `displayPose` here instead does not go subtly wrong. In portrait it
     * lays the reconstructed room on its side.
     * */
    CameraPose sensorPose;

    /**
     * Intrinsics for the CPU camera image, `image` below, not `depth`.
     *
     * Kept even though `depth.intrinsics` is what the reconstruction reads,
     * because the rescale that produces the latter is only checkable against
     * the former. When a reconstruction comes out uniformly too large or too
     * small, these two side by side are where the factor shows up.
     * */
    Intrinsics imageIntrinsics;

    /**
     * This frame's depth map, or a default-constructed one when there is none.
     *
     * `millimetres` null is the normal state on a device without depth support,
     * before tracking has converged, and for the first frames after a resume.
     * It is not an error and nothing should log about it per frame.
     * */
    DepthImage depth;

    /** True only when ARCore reports AR_TRACKING_STATE_TRACKING this frame. */
    bool tracking = false;

    /**
     * The reconstruction's origin, in ARCore world space, re-read every frame.
     *
     * This is the pose of a single local ArAnchor created once, the first time
     * tracking is good. Anything meant to stay put across a resume is stored
     * relative to THIS rather than to ARCore's session origin, because ARCore
     * repositions its own world frame when it improves its understanding of the
     * scene and an anchor's pose is the only thing it carries along with that
     * correction. A raw world coordinate is silently left behind.
     *
     * Rotation is identity by construction, not the first camera's: ARCore's
     * world frame is gravity aligned and the voxel grid is axis aligned, so
     * inheriting however the phone happened to be held at that instant would
     * tilt the grid against gravity. Only the position is taken.
     *
     * Meaningless while `anchorTracking` is false.
     * */
    CameraPose anchorPose;

    /**
     * Whether `anchorPose` can be believed this frame.
     *
     * NOT the same question as `tracking`, and the difference is the whole
     * reason this field exists. `tracking` answers "does ARCore know where the
     * device is", which becomes true within a frame or two of a resume. This
     * answers "has ARCore reconciled where it is now with where it was before",
     * which is what relocalisation does and takes longer. Integrating in the gap
     * between the two writes geometry into the scene at an offset, and that
     * geometry stays there once the poses snap back.
     *
     * False also before the anchor has been created at all, and if ARCore ever
     * reports the anchor as stopped.
     * */
    bool anchorTracking = false;

    /**
     * Every plane ARCore is currently tracking, in ANCHOR space. See [Plane].
     *
     * Rebuilt each Update rather than accumulated, because planes are not facts
     * that arrive once: they grow, they merge, and a plane that has been
     * subsumed by a larger one is dropped from this list without ceremony. What
     * is here is what ARCore believes right now.
     *
     * Rebuilt IN PLACE, though, rather than cleared and refilled: each Plane owns
     * a polygon vector now, and clearing would hand its buffer back to the
     * allocator sixty times a second only to ask for the same size again.
     *
     * EMPTY while `anchorTracking` is false, and that is not a shortcut: the
     * conversion into anchor space needs an anchor pose worth believing, and
     * publishing planes measured against a meaningless one would put walls at
     * arbitrary places for the first second after every resume.
     * */
    std::vector<Plane> planes;

    /**
     * The view-to-image mapping, as an affine basis: the images of the three
     * points (0,0), (1,0) and (0,1) of VIEW-normalised space, laid out
     * origin.u, origin.v, uAxis.u, uAxis.v, vAxis.u, vAxis.v.
     *
     * This is what makes the feed appear the right way up and the right way
     * round. The camera sensor has a fixed orientation and a fixed aspect ratio,
     * neither of which is the screen's, and the mapping between them changes on
     * every rotation. ARCore owns that mapping; the alternative is to rebuild it
     * from the display rotation and two aspect ratios by hand, and get it subtly
     * wrong on the first tablet.
     *
     * A BASIS rather than three finished texture coordinates, for two reasons.
     * The three points handed to ARCore stay inside the unit square, so nothing
     * depends on how it treats out-of-range input. And the space it describes is
     * the VIEW's, what the user is looking at, which is NOT the space a
     * fullscreen triangle is drawn in whenever the swapchain carries a
     * preTransform. Composing the two is the renderer's job, because the
     * preTransform is the renderer's business and this namespace does not know
     * Vulkan exists.
     *
     * Evaluate as: image = origin + u * (uAxis - origin) + v * (vAxis - origin).
     * It is affine, so that extrapolates exactly outside the unit square.
     * */
    float viewToImage[6] = {};
};

class Subsystem {
public:
    /**
     * Creates the session. `context` must be an Android Context, and the Activity
     * is what the samples pass and what the install flow needs.
     *
     * Fails, rather than being tolerated, when ARCore is not installed or the
     * device is unsupported: the manifest declares this app AR Required, so
     * there is no degraded mode to fall back to. The caller reports it and the
     * renderer keeps drawing without a background.
     *
     * Does NOT start the camera. Nothing happens until Resume.
     * */
    static std::unique_ptr<Subsystem> Create(JNIEnv* env, jobject context, std::string& error);

    ~Subsystem();

    Subsystem(const Subsystem&) = delete;
    Subsystem& operator=(const Subsystem&) = delete;

    /**
     * Starts the camera. Call from the activity's onResume, and only once the
     * CAMERA permission has actually been granted: ARCore fails here rather
     * than prompting.
     * */
    bool Resume(std::string& error);

    /** Stops the camera. From onPause, and it must not be skipped. */
    void Pause();

    /**
     * Tells ARCore the shape of the viewport it is projecting into.
     *
     * `rotation` is the DISPLAY rotation, Surface.ROTATION_0/90/180/270 as an
     * int, not the swapchain's preTransform, which is a related but different
     * quantity. Everything ARCore hands back in view coordinates, the UVs above
     * included, is wrong until this has been called with the truth.
     * */
    void SetDisplayGeometry(int32_t rotation, int32_t width, int32_t height);

    /**
     * The clip planes ARCore builds CameraFrame::projection with, in metres.
     *
     * They live here rather than being passed per call because the projection is
     * computed once per Update, inside the lock, along with everything else the
     * frame produced. Whoever owns the camera sets them once and forgets.
     * */
    void SetClipPlanes(float nearPlane, float farPlane);

    /**
     * One session tick: advances tracking and fetches the camera image.
     *
     * Call once per frame, BEFORE anything records a command buffer. It blocks
     * until a new camera image arrives or ARCore's built-in 66ms timeout
     * expires, which is why it belongs beside the world's Update and not inside
     * a render pass; see the frame loop.
     *
     * Releases the previous frame's image, which invalidates every pointer
     * handed out by the last call.
     * */
    void Update();

    /**
     * The most recent frame, borrowed under lock.
     *
     * ## Why this is not a plain getter
     *
     * CameraFrame carries pointers into an ArImage this object owns, and Pause,
     * which arrives on the UI thread, at any moment, because the user pressed
     * Home, releases that image. A frame being recorded on the render thread at
     * the same instant would be memcpy'ing from freed memory. The window is
     * real: onPause runs well before the surface is destroyed, so the render
     * thread is still going.
     *
     * Holding the subsystem's lock for as long as the guard lives closes it. The
     * cost is that Pause waits for the copy, which is a memcpy of about half a
     * megabyte, and the benefit is that it cannot happen underneath one.
     *
     * get() answers null when there is no frame, the normal state for the first
     * handful of frames after a Resume, while the camera stack comes up, which
     * ARCore reports as "not yet available" rather than as an error.
     * */
    class FrameGuard {
    public:
        FrameGuard(std::unique_lock<std::mutex> lock, const CameraFrame* frame)
                : lock_(std::move(lock)), frame_(frame) {}

        const CameraFrame* get() const { return frame_; }

    private:
        std::unique_lock<std::mutex> lock_;
        const CameraFrame* frame_ = nullptr;
    };

    FrameGuard AcquireFrame() const;

    /** True between a successful Resume and the next Pause. */
    bool running() const { return running_; }

    /**
     * Whether this device can produce depth at all, decided once at Create.
     *
     * False is a legitimate device, not a failure: the Depth API is a
     * per-device capability and ARCore runs perfectly well without it. What is
     * NOT legitimate is reconstructing from a session that answered false here,
     * so this is the flag whoever builds the reconstruction has to consult
     * before deciding it has anything to do.
     * */
    bool depthSupported() const { return depthSupported_; }

    /**
     * Turns the camera's torch on or off. False if it was refused, in which case
     * nothing changed.
     *
     * ## Why this goes through ARCore and not CameraManager
     *
     * `CameraManager.setTorchMode` is the obvious door and it is shut:
     * it throws CAMERA_IN_USE while another client holds the device, and ARCore
     * holds it for the whole life of the session. ARCore's own config carries a
     * flash mode for exactly this reason.
     *
     * ## What it costs
     *
     * A session reconfigure, which restarts the camera pipeline: a frame or two
     * of nothing, then auto-exposure settling. Fine for a button, not something
     * to drive from anything automatic.
     *
     * ## Why a torch is a reconstruction control and not a convenience
     *
     * ARCore's depth here is MOTION STEREO on one RGB camera: it matches image
     * patches between frames, so it produces nothing where the picture has no
     * texture to match. A dark room has no texture anywhere, which is not a
     * gentle degradation but a depth map that is mostly zero. The torch puts
     * texture back.
     *
     * It also changes what gets fused as COLOUR, and not in a flattering way: a
     * torch is a point source at the camera, so surfaces get brighter as the
     * phone approaches them and specular highlights travel across them. The TSDF
     * averages that into something that is nobody's idea of the room's albedo.
     * Which does not matter for geometry, and matters a great deal to anyone who
     * later tries to relocalise on appearance.
     *
     * Safe from the UI thread: it takes the same lock every other entry point
     * does.
     * */
    bool SetFlashEnabled(bool enabled);

    /** Whether the torch is on right now. */
    bool flashEnabled() const { return flashEnabled_; }

    /**
     * Whether this device has a torch at all, decided once at Create by writing
     * the mode into a config and reading it back; there is no query to ask. A
     * false here means SetFlashEnabled will refuse and the control for it should
     * not be offered.
     * */
    bool flashSupported() const { return flashSupported_; }

private:
    Subsystem() = default;

    /** Drops the held ArImages, if any. Caller holds the mutex. */
    void ReleaseImage();

    /** Poses, intrinsics, projection, tracking state, UV basis. Caller holds the mutex. */
    void ReadCamera();

    /** The CPU image. Best effort: leaves the planes null when unavailable. */
    void ReadCameraImage();

    /** The depth map. Best effort: leaves it null whenever there is none. */
    void ReadDepthImage();

    /**
     * Creates the anchor on the first good frame, and re-reads its pose after.
     * Caller holds the mutex.
     *
     * After ReadCamera, because the anchor is placed at the camera's position
     * and that has to be this frame's.
     * */
    void UpdateAnchor();

    /**
     * Reads ARCore's planes into `frame_.planes`, in anchor space. Caller holds
     * the mutex.
     *
     * AFTER UpdateAnchor, and that is an ordering requirement rather than a
     * preference: every plane is expressed relative to this frame's anchor pose,
     * so the anchor has to have been read and believed first.
     * */
    void UpdatePlanes();

    mutable std::mutex mutex_;

    // Opaque on purpose: declaring these as ArSession* would drag
    // arcore_c_api.h into every translation unit that includes this header, and
    // this header is included by the renderer.
    void* session_ = nullptr;
    void* arFrame_ = nullptr;
    void* image_ = nullptr;
    void* depthImage_ = nullptr;
    /** The confidence map for depthImage_. Released alongside it. */
    void* confidenceImage_ = nullptr;
    /** The smoothed stream for the same frame. Released alongside it too. */
    void* smoothedDepthImage_ = nullptr;
    /** Allocated once and reused: ArPose_create every frame would be litter. */
    void* pose_ = nullptr;
    /** Likewise, and reused for both the image and the depth reads. */
    void* intrinsics_ = nullptr;
    /**
     * The one local ArAnchor everything persistent is expressed against.
     *
     * Created once and kept for the session's whole life, INCLUDING across a
     * pause: Subsystem::Pause only pauses the session, and anchors die with the
     * session rather than with the pause. Re-creating one on every resume would
     * defeat the point, since a fresh anchor is placed in whatever frame ARCore
     * currently believes in.
     *
     * Detached and released in the destructor, alongside the session.
     * */
    void* anchor_ = nullptr;
    /**
     * The ArTrackableList the plane read fills. Allocated once and reused, the
     * same reasoning as pose_: creating and destroying one per frame is litter
     * on a path that runs sixty times a second.
     * */
    void* trackables_ = nullptr;
    /** So the anchor rotation probe fires on a change, not sixty times a second. */
    float lastAnchorIdentityDot_ = -1.0f;
    /**
     * What the plane probe last reported, so it can fire on a CHANGE rather than
     * sixty times a second.
     *
     * Area and not only the count, and that distinction cost a measurement: a
     * wall grows from a patch to a whole surface while the count sits still, so
     * a probe watching the count is silent through exactly the scan it was added
     * to observe.
     * */
    int32_t lastPlaneCount_ = -1;
    float lastVerticalArea_ = -1.0f;
    float lastHorizontalArea_ = -1.0f;

    float nearPlane_ = 0.1f;
    float farPlane_ = 1000.0f;

    CameraFrame frame_;
    bool hasFrame_ = false;
    bool running_ = false;

    /** Answered by ArSession_isDepthModeSupported at Create, and fixed after. */
    bool depthSupported_ = false;

    /** Probed at Create; see flashSupported(). Fixed after. */
    bool flashSupported_ = false;

    /** What the last accepted SetFlashEnabled asked for. Off at Create. */
    bool flashEnabled_ = false;

    /** So a device that cannot produce CPU images says so once, not every frame. */
    bool warnedAboutImage_ = false;

    /** The same, for depth: one line per reason, not sixty a second. */
    bool warnedAboutDepth_ = false;

    /** And for the confidence map, which fails independently of the depth. */
    bool warnedAboutConfidence_ = false;

    /** And for the smoothed stream, which fails independently of both. */
    bool warnedAboutSmoothed_ = false;

    /**
     * So the first depth map that arrives gets its dimensions and rescaled
     * intrinsics printed exactly once.
     *
     * This is not decoration. The rescale in ReadDepthImage assumes the depth
     * map covers the same field of view as the CPU image, and ARCore documents
     * the depth resolution as depending on "the device and its display aspect
     * ratio", wording that leaves room for a crop rather than a clean scale.
     * The two aspect ratios in that one log line are what settles it on a real
     * device, which is the only place it can be settled.
     * */
    bool logDepthOnce_ = true;

    /** Set by SetDisplayGeometry, so one set of UVs is logged after each change. */
    bool logUvOnce_ = false;
};

/**
 * The one subsystem, reachable by name from the JNI entry points, the same
 * shape as instance_holder, and for the same reason.
 *
 * Deliberately NOT device_holder's shape: that one constructs on first use,
 * which is right for something with no failure mode. Creating an ArSession can
 * fail for half a dozen reasons the user needs to be told about, so it is
 * created explicitly and Get() may answer null forever after.
 * */
namespace subsystem_holder {

/** Builds it. False with the reason in `error`; Get() then stays null. */
bool Create(JNIEnv* env, jobject context, std::string& error);

/** The subsystem, or null when it was never created or creation failed. */
Subsystem* Get();

/** Tears it down. After this the camera is off and Get() is null again. */
void Destroy();

} // namespace subsystem_holder

} // namespace putorana::ar

#endif //PUTORANA_AR_SUBSYSTEM_H
