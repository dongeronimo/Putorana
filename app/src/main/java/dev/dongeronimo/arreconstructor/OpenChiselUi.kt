package dev.dongeronimo.arreconstructor

import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import dev.dongeronimo.arreconstructor.databinding.WorldUiOpenChiselBinding

/**
 * The reconstruction's overlay: a control bar along the bottom of the screen.
 *
 * This is the one the whole per-world UI split exists for. What is going to hang
 * off this bar is save, load and clear of the TSDF, and a readout of what has
 * been fused so far, none of which any other world has any use for.
 *
 * Bottom edge rather than top, and that is not aesthetics: the top left is the
 * hamburger and the VkInstance report, the top right is the GPU timings, and all
 * three of those belong to the app rather than to a world, so they sit above
 * this in the z order. The bottom is the space a world actually owns.
 *
 * Only one control so far, and it is honest about being the only one: the bar is
 * the shell, and it is here now because building it while adding the first
 * interesting control would mean debugging the plumbing and the feature at the
 * same time.
 */
class OpenChiselUi : WorldUi() {

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup,
        actions: WorldActions,
    ): View {
        val binding = WorldUiOpenChiselBinding.inflate(inflater, container, false)
        binding.rebuild.setOnClickListener { actions.rebuildWorld() }
        return binding.root
    }
}
