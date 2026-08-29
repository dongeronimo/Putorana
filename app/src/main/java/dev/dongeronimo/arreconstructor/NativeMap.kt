package dev.dongeronimo.arreconstructor

/**
 * The Kotlin side of the map file: the entry points into
 * putorana::recon::map_store.
 *
 * ## Which half of the problem this is
 *
 * The FORMAT, and nothing else. Where maps live, what they may be called, what
 * is on disk right now and what gets deleted are all [MapStore]'s, on this side,
 * because the file system and the UI are on this side already. Native is handed
 * a finished path and reads or writes it.
 *
 * The one thing that does not fit that split is [openName], and it does not fit
 * for a reason worth reading before moving it: which map is open has to have the
 * same lifetime as the VOXELS, and those live at process scope in C++. They
 * survive the activity being recreated and do not survive the process being
 * killed. Saved instance state has exactly the opposite lifetime, so a copy of
 * this in a Bundle would come back after a process death naming a map whose
 * contents are gone.
 *
 * ## Threads
 *
 * [save] and [load] are RENDER THREAD ONLY, like everything on [NativeRenderer]:
 * they touch the reconstruction, which is unlocked because of that rule.
 * [RenderThread] is what hops them there and hands the answer back. [openName]
 * and [forget] may be called from anywhere; the native side takes a lock for
 * exactly those two.
 */
object NativeMap {

    init {
        // Same reasoning as NativeRenderer's: loadLibrary is process wide and
        // idempotent, so whichever object is touched first does the loading.
        System.loadLibrary("arreconstructor")
    }

    /**
     * Writes the reconstruction currently in memory to [path] and records [name]
     * as open.
     *
     * Returns null on success, or the reason it failed. A string rather than an
     * exception because every one of these is a message for the user ("nothing
     * has been scanned yet", "the storage may be full") rather than a bug: JNI
     * would have to construct and throw, and the caller would catch it
     * immediately to put it in a toast.
     *
     * Overwrites [path] atomically, so an interrupted save cannot destroy the map
     * it was replacing.
     */
    external fun save(path: String, name: String): String?

    /**
     * Replaces the reconstruction in memory with the map at [path] and records
     * [name] as open. Null on success, the reason otherwise.
     *
     * Refuses a map built at a different voxel resolution or chunk size, and says
     * both numbers when it does. That is the loud failure: those two are baked
     * into what the stored coordinates MEAN, so there is no reinterpretation
     * available, only a wrong answer that looks like a room.
     *
     * Rebuilds the world on success, which is what drops the previous map's
     * chunk meshes and re-derives the scene. The room appears over the following
     * second rather than instantly: marching cubes runs at the same per-frame
     * budget the live scan uses.
     */
    external fun load(path: String, name: String): String?

    /** The open map's name, or "" when the scan in memory was never saved. */
    external fun openName(): String

    /**
     * Whether depth frames are still being fused into the map.
     *
     * A [load] turns this OFF, which is what makes an opened scan read-only.
     * Until geometric relocalisation exists, a loaded map sits at an arbitrary
     * yaw and offset from the room the camera is looking at, so integrating on
     * top of it lays a second copy of the room down at an angle and lets carving
     * eat the first. Saving after that writes the merge back over the file.
     *
     * Turning it back on is the user's decision and it takes effect on the next
     * frame. Meshing never stops either way: a loaded map has to be able to
     * appear.
     *
     * Both are safe from the UI thread, unlike [save] and [load]. The native side
     * is an atomic for exactly this.
     */
    external fun captureEnabled(): Boolean

    external fun setCaptureEnabled(enabled: Boolean)

    /**
     * Forgets [name] if it is the open one. For deletion, which happens on this
     * side: without it, deleting the open map would leave the app believing it is
     * still open and the next save would silently recreate the file.
     */
    external fun forget(name: String)
}
