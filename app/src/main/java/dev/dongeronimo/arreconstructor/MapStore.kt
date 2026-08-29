package dev.dongeronimo.arreconstructor

import android.content.Context
import java.io.File

/**
 * One saved scan, as the list needs it.
 *
 * [sizeBytes] and [savedAt] come from the file rather than from its header, so
 * building this costs a stat and never opens anything. That is what lets the
 * list be built on the UI thread: a directory of a few dozen entries, no
 * decompression, nothing that can take a second.
 */
data class SavedMap(
    val name: String,
    val sizeBytes: Long,
    val savedAt: Long,
)

/**
 * Where saved scans live, what they may be called, and which ones exist.
 *
 * ## The split with C++
 *
 * This side owns the directory, the naming and the listing. [NativeMap] owns the
 * format. The seam is a path: this builds one, native reads or writes it, and
 * neither knows the other's half.
 *
 * That is not the only possible split -- native could own the whole store, with
 * std::filesystem -- and it was chosen because the two things that touch names
 * are the file system and the UI, and both are already here. It keeps the JNI
 * surface at four small functions and keeps name validation next to the text
 * field that produces the names.
 *
 * ## Storage
 *
 * `filesDir/maps`, which is app-private internal storage: no permission, no
 * media scanner, and it goes away when the app is uninstalled. A scanned room is
 * the app's own working data rather than a document the user manages elsewhere,
 * so the alternative (the shared Documents collection, through the
 * MediaStore/SAF dance) would buy visibility nobody asked for at the price of a
 * significantly more complicated write path.
 *
 * It is NOT backed up: `backup_rules.xml` would happily ship megabytes of voxels
 * to Google Drive. That is a decision to revisit if maps ever need to follow a
 * user between devices, and it is one to make deliberately rather than by
 * default.
 */
class MapStore(context: Context) {

    /**
     * Created eagerly. A store whose directory does not exist yet would have to
     * check on every call, and the alternative failure -- a save reporting that
     * it could not open a file, because the folder above it was missing -- is
     * needlessly hard to read.
     */
    private val directory: File =
        File(context.filesDir, DIRECTORY_NAME).apply { mkdirs() }

    /**
     * Every saved scan, newest first.
     *
     * Newest first because the reason to come back to this app is usually the
     * job that was scanned last. Ties are broken by name so the order is stable
     * rather than whatever the file system felt like.
     *
     * Ignores anything that is not a `.tsdf`, which includes the `.part` files a
     * save leaves behind when it is interrupted. Those are not offered and not
     * cleaned up either: they are evidence, and one of them is a few megabytes
     * in app-private storage rather than a leak worth writing code about.
     */
    fun list(): List<SavedMap> {
        val files = directory.listFiles() ?: return emptyList()
        return files
            .filter { it.isFile && it.name.endsWith(EXTENSION) }
            .map {
                SavedMap(
                    name = it.name.removeSuffix(EXTENSION),
                    sizeBytes = it.length(),
                    savedAt = it.lastModified(),
                )
            }
            .sortedWith(compareByDescending<SavedMap> { it.savedAt }.thenBy { it.name })
    }

    fun exists(name: String): Boolean = fileFor(name).isFile

    /**
     * The path native writes to or reads from. The name IS the file name, which
     * is why [validate] is strict about what a name may contain.
     */
    fun pathFor(name: String): String = fileFor(name).absolutePath

    /**
     * Deletes the scan, and tells native to stop considering it open.
     *
     * The second half is not tidiness. The open map is what a save overwrites
     * without asking, so a deleted map still marked open means the next save
     * quietly recreates the file the user just got rid of.
     */
    fun delete(name: String): Boolean {
        val deleted = fileFor(name).delete()
        if (deleted) {
            NativeMap.forget(name)
        }
        return deleted
    }

    private fun fileFor(name: String) = File(directory, name + EXTENSION)

    companion object {
        private const val DIRECTORY_NAME = "maps"

        /** Ours, and checked by content anyway: native verifies a magic number. */
        private const val EXTENSION = ".tsdf"

        /** Long enough for "Obra Rua Tal - apartamento 42, sala"; short enough to show. */
        const val MAX_NAME_LENGTH = 48

        /**
         * Why the name is a file name, and therefore why it is restricted.
         *
         * The alternative is a name stored inside the file with an opaque file
         * name beside it, which would allow anything at all. It would also mean
         * the listing could no longer be built without opening every file, and
         * that a file whose header failed to parse would become anonymous. For a
         * handful of job names typed by the person who will read them back, the
         * restriction costs nothing and the indirection would cost a decompress
         * per row.
         *
         * The set below is the union of what is illegal on the platforms this
         * might ever be copied to, not just what Android rejects. A `.tsdf` file
         * pulled off the device with adb should not be a file Windows refuses to
         * write.
         */
        private const val FORBIDDEN = "/\\:*?\"<>|"

        /**
         * Null if [name] can be used, or the reason it cannot.
         *
         * A message rather than a boolean because the caller shows it: the user
         * typed something, and "invalid name" without saying what is wrong makes
         * them guess.
         */
        fun validate(name: String): String? = when {
            name.isEmpty() -> "The scan needs a name."
            name.length > MAX_NAME_LENGTH -> "Keep the name under $MAX_NAME_LENGTH characters."
            // "." and ".." are directory entries, and a leading dot hides the
            // file from anything that honours the convention, including the
            // listing above.
            name.startsWith(".") -> "A name cannot start with a dot."
            name.any { it in FORBIDDEN } -> "A name cannot contain $FORBIDDEN"
            // A trailing space or dot survives here and is silently dropped by
            // Windows, so a file copied off the device would come back under a
            // different name than the one that was typed.
            name != name.trim() -> "A name cannot start or end with a space."
            name.endsWith(".") -> "A name cannot end with a dot."
            else -> null
        }
    }
}
