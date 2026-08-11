package dev.dongeronimo.arreconstructor

import androidx.annotation.StringRes

/**
 * The worlds the app can show, in the order the menu lists them.
 *
 * The menu is built from this enum rather than from a layout, so adding a world
 * is one entry here and nothing else. A hand written row per world in
 * activity_main.xml would be a second list to keep in step with this one, and
 * the failure mode of that going wrong is a menu entry that silently switches
 * to the wrong scene.
 *
 * The FIRST entry is the world the app starts on, twice over: [WorldMenu] ticks
 * it before anything is picked, and the native side defaults to the matching
 * WorldKind. Both have to agree, and they do because both say HelloWorld.
 *
 * Only worlds that EXIST belong here. There used to be an entry for a world that
 * was not written yet, which the renderer knew about and refused: picking it
 * moved the tick and left the scene alone, so on the device it was
 * indistinguishable from a world switch that had broken. It is gone from here
 * and from WorldKind, and the numbering was closed up behind it.
 *
 * @param nativeId what identifies this world to the renderer. Must match
 *   putorana::worlds::WorldKind in WorldRegistry.h, and the two are renumbered
 *   in the same commit or not at all. Spelled out rather than taken from
 *   [ordinal] so that reordering the menu reassigns nothing: the order the rows
 *   appear in and the number the renderer acts on are then independent.
 * @param createUi builds this world's overlay; see [WorldUi]. Here rather than
 *   in a `when` somewhere so that adding a world stays one entry in this file,
 *   which is the same reason the menu rows are built from this enum. The cost is
 *   that this enum now knows about Views, and it is worth paying: an exhaustive
 *   `when` would only fail to COMPILE when a world was added, and the whole
 *   point of this list is that there is nothing to remember.
 */
enum class WorldId(
    @StringRes val label: Int,
    val nativeId: Int,
    val createUi: () -> WorldUi,
) {
    HELLO_WORLD(R.string.world_hello_world, 0, ::HelloWorldUi),
    OPEN_CHISEL(R.string.world_open_chisel, 1, ::OpenChiselUi),
}
