#include <jni.h>
#include <android/native_window_jni.h>

#include <string>
#include <vector>

#include "native_self_test.h"
#include "putorana/Assets.h"
#include "putorana/ar/Subsystem.h"
#include "putorana/input/Tap.h"
#include "putorana/graphics/Device.h"
#include "putorana/graphics/Frame.h"
#include "putorana/graphics/Instance.h"
#include "putorana/recon/MapStore.h"
// For recon::capture, which lives beside the reconstruction it describes rather
// than with the map format that switches it off.
#include "putorana/recon/Reconstruction.h"
#include "putorana/worlds/WorldRegistry.h"
#include "putorana/worlds/openChiselWorld/Visibility.h"
#include "vulkan_check.h"

namespace {

#if defined(APP_ENABLE_VALIDATION)
constexpr bool kEnableValidation = true;
#else
constexpr bool kEnableValidation = false;
#endif

} // namespace

// Runs the moment System.loadLibrary("arreconstructor") returns. The VkInstance
// is created here because its lifetime is exactly the lifetime of this loaded
// library, unlike the device and the swapchain, which follow the Android surface
// and get created and destroyed many times over a single library load.
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* /*vm*/, void* /*reserved*/) {
    putorana::graphics::instance_holder::CreateInstance(kEnableValidation);
    // Deliberately not JNI_ERR when creation fails: that surfaces in Kotlin as a
    // bare UnsatisfiedLinkError and throws away the reason. The reason is
    // reported through vulkanInstanceReport() instead, so the UI can show it.
    return JNI_VERSION_1_6;
}

// Android does not unload native libraries in practice, so this is here for
// correctness rather than because it is expected to run.
extern "C" JNIEXPORT void JNICALL JNI_OnUnload(JavaVM* /*vm*/, void* /*reserved*/) {
    putorana::ar::subsystem_holder::Destroy();
    putorana::graphics::instance_holder::DestroyInstance();
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_dongeronimo_arreconstructor_MainActivity_stringFromJNI(
        JNIEnv* env,
        jobject /* this */) {
    std::string hello = "Hello from C++";
    return env->NewStringUTF(hello.c_str());
}

// Reports what JNI_OnLoad managed to build. Reuses NativeSelfTestResult purely as
// an (ok, report) pair for crossing the JNI boundary.
extern "C" JNIEXPORT jobject JNICALL
Java_dev_dongeronimo_arreconstructor_MainActivity_vulkanInstanceReport(
        JNIEnv* env,
        jobject /* this */) {
    const putorana::graphics::Instance* instance = putorana::graphics::instance_holder::Get();

    SelfTestResult result;
    result.ok = instance != nullptr;
    result.report = result.ok ? instance->Describe()
                             : putorana::graphics::instance_holder::Error();
    return MakeNativeSelfTestResult(env, result);
}

// --- NativeRenderer -------------------------------------------------------
// The native entry points of the renderer, forwarded by RenderThread.kt. Unlike
// everything above, these do NOT run on the UI thread: RenderThread hops them
// onto the render thread first, and they all run on that same one thread.

// Hands over the AssetManager. Separate from JNI_OnLoad because there is no
// Context there to get one from, and it has to arrive before anything tries to
// load — see Assets.h on why the reference is kept global.
extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_setAssetManager(
        JNIEnv* env,
        jobject /* this */,
        jobject assetManager) {
    putorana::assets::Attach(env, assetManager);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_surfaceCreated(
        JNIEnv* env,
        jobject /* this */,
        jobject surface) {
    // ANativeWindow_fromSurface takes its own reference on the window, so it
    // stays alive even if Kotlin drops the Surface object right after this
    // returns. Device takes ownership of that reference and is what releases it,
    // in OnSurfaceDestroyed.
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    putorana::graphics::device_holder::Get().OnSurfaceCreated(window);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_surfaceChanged(
        JNIEnv* /* env */,
        jobject /* this */,
        jint /* format */,
        jint width,
        jint height) {
    putorana::graphics::device_holder::Get().OnSurfaceChanged(width, height);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_surfaceDestroyed(
        JNIEnv* /* env */,
        jobject /* this */) {
    putorana::graphics::device_holder::Get().OnSurfaceDestroyed();
    putorana::graphics::ResetFrameStats();
    // Anything queued belonged to the world that is going away. Answering it on
    // the way back would cast a ray from wherever the phone is by then into a
    // scene that was rebuilt in between.
    putorana::input::Clear();
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_drawFrame(
        JNIEnv* /* env */,
        jobject /* this */,
        jlong frameTimeNanos) {
    putorana::graphics::DrawFrame(frameTimeNanos);
}

// A tap, already normalised against the view that produced it. Only records it,
// for the same reason setWorld does: this runs on the render thread but BETWEEN
// frames, where the world matrices are the previous frame's and there may be no
// world at all. The next frame's late update is what answers it. See input/Tap.h.
extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_tap(
        JNIEnv* /* env */,
        jobject /* this */,
        jfloat x,
        jfloat y) {
    putorana::input::Push(putorana::input::Tap{glm::vec2(x, y)});
}

// Switches the scene. Only records the request: the world is torn down and the
// new one built by the next frame, which is the only moment there is a swapchain
// to build its pipelines against. See WorldRegistry.h.
extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeRenderer_setWorld(
        JNIEnv* /* env */,
        jobject /* this */,
        jint worldId) {
    putorana::worlds::Request(worldId);
}

// --- NativeMap --------------------------------------------------------------
// Saving and loading the TSDF. save and load are on the RENDER THREAD, hopped
// there by RenderThread.kt like everything under NativeRenderer: they read and
// write recon::Reconstruction, which takes no locks because of that rule.
// openName and forget are the exceptions, and putorana::recon::map_store holds
// the one mutex in recon:: so that they can be.
//
// The path arrives from Kotlin fully formed. Which directory maps live in and
// what they may be called is MapStore.kt's; the format is C++'s. See
// recon/MapStore.h.

namespace {

/**
 * A jstring as a std::string, or empty when it is null.
 *
 * GetStringUTFChars gives MODIFIED UTF-8, which differs from real UTF-8 for
 * codepoints above the BMP and for embedded nulls. Neither reaches here: the
 * names are validated on the Kotlin side and the paths are ASCII-ish app
 * storage, and what the byte string is used for is fopen, which wants bytes.
 * */
std::string ToStdString(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return {};
    }
    const char* bytes = env->GetStringUTFChars(value, nullptr);
    if (bytes == nullptr) {
        return {};
    }
    std::string result(bytes);
    env->ReleaseStringUTFChars(value, bytes);
    return result;
}

/** null for success, the message otherwise. See NativeMap.kt. */
jstring ToError(JNIEnv* env, bool ok, const std::string& error) {
    return ok ? nullptr : env->NewStringUTF(error.c_str());
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_save(
        JNIEnv* env,
        jobject /* this */,
        jstring path,
        jstring name) {
    std::string error;
    const bool ok = putorana::recon::map_store::Save(ToStdString(env, path),
                                                    ToStdString(env, name), error);
    return ToError(env, ok, error);
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_load(
        JNIEnv* env,
        jobject /* this */,
        jstring path,
        jstring name) {
    std::string error;
    const bool ok = putorana::recon::map_store::Load(ToStdString(env, path),
                                                     ToStdString(env, name), error);
    if (ok) {
        // The voxels are in; the scene is not. Every chunk node on screen belongs
        // to the map that was just replaced, and only a world rebuild drops them:
        // OpenChiselWorld's chunk nodes die with the world, and its CreateWorld
        // asks the reconstruction to re-report everything it holds.
        //
        // Here rather than in map_store because the map store must not know what
        // a world is, and here rather than in Kotlin because a load and the
        // rebuild that completes it should not be two things a caller can get
        // half right.
        putorana::worlds::Rebuild();
    }
    return ToError(env, ok, error);
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_openName(
        JNIEnv* env,
        jobject /* this */) {
    return env->NewStringUTF(putorana::recon::map_store::OpenName().c_str());
}

// Whether depth is still being fused. UI thread, like openName above and for the
// same reason: recon::capture is an atomic precisely so the overlay's toggle can
// read and write it without a hop.
//
// Grouped with the map calls rather than given an object of its own because a
// LOAD is what turns it off, and because it shares openName's lifetime and
// threading exactly: process scoped, readable off the render thread, gone when
// the process is.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_captureEnabled(
        JNIEnv* /* env */,
        jobject /* this */) {
    return putorana::recon::capture::Enabled() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_setCaptureEnabled(
        JNIEnv* /* env */,
        jobject /* this */,
        jboolean enabled) {
    putorana::recon::capture::SetEnabled(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeMap_forget(
        JNIEnv* env,
        jobject /* this */,
        jstring name) {
    putorana::recon::map_store::Forget(ToStdString(env, name));
}

// --- NativeFlash -------------------------------------------------------------

// The camera torch. UI thread: ar::Subsystem takes its own lock on every entry
// point, which is what makes this safe while the render thread is mid-frame.
//
// Not on NativeRenderer, and the distinction is the same one AcquireFrame draws:
// the SESSION is process scoped and outlives every Device, so a torch left on
// stays on across a trip to background, which is what anyone holding the phone
// would expect of a torch.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_dongeronimo_arreconstructor_NativeFlash_nativeSupported(
        JNIEnv* /* env */,
        jobject /* this */) {
    const putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get();
    return subsystem != nullptr && subsystem->flashSupported() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_dev_dongeronimo_arreconstructor_NativeFlash_nativeEnabled(
        JNIEnv* /* env */,
        jobject /* this */) {
    const putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get();
    return subsystem != nullptr && subsystem->flashEnabled() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_dev_dongeronimo_arreconstructor_NativeFlash_nativeSetEnabled(
        JNIEnv* /* env */,
        jobject /* this */,
        jboolean enabled) {
    putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get();
    if (subsystem == nullptr) {
        return JNI_FALSE;
    }
    return subsystem->SetFlashEnabled(enabled == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

// --- NativeVisibility --------------------------------------------------------

// What the reconstruction world draws. UI thread, like the capture toggle above
// and for the same reason: the state behind these is an atomic per layer,
// written here and read once per frame on the render thread.
//
// The layer arrives as an int and is range checked on the far side. See
// putorana::worlds::openChisel::visibility::Layer, whose numbering
// NativeVisibility.kt repeats.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_dongeronimo_arreconstructor_NativeVisibility_nativeVisible(
        JNIEnv* /* env */,
        jobject /* this */,
        jint layer) {
    namespace visibility = putorana::worlds::openChisel::visibility;
    return visibility::Visible(static_cast<visibility::Layer>(layer)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeVisibility_nativeSetVisible(
        JNIEnv* /* env */,
        jobject /* this */,
        jint layer,
        jboolean visible) {
    namespace visibility = putorana::worlds::openChisel::visibility;
    visibility::SetVisible(static_cast<visibility::Layer>(layer), visible == JNI_TRUE);
}

// --- NativeProfiler ---------------------------------------------------------

// Reads the GPU timings. UI thread, unlike everything under NativeRenderer:
// GpuProfiler::Snapshot takes a lock so that this can be, because the whole
// point is to read while the render thread keeps rendering.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_dev_dongeronimo_arreconstructor_NativeProfiler_passTimings(
        JNIEnv* env,
        jobject /* this */) {
    jclass timingClass = env->FindClass("dev/dongeronimo/arreconstructor/PassTiming");
    jmethodID constructor = env->GetMethodID(timingClass, "<init>", "(Ljava/lang/String;F)V");

    putorana::graphics::Device& device = putorana::graphics::device_holder::Get();
    // SnapshotTimings, not HasSurface() + profiler(). That pairing was a
    // use-after-free: the profiler is NOT destroyed with the device, it is
    // destroyed before it, so HasSurface() stays true across a window in which
    // the profiler is already gone. Checking and using under one lock is the
    // whole reason that method exists — see Device.h.
    std::vector<putorana::graphics::PassTiming> timings = device.SnapshotTimings();

    jobjectArray result = env->NewObjectArray(static_cast<jsize>(timings.size()), timingClass,
                                              nullptr);
    for (size_t i = 0; i < timings.size(); ++i) {
        jstring name = env->NewStringUTF(timings[i].name.c_str());
        jobject timing = env->NewObject(timingClass, constructor, name,
                                        static_cast<jfloat>(timings[i].milliseconds));
        env->SetObjectArrayElement(result, static_cast<jsize>(i), timing);
        // The local reference table is small and this runs several times a
        // second. Two objects per entry left behind would overflow it long
        // before the frame loop noticed.
        env->DeleteLocalRef(timing);
        env->DeleteLocalRef(name);
    }
    return result;
}

// --- NativeAr ---------------------------------------------------------------
// The AR subsystem's entry points. Unlike NativeRenderer these run on the UI
// thread, driven by the activity's lifecycle, while Update runs on the render
// thread — putorana::ar::Subsystem takes a lock precisely because of that split.

// Creates the ArSession. Separate from JNI_OnLoad, which is where the VkInstance
// is built, because this one needs a Context and a granted camera permission,
// and neither exists when the library loads.
extern "C" JNIEXPORT jobject JNICALL
Java_dev_dongeronimo_arreconstructor_NativeAr_nativeCreate(
        JNIEnv* env,
        jobject /* this */,
        jobject context) {
    SelfTestResult result;
    std::string error;
    result.ok = putorana::ar::subsystem_holder::Create(env, context, error);
    result.report = result.ok ? "AR session created" : error;
    return MakeNativeSelfTestResult(env, result);
}

// Starts the camera. Fails, rather than prompting, when the permission is not
// granted — asking is the activity's job and has to have happened already.
extern "C" JNIEXPORT jobject JNICALL
Java_dev_dongeronimo_arreconstructor_NativeAr_resume(
        JNIEnv* env,
        jobject /* this */) {
    SelfTestResult result;
    putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get();
    if (subsystem == nullptr) {
        result.report = "no AR session";
        return MakeNativeSelfTestResult(env, result);
    }
    std::string error;
    result.ok = subsystem->Resume(error);
    result.report = result.ok ? "AR session resumed" : error;
    return MakeNativeSelfTestResult(env, result);
}

extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeAr_pause(
        JNIEnv* /* env */,
        jobject /* this */) {
    if (putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get()) {
        subsystem->Pause();
    }
}

// The display rotation, not the swapchain's preTransform. Everything ARCore
// reports in view coordinates is wrong until this has been told the truth, which
// includes the UVs the camera background is drawn with.
extern "C" JNIEXPORT void JNICALL
Java_dev_dongeronimo_arreconstructor_NativeAr_nativeSetDisplayGeometry(
        JNIEnv* /* env */,
        jobject /* this */,
        jint rotation,
        jint width,
        jint height) {
    if (putorana::ar::Subsystem* subsystem = putorana::ar::subsystem_holder::Get()) {
        subsystem->SetDisplayGeometry(rotation, width, height);
    }
}

// Not called by the UI. It is the "is anything working at all?" button: it runs
// on the application's instance, so it never creates a second one.
extern "C" JNIEXPORT jobject JNICALL
Java_dev_dongeronimo_arreconstructor_MainActivity_runVulkanSelfTest(
        JNIEnv* env,
        jobject /* this */) {
    const putorana::graphics::Instance* instance = putorana::graphics::instance_holder::Get();
    const VkInstance handle = instance != nullptr ? instance->handle() : VK_NULL_HANDLE;
    return MakeNativeSelfTestResult(env, RunVulkanVmaSelfTest(handle));
}
