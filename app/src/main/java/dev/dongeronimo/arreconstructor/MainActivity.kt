package dev.dongeronimo.arreconstructor

import android.Manifest
import android.content.pm.PackageManager
import androidx.appcompat.app.AppCompatActivity
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.ViewGroup
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.core.view.updateLayoutParams
import androidx.core.view.updatePadding
import dev.dongeronimo.arreconstructor.databinding.ActivityMainBinding

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding

    private lateinit var worldMenu: WorldMenu

    /** The current world's own overlay. Swapped when the world changes. */
    private lateinit var worldUi: WorldUiHost

    /**
     * Back closes the menu rather than leaving the app, but only while the menu
     * is open, hence the arming from WorldMenu's open callback. Disabled by
     * default, so a back press before the menu is ever used behaves normally.
     */
    private val closeMenuOnBack = object : OnBackPressedCallback(false) {
        override fun handleOnBackPressed() {
            worldMenu.close()
        }
    }

    /** True once NativeAr.create has succeeded. Nothing else may be called before it. */
    private var arCreated = false

    /** UI thread, for the overlay poll. */
    private val timingsHandler = Handler(Looper.getMainLooper())

    /**
     * Whether the activity is between onResume and onPause.
     *
     * Needed because the permission dialog breaks the usual ordering: the grant
     * can land after onResume has already run, so the code that starts the
     * camera cannot assume it is the one being resumed.
     */
    private var activityResumed = false

    private val requestCamera =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            if (granted) {
                startAr()
            } else {
                // AR Required, so there is no degraded mode to fall back to. The
                // renderer keeps drawing the cube on its clear colour, which is
                // a good deal more informative than a black screen.
                binding.sampleText.text = "camera permission denied, no AR"
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        goFullscreen()

        setUpWorldMenu(savedInstanceState)
        setUpWorldUi()
        applyOverlayInsets()

        // The instance was already created by JNI_OnLoad, when the companion
        // object below loaded the library. This only reads back the outcome.
        // The same report goes to logcat under the tag "ARReconstructor".
        binding.sampleText.text = vulkanInstanceReport().report

        // ARCore never prompts for the camera itself; it just fails. So the
        // permission has to be settled before the session is created.
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            startAr()
        } else {
            requestCamera.launch(Manifest.permission.CAMERA)
        }
    }

    /**
     * Wires the hamburger to the world list.
     *
     * The activity does not switch the world itself: it hands the choice to the
     * surface view, which owns the render thread the renderer has to be spoken
     * to on. What comes back is nothing: the switch is fire and forget, and
     * whether it worked is a question for logcat, not for the UI.
     *
     * On a FIRST launch the menu opens with the first entry ticked and the
     * renderer starts on the matching world, so nothing has to be sent to make
     * the initial state true. On a relaunch [restoreSelectedWorld] has work to
     * do.
     */
    private fun setUpWorldMenu(savedInstanceState: Bundle?) {
        worldMenu = WorldMenu(
            button = binding.menuButton,
            scrim = binding.menuScrim,
            panel = binding.worldMenu,
            onOpenChanged = { open -> closeMenuOnBack.isEnabled = open },
        ) { world ->
            Log.i(TAG, "world selected: $world")
            binding.vulkanSurface.setWorld(world)
            // Immediately, and not when the renderer confirms the switch: there
            // is no confirmation to wait for. setWorld records a request that the
            // next frame acts on, and the rule the overlay follows is simply that
            // it matches the ticked entry.
            worldUi.show(world)
        }
        onBackPressedDispatcher.addCallback(this, closeMenuOnBack)
        restoreSelectedWorld(savedInstanceState)
    }

    /**
     * Puts the tick back where the destroyed activity left it, and tells the
     * renderer. That second half is what makes the restore true rather than
     * decorative, and it is needed because the two ways this activity comes back
     * leave the native side in DIFFERENT states:
     *
     *  - recreated with the process alive (a rotation on a large screen, where
     *    API 36 ignores the portrait lock): ```WorldRegistry```'s ```g_requested```
     *    is a process-scoped global, so it survived, and re-sending it is a log
     *    line and nothing else. The world is rebuilt regardless, because the
     *    surface cycled and the Device went with it.
     *  - restored after the process was killed: the Bundle survived and the
     *    global did not. Native is back on HelloWorld and only this call moves
     *    it.
     *
     * Without the send, the second case ticks OpenChisel, puts OpenChisel's
     * overlay up, and renders the spinning cube.
     *
     * The send lands before there is a surface, so it goes through
     * [VulkanSurfaceView]'s pendingWorld and is replayed when there is one.
     *
     * Looked up by name rather than [WorldId.valueOf] because a Bundle can
     * outlive the build that wrote it, which is not hypothetical: a Bundle
     * written before Behaviours was retired still names it. An entry that has
     * since been renamed or removed should start on the default, not throw.
     */
    private fun restoreSelectedWorld(savedInstanceState: Bundle?) {
        val saved = savedInstanceState?.getString(KEY_SELECTED_WORLD) ?: return
        val world = WorldId.entries.firstOrNull { it.name == saved }
        if (world == null) {
            Log.w(TAG, "saved world \"$saved\" is no WorldId; starting on ${worldMenu.selected}")
            return
        }
        Log.i(TAG, "world restored: $world")
        worldMenu.selected = world
        binding.vulkanSurface.setWorld(world)
    }

    /**
     * The world is the only thing here worth remembering. Everything else the
     * activity holds is either rebuilt from the native side (the report, the
     * timings) or has no state at all.
     */
    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putString(KEY_SELECTED_WORLD, worldMenu.selected.name)
    }

    /**
     * Puts the starting world's overlay up and gives every overlay the one way
     * it has of talking back.
     *
     * After [setUpWorldMenu], because the menu is what decides which world is
     * current, and it decides by ticking the first entry.
     *
     * The activity implements [WorldActions] anonymously rather than the
     * overlays reaching for the surface view themselves: everything the renderer
     * exposes has to be called on the render thread, and the hop is
     * [VulkanSurfaceView]'s.
     */
    private fun setUpWorldUi() {
        val maps = MapStore(this)
        worldUi = WorldUiHost(binding.worldUi, object : WorldActions {
            override fun rebuildWorld() {
                // The world already showing. Asking the renderer for it again is
                // what rebuilds it, which is the documented behaviour of
                // setWorld and not a trick.
                binding.vulkanSurface.setWorld(worldMenu.selected)
            }

            override val maps = maps

            override fun saveMap(name: String, onDone: (String?) -> Unit) {
                binding.vulkanSurface.saveMap(maps.pathFor(name), name, onDone)
            }

            override fun loadMap(name: String, onDone: (String?) -> Unit) {
                binding.vulkanSurface.loadMap(maps.pathFor(name), name, onDone)
            }

            // Straight through to native, on the UI thread, which is safe for
            // this one call and for no other: map_store holds a mutex over the
            // open name precisely so the overlay can ask while the render thread
            // is rendering.
            override fun openMapName() = NativeMap.openName().ifEmpty { null }

            override var scanning: Boolean
                get() = NativeMap.captureEnabled()
                set(value) = NativeMap.setCaptureEnabled(value)

            // The render toggles, on the UI thread for the same reason: an
            // atomic per layer on the far side.
            override var showReconstruction: Boolean
                get() = NativeVisibility.reconstruction
                set(value) { NativeVisibility.reconstruction = value }

            override var showPlanes: Boolean
                get() = NativeVisibility.planes
                set(value) { NativeVisibility.planes = value }

            override var showCameraFeed: Boolean
                get() = NativeVisibility.cameraFeed
                set(value) { NativeVisibility.cameraFeed = value }

            // The torch, which belongs to the AR session rather than to the
            // renderer, so it goes nowhere near the render thread hop.
            override val flashSupported: Boolean
                get() = NativeFlash.supported

            override val flashEnabled: Boolean
                get() = NativeFlash.enabled

            override fun setFlash(enabled: Boolean): Boolean {
                NativeFlash.enabled = enabled
                // Asked rather than assumed: a reconfigure of a running session
                // can be refused, and the answer is what the button shows.
                return NativeFlash.enabled
            }
        })
        worldUi.show(worldMenu.selected)
    }

    /**
     * Keeps the overlays clear of a notch or punch-hole.
     *
     * Only the overlays. The surface underneath is meant to be full bleed,
     * cutout included, so it deliberately gets no inset handling at all. Nor do
     * the system bars need any: they are hidden, and come back only as a
     * transient overlay that draws over everything anyway.
     *
     * The button takes it as margins rather than padding: padding on an
     * ImageButton moves the icon inside its background, which would leave the
     * translucent rectangle sitting under the notch with the hamburger pushed
     * off centre. Everything below it is constrained to the button, so shifting
     * the button carries the report and the panel along with it.
     */
    private fun applyOverlayInsets() {
        val margin = resources.getDimensionPixelSize(R.dimen.overlay_margin)

        ViewCompat.setOnApplyWindowInsetsListener(binding.menuButton) { view, insets ->
            val safe = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            // Absolute, not additive: this runs again on every rotation, and
            // adding to the current value would accumulate.
            view.updateLayoutParams<ViewGroup.MarginLayoutParams> {
                marginStart = margin + safe.left
                topMargin = margin + safe.top
            }
            insets
        }

        // Top comes from the button above it; only the sides are left.
        ViewCompat.setOnApplyWindowInsetsListener(binding.sampleText) { view, insets ->
            val safe = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            view.updatePadding(left = safe.left, right = safe.right)
            insets
        }

        // All four sides, and here rather than in each world's layout: the slot
        // is a safe area, so a world puts its controls at the bottom of it
        // without having to know that the bottom of the screen is where the
        // gesture bar is. The alternative is every new world layout being one
        // forgotten listener away from a button under the navigation gesture.
        //
        // The margin is included so a world's own layout needs no margin of its
        // own; the panel backgrounds go right to the edge of the slot.
        ViewCompat.setOnApplyWindowInsetsListener(binding.worldUi) { view, insets ->
            val safe = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            view.updatePadding(
                left = margin + safe.left,
                top = margin + safe.top,
                right = margin + safe.right,
                bottom = margin + safe.bottom,
            )
            insets
        }
    }

    override fun onResume() {
        super.onResume()
        activityResumed = true
        if (arCreated) {
            NativeAr.resume()
        }
        timingsHandler.post(refreshTimings)
    }

    override fun onPause() {
        activityResumed = false
        // Stop polling before anything else: the device, and with it the query
        // pools the numbers come from, is torn down on the way out.
        timingsHandler.removeCallbacks(refreshTimings)
        if (arCreated) {
            // Before super, so the camera is released on the way out rather than
            // after the framework has already begun tearing the window down.
            NativeAr.pause()
        }
        super.onPause()
    }

    /**
     * Polls the GPU timings onto the overlay.
     *
     * Polled rather than pushed from native, and deliberately: a callback per
     * frame would cross the JNI boundary thirty times a second to update a label
     * nobody can read that fast, and would have to hop to the UI thread each
     * time. Four times a second is faster than the smoothing settles anyway.
     */
    private val refreshTimings = object : Runnable {
        override fun run() {
            val timings = NativeProfiler.passTimings()
            binding.gpuTimings.text = if (timings.isEmpty()) {
                "gpu: no timings"
            } else {
                // Right-aligned to a fixed width so the numbers do not dance
                // horizontally as they change, the whole reason for a monospace
                // font here.
                timings.joinToString("\n") { "%-14s %6.2f ms".format(it.name, it.milliseconds) }
            }
            timingsHandler.postDelayed(this, TIMINGS_INTERVAL_MS)
        }
    }

    /**
     * Creates the session and, if the activity is already running, starts the
     * camera.
     *
     * The second half is what makes this callable from the permission result: by
     * then onResume has long since been and gone, so nothing else would ever
     * start the camera.
     */
    private fun startAr() {
        if (arCreated) {
            return
        }
        val created = NativeAr.create(this)
        binding.sampleText.text = created.report
        if (!created.ok) {
            return
        }
        arCreated = true
        if (activityResumed) {
            NativeAr.resume()
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        // The bars come back on their own after an app switch, a notification
        // shade pull or a permission dialog, so re-assert on every focus gain
        // instead of assuming onCreate settled it.
        if (hasFocus) {
            goFullscreen()
        }
    }

    /**
     * Hands the whole display to the renderer.
     *
     * Two separate things happen here, and only doing one of them is the usual
     * mistake. setDecorFitsSystemWindows(false) stops the decor view from
     * shrinking the content to fit the bars. Without it the SurfaceView is
     * built for a shorter rectangle than the screen, and the swapchain follows.
     * Hiding the bars is what actually gets them off the pixels.
     */
    private fun goFullscreen() {
        WindowCompat.setDecorFitsSystemWindows(window, false)

        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            // Sticky immersive. An edge swipe brings the bars back as a
            // transient overlay that hides itself again, without resizing the
            // window, which matters here, because a resize means a
            // surfaceChanged and a swapchain rebuild every single time.
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    /**
     * A native method that is implemented by the 'arreconstructor' native library,
     * which is packaged with this application.
     */
    external fun stringFromJNI(): String

    /**
     * Reports the VkInstance built by JNI_OnLoad: API versions, whether the
     * validation layer was found, and which extensions are enabled. `ok` is false
     * when the instance could not be created, and `report` says why.
     */
    external fun vulkanInstanceReport(): NativeSelfTestResult

    /**
     * Runs the native Vulkan 1.3 + VMA self-test. Implemented in vulkan_check.cpp.
     */
    external fun runVulkanSelfTest(): NativeSelfTestResult

    companion object {
        private const val TAG = "ARReconstructor"

        /** Four times a second: faster than the smoothing settles, slower than an eye reads. */
        private const val TIMINGS_INTERVAL_MS = 250L

        /** Holds [WorldId.name] across an activity death. See restoreSelectedWorld. */
        private const val KEY_SELECTED_WORLD = "selected_world"

        // Used to load the 'arreconstructor' library on application startup.
        init {
            System.loadLibrary("arreconstructor")
        }
    }
}
