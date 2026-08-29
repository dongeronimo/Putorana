package dev.dongeronimo.arreconstructor

import android.content.Context
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.ViewConfiguration
import kotlin.math.abs

/**
 * The window Vulkan draws into.
 *
 * SurfaceView is the right choice here: it gets its own compositor layer, backed
 * by a BufferQueue that SurfaceFlinger consumes directly, and that layer's
 * ANativeWindow is exactly what vkCreateAndroidSurfaceKHR wants. A TextureView
 * would work too but its buffers have to make a detour through the view
 * hierarchy's own rendering, which costs a copy per frame and adds latency.
 *
 * The view holds nothing but the render thread, and only for as long as there is
 * a surface to feed it. Everything that matters (surface, device, swapchain)
 * has a lifetime tied to the surface, not to the view or the Activity, so
 * putting any of it here would be tying it to the wrong thing.
 */
class VulkanSurfaceView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0,
) : SurfaceView(context, attrs, defStyleAttr), SurfaceHolder.Callback {

    private var renderThread: RenderThread? = null

    /**
     * A world picked while there was no render thread to tell, replayed when one
     * appears. Null the rest of the time.
     *
     * This is the path a RELAUNCH takes, and the reason it is no longer the
     * defensive branch it started as: MainActivity restores the ticked world in
     * onCreate, long before this view is attached and a surface exists, so the
     * request has nowhere to go when it is made.
     *
     * Nothing is stashed once the thread exists. Coming back from BACKGROUND
     * needs no replay either: the renderer's requested world is a process-scoped
     * global that outlives the Device. It does not outlive the PROCESS, which is
     * the case the restore exists for.
     */
    private var pendingWorld: WorldId? = null

    init {
        // Before the callback is registered, so it cannot lose a race with a
        // surface that already exists: the world is loaded from assets the
        // moment there is a device to load it onto.
        //
        // The application context's AssetManager and not this view's, because
        // native holds a global reference to it for the life of the process and
        // an Activity-scoped one would be pinned across configuration changes.
        NativeRenderer.setAssetManager(context.applicationContext.assets)
        holder.addCallback(this)
    }

    /**
     * The surface exists. Note that its size is not trustworthy yet: Android
     * always follows this with [surfaceChanged], which is where the real
     * dimensions show up and where the frame loop starts.
     */
    override fun surfaceCreated(holder: SurfaceHolder) {
        val thread = RenderThread().apply { surfaceCreated(holder.surface) }
        renderThread = thread
        pendingWorld?.let {
            pendingWorld = null
            thread.setWorld(it.nativeId)
        }
    }

    /**
     * Shows a different world. The switch itself happens on the render thread,
     * inside the next frame; see [NativeRenderer.setWorld].
     *
     * Here rather than on the Activity because the render thread is this view's,
     * and it is this view's precisely because it lives and dies with the surface.
     */
    fun setWorld(world: WorldId) {
        val thread = renderThread
        if (thread == null) {
            pendingWorld = world
            return
        }
        thread.setWorld(world.nativeId)
    }

    /**
     * Writes the scan, answering on the UI thread. See [RenderThread.saveMap].
     *
     * NOT stashed like [setWorld] does when there is no render thread. A world
     * request is a preference that can wait for a surface; a save is an action
     * with a button behind it, and replaying it minutes later when the app comes
     * back to the foreground would write whatever has been scanned by then under
     * a name the user chose for something else. There is no surface only while
     * the app is in the background, which is not a moment anyone can press save
     * in, so this reports rather than queues.
     */
    fun saveMap(path: String, name: String, onDone: (String?) -> Unit) {
        val thread = renderThread
        if (thread == null) {
            onDone("the renderer is not running")
            return
        }
        thread.saveMap(path, name, onDone)
    }

    /** Loads the scan, answering on the UI thread. See [RenderThread.loadMap]. */
    fun loadMap(path: String, name: String, onDone: (String?) -> Unit) {
        val thread = renderThread
        if (thread == null) {
            onDone("the renderer is not running")
            return
        }
        thread.loadMap(path, name, onDone)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        // ARCore first, and from THIS thread rather than the render thread. It
        // needs the display rotation, which is a property of the view hierarchy,
        // and it is the one piece of per-surface information the session, whose
        // life is the activity's, not the surface's, still has to be told.
        //
        // Every rotation comes through here, which is what keeps the camera
        // background upright without anything having to be rebuilt: only the UVs
        // ARCore hands back change.
        // View.getDisplay() is a platform type, so Kotlin will hand it over
        // without complaint and it is null for a detached view. A surface that
        // is changing size is attached by definition, but the fallback costs
        // nothing and beats an NPE on a path this hard to reproduce.
        NativeAr.setDisplayGeometry(display?.rotation ?: Surface.ROTATION_0, width, height)

        renderThread?.surfaceChanged(format, width, height)
    }

    /**
     * A tap becomes a raycast; see [NativeRenderer.tap].
     *
     * ACTION_UP and not ACTION_DOWN, and only when the finger stayed within the
     * platform's touch slop of where it landed. Otherwise every drag would end
     * in a spawn, and dragging is what the gesture will be needed for the moment
     * anything can be moved after it is placed.
     *
     * Normalising here rather than natively is the point of doing it in this
     * class at all: [getWidth] and [getHeight] are this view's, which is the
     * same space [MotionEvent.getX] reports in, and no other copy of those
     * numbers can be picked by mistake.
     */
    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                downX = event.x
                downY = event.y
                return true
            }
            MotionEvent.ACTION_UP -> {
                val slop = ViewConfiguration.get(context).scaledTouchSlop
                val moved = abs(event.x - downX) > slop || abs(event.y - downY) > slop
                // A view mid-layout can report zero, and dividing by it would
                // send native a NaN that survives all the way to a node position.
                if (!moved && width > 0 && height > 0) {
                    renderThread?.tap(event.x / width, event.y / height)
                }
                return true
            }
        }
        return super.onTouchEvent(event)
    }

    /** Where the current gesture started, in this view's pixels. */
    private var downX = 0f
    private var downY = 0f

    /**
     * Blocking, by way of [RenderThread.shutdown]. Returning from here tells
     * Android that nothing is using the surface any more, so the render thread
     * has to be genuinely finished with it, not merely told to stop.
     */
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        renderThread?.shutdown()
        renderThread = null
    }
}
