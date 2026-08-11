package dev.dongeronimo.arreconstructor

import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import dev.dongeronimo.arreconstructor.databinding.WorldUiHelloBinding

/**
 * HelloWorld's overlay: a caption, and deliberately nothing else.
 *
 * That world is a smoke test (asset read, glTF parse, mesh upload, node graph,
 * material, pipeline, instanced draw, composite) and it has no state a control
 * could change. A row of buttons here would be inventing a scene that is not
 * there.
 *
 * It is not dead weight either. It is what proves the swap works: switching to
 * OpenChisel has to take this caption away and put a control bar up, and the
 * only way to see that go wrong is to have something visible on both sides.
 */
class HelloWorldUi : WorldUi() {

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup,
        actions: WorldActions,
    ): View = WorldUiHelloBinding.inflate(inflater, container, false).root
}
