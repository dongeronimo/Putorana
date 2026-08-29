package dev.dongeronimo.arreconstructor

/**
 * The camera torch, which belongs to ARCore rather than to Android.
 *
 * ## Why not CameraManager
 *
 * `CameraManager.setTorchMode` is the obvious call and it does not work here: it
 * throws `CAMERA_IN_USE` while another client holds the camera device, and
 * ARCore holds it for the whole life of the session. ARCore's session config
 * carries a flash mode for exactly this case, so the torch goes through
 * `ar::Subsystem` like everything else about the camera.
 *
 * ## What it is for
 *
 * Light, and not for the operator's comfort. ARCore's depth on this hardware is
 * motion stereo on one RGB camera: it matches image patches between frames and
 * produces nothing where there is nothing to match. A dark room does not
 * degrade the depth map gently, it empties it. In a windowless bathroom or a
 * building with the power not yet connected, which is most of a construction
 * site, the torch is the difference between a scan and no scan.
 *
 * ## Threads and lifetime
 *
 * Safe from the UI thread; the subsystem locks. Process scoped like the session,
 * so a torch left on stays on across a trip to background, which is what anyone
 * holding a phone expects of a torch.
 *
 * Every call answers false when there is no AR session at all, which is the
 * state on a device without ARCore and for the moment before the session comes
 * up.
 */
object NativeFlash {

    init {
        System.loadLibrary("arreconstructor")
    }

    /**
     * Whether this device has a torch. Probed once when the session was created,
     * by writing the mode into a config and reading it back, because ARCore
     * offers no query for it.
     *
     * False means the control should not be offered rather than offered and
     * refused.
     */
    val supported: Boolean
        get() = nativeSupported()

    /**
     * Whether the torch is on, and the setter that changes it.
     *
     * Setting costs a session reconfigure, so the camera pipeline restarts: a
     * frame or two of black, then auto-exposure settling. Fine for a button and
     * not something to drive from anything automatic.
     *
     * A refused write leaves this reading false, which is why the UI has to ask
     * again after setting rather than assume the press took.
     */
    var enabled: Boolean
        get() = nativeEnabled()
        set(value) { nativeSetEnabled(value) }

    private external fun nativeSupported(): Boolean

    private external fun nativeEnabled(): Boolean

    /** True if the change was accepted. */
    private external fun nativeSetEnabled(enabled: Boolean): Boolean
}
