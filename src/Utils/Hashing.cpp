#include "Utils/Hashing.hpp"
#include "CustomJSONData.hpp"
#include "Utils/Cache.hpp"
#include "Utils/File.hpp"
#include "logging.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <dirent.h>

using namespace GlobalNamespace;

namespace {

struct ScopedFile {
    FILE* fp{nullptr};
    ScopedFile(char const* path, char const* mode) noexcept : fp(std::fopen(path, mode)) {}
    ~ScopedFile() { if (fp) std::fclose(fp); }
    explicit operator bool() const noexcept { return fp != nullptr; }
    ScopedFile(ScopedFile const&) = delete;
    ScopedFile& operator=(ScopedFile const&) = delete;
};

struct ScopedDir {
    DIR* dir{nullptr};
    explicit ScopedDir(char const* path) noexcept : dir(::opendir(path)) {}
    ~ScopedDir() { if (dir) ::closedir(dir); }
    explicit operator bool() const noexcept { return dir != nullptr; }
    ScopedDir(ScopedDir const&) = delete;
    ScopedDir& operator=(ScopedDir const&) = delete;
};

// Self-contained FIPS 180-4 SHA-1 implementation (zero external library deps,
// streaming 32 KB buffer with S_ISREG, ferror(), and pre/post fstat snapshot consistency).
class FastSHA1 {
public:
    FastSHA1() { Reset(); }

    void Reset() {
        h_[0] = 0x67452301u;
        h_[1] = 0xEFCDAB89u;
        h_[2] = 0x98BADCFEu;
        h_[3] = 0x10325476u;
        h_[4] = 0xC3D2E1F0u;
        totalBytes_ = 0;
        bufLen_ = 0;
    }

    void Update(uint8_t const* data, size_t len) {
        if (len == 0) return;
        totalBytes_ += len;
        size_t i = 0;
        if (bufLen_ > 0) {
            size_t take = std::min(len, 64 - bufLen_);
            std::memcpy(buf_ + bufLen_, data, take);
            bufLen_ += take;
            i += take;
            if (bufLen_ == 64) {
                ProcessBlock(buf_);
                bufLen_ = 0;
            }
        }
        while (i + 64 <= len) {
            ProcessBlock(data + i);
            i += 64;
        }
        if (i < len) {
            bufLen_ = len - i;
            std::memcpy(buf_, data + i, bufLen_);
        }
    }

    bool UpdateFile(std::filesystem::path const& path,
                    struct stat* outObservedSt = nullptr,
                    bool* outFileChangedOrMissing = nullptr) {
        if (outFileChangedOrMissing) *outFileChangedOrMissing = false;
        errno = 0;
        ScopedFile f(path.c_str(), "rb");
        if (!f) {
            if (outFileChangedOrMissing && (errno == ENOENT || errno == ENOTDIR)) {
                *outFileChangedOrMissing = true;
            }
            return false;
        }

        struct stat stBefore{};
        if (::fstat(::fileno(f.fp), &stBefore) != 0) {
            return false;
        }
        if (!S_ISREG(stBefore.st_mode) || stBefore.st_size < 0) {
            if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
            return false;
        }

        uint64_t bytesRead = 0;
        uint8_t chunk[32768];
        while (true) {
            size_t n = std::fread(chunk, 1, sizeof(chunk), f.fp);
            if (n > 0) {
                Update(chunk, n);
                bytesRead += n;
            }
            if (n < sizeof(chunk)) {
                if (std::ferror(f.fp) != 0) {
                    return false;
                }
                break;
            }
        }

        // Verify the file was not concurrently truncated, extended, or rewritten mid-hash.
        struct stat stAfter{};
        if (::fstat(::fileno(f.fp), &stAfter) != 0) {
            return false;
        }
        if (bytesRead != static_cast<uint64_t>(stBefore.st_size) ||
            stAfter.st_size != stBefore.st_size ||
            stAfter.st_mtim.tv_sec != stBefore.st_mtim.tv_sec ||
            stAfter.st_mtim.tv_nsec != stBefore.st_mtim.tv_nsec) {
            if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
            return false;
        }
        if (outObservedSt) {
            *outObservedSt = stBefore;
        }
        return true;
    }

    std::string FinalHexUpper() {
        uint64_t totalBits = totalBytes_ * 8ULL;
        uint8_t pad = 0x80;
        Update(&pad, 1);
        uint8_t zero = 0x00;
        while (bufLen_ != 56) {
            Update(&zero, 1);
        }
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) {
            lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - i * 8)) & 0xFFu);
        }
        Update(lenBytes, 8);

        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string hex;
        hex.resize(40);
        for (int i = 0; i < 5; ++i) {
            uint32_t v = h_[i];
            for (int j = 0; j < 8; ++j) {
                hex[i * 8 + j] = kHex[(v >> (28 - j * 4)) & 0xFu];
            }
        }
        return hex;
    }

private:
    static inline uint32_t RotL(uint32_t x, unsigned n) {
        return (x << n) | (x >> (32 - n));
    }

    void ProcessBlock(uint8_t const* block) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   (static_cast<uint32_t>(block[i * 4 + 3]));
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = RotL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            uint32_t temp = RotL(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = RotL(b, 30);
            b = a;
            a = temp;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
    }

    uint32_t h_[5];
    uint64_t totalBytes_{0};
    uint8_t buf_[64];
    size_t bufLen_{0};
};

inline void FnvMixBytes(uint64_t& h, void const* data, size_t len) {
    auto const* p = static_cast<uint8_t const*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
}

struct DirHashEntry {
    std::string relName;
    uint64_t size;
    int64_t mtimeSec;
    int64_t mtimeNsec;
};

bool VerifyHashedDepStamp(SongCore::Utils::FastLoadContext& ctx, std::string const& relName, struct stat const& observedSt) {
    for (auto const& dep : ctx.depFiles) {
        if (dep.relPath == relName) {
            if (observedSt.st_mtim.tv_sec != dep.mtimeSec ||
                observedSt.st_mtim.tv_nsec != dep.mtimeNsec ||
                static_cast<uint64_t>(observedSt.st_size) != dep.size) {
                ctx.depStampMismatch = true;
                return false;
            }
            return true;
        }
    }
    ctx.depStampMismatch = true;
    return false;
}

void CollectDirHashEntries(std::string const& absDir, std::string const& relPrefix,
                           int depth, std::vector<DirHashEntry>& out, bool& outIoError) {
    if (depth > 16) {
        outIoError = true;
        return;
    }
    ScopedDir d(absDir.c_str());
    if (!d) {
        outIoError = true;
        return;
    }

    std::string base = absDir;
    if (!base.empty() && base.back() != '/') base.push_back('/');

    while (true) {
        errno = 0;
        struct dirent* ent = ::readdir(d.dir);
        if (!ent) {
            if (errno != 0) outIoError = true;
            break;
        }

        char const* name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        std::string full = base + name;
        std::string rel = relPrefix.empty() ? std::string(name) : (relPrefix + "/" + name);

        struct stat lst{};
        if (::lstat(full.c_str(), &lst) != 0) {
            outIoError = true;
            continue;
        }

        // Skip all symlinks cleanly (both file and directory symlinks).
        if (S_ISLNK(lst.st_mode)) continue;

        if (S_ISDIR(lst.st_mode)) {
            CollectDirHashEntries(full, rel, depth + 1, out, outIoError);
            continue;
        }

        if (!S_ISREG(lst.st_mode)) continue;

        out.push_back({
            std::move(rel),
            static_cast<uint64_t>(lst.st_size),
            static_cast<int64_t>(lst.st_mtim.tv_sec),
            static_cast<int64_t>(lst.st_mtim.tv_nsec),
        });
    }
}

}  // namespace

namespace SongCore::Utils {
    std::optional<std::string> GetCustomLevelHash(std::filesystem::path const& levelPath, SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* saveData) {
        if (!saveData) return std::nullopt;

        std::string pathStr = levelPath.string();
        auto& ctx = GetFastLoadContext();
        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);

        std::optional<CachedSongData> cacheData;
        if (!managedByLoader && !ctx.bypassCache) {
            cacheData = GetCachedInfo(levelPath);
            if (!cacheData.has_value()) return std::nullopt;
            if (cacheData->sha1.has_value()) return *cacheData->sha1;
        }

        FastSHA1 sha1;
        if (managedByLoader && !ctx.rawInfoView.empty()) {
            sha1.Update(reinterpret_cast<uint8_t const*>(ctx.rawInfoView.data()), ctx.rawInfoView.size());
        } else {
            std::filesystem::path infoPath;
            if (!ResolveSongFile(levelPath, "info.dat", infoPath) || !IsRegularFile(infoPath)) {
                if (!ResolveSongFile(levelPath, "Info.dat", infoPath) || !IsRegularFile(infoPath)) {
                    return std::nullopt;
                }
            }
            if (!sha1.UpdateFile(infoPath)) return std::nullopt;
        }

        if (saveData->difficultyBeatmapSets) {
            for (auto val : saveData->difficultyBeatmapSets) {
                if (!val) continue;
                auto difficultyBeatmaps = val->difficultyBeatmaps;
                if (!difficultyBeatmaps) continue;
                for (auto difficultyBeatmap : difficultyBeatmaps) {
                    if (!difficultyBeatmap) continue;
                    std::string fileName = difficultyBeatmap->beatmapFilename
                        ? static_cast<std::string>(difficultyBeatmap->beatmapFilename)
                        : std::string();
                    std::filesystem::path diffPath;
                    struct stat observedSt{};
                    bool fileChangedOrMissing = false;
                    if (!ResolveSongFile(levelPath, fileName, diffPath)) {
                        if (managedByLoader) ctx.depStampMismatch = true;
                        ERROR("GetCustomLevelHash rejected invalid diff filename '{}' in '{}'", fileName, pathStr);
                        return std::nullopt;
                    }
                    if (!sha1.UpdateFile(diffPath, &observedSt, &fileChangedOrMissing)) {
                        if (managedByLoader && fileChangedOrMissing) ctx.depStampMismatch = true;
                        ERROR("GetCustomLevelHash failed reading diff file '{}' in '{}'", fileName, pathStr);
                        return std::nullopt;
                    }
                    if (managedByLoader && !VerifyHashedDepStamp(ctx, fileName, observedSt)) {
                        WARNING("GetCustomLevelHash detected concurrent modification of diff '{}' in '{}'", fileName, pathStr);
                        return std::nullopt;
                    }
                }
            }
        }

        std::string hashHex = sha1.FinalHexUpper();
        if (cacheData.has_value()) {
            cacheData->sha1 = hashHex;
            SetCachedInfo(levelPath, *cacheData);
        }
        return hashHex;
    }

    std::optional<std::string> GetCustomLevelHash(std::filesystem::path const& levelPath, SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) {
        if (!saveData) return std::nullopt;

        std::string pathStr = levelPath.string();
        auto& ctx = GetFastLoadContext();
        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);

        std::optional<CachedSongData> cacheData;
        if (!managedByLoader && !ctx.bypassCache) {
            cacheData = GetCachedInfo(levelPath);
            if (!cacheData.has_value()) return std::nullopt;
            if (cacheData->sha1.has_value()) return *cacheData->sha1;
        }

        FastSHA1 sha1;
        if (managedByLoader && !ctx.rawInfoView.empty()) {
            sha1.Update(reinterpret_cast<uint8_t const*>(ctx.rawInfoView.data()), ctx.rawInfoView.size());
        } else {
            std::filesystem::path infoPath;
            if (!ResolveSongFile(levelPath, "info.dat", infoPath) || !IsRegularFile(infoPath)) {
                if (!ResolveSongFile(levelPath, "Info.dat", infoPath) || !IsRegularFile(infoPath)) {
                    return std::nullopt;
                }
            }
            if (!sha1.UpdateFile(infoPath)) return std::nullopt;
        }

        std::string audioFileName = saveData->audio.audioDataFilename
            ? static_cast<std::string>(saveData->audio.audioDataFilename)
            : std::string();
        std::filesystem::path audioPath;
        struct stat audioObservedSt{};
        bool audioChangedOrMissing = false;
        if (!ResolveSongFile(levelPath, audioFileName, audioPath)) {
            if (managedByLoader) ctx.depStampMismatch = true;
            ERROR("GetCustomLevelHash rejected invalid V4 audioData filename '{}' in '{}'", audioFileName, pathStr);
            return std::nullopt;
        }
        if (!sha1.UpdateFile(audioPath, &audioObservedSt, &audioChangedOrMissing)) {
            if (managedByLoader && audioChangedOrMissing) ctx.depStampMismatch = true;
            ERROR("GetCustomLevelHash failed reading V4 audioData '{}' in '{}'", audioFileName, pathStr);
            return std::nullopt;
        }
        if (managedByLoader && !VerifyHashedDepStamp(ctx, audioFileName, audioObservedSt)) {
            WARNING("GetCustomLevelHash detected concurrent modification of V4 audioData '{}' in '{}'", audioFileName, pathStr);
            return std::nullopt;
        }

        if (saveData->difficultyBeatmaps) {
            for (auto val : saveData->difficultyBeatmaps) {
                if (!val) continue;

                std::string diffName = val->beatmapDataFilename
                    ? static_cast<std::string>(val->beatmapDataFilename)
                    : std::string();
                std::filesystem::path diffPath;
                struct stat diffObservedSt{};
                bool diffChangedOrMissing = false;
                if (!ResolveSongFile(levelPath, diffName, diffPath)) {
                    if (managedByLoader) ctx.depStampMismatch = true;
                    ERROR("GetCustomLevelHash rejected invalid V4 diff filename '{}' in '{}'", diffName, pathStr);
                    return std::nullopt;
                }
                if (!sha1.UpdateFile(diffPath, &diffObservedSt, &diffChangedOrMissing)) {
                    if (managedByLoader && diffChangedOrMissing) ctx.depStampMismatch = true;
                    ERROR("GetCustomLevelHash failed reading V4 diff '{}' in '{}'", diffName, pathStr);
                    return std::nullopt;
                }
                if (managedByLoader && !VerifyHashedDepStamp(ctx, diffName, diffObservedSt)) {
                    WARNING("GetCustomLevelHash detected concurrent modification of V4 diff '{}' in '{}'", diffName, pathStr);
                    return std::nullopt;
                }

                std::string lightName = val->lightshowDataFilename
                    ? static_cast<std::string>(val->lightshowDataFilename)
                    : std::string();
                if (!lightName.empty()) {
                    std::filesystem::path lightPath;
                    struct stat lightObservedSt{};
                    bool lightChangedOrMissing = false;
                    if (!ResolveSongFile(levelPath, lightName, lightPath)) {
                        if (managedByLoader) ctx.depStampMismatch = true;
                        ERROR("GetCustomLevelHash rejected invalid V4 lightshow filename '{}' in '{}'", lightName, pathStr);
                        return std::nullopt;
                    }
                    if (!sha1.UpdateFile(lightPath, &lightObservedSt, &lightChangedOrMissing)) {
                        if (managedByLoader && lightChangedOrMissing) ctx.depStampMismatch = true;
                        ERROR("GetCustomLevelHash failed reading V4 lightshow '{}' in '{}'", lightName, pathStr);
                        return std::nullopt;
                    }
                    if (managedByLoader && !VerifyHashedDepStamp(ctx, lightName, lightObservedSt)) {
                        WARNING("GetCustomLevelHash detected concurrent modification of V4 lightshow '{}' in '{}'", lightName, pathStr);
                        return std::nullopt;
                    }
                }
            }
        }

        std::string hashHex = sha1.FinalHexUpper();
        if (cacheData.has_value()) {
            cacheData->sha1 = hashHex;
            SetCachedInfo(levelPath, *cacheData);
        }
        return hashHex;
    }

    std::optional<int> GetDirectoryHash(std::filesystem::path const& directoryPath) {
        struct stat rootSt{};
        if (::stat(directoryPath.c_str(), &rootSt) != 0 || !S_ISDIR(rootSt.st_mode)) {
            return std::nullopt;
        }

        std::vector<DirHashEntry> entries;
        bool ioError = false;
        CollectDirHashEntries(directoryPath.string(), "", 0, entries, ioError);
        if (ioError || entries.empty()) return std::nullopt;

        std::sort(entries.begin(), entries.end(), [](DirHashEntry const& a, DirHashEntry const& b) {
            return a.relName < b.relName;
        });

        uint64_t h = 14695981039346656037ULL;
        for (auto const& e : entries) {
            FnvMixBytes(h, e.relName.data(), e.relName.size());
            uint8_t sep = 0;
            FnvMixBytes(h, &sep, 1);
            FnvMixBytes(h, &e.size, sizeof(e.size));
            FnvMixBytes(h, &e.mtimeSec, sizeof(e.mtimeSec));
            FnvMixBytes(h, &e.mtimeNsec, sizeof(e.mtimeNsec));
        }
        return static_cast<int>(h ^ (h >> 32));
    }
}
