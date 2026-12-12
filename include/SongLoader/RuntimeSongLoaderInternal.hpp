#pragma once

#include "SongLoader/RuntimeSongLoader.hpp"

#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace SongCore::SongLoader::Internal {
    // Thread-safe acquisition of the active RuntimeSongLoader with a Boehm GC SafePtr pin.
    // Eliminates unsynchronized reads of RuntimeSongLoader::_instance across SongCore's
    // internal async tasks and API wrappers without modifying frozen shared/ headers.
    std::shared_ptr<SafePtr<RuntimeSongLoader>> GetActiveLoaderPinned();

    // Lifecycle hooks invoked from RuntimeSongLoader::Initialize() and Dispose().
    void SetActiveLoader(RuntimeSongLoader* loader);
    void ClearActiveLoader(RuntimeSongLoader* expected);

    // Holds both the resolved IBeatmapLevelData* AND the owning PinnedLevelsSnapshot GC root
    // so callers (e.g. BeatmapLevelsModel_LoadBeatmapLevelDataAsync) keep the managed object
    // explicitly rooted all the way through Task::TrySetResult().
    struct PinnedBeatmapLevelData {
        GlobalNamespace::IBeatmapLevelData* data{nullptr};
        std::shared_ptr<void const> keepAlive;
    };

    PinnedBeatmapLevelData GetBeatmapLevelDataPinnedByLevelID(std::string_view levelID);
    GlobalNamespace::IBeatmapLevelData* GetBeatmapLevelDataByLevelID(std::string_view levelID);
    // Lock-synchronized loaded level count from activeSnapshot (avoids unsynchronized reads of _allLoadedLevels).
    size_t GetLoadedLevelCount(RuntimeSongLoader const* loader);

    // Main-thread synchronized refresh UI state & internal abort notification (separated from
    // public SongsLoaded so failed refreshes unlock PlayButtonsUpdater without emitting false
    // SongsLoaded success events or missing SongsLoaded during background cache persistence).
    bool IsRefreshUiBusy();
    UnorderedEventCallback<>& GetInternalRefreshAbortedEvent();

    // Shared synchronization between Characteristics collection mutations and LevelLoader's
    // characteristic lookup cache (guarantees collection mutation + cache invalidation are
    // serialized atomically with cache-miss reads).
    std::mutex& GetCharacteristicsSyncMutex();
    void InvalidateCharacteristicCache();

    // Authoritative Characteristic registry helpers (safe owned snapshot, object presence,
    // and serializedName authoritative lookup under _registeredCharacteristicsMutex).
    std::vector<GlobalNamespace::BeatmapCharacteristicSO*> SnapshotRegisteredCharacteristics();
    bool IsCharacteristicRegistered(GlobalNamespace::BeatmapCharacteristicSO* characteristic);
    GlobalNamespace::BeatmapCharacteristicSO* GetRegisteredCharacteristicBySerializedName(std::string_view serializedName);
}
