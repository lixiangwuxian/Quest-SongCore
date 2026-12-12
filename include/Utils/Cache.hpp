#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include "beatsaber-hook/shared/config/rapidjson-utils.hpp"

namespace SongCore::Utils {
    struct CachedSongData {
        int directoryHash;
        std::optional<std::string> sha1 = std::nullopt;
        std::optional<float> songDuration = std::nullopt;

        /// @brief serializes the data to a rapidjson value using the provided allocator
        rapidjson::Value Serialize(rapidjson::Document::AllocatorType& allocator) const;

        /// @brief deserializes the songdata from a provided value
        /// @return true if deserialization was succesful, false if something required wasn't found
        bool Deserialize(rapidjson::Value const& value);
    };

    // Fingerprint for every dependent file of a song (beatmaps, audio, cover,
    // V4 audioData, lightshow — including files in subdirectories) so in-place
    // edits of any song file reliably invalidate FastSongCache.bin.
    struct FastFileStamp {
        std::string relPath;
        int64_t mtimeSec{0};
        int64_t mtimeNsec{0};
        uint64_t size{0};
    };

    // Single-file binary cache entry (FastSongCache.bin v4 with FNV-1a 64-bit checksum).
    // Stored as immutable shared_ptr<const FastCachedSong> to eliminate full-cache deep copies
    // on save and per-song raw JSON copies on hit.
    struct FastCachedSong {
        std::string path;
        int64_t dirMtimeSec{0};
        int64_t dirMtimeNsec{0};
        int64_t infoMtimeSec{0};
        int64_t infoMtimeNsec{0};
        uint64_t infoSize{0};
        uint8_t infoIsCapitalized{0};  // 0="info.dat", 1="Info.dat"
        uint8_t isV4{0};
        uint8_t verified{0};
        std::string sha1;
        float songDuration{0.0f};
        std::string rawInfoUtf8;
        std::vector<FastFileStamp> depFiles;
    };

    // Per-thread fast-load handoff between RuntimeSongLoader and LevelLoader
    // (keeps shared/SongLoader/LevelLoader.hpp 100% ABI-unchanged).
    struct FastLoadContext {
        bool active{false};
        bool cacheHit{false};
        bool bypassCache{false};
        std::string levelPath;
        // Zero-copy reference to immutable cache entry (on cache hit) OR local rawInfoUtf8 (on miss).
        std::shared_ptr<FastCachedSong const> pinnedCacheEntry;
        std::string rawInfoUtf8;
        std::string_view rawInfoView;
        std::string sha1;
        float songDuration{0.0f};
        bool hasDuration{false};
        bool verified{false};
        bool depStampMismatch{false};
        bool isV4{false};
        int64_t dirMtimeSec{0};
        int64_t dirMtimeNsec{0};
        int64_t infoMtimeSec{0};
        int64_t infoMtimeNsec{0};
        uint64_t infoSize{0};
        uint8_t infoIsCapitalized{0};
        std::vector<FastFileStamp> depFiles;
    };

    FastLoadContext& GetFastLoadContext();

    /// @brief gets in-memory cached info for standalone callers outside RuntimeSongLoader
    std::optional<CachedSongData> GetCachedInfo(std::filesystem::path const& levelPath);

    /// @brief sets in-memory cached info for standalone callers
    void SetCachedInfo(std::filesystem::path const& levelPath, CachedSongData const& newInfo);

    /// @brief removes cached info for a song path from all in-memory caches
    void RemoveCachedInfo(std::filesystem::path const& levelPath);

    /// @brief clears all entries from song info cache
    void ClearSongInfoCache();

    /// @brief saves FastSongCache.bin atomically via streaming stdio (only when dirty)
    void SaveSongInfoCache();

    /// @brief loads FastSongCache.bin from disk storage
    /// @return boolean whether cache loaded succesfully
    bool LoadSongInfoCache();

    // FastSongCache.bin helpers
    bool HasFastCacheEntry(std::string const& levelPath);
    // True only if levelPath exists in FastSongCache AND its directory mtime is unchanged
    // (so a song folder converted into a nested pack folder is never misclassified).
    bool IsFastCacheDirUnchanged(std::string const& levelPath);
    bool TryLookupFastCache(std::string const& levelPath, bool forceVerify,
                            std::shared_ptr<FastCachedSong const>& outEntry);
    void StoreFastCacheEntry(FastCachedSong entry);
    void PruneCacheNotIn(std::unordered_set<std::string> const& livePaths);
    size_t GetFastCacheCount();

    // Monotonic loader-generation epoch fencing so a disposed RuntimeSongLoader's background
    // runner can never mutate, prune, or save the process-global cache across a new generation.
    uint64_t AdvanceCacheEpoch();
    void StoreFastCacheEntryForEpoch(uint64_t epoch, FastCachedSong entry);
    void RemoveCachedInfoForEpoch(uint64_t epoch, std::filesystem::path const& levelPath);
    // Zero-allocation noexcept overload for post-delete commit paths where pathKey is already materialized.
    void RemoveCachedInfoForEpoch(uint64_t epoch, std::string const& pathKey) noexcept;
    void PruneCacheNotInForEpoch(uint64_t epoch, std::unordered_set<std::string> const& livePaths);
    void SaveSongInfoCacheForEpoch(uint64_t epoch);
}
