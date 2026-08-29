package dev.dongeronimo.arreconstructor

import android.content.Context
import android.content.ContextWrapper
import android.text.format.DateUtils
import android.text.format.Formatter
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.CheckBox
import android.widget.EditText
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AlertDialog
import androidx.core.view.isVisible
import dev.dongeronimo.arreconstructor.databinding.ItemSavedMapBinding
import dev.dongeronimo.arreconstructor.databinding.WorldUiOpenChiselBinding

/**
 * The reconstruction's overlay: a control bar along the bottom, and the saving,
 * opening and deleting of scanned rooms.
 *
 * This is the one the whole per-world UI split exists for. None of what follows
 * makes any sense in a world that has no TSDF, and putting it in the activity's
 * layout would mean every world carrying it and hiding it.
 *
 * ## What the controls mean
 *
 * Save writes the voxels. With a scan already open it OVERWRITES that scan
 * without asking, which is why the bar shows its name at all times: the thing
 * about to be replaced has to be visible before the button is pressed. With
 * nothing open it asks for a name, and asks again before replacing a name that
 * is already taken.
 *
 * Open replaces the scan in memory. Delete removes a file and asks first,
 * because a scan is a site visit and the site is not next door.
 *
 * ## What it may not do
 *
 * Touch [NativeRenderer] or [NativeMap.save]/[NativeMap.load] directly. Those
 * are render-thread calls and this only ever runs on the UI thread; every one of
 * them goes out through [WorldActions] and comes back on the UI thread. The one
 * native call made from here is [WorldActions.openMapName], which is locked on
 * the far side precisely so it can be.
 *
 * ## Nothing here is remembered across a rebuild, on purpose
 *
 * An overlay belongs to a world KIND and survives the native world being torn
 * down and rebuilt (see [WorldUi]), and nothing tells this side when that
 * happens. So the open scan's name is read from native on attach and after every
 * save or load, rather than being cached from the last thing that was pressed.
 */
class OpenChiselUi : WorldUi() {

    /** Which of the two panels is up. Only ever one. */
    private enum class Panel { NONE, MENU, LIST }

    private var binding: WorldUiOpenChiselBinding? = null
    private var actions: WorldActions? = null
    private var panel = Panel.NONE

    /**
     * Back closes whichever panel is open instead of leaving the app, matching
     * what [WorldMenu] does for the world list. Disabled while nothing is open,
     * so a back press on the plain bar behaves normally.
     */
    private val closePanelOnBack = object : OnBackPressedCallback(false) {
        override fun handleOnBackPressed() = showPanel(Panel.NONE)
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup,
        actions: WorldActions,
    ): View {
        val binding = WorldUiOpenChiselBinding.inflate(inflater, container, false)
        this.binding = binding
        this.actions = actions

        binding.scrim.setOnClickListener { showPanel(Panel.NONE) }
        binding.more.setOnClickListener {
            showPanel(if (panel == Panel.MENU) Panel.NONE else Panel.MENU)
        }
        binding.menuRebuild.setOnClickListener {
            showPanel(Panel.NONE)
            actions.rebuildWorld()
        }
        binding.menuOpen.setOnClickListener { showPanel(Panel.LIST) }
        binding.save.setOnClickListener { onSavePressed() }
        binding.flash.setOnClickListener { onFlashPressed() }
        // The scan toggle's listener is attached by refreshScanning, below, which
        // has to detach it to set the initial state without writing it back.

        // The activity outlives this view, so the callback has to be taken back
        // out in onDestroyView; addCallback without an owner is what makes that
        // this class's job rather than a lifecycle's.
        activityOf(container.context)?.onBackPressedDispatcher?.addCallback(closePanelOnBack)

        refreshName()
        refreshScanning()
        refreshLayers()
        refreshFlash()
        return binding.root
    }

    override fun onDestroyView() {
        // Before the fields go: a save still in flight will call back onto a
        // null binding and return, which is the whole reason those callbacks
        // re-read the field instead of capturing it.
        closePanelOnBack.remove()
        binding = null
        actions = null
        panel = Panel.NONE
    }

    // --- the bar --------------------------------------------------------------

    /** The open scan's name, or a reminder that there is not one. */
    private fun refreshName() {
        val binding = binding ?: return
        val open = actions?.openMapName()
        binding.mapName.text = open ?: binding.root.context.getString(R.string.recon_unsaved)
    }

    /**
     * Puts the toggle where native says it is.
     *
     * The listener is detached around the assignment, and that is not paranoia:
     * setting [android.widget.CompoundButton.setChecked] fires the change
     * listener, so leaving it attached would make this write straight back to
     * native. Harmless today, because it would write the value it just read, and
     * exactly the shape of bug that stops being harmless the moment the setter
     * does anything besides store.
     */
    private fun refreshScanning() {
        val binding = binding ?: return
        val scanning = actions?.scanning ?: return
        binding.scan.setOnCheckedChangeListener(null)
        binding.scan.isChecked = scanning
        binding.scan.setOnCheckedChangeListener { _, checked ->
            actions?.scanning = checked
            refreshReadOnly()
        }
        refreshReadOnly()
    }

    /**
     * Puts the three render toggles where native says they are.
     *
     * Read rather than remembered, and re-read every time the menu opens, for the
     * reason in the class comment: these live natively because they have to
     * survive the world being torn down, and nothing tells this side when that
     * happened or whether something else moved them meanwhile.
     */
    private fun refreshLayers() {
        val binding = binding ?: return
        val actions = actions ?: return
        bindCheck(binding.showReconstruction, actions.showReconstruction) {
            actions.showReconstruction = it
        }
        bindCheck(binding.showPlanes, actions.showPlanes) { actions.showPlanes = it }
        bindCheck(binding.showCameraFeed, actions.showCameraFeed) { actions.showCameraFeed = it }
    }

    /**
     * Sets a checkbox without its own listener hearing about it, then reattaches.
     *
     * The same dance [refreshScanning] does and for the same reason: assigning
     * [android.widget.CompoundButton.setChecked] fires the change listener, so
     * putting the box where native says it is would write that value straight
     * back out again.
     */
    private fun bindCheck(box: CheckBox, checked: Boolean, onSet: (Boolean) -> Unit) {
        box.setOnCheckedChangeListener(null)
        box.isChecked = checked
        box.setOnCheckedChangeListener { _, value -> onSet(value) }
    }

    // --- the torch ------------------------------------------------------------

    /**
     * Flips the torch and shows whatever actually happened.
     *
     * Reads the state back out of [WorldActions.setFlash] rather than toggling a
     * local copy: this reconfigures the running ARCore session and the session
     * may refuse. A button that assumed the press took would sit there showing a
     * light that is not on, in a dark room, which is the one place that
     * particular lie costs something.
     */
    private fun onFlashPressed() {
        val actions = actions ?: return
        val wanted = !actions.flashEnabled
        val settled = actions.setFlash(wanted)
        refreshFlash()
        if (settled != wanted) {
            toast(binding?.root?.context?.getString(R.string.recon_flash_refused) ?: return)
        }
    }

    /**
     * Puts the torch button where native says it is, and hides it altogether on
     * a device with no flash.
     *
     * Gone rather than disabled: a greyed-out control invites pressing it to find
     * out why, and there is no answer that helps.
     */
    private fun refreshFlash() {
        val binding = binding ?: return
        val actions = actions ?: return
        if (!actions.flashSupported) {
            binding.flash.visibility = View.GONE
            return
        }
        val on = actions.flashEnabled
        binding.flash.visibility = View.VISIBLE
        binding.flash.setImageResource(if (on) R.drawable.ic_flash_on else R.drawable.ic_flash_off)
        binding.flash.isSelected = on
    }

    /** The caption under the name, which only exists while capture is off. */
    private fun refreshReadOnly() {
        val binding = binding ?: return
        binding.readOnly.visibility =
            if (binding.scan.isChecked) View.GONE else View.VISIBLE
    }

    /**
     * Save, with the overwrite rule: an open scan is replaced without a prompt,
     * and only an unnamed one asks.
     */
    private fun onSavePressed() {
        val actions = actions ?: return
        val open = actions.openMapName()
        if (open != null) {
            save(open)
        } else {
            promptForName()
        }
    }

    /**
     * Writes the scan, with the button showing that something is happening.
     *
     * That is not decoration. The write runs on the render thread and holds it
     * for as long as it takes to compress a room, so the camera image is frozen
     * meanwhile; a button that still said "Save" would read as an app that had
     * hung, and would invite a second press.
     */
    private fun save(name: String) {
        val actions = actions ?: return
        val binding = binding ?: return
        binding.save.isEnabled = false
        binding.save.setText(R.string.recon_saving)

        actions.saveMap(name) { error ->
            // Re-read rather than reuse: between the press and the answer the
            // world may have been switched away from and this view removed.
            val current = this.binding ?: return@saveMap
            current.save.isEnabled = true
            current.save.setText(R.string.recon_save)
            if (error != null) {
                toast(error)
            } else {
                toast(current.root.context.getString(R.string.recon_saved_toast, name))
            }
            refreshName()
        }
    }

    /**
     * Asks for a name, and refuses to close on one that cannot be used.
     *
     * The listener is replaced AFTER show(), which is the only way to keep an
     * AlertDialog's positive button from dismissing: set through the builder, it
     * always closes, so a rejected name would take the typing with it.
     */
    private fun promptForName() {
        val binding = binding ?: return
        val context = binding.root.context

        val view = LayoutInflater.from(context).inflate(R.layout.dialog_map_name, null)
        val field = view.findViewById<EditText>(R.id.name)

        val dialog = AlertDialog.Builder(context)
            .setTitle(R.string.recon_name_title)
            .setView(view)
            .setPositiveButton(R.string.recon_save, null)
            .setNegativeButton(R.string.cancel, null)
            .create()
        dialog.window?.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE)
        dialog.show()

        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
            val name = field.text.toString().trim()
            val problem = MapStore.validate(name)
            if (problem != null) {
                field.error = problem
                return@setOnClickListener
            }
            dialog.dismiss()
            // Existing name, new scan: the same destruction the overwrite rule
            // performs silently for an OPEN scan, except that here the user has
            // not been looking at the name on the bar and may not know it is
            // taken.
            if (actions?.maps?.exists(name) == true) {
                confirmOverwrite(name)
            } else {
                save(name)
            }
        }
    }

    private fun confirmOverwrite(name: String) {
        val context = binding?.root?.context ?: return
        AlertDialog.Builder(context)
            .setTitle(context.getString(R.string.recon_overwrite_title, name))
            .setMessage(R.string.recon_overwrite_message)
            .setPositiveButton(R.string.recon_overwrite_confirm) { _, _ -> save(name) }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    // --- the list of saved scans ---------------------------------------------

    /**
     * Rebuilds the rows from what is on disk.
     *
     * Every time the panel opens, rather than being kept in step as things
     * change. The list is a few dozen files at most and building it is a
     * directory listing, so the version that cannot go stale is also the cheap
     * one.
     */
    private fun refreshList() {
        val binding = binding ?: return
        val maps = actions?.maps ?: return
        val context = binding.root.context

        val entries = maps.list()
        binding.listRows.removeAllViews()
        binding.listEmpty.visibility = if (entries.isEmpty()) View.VISIBLE else View.GONE
        binding.listScroll.visibility = if (entries.isEmpty()) View.GONE else View.VISIBLE

        val inflater = LayoutInflater.from(context)
        for (entry in entries) {
            val row = ItemSavedMapBinding.inflate(inflater, binding.listRows, true)
            row.name.text = entry.name
            row.detail.text = context.getString(
                R.string.recon_map_detail,
                Formatter.formatShortFileSize(context, entry.sizeBytes),
                DateUtils.formatDateTime(
                    context,
                    entry.savedAt,
                    DateUtils.FORMAT_SHOW_DATE or DateUtils.FORMAT_ABBREV_MONTH or
                            DateUtils.FORMAT_SHOW_TIME,
                ),
            )
            row.root.setOnClickListener { load(entry.name) }
            row.delete.setOnClickListener { confirmDelete(entry.name) }
        }
    }

    /**
     * Opens a scan.
     *
     * The panel closes first, and the name label carries the wait: like a save,
     * this holds the render thread, so the picture stops. What comes back is only
     * the voxels being in place. The ROOM appears over the following second, as
     * marching cubes works through the loaded chunks at the same per-frame budget
     * a live scan uses.
     */
    private fun load(name: String) {
        val actions = actions ?: return
        showPanel(Panel.NONE)
        binding?.mapName?.setText(R.string.recon_opening)

        actions.loadMap(name) { error ->
            val current = binding ?: return@loadMap
            if (error != null) {
                toast(error)
            } else {
                toast(current.root.context.getString(R.string.recon_loaded_toast, name))
            }
            // On both paths: a refused load leaves the previous scan open, and
            // the label is still showing "Opening…".
            refreshName()
            // A successful load turned capture off natively, so the toggle has to
            // be asked rather than assumed. On a refused load it did not, and
            // asking gives the right answer there too.
            refreshScanning()
        }
    }

    private fun confirmDelete(name: String) {
        val context = binding?.root?.context ?: return
        AlertDialog.Builder(context)
            .setTitle(context.getString(R.string.recon_delete_title, name))
            .setMessage(R.string.recon_delete_message)
            .setPositiveButton(R.string.recon_delete) { _, _ -> delete(name) }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun delete(name: String) {
        val maps = actions?.maps ?: return
        val context = binding?.root?.context ?: return
        if (maps.delete(name)) {
            toast(context.getString(R.string.recon_deleted_toast, name))
        } else {
            toast(context.getString(R.string.recon_delete_failed, name))
        }
        refreshList()
        // MapStore.delete tells native to stop considering a deleted scan open,
        // so the bar has to be asked again: the next Save must prompt for a name
        // rather than quietly recreating the file that was just removed.
        refreshName()
    }

    // --- panels ---------------------------------------------------------------

    private fun showPanel(next: Panel) {
        val binding = binding ?: return
        if (next == panel) {
            return
        }
        // Before the fade, so a panel that is opening is already showing the
        // truth when its first frame is drawn.
        if (next == Panel.LIST) {
            refreshList()
        }
        if (next == Panel.MENU) {
            refreshLayers()
        }
        panel = next

        // The scrim switches instantly while the panels fade, the same split
        // WorldMenu makes: a scrim that lingered for the length of a fade would
        // eat the first tap after a close.
        binding.scrim.visibility = if (next == Panel.NONE) View.GONE else View.VISIBLE
        fade(binding.menuPanel, next == Panel.MENU)
        fade(binding.listPanel, next == Panel.LIST)

        // The list covers the bar rather than sitting above it, and the panel
        // background is translucent by design (it has a camera image behind it,
        // not a page). So without this the bar reads THROUGH the list: "Unsaved
        // scan" and a ghost SAVE button sitting under the first row.
        //
        // Instantly rather than faded with the panel. For the length of the fade
        // the bar's space is empty, which is invisible at 120 ms, whereas
        // cross-fading the two would put them on top of each other for exactly
        // the window this exists to prevent.
        binding.bar.visibility = if (next == Panel.LIST) View.INVISIBLE else View.VISIBLE

        // The torch button sits in exactly the rectangle the overflow panel opens
        // into, and under the list panel as well. Hidden for BOTH, unlike the bar,
        // which only has to get out of the list's way: while the menu is open,
        // this button is behind it, and a translucent panel with a bolt showing
        // through is the same bug the bar had.
        //
        // INVISIBLE and not GONE: GONE is what refreshFlash uses to mean "this
        // device has no torch", and the two must not be able to be confused.
        binding.flash.visibility = when {
            !(actions?.flashSupported ?: false) -> View.GONE
            next == Panel.NONE -> View.VISIBLE
            else -> View.INVISIBLE
        }

        closePanelOnBack.isEnabled = next != Panel.NONE
    }

    private fun fade(view: View, visible: Boolean) {
        if (visible == view.isVisible) {
            return
        }
        // Whatever the previous open or close left running: without this a fast
        // double tap ends with a panel hidden but its alpha animating up.
        view.animate().cancel()
        if (visible) {
            view.alpha = 0f
            view.visibility = View.VISIBLE
            view.animate().alpha(1f).setDuration(FADE_MS).start()
        } else {
            view.animate()
                .alpha(0f)
                .setDuration(FADE_MS)
                .withEndAction { view.visibility = View.GONE }
                .start()
        }
    }

    // --- odds and ends --------------------------------------------------------

    private fun toast(message: String) {
        val context = binding?.root?.context ?: return
        Toast.makeText(context, message, Toast.LENGTH_LONG).show()
    }

    /**
     * The activity behind a view's context.
     *
     * A view is inflated against whatever the layout inflater was given, which
     * for a themed inflater is a ContextThemeWrapper around the activity rather
     * than the activity itself. Unwrapping is the documented way to get back to
     * it; returning null rather than throwing because the only thing lost is the
     * back gesture, and the scrim still closes every panel.
     */
    private fun activityOf(context: Context): ComponentActivity? {
        var current = context
        while (current is ContextWrapper) {
            if (current is ComponentActivity) {
                return current
            }
            current = current.baseContext
        }
        return null
    }

    private companion object {
        /** Long enough to read as a fade, short enough that nobody waits. */
        const val FADE_MS = 120L
    }
}
