package dev.dongeronimo.arreconstructor

import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup

/**
 * What a world's overlay is allowed to ask of the rest of the app.
 *
 * A [WorldUi] never touches [NativeRenderer] or [RenderThread] itself. Not for
 * tidiness: every renderer call has to happen on the render thread, an overlay
 * only ever runs on the UI thread, and the hop is [VulkanSurfaceView]'s to make.
 * An overlay that reached for the native side directly would be one posted call
 * away from working by accident.
 *
 * One method so far, and it is expected to grow: the reconstruction's controls
 * (save the TSDF, load it, clear it) all land here, which is also why this is an
 * interface the activity implements rather than a pile of lambdas per world.
 */
interface WorldActions {

    /**
     * Tears the world on screen down and builds it again, the same thing picking
     * the already-ticked menu entry does.
     *
     * Worth having as a control and not only as a debug path: the reconstruction
     * survives the rebuild (recon::Reconstruction is process scoped, the chunk
     * NODES are not) so this is what re-derives the whole scene from the voxels,
     * which is exactly the step a load has to end with.
     */
    fun rebuildWorld()
}

/**
 * The overlay that belongs to one world.
 *
 * Worlds do not want the same interface. The reconstruction needs controls and a
 * readout of what it has fused so far; a smoke-test scene needs a caption at
 * most. Until now every overlay in the app was a sibling in activity_main.xml,
 * which meant one layout accumulating the union of everything any world might
 * want, with the visibility juggling to match. This is the seam that stops that:
 * one subtree per world, inflated when the world is shown and removed when it is
 * not, so a world's UI can be as complicated as that world needs without any
 * other world paying for it.
 *
 * ## Lifetime: the activity's, NOT the world's
 *
 * This is the part worth being careful about. The native world dies constantly:
 * every trip to background takes the Device with it, and the world with that.
 * The overlay must not follow, because it is a View in the activity's hierarchy
 * and the activity is still there. So an overlay belongs to a world KIND, not to
 * a world instance, and [WorldUiHost] only swaps it when the kind changes.
 *
 * The practical consequence: an overlay cannot hold anything it read out of the
 * native world and assume it is still true. There is nothing that tells this
 * side a world was rebuilt underneath it.
 *
 * ## What the subclass gets
 *
 *   1. [onCreateView]: inflate, wire the listeners. The host adds the view.
 *   2. [onDestroyView]: stop anything still running (a poll, an animation).
 *      The host removes the view straight after.
 *
 * Two calls rather than a constructor and a finalizer because an overlay may be
 * attached long after it was constructed, and because something has to be able
 * to cancel a Handler post before the view it would touch is gone.
 */
abstract class WorldUi {

    /** The world's root view, or null while detached. */
    private var view: View? = null

    /**
     * Inflates this world's subtree into [container] and wires it up.
     *
     * [actions] is passed down rather than stored here: a world that needs it
     * later keeps it, and one that has nothing to drive never has to mention it.
     */
    fun attach(container: ViewGroup, actions: WorldActions) {
        check(view == null) { "${javaClass.simpleName} is already attached" }
        val created = onCreateView(LayoutInflater.from(container.context), container, actions)
        container.addView(created)
        view = created
    }

    /**
     * Removes the subtree. Idempotent, and safe on an overlay that was never
     * attached, so the host does not have to track which state it is in.
     */
    fun detach() {
        val attached = view ?: return
        // Cleared first, so an onDestroyView that somehow attaches again does not
        // end up overwritten by this null.
        view = null
        onDestroyView()
        (attached.parent as? ViewGroup)?.removeView(attached)
    }

    /**
     * Builds the world's view tree. Return its root; do NOT add it to
     * [container], [attach] does that.
     *
     * [container] is still needed here: inflating against it is what makes the
     * root's layout params the container's kind, and therefore what makes
     * `layout_gravity` in the world's own layout mean anything.
     */
    protected abstract fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup,
        actions: WorldActions,
    ): View

    /**
     * The view is about to be removed. Anything that would touch it afterwards
     * has to stop here: a posted Runnable outliving the view it updates is the
     * one leak this design makes easy to write.
     */
    protected open fun onDestroyView() {}
}
