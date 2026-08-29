#ifndef PUTORANA_RECON_MAPSTORE_H
#define PUTORANA_RECON_MAPSTORE_H

#include <cstdint>
#include <string>

/**
 * Reading and writing the TSDF: one scanned room, one file.
 *
 * ## What is stored, and what is deliberately not
 *
 * The VOXELS, and the frame they are expressed in. The second is the part that
 * is easy to leave out and fatal to leave out: since the local anchor landed,
 * the reconstruction works in ANCHOR SPACE rather than in ARCore's world space,
 * and that is the only reason a stored coordinate means anything in a later run.
 * ARCore's session origin is wherever the app happened to start, so a raw world
 * coordinate saved today points at nothing tomorrow. The header says which frame
 * the numbers are in so a future reader cannot assume wrongly.
 *
 * Not stored: the meshes. Marching cubes is a pure function of the voxels and
 * runs at about half a millisecond per chunk, so writing the triangles as well
 * would roughly double the file to save a fraction of a second of work that the
 * remesh budget already spreads over the frames after a load.
 *
 * ## Where the directory lives, and why not here
 *
 * This side owns the FORMAT and nothing else: it is handed a path and it reads
 * or writes that path. Which directory the maps live in, what a map may be
 * called, what is on disk right now and what gets deleted are all Kotlin's, in
 * MapStore.kt, because that is the side the file system and the UI are both on
 * already. The one piece of state that does NOT belong there is [OpenName]; see
 * below.
 *
 * ## Threads
 *
 * [Save] and [Load] are RENDER THREAD ONLY, like everything else that touches
 * recon::Reconstruction. [OpenName] and [Forget] take a lock and may be called
 * from anywhere, which is what lets the overlay ask what is open while the
 * render thread is busy.
 * */
namespace putorana::recon::map_store {

/**
 * The format version this build writes, and the only one it reads.
 *
 * Present from the very first write on purpose. The format is expected to
 * change, and a version field costs four bytes now and cannot be added later:
 * without it, the first change would have to guess whether a file predates it.
 *
 * Refusing to read anything else is the strict choice, and it is the right one
 * while there is exactly one version in existence. A reader that tries to
 * interpret an unknown layout produces a plausible-looking room in the wrong
 * place, which is the failure this whole file is written to avoid.
 * */
constexpr uint32_t kFormatVersion = 1;

/**
 * Writes the reconstruction currently in memory to `path`, and records `name`
 * as the open map.
 *
 * Writes to `path` + ".part" and renames on success, so a listing on another
 * thread never sees a half-written file and an interrupted save cannot destroy
 * the map it was overwriting. That matters more here than the usual amount: a
 * scan represents a site visit, and the visit cannot be repeated cheaply.
 *
 * Fails, rather than writing an empty file, when nothing has been scanned. A
 * zero-chunk map is not a state worth being able to restore.
 *
 * Returns false with `error` set. On failure nothing at `path` has changed and
 * the open map is left alone.
 * */
bool Save(const std::string& path, const std::string& name, std::string& error);

/**
 * Replaces the reconstruction in memory with the map at `path`, and records
 * `name` as the open map.
 *
 * ## What it refuses
 *
 * A map built at a different voxel resolution or chunk size, loudly. Those two
 * numbers are baked into what the stored numbers MEAN -- a voxel index at 4 cm
 * and one at 2 cm describe different points in space -- so there is no
 * reinterpretation available, only a quiet wrong answer.
 *
 * Everything else in recon::Config is read, logged and NOT enforced, and the
 * split is deliberate. Truncation distances, weight ceilings and the confidence
 * curve are policy for FUTURE observations, not a description of the stored
 * data, so the running build's policy wins: a map scanned before a parameter was
 * improved keeps being integrated with the improved one. The numbers are in the
 * header anyway, as a record of what built the map, because a scan that looks
 * wrong a month later is much easier to explain with them than without.
 *
 * ## What it leaves for the caller
 *
 * The scene. This puts voxels in the ChunkManager and marks every one of them
 * for meshing; the node tree still holds the PREVIOUS map's chunks, and nothing
 * here can reach it. The caller has to rebuild the world, which is what drops
 * those nodes and re-derives the scene from the voxels. See
 * putorana::worlds::Rebuild.
 *
 * On failure the reconstruction in memory is untouched.
 * */
bool Load(const std::string& path, const std::string& name, std::string& error);

/**
 * The name of the map currently open, or empty when the scan in memory has
 * never been saved or loaded.
 *
 * ## Why this is native state and not a field in the activity
 *
 * Because its lifetime has to be the RECONSTRUCTION's, and that is a native
 * lifetime. recon::reconstruction_holder is process scoped: it survives the
 * activity being destroyed and recreated, and it does not survive the process
 * being killed. A Bundle has exactly the opposite lifetime -- saved instance
 * state outlives process death -- so an activity-side copy would come back
 * after a kill claiming a map is open while the voxels it named are gone. That
 * is the same class of bug as the world tick coming back out of step with the
 * renderer, and the fix is the same one: keep the fact where the thing it
 * describes lives.
 *
 * What it is FOR: a save with a map open overwrites that map instead of asking
 * for a name.
 * */
std::string OpenName();

/**
 * Clears the open map if it is `name`; does nothing otherwise.
 *
 * For deletion, which happens on the Kotlin side. Without it, deleting the open
 * map would leave the app believing it is still open, and the next save would
 * silently recreate the file the user just asked to be rid of.
 * */
void Forget(const std::string& name);

} // namespace putorana::recon::map_store

#endif // PUTORANA_RECON_MAPSTORE_H
