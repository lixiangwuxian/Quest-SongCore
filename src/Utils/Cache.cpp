#include "Utils/Cache.hpp"
#include "Utils/Errors.hpp"
#include "Utils/Hashing.hpp"
#include "Utils/File.hpp"
#include "logging.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>

namespace SongCore::Utils {
    rapidjson::Value CachedSongData::Serialize(rapidjson::Document::AllocatorType& allocator) const {
        rapidjson::Value val;
        val.SetObject();

        val.AddMember("directoryHash", directoryHash, allocator);
        if (sha1.has_value()) val.AddMember("sha1", rapidjson::Value(sha1->c_str(), sha1->size(), allocator), allocator);
        if (songDuration.has_value()) val.AddMember("songDuration", songDuration.value(), allocator);

        return val;
    }

    bool CachedSongData::Deserialize(rapidjson::Value const& value) {
        if (!value.IsObject()) return false;

        bool foundEverything = true;
        auto memberEnd = value.MemberEnd();
        auto directoryHashItr = value.FindMember("directoryHash");
        if (directoryHashItr != memberEnd && directoryHashItr->value.IsInt()) {
            directoryHash = directoryHashItr->value.GetInt();
        } else {
            foundEverything = false;
        }

        auto sha1Itr = value.FindMember("sha1");
        if (sha1Itr != memberEnd && sha1Itr->value.IsString()) {
            sha1 = sha1Itr->value.Get<std::string>();
        }

        auto songDurationItr = value.FindMember("songDuration");
        if (songDurationItr != memberEnd && songDurationItr->value.IsNumber()) {
            double d = songDurationItr->value.GetDouble();
            if (std::isfinite(d) && d >= 0.0 && d <= static_cast<double>(std::numeric_limits<float>::max())) {
                songDuration = static_cast<float>(d);
            }
        }

        return foundEverything;
    }

    namespace {
        constexpr char kFastMagic[4] = {'S', 'C', 'F', 'C'};
        constexpr uint32_t kFastVersion = 4;
        constexpr uint32_t kMaxCacheEntries = 200000u;
        constexpr uint64_t kMaxCacheFileBytes = 128ULL * 1024ULL * 1024ULL;
        constexpr uint32_t kMaxPathLen = 4096u;
        constexpr uint32_t kMaxRawInfoBytes = 8u * 1024u * 1024u;
        constexpr uint32_t kMaxDepFilesPerSong = 512u;
        constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
        constexpr uint64_t kFnvPrime = 1099511628211ULL;

        std::shared_mutex _cacheMutex;
        std::mutex _saveFileMutex;
        std::unordered_map<std::string, CachedSongData> _cachedSongData;
        std::unordered_map<std::string, std::shared_ptr<FastCachedSong const>> _fastCache;
        std::atomic<bool> _fastDirty{false};
        // Protected by _cacheMutex (unique_lock on advance/writes, shared_lock on checks).
        uint64_t _cacheEpoch{0};

        std::filesystem::path const _fastCachePath = "/sdcard/ModData/com.beatgames.beatsaber/Mods/SongCore/FastSongCache.bin";
        std::filesystem::path const _fastCacheTmpPath = "/sdcard/ModData/com.beatgames.beatsaber/Mods/SongCore/FastSongCache.bin.tmp";

        // RAII FILE* wrapper ensuring buffers outlive FILE* and handles never leak on throw.
        struct ScopedFile {
            std::vector<char> ioBuf;
            FILE* fp{nullptr};

            explicit ScopedFile(char const* path, char const* mode, size_t bufSize = 64 * 1024) {
                // Allocate stdio buffer BEFORE opening FILE* so std::bad_alloc can never leak a handle.
                if (bufSize > 0) {
                    ioBuf.resize(bufSize);
                }
                fp = std::fopen(path, mode);
                if (fp && !ioBuf.empty()) {
                    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());
                }
            }

            ~ScopedFile() {
                close();
            }

            bool close() noexcept {
                if (!fp) return true;
                FILE* f = fp;
                fp = nullptr;
                return std::fclose(f) == 0;
            }

            explicit operator bool() const noexcept { return fp != nullptr; }
            ScopedFile(ScopedFile const&) = delete;
            ScopedFile& operator=(ScopedFile const&) = delete;
        };

        inline void HashBytes(uint64_t& h, void const* data, size_t len) noexcept {
            auto const* p = static_cast<uint8_t const*>(data);
            for (size_t i = 0; i < len; ++i) {
                h ^= p[i];
                h *= kFnvPrime;
            }
        }

        bool IsValidSha1Hex(std::string const& s) {
            if (s.size() != 40) return false;
            for (unsigned char c : s) {
                if (!std::isxdigit(c)) return false;
            }
            return true;
        }

        bool IsEntrySelfConsistent(FastCachedSong const& e) {
            if (e.path.empty() || e.path.size() > kMaxPathLen) return false;
            if (e.verified != 1) return false;
            if (e.isV4 > 1 || e.infoIsCapitalized > 1) return false;
            if (!IsValidSha1Hex(e.sha1)) return false;
            if (!std::isfinite(e.songDuration) || e.songDuration < 0.0f) return false;
            if (e.rawInfoUtf8.empty() || e.rawInfoUtf8.size() > kMaxRawInfoBytes) return false;
            if (static_cast<uint64_t>(e.rawInfoUtf8.size()) != e.infoSize) return false;
            if (e.depFiles.empty() || e.depFiles.size() > kMaxDepFilesPerSong) return false;
            for (auto const& dep : e.depFiles) {
                if (dep.relPath.empty() || dep.relPath.size() > kMaxPathLen) return false;
                if (dep.relPath.find('\0') != std::string::npos) return false;
            }
            return true;
        }

        bool WriteBytesChecked(FILE* fp, void const* data, size_t len, uint64_t& bytesOut, uint64_t& checksum) {
            // Reserve 8 bytes at the end for the 64-bit integrity trailer.
            if (bytesOut + len + sizeof(uint64_t) > kMaxCacheFileBytes) {
                return false;
            }
            if (len > 0 && std::fwrite(data, 1, len, fp) != len) return false;
            bytesOut += len;
            HashBytes(checksum, data, len);
            return true;
        }

        template <typename T>
        bool WritePodFile(FILE* fp, T const& v, uint64_t& bytesOut, uint64_t& checksum) {
            return WriteBytesChecked(fp, &v, sizeof(T), bytesOut, checksum);
        }

        bool WriteStringFile(FILE* fp, std::string const& s, uint32_t maxLen, uint64_t& bytesOut, uint64_t& checksum) {
            if (s.size() > maxLen) return false;
            uint32_t len = static_cast<uint32_t>(s.size());
            if (!WritePodFile(fp, len, bytesOut, checksum)) return false;
            if (len > 0 && !WriteBytesChecked(fp, s.data(), len, bytesOut, checksum)) return false;
            return true;
        }

        template <typename T>
        bool ReadPodFile(FILE* fp, T& out, uint64_t& checksum) {
            if (std::fread(&out, sizeof(T), 1, fp) != 1) return false;
            HashBytes(checksum, &out, sizeof(T));
            return true;
        }

        bool ReadStringFile(FILE* fp, uint32_t maxLen, std::string& out, uint64_t& checksum) {
            uint32_t len = 0;
            if (!ReadPodFile(fp, len, checksum) || len > maxLen) return false;
            out.resize(len);
            if (len > 0) {
                if (std::fread(out.data(), 1, len, fp) != len) {
                    out.clear();
                    return false;
                }
                HashBytes(checksum, out.data(), len);
            }
            return true;
        }

        bool LoadFastCacheUnlocked() {
            ScopedFile file(_fastCachePath.c_str(), "rb");
            if (!file) return false;

            struct stat st{};
            // Minimum file size: 12-byte header + 8-byte checksum trailer = 20 bytes.
            if (::fstat(::fileno(file.fp), &st) != 0 || !S_ISREG(st.st_mode) ||
                st.st_size < 20 || static_cast<uint64_t>(st.st_size) > kMaxCacheFileBytes) {
                return false;
            }

            uint64_t checksum = kFnvOffsetBasis;

            // Validate fixed 12-byte header BEFORE reserving or reading entries.
            char magic[4]{};
            uint32_t ver = 0;
            uint32_t count = 0;
            if (std::fread(magic, 1, 4, file.fp) != 4) return false;
            HashBytes(checksum, magic, 4);
            if (std::memcmp(magic, kFastMagic, 4) != 0 ||
                !ReadPodFile(file.fp, ver, checksum) || ver != kFastVersion ||
                !ReadPodFile(file.fp, count, checksum) || count > kMaxCacheEntries) {
                return false;
            }

            std::unordered_map<std::string, std::shared_ptr<FastCachedSong const>> loaded;
            loaded.reserve(count);

            for (uint32_t i = 0; i < count; ++i) {
                auto entry = std::make_shared<FastCachedSong>();
                uint32_t depCount = 0;
                if (!ReadStringFile(file.fp, kMaxPathLen, entry->path, checksum) ||
                    !ReadPodFile(file.fp, entry->dirMtimeSec, checksum) ||
                    !ReadPodFile(file.fp, entry->dirMtimeNsec, checksum) ||
                    !ReadPodFile(file.fp, entry->infoMtimeSec, checksum) ||
                    !ReadPodFile(file.fp, entry->infoMtimeNsec, checksum) ||
                    !ReadPodFile(file.fp, entry->infoSize, checksum) ||
                    !ReadPodFile(file.fp, entry->infoIsCapitalized, checksum) ||
                    !ReadPodFile(file.fp, entry->isV4, checksum) ||
                    !ReadPodFile(file.fp, entry->verified, checksum) ||
                    !ReadStringFile(file.fp, 64u, entry->sha1, checksum) ||
                    !ReadPodFile(file.fp, entry->songDuration, checksum) ||
                    !ReadStringFile(file.fp, kMaxRawInfoBytes, entry->rawInfoUtf8, checksum) ||
                    !ReadPodFile(file.fp, depCount, checksum) || depCount > kMaxDepFilesPerSong) {
                    return false;
                }
                entry->depFiles.resize(depCount);
                for (uint32_t d = 0; d < depCount; ++d) {
                    auto& dep = entry->depFiles[d];
                    if (!ReadStringFile(file.fp, kMaxPathLen, dep.relPath, checksum) ||
                        !ReadPodFile(file.fp, dep.mtimeSec, checksum) ||
                        !ReadPodFile(file.fp, dep.mtimeNsec, checksum) ||
                        !ReadPodFile(file.fp, dep.size, checksum)) {
                        return false;
                    }
                }

                if (!IsEntrySelfConsistent(*entry)) {
                    WARNING("FastSongCache.bin contains inconsistent entry '{}'; rejecting cache file", entry->path);
                    return false;
                }
                // Reject duplicate path entries inside the same cache file.
                if (!loaded.emplace(entry->path, std::move(entry)).second) {
                    WARNING("FastSongCache.bin contains duplicate path entry; rejecting cache file");
                    return false;
                }
            }

            // Verify 64-bit integrity checksum trailer AND exact EOF (no trailing garbage).
            uint64_t storedChecksum = 0;
            if (std::fread(&storedChecksum, sizeof(storedChecksum), 1, file.fp) != 1 ||
                storedChecksum != checksum) {
                WARNING("FastSongCache.bin integrity checksum mismatch; ignoring corrupt cache");
                return false;
            }
            if (std::fgetc(file.fp) != EOF || std::ferror(file.fp) != 0) {
                WARNING("FastSongCache.bin has unexpected trailing bytes or read error; ignoring cache");
                return false;
            }

            _fastCache = std::move(loaded);
            return true;
        }

        // Streaming buffered write sharing immutable shared_ptr entries (zero full-cache copy!)
        // and strictly enforcing the exact same entry/size limits as the reader.
        bool SaveFastCacheSnapshot(std::vector<std::shared_ptr<FastCachedSong const>> const& entries,
                                   std::optional<uint64_t> expectedEpoch = std::nullopt) {
            if (entries.size() > kMaxCacheEntries) {
                WARNING("FastSongCache exceeds max entry cap ({} > {}); skipping write",
                        entries.size(), kMaxCacheEntries);
                return false;
            }

            std::error_code dirEc;
            std::filesystem::create_directories(_fastCachePath.parent_path(), dirEc);

            bool ok = true;
            uint64_t totalBytes = 0;
            {
                ScopedFile file(_fastCacheTmpPath.c_str(), "wb");
                if (!file) {
                    WARNING("Failed to open FastSongCache tmp for write");
                    return false;
                }

                uint64_t checksum = kFnvOffsetBasis;
                ok = WriteBytesChecked(file.fp, kFastMagic, 4, totalBytes, checksum);
                ok = ok && WritePodFile(file.fp, kFastVersion, totalBytes, checksum);
                uint32_t count = static_cast<uint32_t>(entries.size());
                ok = ok && WritePodFile(file.fp, count, totalBytes, checksum);

                for (auto const& ptr : entries) {
                    if (!ok || !ptr) { ok = false; break; }
                    auto const& e = *ptr;
                    if (!IsEntrySelfConsistent(e)) { ok = false; break; }
                    uint32_t depCount = static_cast<uint32_t>(e.depFiles.size());
                    ok = ok && WriteStringFile(file.fp, e.path, kMaxPathLen, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.dirMtimeSec, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.dirMtimeNsec, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.infoMtimeSec, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.infoMtimeNsec, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.infoSize, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.infoIsCapitalized, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.isV4, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.verified, totalBytes, checksum);
                    ok = ok && WriteStringFile(file.fp, e.sha1, 64u, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, e.songDuration, totalBytes, checksum);
                    ok = ok && WriteStringFile(file.fp, e.rawInfoUtf8, kMaxRawInfoBytes, totalBytes, checksum);
                    ok = ok && WritePodFile(file.fp, depCount, totalBytes, checksum);
                    for (auto const& dep : e.depFiles) {
                        ok = ok && WriteStringFile(file.fp, dep.relPath, kMaxPathLen, totalBytes, checksum);
                        ok = ok && WritePodFile(file.fp, dep.mtimeSec, totalBytes, checksum);
                        ok = ok && WritePodFile(file.fp, dep.mtimeNsec, totalBytes, checksum);
                        ok = ok && WritePodFile(file.fp, dep.size, totalBytes, checksum);
                    }
                }

                // Append 64-bit integrity checksum trailer.
                if (ok) {
                    if (totalBytes + sizeof(checksum) > kMaxCacheFileBytes ||
                        std::fwrite(&checksum, sizeof(checksum), 1, file.fp) != 1) {
                        ok = false;
                    } else {
                        totalBytes += sizeof(checksum);
                    }
                }

                if (ok && std::fflush(file.fp) != 0) ok = false;
                if (ok && std::ferror(file.fp) != 0) ok = false;
                if (!file.close()) ok = false;
            }

            if (!ok) {
                std::remove(_fastCacheTmpPath.c_str());
                WARNING("Failed writing FastSongCache.bin.tmp (size limit or I/O error); dirty flag preserved");
                return false;
            }

            int renameRes = -1;
            if (expectedEpoch.has_value()) {
                // Hold _cacheMutex shared_lock ACROSS both the epoch verification and POSIX
                // atomic rename() so AdvanceCacheEpoch() (unique_lock) cannot interleave and
                // allow a disposed generation to overwrite a newer generation's cache file.
                std::shared_lock<std::shared_mutex> lock(_cacheMutex);
                if (*expectedEpoch != _cacheEpoch) {
                    std::remove(_fastCacheTmpPath.c_str());
                    return false;
                }
                renameRes = std::rename(_fastCacheTmpPath.c_str(), _fastCachePath.c_str());
            } else {
                renameRes = std::rename(_fastCacheTmpPath.c_str(), _fastCachePath.c_str());
            }

            if (renameRes != 0) {
                std::remove(_fastCacheTmpPath.c_str());
                WARNING("Failed renaming FastSongCache.bin.tmp -> FastSongCache.bin; dirty flag preserved");
                return false;
            }

            INFO("Saved FastSongCache.bin v{} ({} songs, {:.2f} MB)",
                 kFastVersion, entries.size(), static_cast<double>(totalBytes) / (1024.0 * 1024.0));
            return true;
        }
    }  // namespace

    FastLoadContext& GetFastLoadContext() {
        thread_local FastLoadContext ctx;
        return ctx;
    }

    std::optional<CachedSongData> GetCachedInfo(std::filesystem::path const& levelPath) {
        auto dirHashOpt = Utils::GetDirectoryHash(levelPath);
        if (!dirHashOpt.has_value()) {
            WARNING("Can't get cached info for {} because directory hash could not be calculated!", levelPath.string());
            return std::nullopt;
        }

        auto directoryHash = *dirHashOpt;
        std::string key = levelPath.string();
        std::shared_lock<std::shared_mutex> lock(_cacheMutex);
        auto itr = _cachedSongData.find(key);
        if (itr != _cachedSongData.end() && itr->second.directoryHash == directoryHash) return itr->second;
        lock.unlock();

        CachedSongData newCacheEntry;
        newCacheEntry.directoryHash = directoryHash;
        SetCachedInfo(levelPath, newCacheEntry);
        return newCacheEntry;
    }

    void SetCachedInfo(std::filesystem::path const& levelPath, CachedSongData const& newInfo) {
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        _cachedSongData[levelPath.string()] = newInfo;
    }

    void RemoveCachedInfo(std::filesystem::path const& levelPath) {
        std::string key = levelPath.string();
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        _cachedSongData.erase(key);
        if (_fastCache.erase(key) > 0) {
            _fastDirty.store(true, std::memory_order_release);
        }
    }

    void ClearSongInfoCache() {
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        _cachedSongData.clear();
        _fastCache.clear();
        _fastDirty.store(true, std::memory_order_release);
    }

    bool HasFastCacheEntry(std::string const& levelPath) {
        std::shared_lock<std::shared_mutex> lock(_cacheMutex);
        return _fastCache.find(levelPath) != _fastCache.end();
    }

    bool IsFastCacheDirUnchanged(std::string const& levelPath) {
        int64_t expectedSec = 0;
        int64_t expectedNsec = 0;
        {
            std::shared_lock<std::shared_mutex> lock(_cacheMutex);
            auto itr = _fastCache.find(levelPath);
            if (itr == _fastCache.end() || !itr->second) return false;
            expectedSec = itr->second->dirMtimeSec;
            expectedNsec = itr->second->dirMtimeNsec;
        }
        struct stat dirSt{};
        if (::stat(levelPath.c_str(), &dirSt) != 0 || !S_ISDIR(dirSt.st_mode)) return false;
        return dirSt.st_mtim.tv_sec == expectedSec && dirSt.st_mtim.tv_nsec == expectedNsec;
    }

    bool TryLookupFastCache(std::string const& levelPath, bool forceVerify,
                            std::shared_ptr<FastCachedSong const>& outEntry) {
        outEntry.reset();
        if (forceVerify) return false;

        std::shared_ptr<FastCachedSong const> entry;
        {
            std::shared_lock<std::shared_mutex> lock(_cacheMutex);
            auto itr = _fastCache.find(levelPath);
            if (itr == _fastCache.end() || !itr->second) return false;
            entry = itr->second;
        }

        if (!IsEntrySelfConsistent(*entry)) {
            return false;
        }

        // 1. Validate folder mtime (catches any file add/delete/rename inside the song dir).
        struct stat dirSt{};
        if (::stat(levelPath.c_str(), &dirSt) != 0 || !S_ISDIR(dirSt.st_mode)) return false;
        if (dirSt.st_mtim.tv_sec != entry->dirMtimeSec ||
            dirSt.st_mtim.tv_nsec != entry->dirMtimeNsec) {
            return false;
        }

        // 2. Validate info.dat mtime + nsec + size (catches in-place info.dat edits).
        std::filesystem::path levelFsPath(levelPath);
        std::filesystem::path infoPath;
        if (!ResolveSongFile(levelFsPath, entry->infoIsCapitalized ? "Info.dat" : "info.dat", infoPath)) {
            return false;
        }
        struct stat infoSt{};
        if (!IsRegularFile(infoPath, &infoSt)) return false;
        if (infoSt.st_mtim.tv_sec != entry->infoMtimeSec ||
            infoSt.st_mtim.tv_nsec != entry->infoMtimeNsec ||
            static_cast<uint64_t>(infoSt.st_size) != entry->infoSize) {
            return false;
        }

        // 3. Validate EVERY referenced dependent file (beatmaps, audio, cover, lightshow,
        //    V4 audioData — including subdirectory paths) so any in-place overwrite invalidates.
        for (auto const& dep : entry->depFiles) {
            std::filesystem::path depPath;
            if (!ResolveSongFile(levelFsPath, dep.relPath, depPath)) return false;
            struct stat depSt{};
            if (!IsRegularFile(depPath, &depSt)) return false;
            if (depSt.st_mtim.tv_sec != dep.mtimeSec ||
                depSt.st_mtim.tv_nsec != dep.mtimeNsec ||
                static_cast<uint64_t>(depSt.st_size) != dep.size) {
                return false;
            }
        }

        outEntry = std::move(entry);
        return true;
    }

    void StoreFastCacheEntry(FastCachedSong entry) {
        if (!IsEntrySelfConsistent(entry)) return;
        auto shared = std::make_shared<FastCachedSong const>(std::move(entry));
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        _fastCache[shared->path] = std::move(shared);
        _fastDirty.store(true, std::memory_order_release);
    }

    void PruneCacheNotIn(std::unordered_set<std::string> const& livePaths) {
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        for (auto it = _fastCache.begin(); it != _fastCache.end(); ) {
            if (livePaths.find(it->first) == livePaths.end()) {
                it = _fastCache.erase(it);
                _fastDirty.store(true, std::memory_order_release);
            } else {
                ++it;
            }
        }
        for (auto it = _cachedSongData.begin(); it != _cachedSongData.end(); ) {
            if (livePaths.find(it->first) == livePaths.end()) {
                it = _cachedSongData.erase(it);
            } else {
                ++it;
            }
        }
    }

    size_t GetFastCacheCount() {
        std::shared_lock<std::shared_mutex> lock(_cacheMutex);
        return _fastCache.size();
    }

    void SaveSongInfoCache() {
        std::lock_guard<std::mutex> saveLock(_saveFileMutex);
        if (!_fastDirty.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        // RAII guard ensures _fastDirty is restored even if vector allocation or I/O throws.
        struct DirtyRestoreGuard {
            bool saved{false};
            ~DirtyRestoreGuard() {
                if (!saved) {
                    _fastDirty.store(true, std::memory_order_release);
                }
            }
        } dirtyGuard;

        std::vector<std::shared_ptr<FastCachedSong const>> snapshot;
        {
            std::shared_lock<std::shared_mutex> lock(_cacheMutex);
            snapshot.reserve(_fastCache.size());
            for (auto const& [k, v] : _fastCache) {
                if (v) snapshot.push_back(v);
            }
        }

        dirtyGuard.saved = SaveFastCacheSnapshot(snapshot);
    }

    uint64_t AdvanceCacheEpoch() {
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        return ++_cacheEpoch;
    }

    void StoreFastCacheEntryForEpoch(uint64_t epoch, FastCachedSong entry) {
        if (!IsEntrySelfConsistent(entry)) return;
        auto shared = std::make_shared<FastCachedSong const>(std::move(entry));
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        if (epoch != _cacheEpoch) return;
        _fastCache[shared->path] = std::move(shared);
        _fastDirty.store(true, std::memory_order_release);
    }

    void RemoveCachedInfoForEpoch(uint64_t epoch, std::string const& pathKey) noexcept {
        try {
            std::unique_lock<std::shared_mutex> lock(_cacheMutex);
            if (epoch != _cacheEpoch) return;
            _cachedSongData.erase(pathKey);
            if (_fastCache.erase(pathKey) > 0) {
                _fastDirty.store(true, std::memory_order_release);
            }
        } catch (...) {
        }
    }

    void RemoveCachedInfoForEpoch(uint64_t epoch, std::filesystem::path const& levelPath) {
        std::string key = levelPath.string();
        RemoveCachedInfoForEpoch(epoch, key);
    }

    void PruneCacheNotInForEpoch(uint64_t epoch, std::unordered_set<std::string> const& livePaths) {
        std::unique_lock<std::shared_mutex> lock(_cacheMutex);
        if (epoch != _cacheEpoch) return;
        for (auto it = _fastCache.begin(); it != _fastCache.end(); ) {
            if (livePaths.find(it->first) == livePaths.end()) {
                it = _fastCache.erase(it);
                _fastDirty.store(true, std::memory_order_release);
            } else {
                ++it;
            }
        }
        for (auto it = _cachedSongData.begin(); it != _cachedSongData.end(); ) {
            if (livePaths.find(it->first) == livePaths.end()) {
                it = _cachedSongData.erase(it);
            } else {
                ++it;
            }
        }
    }

    void SaveSongInfoCacheForEpoch(uint64_t epoch) {
        std::lock_guard<std::mutex> saveLock(_saveFileMutex);
        {
            std::shared_lock<std::shared_mutex> lock(_cacheMutex);
            if (epoch != _cacheEpoch) return;
        }
        if (!_fastDirty.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        struct DirtyRestoreGuard {
            bool saved{false};
            ~DirtyRestoreGuard() {
                if (!saved) {
                    _fastDirty.store(true, std::memory_order_release);
                }
            }
        } dirtyGuard;

        std::vector<std::shared_ptr<FastCachedSong const>> snapshot;
        {
            std::shared_lock<std::shared_mutex> lock(_cacheMutex);
            if (epoch != _cacheEpoch) return;
            snapshot.reserve(_fastCache.size());
            for (auto const& [k, v] : _fastCache) {
                if (v) snapshot.push_back(v);
            }
        }

        dirtyGuard.saved = SaveFastCacheSnapshot(snapshot, epoch);
    }

    bool LoadSongInfoCache() {
        auto t0 = std::chrono::high_resolution_clock::now();
        bool fastOk = false;
        size_t count = 0;
        {
            std::unique_lock<std::shared_mutex> lock(_cacheMutex);
            fastOk = LoadFastCacheUnlocked();
            count = _fastCache.size();
        }
        _fastDirty.store(false, std::memory_order_release);
        if (fastOk) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::high_resolution_clock::now() - t0).count();
            INFO("Loaded FastSongCache.bin v{} ({} entries) in {}ms", kFastVersion, count, ms);
        }
        return fastOk;
    }
}
