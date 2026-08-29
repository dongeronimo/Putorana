#include "MapStore.h"

#include "Internal.h"
#include "MapShape.h"
#include "Reconstruction.h"

#include <android/log.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace putorana::recon::map_store {

namespace {

constexpr const char* kLogTag = "ARReconstructor";

/**
 * The eight bytes at the start of every map. Checked before anything else, so a
 * file that is not one of ours is rejected by content rather than by extension.
 * */
constexpr char kMagic[8] = {'P', 'T', 'R', 'N', 'T', 'S', 'D', 'F'};

/** bit 0 of FileHeader::flags: the chunks carry ColorVoxels after their SDF. */
constexpr uint32_t kFlagColor = 1u << 0;
/** bits 1 and 2: what the map was built WITH. Informational; see the header. */
constexpr uint32_t kFlagCarving = 1u << 1;
constexpr uint32_t kFlagHoleFill = 1u << 2;

/** FileHeader::frame. Only one value so far, and it is the point of the field. */
constexpr uint32_t kFrameAnchor = 0;

/**
 * A ceiling on what a header may ask us to allocate per chunk.
 *
 * 64^3 is four times the linear size anything sane would configure, and the
 * number that matters is what it rules out rather than what it allows: without
 * it a corrupt or hostile chunkVoxels of 2^20 asks for a petabyte and the
 * process dies inside a resize with nothing in the log.
 * */
constexpr int32_t kMaxChunkVoxels = 64;

/**
 * The file's fixed-size head, written raw.
 *
 * Written as a struct rather than field by field because every member is a
 * naturally aligned scalar and the target is one ABI: arm64-v8a, little endian,
 * where this layout is fully determined. The static_assert below is what keeps
 * that true -- adding a member of the wrong width would move every field after
 * it, and the assert fails at compile time instead of the change silently
 * becoming a format break that only shows up when an old file is opened.
 *
 * NOT compressed, unlike the payload behind it. A reader has to know the chunk
 * geometry before it can size anything, and a fixed offset is also what would
 * let a listing read a file's provenance without inflating megabytes of voxels.
 * */
struct FileHeader {
    char magic[8];
    uint32_t version;
    uint32_t flags;

    /** Unix milliseconds UTC, from the clock at save time. Informational. */
    int64_t savedAtMillis;

    /** The payload's size BEFORE compression, for the ratio in the log. */
    uint64_t voxelBytes;

    // --- the two numbers a load actually validates -------------------------
    int32_t chunkVoxels;
    float voxelMetres;

    uint32_t chunkCount;

    /** Which space the chunk coordinates are in. kFrameAnchor so far. */
    uint32_t frame;

    /**
     * Down, as a unit vector, in that same space.
     *
     * (0, -1, 0) today, and DERIVED rather than measured: the local anchor is
     * created with identity rotation against ARCore's gravity-aligned world
     * frame, so anchor space is gravity aligned by construction. The field is
     * here anyway because that construction is a decision that could be revised
     * (an anchor that inherited a camera's rotation would not be), and because
     * geometric relocalisation leans on knowing which way is down to cut its
     * search from six degrees of freedom to four. A reader that assumes the
     * constant instead of reading this would be silently wrong the day the
     * anchor changes.
     * */
    float gravity[3];

    // --- provenance: the Config that BUILT this map ------------------------
    //
    // Read and logged on load, not enforced. See MapStore.h on Load for why the
    // policy numbers do not get a vote over the running build's.
    float truncationQuadratic;
    float truncationLinear;
    float truncationConstant;
    float truncationScale;
    float weight;
    float maxWeight;
    float carvingDistance;
    float carvingDecay;
    float carvingMinWeight;
    float nearPlane;
    float farPlane;
    float confidenceWeightFloor;
    float confidenceWeightExponent;
    float colorMinWeight;
    uint32_t confidenceThreshold;
    uint32_t colorMaxWeight;
    uint32_t colorFullConfidenceWeight;

    /** Zeroed on write. Somewhere for a v2 field to go without moving anything. */
    uint32_t reserved[8];
};
static_assert(sizeof(FileHeader) == 160, "the map header's layout IS the format");
static_assert(alignof(FileHeader) == 8, "the header must not need padding before the payload");

/**
 * The voxel layout is SPLIT INTO PLANES, and that is the one compression
 * decision in this file worth arguing about.
 *
 * A chunk is written as all of its SDFs, then all of its weights, then all of
 * its colours -- not as an array of voxels. In memory a DistVoxel is
 * {sdf, weight} and dumping the vector would be one memcpy, so this costs an
 * extra pass and exists to make deflate's job possible rather than merely easy.
 *
 * Unobserved voxels compress either way: they are a repeating 8-byte pattern
 * and LZ77 collapses a run of those to nothing. The OBSERVED ones are the
 * incompressible part, and interleaved they are 4 bytes that vary next to 4
 * bytes that are usually the same saturated weight, over and over. A matcher
 * looking for repeats of at least three bytes finds almost nothing in that.
 * Split, the weight plane becomes a long run of one repeated value and costs
 * about nothing, leaving only the SDFs to actually encode.
 *
 * The next lever, if this is ever not enough, is a byte-plane shuffle within
 * the SDF plane: float exponents repeat far more than mantissas do, and
 * separating them is what HDF5 and blosc do for exactly this data. Not done
 * because it is a second transform to get right and the ratio this achieves is
 * logged on every save, so the argument can be had with a number.
 * */

/**
 * One deflate stream for the WHOLE payload, not one per chunk.
 *
 * Adjacent chunks of a room are highly alike -- the same saturated weights, the
 * same unobserved runs -- and a stream per chunk would restart the dictionary
 * and throw that away every 48 KiB. The cost is that the payload can only be
 * read from the front, which is what a load does anyway.
 * */
class DeflateWriter {
public:
    explicit DeflateWriter(std::FILE* file) : file_(file) {
        // Z_DEFAULT_COMPRESSION rather than 9. Measured against nothing yet, and
        // that is the honest reason: 9 spends several times the CPU for a few
        // percent on data whose redundancy is long runs, which level 6 already
        // finds. The save happens on the render thread, so the seconds are
        // visible as a stalled camera image.
        ok_ = deflateInit(&stream_, Z_DEFAULT_COMPRESSION) == Z_OK;
    }

    ~DeflateWriter() {
        if (ok_) {
            deflateEnd(&stream_);
        }
    }

    DeflateWriter(const DeflateWriter&) = delete;
    DeflateWriter& operator=(const DeflateWriter&) = delete;

    bool ok() const { return ok_; }

    /** Compressed bytes written so far. Valid after Finish. */
    uint64_t compressedBytes() const { return written_; }

    bool Write(const void* data, size_t bytes) {
        if (!ok_) {
            return false;
        }
        stream_.next_in = reinterpret_cast<Bytef*>(const_cast<void*>(data));
        stream_.avail_in = static_cast<uInt>(bytes);
        while (stream_.avail_in > 0) {
            if (!Pump(Z_NO_FLUSH)) {
                return false;
            }
        }
        return true;
    }

    bool Finish() {
        if (!ok_) {
            return false;
        }
        stream_.next_in = nullptr;
        stream_.avail_in = 0;
        for (;;) {
            stream_.next_out = buffer_.data();
            stream_.avail_out = static_cast<uInt>(buffer_.size());
            const int result = deflate(&stream_, Z_FINISH);
            if (result != Z_OK && result != Z_STREAM_END && result != Z_BUF_ERROR) {
                return false;
            }
            if (!Flush()) {
                return false;
            }
            if (result == Z_STREAM_END) {
                return true;
            }
            // Z_BUF_ERROR with a full output buffer just means "call me again".
            // With an EMPTY one it means no progress is possible, and looping
            // on that is how this would hang instead of failing.
            if (result == Z_BUF_ERROR && stream_.avail_out != 0) {
                return false;
            }
        }
    }

private:
    bool Pump(int flush) {
        stream_.next_out = buffer_.data();
        stream_.avail_out = static_cast<uInt>(buffer_.size());
        if (deflate(&stream_, flush) != Z_OK) {
            return false;
        }
        return Flush();
    }

    bool Flush() {
        const size_t produced = buffer_.size() - stream_.avail_out;
        if (produced == 0) {
            return true;
        }
        if (std::fwrite(buffer_.data(), 1, produced, file_) != produced) {
            return false;
        }
        written_ += produced;
        return true;
    }

    std::FILE* file_;
    z_stream stream_{};
    bool ok_ = false;
    uint64_t written_ = 0;
    // 64 KiB: two chunks' worth of output at a plausible ratio, so the write
    // syscalls stay large without the buffer showing up in a memory profile.
    std::vector<Bytef> buffer_ = std::vector<Bytef>(64 * 1024);
};

/** The read side of the above. Same stream, same front-to-back rule. */
class InflateReader {
public:
    explicit InflateReader(std::FILE* file) : file_(file) {
        ok_ = inflateInit(&stream_) == Z_OK;
    }

    ~InflateReader() {
        if (ok_) {
            inflateEnd(&stream_);
        }
    }

    InflateReader(const InflateReader&) = delete;
    InflateReader& operator=(const InflateReader&) = delete;

    bool ok() const { return ok_; }

    /**
     * Exactly `bytes` into `data`, pumping the file and the stream as needed.
     *
     * Fixed destinations one chunk at a time rather than inflating the whole
     * payload into one buffer first. A room is on the order of ten megabytes
     * uncompressed, and this process has died twice with the graphics allocator
     * out of memory once a scan got large; a transient ten megabyte allocation
     * on the way in is exactly the kind of thing that makes that worse for no
     * reason.
     * */
    bool Read(void* data, size_t bytes) {
        if (!ok_) {
            return false;
        }
        stream_.next_out = reinterpret_cast<Bytef*>(data);
        stream_.avail_out = static_cast<uInt>(bytes);
        while (stream_.avail_out > 0) {
            if (stream_.avail_in == 0) {
                const size_t read = std::fread(buffer_.data(), 1, buffer_.size(), file_);
                if (read == 0) {
                    // The stream promised more than the file holds: truncated,
                    // or a header whose chunk count does not match its payload.
                    return false;
                }
                stream_.next_in = buffer_.data();
                stream_.avail_in = static_cast<uInt>(read);
            }
            const int result = inflate(&stream_, Z_NO_FLUSH);
            if (result == Z_STREAM_END) {
                // Fine only if it filled the request; the loop condition says so.
                return stream_.avail_out == 0;
            }
            if (result != Z_OK) {
                return false;
            }
        }
        return true;
    }

private:
    std::FILE* file_;
    z_stream stream_{};
    bool ok_ = false;
    std::vector<Bytef> buffer_ = std::vector<Bytef>(64 * 1024);
};

/** Closes a FILE* however the function returns. */
struct FileCloser {
    void operator()(std::FILE* file) const {
        if (file != nullptr) {
            std::fclose(file);
        }
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

int64_t NowMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
}

/**
 * The open map, and the lock that lets the UI thread ask about it.
 *
 * The only locked state in recon::. Everything else here is render thread only
 * and says so; this one is read by the overlay while the render thread is
 * rendering, so the alternative to a mutex is a data race on a std::string,
 * which is not the kind of race that merely returns a stale answer.
 * */
std::mutex g_openMutex;
std::string g_openName;

void SetOpenName(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_openMutex);
    g_openName = name;
}

bool WriteHeader(std::FILE* file, const Config& config, uint32_t chunkCount,
                 uint64_t voxelBytes) {
    FileHeader header{};
    std::memcpy(header.magic, kMagic, sizeof(kMagic));
    header.version = kFormatVersion;
    header.flags = (config.colorEnabled ? kFlagColor : 0u) |
                   (config.carvingEnabled ? kFlagCarving : 0u) |
                   (config.holeFillEnabled ? kFlagHoleFill : 0u);
    header.savedAtMillis = NowMillis();
    header.voxelBytes = voxelBytes;
    header.chunkVoxels = config.chunkVoxels;
    header.voxelMetres = config.voxelMetres;
    header.chunkCount = chunkCount;
    header.frame = kFrameAnchor;
    header.gravity[0] = 0.0f;
    header.gravity[1] = -1.0f;
    header.gravity[2] = 0.0f;
    header.truncationQuadratic = config.truncationQuadratic;
    header.truncationLinear = config.truncationLinear;
    header.truncationConstant = config.truncationConstant;
    header.truncationScale = config.truncationScale;
    header.weight = config.weight;
    header.maxWeight = config.maxWeight;
    header.carvingDistance = config.carvingDistance;
    header.carvingDecay = config.carvingDecay;
    header.carvingMinWeight = config.carvingMinWeight;
    header.nearPlane = config.nearPlane;
    header.farPlane = config.farPlane;
    header.confidenceWeightFloor = config.confidenceWeightFloor;
    header.confidenceWeightExponent = config.confidenceWeightExponent;
    header.colorMinWeight = config.colorMinWeight;
    header.confidenceThreshold = config.confidenceThreshold;
    header.colorMaxWeight = config.colorMaxWeight;
    header.colorFullConfidenceWeight = config.colorFullConfidenceWeight;
    return std::fwrite(&header, sizeof(header), 1, file) == 1;
}

/**
 * What a map IS, in numbers, independent of how it is stored or where it is
 * drawn.
 *
 * ## The question this exists to answer
 *
 * "Did the load work?" cannot be answered by looking at the screen, and trying
 * to is how an afternoon gets lost. A loaded room lands in the CURRENT session's
 * anchor frame, and that frame differs from the one it was saved in by an
 * arbitrary yaw and an arbitrary offset: ARCore's world frame is gravity aligned
 * but its heading is whatever direction the phone happened to be facing when the
 * session started. So a map that round-tripped perfectly still appears rotated
 * about the vertical and displaced, every single time, and that is stage 3's
 * problem rather than this file's.
 *
 * Printing this on both sides of the round trip separates the two questions for
 * good:
 *
 *   digest equal      the bytes came back exactly. Anything wrong on screen is
 *                     placement, not serialisation.
 *   digest different  the format is losing or reordering something, and the
 *                     bounds below say which axis.
 *
 * The digest is order independent -- chunk hashes summed, not chained -- because
 * the chunks live in an unordered_map whose iteration order is not the same
 * between two runs of the same program. Chaining them would make this report a
 * difference on every load and be worse than useless.
 *
 * The bounds are of OBSERVED voxels, not of allocated chunks, and in metres in
 * the map's own frame. That is what makes an axis swap visible: a room that is
 * wide in x and short in y comes back the other way round, and no amount of
 * looking at a dark room through a phone would have told you that.
 * */
struct Fingerprint {
    uint64_t digest = 0;
    uint64_t observedVoxels = 0;
    float min[3] = {0.0f, 0.0f, 0.0f};
    float max[3] = {0.0f, 0.0f, 0.0f};
};

uint64_t FnvAppend(uint64_t hash, const void* data, size_t bytes) {
    const auto* source = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= source[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

/**
 * Hashes and measures `ids` as they stand in memory.
 *
 * Hashing the RAW float bytes, which is exact rather than approximate because
 * the format writes those same bytes: a value that survives the round trip
 * survives it bit for bit, so there is no tolerance to choose and no way for a
 * near miss to pass.
 * */
Fingerprint FingerprintOf(const chisel::ChunkManager& chunks,
                          const std::vector<chisel::ChunkID>& ids, int32_t chunkVoxels,
                          float voxelMetres) {
    Fingerprint print;
    bool anyObserved = false;
    const size_t voxelsPerChunk = static_cast<size_t>(chunkVoxels) *
                                  static_cast<size_t>(chunkVoxels) *
                                  static_cast<size_t>(chunkVoxels);

    for (const chisel::ChunkID& id : ids) {
        if (!chunks.HasChunk(id)) {
            continue;
        }
        const chisel::ChunkPtr chunk = chunks.GetChunk(id);
        if (chunk == nullptr || !chunk->HasVoxels()) {
            continue;
        }

        const int32_t coordinates[3] = {id.x(), id.y(), id.z()};
        uint64_t hash = 14695981039346656037ull;
        hash = FnvAppend(hash, coordinates, sizeof(coordinates));

        const std::vector<chisel::DistVoxel>& voxels = chunk->GetVoxels();
        const std::vector<chisel::ColorVoxel>& colors = chunk->GetColorVoxels();
        const bool hasColor = colors.size() == voxelsPerChunk;

        for (size_t i = 0; i < voxelsPerChunk; ++i) {
            const float sdf = voxels[i].GetSDF();
            const float weight = voxels[i].GetWeight();
            hash = FnvAppend(hash, &sdf, sizeof(sdf));
            hash = FnvAppend(hash, &weight, sizeof(weight));
            if (hasColor) {
                const uint8_t rgba[4] = {colors[i].GetRed(), colors[i].GetGreen(),
                                         colors[i].GetBlue(), colors[i].GetWeight()};
                hash = FnvAppend(hash, rgba, sizeof(rgba));
            }

            if (weight <= 0.0f) {
                continue;
            }
            // Linear index back to local coordinates. The same decomposition
            // Chunk::GetVoxelID does, read backwards: id = (z * ny + y) * nx + x.
            const auto n = static_cast<size_t>(chunkVoxels);
            const size_t lx = i % n;
            const size_t ly = (i / n) % n;
            const size_t lz = i / (n * n);
            const float centre[3] = {
                    (static_cast<float>(id.x()) * chunkVoxels + lx + 0.5f) * voxelMetres,
                    (static_cast<float>(id.y()) * chunkVoxels + ly + 0.5f) * voxelMetres,
                    (static_cast<float>(id.z()) * chunkVoxels + lz + 0.5f) * voxelMetres,
            };
            for (int axis = 0; axis < 3; ++axis) {
                if (!anyObserved) {
                    print.min[axis] = centre[axis];
                    print.max[axis] = centre[axis];
                } else {
                    print.min[axis] = std::min(print.min[axis], centre[axis]);
                    print.max[axis] = std::max(print.max[axis], centre[axis]);
                }
            }
            anyObserved = true;
            ++print.observedVoxels;
        }

        // Summed, not chained. See the struct's comment.
        print.digest += hash;
    }
    return print;
}

/** One line, phrased so the two sides of a round trip can be diffed by eye. */
void LogFingerprint(const char* what, const std::string& name, const Fingerprint& print,
                    size_t chunkCount) {
    __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "RECONPROBE map fingerprint %s \"%s\": digest %016llx, %zu chunks, %llu observed "
            "voxels, bounds x[%.2f, %.2f] y[%.2f, %.2f] z[%.2f, %.2f] m in ANCHOR space. "
            "Compare with the other side of the round trip: equal digests mean the bytes came "
            "back exactly, and anything wrong on screen is then PLACEMENT -- a loaded map lands "
            "in this session's anchor frame, which differs from the one it was saved in by an "
            "arbitrary yaw and offset, because ARCore's heading is set by wherever the phone was "
            "pointing at session start. Different digests mean the format is at fault, and the "
            "bounds say which axis.",
            what, name.c_str(), static_cast<unsigned long long>(print.digest), chunkCount,
            static_cast<unsigned long long>(print.observedVoxels), print.min[0], print.max[0],
            print.min[1], print.max[1], print.min[2], print.max[2]);
}

/** True if the chunk has at least one voxel anybody has ever observed. */
bool HoldsSomething(const chisel::Chunk& chunk) {
    for (const chisel::DistVoxel& voxel : chunk.GetVoxels()) {
        if (voxel.GetWeight() > 0.0f) {
            return true;
        }
    }
    return false;
}

} // namespace

bool Save(const std::string& path, const std::string& name, std::string& error) {
    Reconstruction* reconstruction = reconstruction_holder::Get();
    if (reconstruction == nullptr) {
        error = "there is no reconstruction to save";
        return false;
    }

    const Config& config = reconstruction->config();
    const chisel::ChunkManager& chunks =
            detail::Access::ChiselOf(*reconstruction).GetChunkManager();
    const size_t voxelsPerChunk = static_cast<size_t>(config.chunkVoxels) *
                                  static_cast<size_t>(config.chunkVoxels) *
                                  static_cast<size_t>(config.chunkVoxels);

    // Which chunks are worth writing, decided BEFORE the file is opened so the
    // count can go in the header and a scan with nothing in it never creates a
    // file at all.
    //
    // "Holds something" is about OBSERVATION, not about surface. A chunk full of
    // voxels the sensor has seen through carries the evidence that there is
    // nothing there, which is what stops a reloaded map from re-growing geometry
    // that was carved away. Chunks the frustum walk allocated and never reached
    // carry nothing and are the ones dropped here.
    std::vector<chisel::ChunkID> toWrite;
    toWrite.reserve(chunks.GetChunks().size());
    for (const auto& entry : chunks.GetChunks()) {
        if (entry.second != nullptr && entry.second->HasVoxels() &&
            HoldsSomething(*entry.second)) {
            toWrite.push_back(entry.first);
        }
    }
    if (toWrite.empty()) {
        error = "nothing has been scanned yet";
        return false;
    }

    // Written beside the real file and renamed at the end. An interrupted save
    // then leaves a .part behind instead of a truncated map where a good one
    // used to be, and a directory listing on another thread never sees a file
    // that is half a room.
    const std::string temporaryPath = path + ".part";
    FilePtr file(std::fopen(temporaryPath.c_str(), "wb"));
    if (file == nullptr) {
        error = "could not open " + temporaryPath + " for writing";
        return false;
    }

    const bool withColor = config.colorEnabled;
    const uint64_t bytesPerChunk =
            static_cast<uint64_t>(sizeof(int32_t) * 3) +
            static_cast<uint64_t>(voxelsPerChunk) * (withColor ? 12u : 8u);
    const uint64_t voxelBytes = bytesPerChunk * toWrite.size();

    if (!WriteHeader(file.get(), config, static_cast<uint32_t>(toWrite.size()), voxelBytes)) {
        error = "could not write the map header";
        std::remove(temporaryPath.c_str());
        return false;
    }

    // Planes, reused across chunks so the loop allocates nothing. See the note
    // above DeflateWriter on why the voxels are not written as they are stored.
    std::vector<float> sdf(voxelsPerChunk);
    std::vector<float> weight(voxelsPerChunk);
    std::vector<uint8_t> color(withColor ? voxelsPerChunk * 4 : 0);

    const auto began = std::chrono::steady_clock::now();
    bool wrote = true;
    {
        DeflateWriter writer(file.get());
        if (!writer.ok()) {
            error = "could not start the compressor";
            std::remove(temporaryPath.c_str());
            return false;
        }

        for (const chisel::ChunkID& id : toWrite) {
            // By value: ChunkManager hands out a shared_ptr copy rather than a
            // reference into its map. One atomic increment per chunk, once per
            // save.
            const chisel::ChunkPtr chunk = chunks.GetChunk(id);
            const int32_t coordinates[3] = {id.x(), id.y(), id.z()};
            if (!writer.Write(coordinates, sizeof(coordinates))) {
                wrote = false;
                break;
            }

            const std::vector<chisel::DistVoxel>& voxels = chunk->GetVoxels();
            for (size_t i = 0; i < voxelsPerChunk; ++i) {
                sdf[i] = voxels[i].GetSDF();
                weight[i] = voxels[i].GetWeight();
            }
            if (!writer.Write(sdf.data(), sdf.size() * sizeof(float)) ||
                !writer.Write(weight.data(), weight.size() * sizeof(float))) {
                wrote = false;
                break;
            }

            if (withColor) {
                // A chunk created while colour was off has an empty colour
                // array, and the config cannot be flipped on a live
                // reconstruction (see Config::colorEnabled), so this can only
                // be a chunk from a build that predates the flag. Zeros mean
                // "no colour evidence", which is exactly what it has.
                const std::vector<chisel::ColorVoxel>& colors = chunk->GetColorVoxels();
                if (colors.size() == voxelsPerChunk) {
                    for (size_t i = 0; i < voxelsPerChunk; ++i) {
                        color[i * 4 + 0] = colors[i].GetRed();
                        color[i * 4 + 1] = colors[i].GetGreen();
                        color[i * 4 + 2] = colors[i].GetBlue();
                        color[i * 4 + 3] = colors[i].GetWeight();
                    }
                } else {
                    std::fill(color.begin(), color.end(), uint8_t{0});
                }
                if (!writer.Write(color.data(), color.size())) {
                    wrote = false;
                    break;
                }
            }
        }

        if (wrote && !writer.Finish()) {
            wrote = false;
        }
        if (wrote) {
            const uint64_t compressed = writer.compressedBytes();
            const double millis =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - began)
                            .count() /
                    1000.0;
            __android_log_print(
                    ANDROID_LOG_INFO, kLogTag,
                    "RECONPROBE saved \"%s\": %zu of %zu chunks (%zu held nothing), %.1f MiB of "
                    "voxels to %.1f MiB compressed, %.1fx, in %.0f ms. This runs on the render "
                    "thread, so the milliseconds are frames the camera image did not move.",
                    name.c_str(), toWrite.size(), chunks.GetChunks().size(),
                    chunks.GetChunks().size() - toWrite.size(),
                    static_cast<double>(voxelBytes) / (1024.0 * 1024.0),
                    static_cast<double>(compressed) / (1024.0 * 1024.0),
                    compressed > 0 ? static_cast<double>(voxelBytes) /
                                             static_cast<double>(compressed)
                                   : 0.0,
                    millis);
        }
    }

    if (!wrote) {
        error = "writing the voxels failed; the storage may be full";
        file.reset();
        std::remove(temporaryPath.c_str());
        return false;
    }

    // Flushed and closed BEFORE the rename, not after. A rename of a file with
    // bytes still in a stdio buffer publishes a name pointing at a short file.
    if (std::fflush(file.get()) != 0) {
        error = "could not flush the map to storage";
        file.reset();
        std::remove(temporaryPath.c_str());
        return false;
    }
    file.reset();

    // POSIX rename replaces the destination atomically, which is what makes an
    // overwrite of an existing map safe: the old one is intact until the new one
    // is complete, and there is no moment where neither exists.
    if (std::rename(temporaryPath.c_str(), path.c_str()) != 0) {
        error = "could not put the map in place";
        std::remove(temporaryPath.c_str());
        return false;
    }

    // After the rename, so the line in the log describes a map that exists.
    LogFingerprint("after saving", name,
                   FingerprintOf(chunks, toWrite, config.chunkVoxels, config.voxelMetres),
                   toWrite.size());
    LogShape("of the map just saved", DescribeShape(*reconstruction));

    SetOpenName(name);
    return true;
}

bool Load(const std::string& path, const std::string& name, std::string& error) {
    Reconstruction* reconstruction = reconstruction_holder::Get();
    if (reconstruction == nullptr) {
        error = "there is no reconstruction to load into";
        return false;
    }

    FilePtr file(std::fopen(path.c_str(), "rb"));
    if (file == nullptr) {
        error = "could not open the map";
        return false;
    }

    FileHeader header{};
    if (std::fread(&header, sizeof(header), 1, file.get()) != 1) {
        error = "the map is too short to have a header";
        return false;
    }
    if (std::memcmp(header.magic, kMagic, sizeof(kMagic)) != 0) {
        error = "that file is not a Putorana map";
        return false;
    }
    if (header.version != kFormatVersion) {
        error = "the map was written by format version " + std::to_string(header.version) +
                "; this build reads version " + std::to_string(kFormatVersion);
        return false;
    }
    if (header.frame != kFrameAnchor) {
        error = "the map is in an unknown coordinate frame (" +
                std::to_string(header.frame) + ")";
        return false;
    }

    const Config& config = reconstruction->config();
    if (header.chunkVoxels != config.chunkVoxels) {
        error = "the map has " + std::to_string(header.chunkVoxels) +
                " voxels per chunk edge; this reconstruction uses " +
                std::to_string(config.chunkVoxels);
        return false;
    }
    // Exact-ish rather than exact: the number went through a float on the way
    // out and comes back bit identical, so anything past this tolerance is a
    // genuinely different resolution rather than rounding. Reported in
    // centimetres because that is how the difference reads to a person.
    if (std::fabs(header.voxelMetres - config.voxelMetres) > 1e-6f) {
        char message[160];
        std::snprintf(message, sizeof(message),
                      "the map was built at %.1f cm voxels; this reconstruction uses %.1f cm",
                      header.voxelMetres * 100.0f, config.voxelMetres * 100.0f);
        error = message;
        return false;
    }
    if (header.chunkVoxels <= 0 || header.chunkVoxels > kMaxChunkVoxels) {
        error = "the map's chunk size is out of range";
        return false;
    }

    const bool fileHasColor = (header.flags & kFlagColor) != 0;
    if (fileHasColor != config.colorEnabled) {
        // Survivable both ways, which is why this is a log line and not a
        // refusal. A colourless map loads into a colour build as geometry with
        // zero colour weight, which is precisely the state the shader already
        // draws with the flat fallback; a colour map loading into a colourless
        // build has its colour bytes read and dropped.
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "map \"%s\" %s colour and this build %s; loading anyway",
                            name.c_str(), fileHasColor ? "has" : "has no",
                            config.colorEnabled ? "wants it" : "does not");
    }

    __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "RECONPROBE loading \"%s\": %u chunks at %.1f cm, gravity (%.2f, %.2f, %.2f) in "
            "anchor space. It was built with truncation |%.3g d^2 + %.3g d + %.3g| * %.3g, "
            "max weight %.0f, carving %s, depth [%.2f, %.2f] m -- recorded, not applied: this "
            "build keeps its own integration policy from here on.",
            name.c_str(), header.chunkCount, header.voxelMetres * 100.0f, header.gravity[0],
            header.gravity[1], header.gravity[2], header.truncationQuadratic,
            header.truncationLinear, header.truncationConstant, header.truncationScale,
            header.maxWeight, (header.flags & kFlagCarving) != 0 ? "on" : "off",
            header.nearPlane, header.farPlane);

    const size_t voxelsPerChunk = static_cast<size_t>(header.chunkVoxels) *
                                  static_cast<size_t>(header.chunkVoxels) *
                                  static_cast<size_t>(header.chunkVoxels);

    InflateReader reader(file.get());
    if (!reader.ok()) {
        error = "could not start the decompressor";
        return false;
    }

    std::vector<float> sdf(voxelsPerChunk);
    std::vector<float> weight(voxelsPerChunk);
    std::vector<uint8_t> color(fileHasColor ? voxelsPerChunk * 4 : 0);

    // The live scan, described BEFORE it is thrown away, because it is the query
    // relocalisation will match against the map about to arrive. Only a log line
    // today; the point of putting it here now is that the two shapes appear
    // side by side in one logcat, from one real room, which is the measurement
    // the matching stage has to be designed against.
    LogShape("of the live scan, the QUERY", DescribeShape(*reconstruction));

    // --- the point of no return -------------------------------------------
    //
    // Everything that can be checked has been checked, so the old map goes now.
    // Doing this earlier would mean a rejected file had already destroyed the
    // scan in memory, and the scan in memory is a site visit.
    //
    // A load REPLACES, it does not merge. Every chunk, every voxel and every mesh
    // that existed before this line is discarded, and that is a requirement
    // rather than an implementation detail: the incoming map is expressed against
    // a different anchor, so anything left over would sit at an arbitrary yaw and
    // offset from it and there is no frame in which both are right at once.
    chisel::Chisel& chisel = detail::Access::ChiselOf(*reconstruction);
    chisel.Reset();
    detail::Access::ForgetDerivedState(*reconstruction);

    // Read-only from here. Integrating on top of a loaded map lays a second,
    // yawed copy of the room over it and lets carving erode the first; see
    // recon::capture. Turned off BEFORE the chunks land rather than after, so
    // there is no window in which a frame could be fused into a half-loaded map.
    capture::SetEnabled(false);

    // The incoming map defines a NEW frame, and whatever transform was in force
    // described the relationship between this session's anchor and the map that
    // is being discarded. Carrying it over would place the new map by the old
    // one's alignment, which is a wrong answer that looks like a considered one.
    // Identity means "unaligned", which is the honest starting state until
    // relocalisation says otherwise.
    reconstruction->SetMapFromAnchor(Rigid{});

    chisel::ChunkManager& chunks = chisel.GetMutableChunkManager();
    const auto began = std::chrono::steady_clock::now();

    // Kept only so the fingerprint below walks exactly what arrived, rather than
    // whatever happens to be in the manager by the time it runs.
    std::vector<chisel::ChunkID> loaded;
    loaded.reserve(header.chunkCount);

    for (uint32_t index = 0; index < header.chunkCount; ++index) {
        int32_t coordinates[3];
        if (!reader.Read(coordinates, sizeof(coordinates)) ||
            !reader.Read(sdf.data(), sdf.size() * sizeof(float)) ||
            !reader.Read(weight.data(), weight.size() * sizeof(float)) ||
            (fileHasColor && !reader.Read(color.data(), color.size()))) {
            // Partway through, with the previous map already gone. Nothing can
            // put that back, so the honest outcome is a truncated map plus a
            // message, rather than pretending either that it worked or that
            // nothing happened.
            error = "the map is truncated: " + std::to_string(index) + " of " +
                    std::to_string(header.chunkCount) + " chunks were read";
            __android_log_print(ANDROID_LOG_ERROR, kLogTag, "map \"%s\": %s", name.c_str(),
                                error.c_str());
            SetOpenName(std::string());
            return false;
        }

        const chisel::ChunkID id(coordinates[0], coordinates[1], coordinates[2]);
        chunks.CreateChunk(id);
        const chisel::ChunkPtr chunk = chunks.GetChunk(id);

        // Through the accessors rather than a memcpy into the vector, which the
        // write side does do. Not symmetry for its own sake: GetVoxels() is
        // const and there is no mutable whole-array accessor, and casting one
        // in would make this file the only place in the app that reaches past a
        // library's own interface. Four thousand assignments per chunk on a
        // path that runs once per load is not worth that.
        const bool chunkHasColor = chunk->HasColors();
        for (size_t i = 0; i < voxelsPerChunk; ++i) {
            const auto voxelId = static_cast<chisel::VoxelID>(i);
            chisel::DistVoxel& voxel = chunk->GetDistVoxelMutable(voxelId);
            voxel.SetSDF(sdf[i]);
            voxel.SetWeight(weight[i]);

            if (fileHasColor && chunkHasColor) {
                chisel::ColorVoxel& colorVoxel = chunk->GetColorVoxelMutable(voxelId);
                colorVoxel.SetRed(color[i * 4 + 0]);
                colorVoxel.SetGreen(color[i * 4 + 1]);
                colorVoxel.SetBlue(color[i * 4 + 2]);
                colorVoxel.SetWeight(color[i * 4 + 3]);
            }
        }

        // Into Chisel's own dirty set and NOT into the remesh queue inside
        // Reconstruction. The queue is a cycle that gets drained and refilled
        // from this set, and MarkAllDirty clears it -- which is exactly what the
        // world rebuild after this load is about to do. Marks put here survive
        // that and are picked up by the next Remesh.
        chisel.GetMutableMeshesToUpdate()[id] = true;
        loaded.push_back(id);
    }

    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "RECONPROBE loaded \"%s\": %u chunks in %.0f ms. They are marked dirty, "
                        "not meshed: marching cubes runs at the usual per-frame budget, so the "
                        "room appears over the next second rather than in one stalled frame.",
                        name.c_str(), header.chunkCount,
                        std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - began)
                                        .count() /
                                1000.0);

    LogFingerprint("after loading", name,
                   FingerprintOf(chunks, loaded, header.chunkVoxels, header.voxelMetres),
                   loaded.size());
    // The other half of the pair. Its wall samples will read 0: nothing has been
    // meshed yet at this point, which is the split MapShape.h documents.
    LogShape("of the map just loaded, the TARGET", DescribeShape(*reconstruction));

    SetOpenName(name);
    return true;
}

std::string OpenName() {
    std::lock_guard<std::mutex> lock(g_openMutex);
    return g_openName;
}

void Forget(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_openMutex);
    if (g_openName == name) {
        g_openName.clear();
    }
}

} // namespace putorana::recon::map_store
