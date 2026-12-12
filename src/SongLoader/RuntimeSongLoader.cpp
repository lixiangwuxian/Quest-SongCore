#include "SongLoader/RuntimeSongLoader.hpp"
#include "SongLoader/RuntimeSongLoaderInternal.hpp"
#include "SongLoader/CustomBeatmapLevel.hpp"
#include "SongLoader/CustomBeatmapLevelsRepository.hpp"
#include "SongLoader/CustomLevelPack.hpp"
#include "CustomJSONData.hpp"
#include "SongCore.hpp"

#include "logging.hpp"
#include "config.hpp"
#include "assets.hpp"

#include "paper2_scotland2/shared/utfcpp/source/utf8.h"
#include "bsml/shared/BSML/MainThreadScheduler.hpp"
#include "bsml/shared/Helpers/utilities.hpp"

#include "Utils/Hashing.hpp"
#include "Utils/File.hpp"
#include "Utils/Cache.hpp"

#include "System/Collections/Generic/ICollection_1.hpp"
#include "System/Collections/Generic/IEnumerable_1.hpp"
#include "System/Collections/Generic/IEnumerator_1.hpp"
#include "System/Collections/IEnumerator.hpp"
#include "System/IDisposable.hpp"

#include "Utils/SaveDataVersion.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

DEFINE_TYPE(SongCore::SongLoader, RuntimeSongLoader);

#define MAX_THREAD_COUNT 8

using namespace std::chrono;

namespace SongCore::SongLoader {

namespace {

// On-disk identity captured when a song is loaded, binding the in-memory CustomBeatmapLevel
// to the exact directory (dev, ino), exact info.dat/Info.dat version, AND every dependent
// file (difficulties, V4 AudioData/Lightshow, song audio, cover) that determines levelID.
struct DiskSongIdentity {
    dev_t dirDev{0};
    ino_t dirIno{0};
    int64_t infoMtimeSec{0};
    int64_t infoMtimeNsec{0};
    uint64_t infoSize{0};
    uint8_t infoIsCapitalized{0};
    std::string levelId;
    std::vector<Utils::FastFileStamp> depFiles;
    bool valid{false};
};

// Immutable published snapshot holding native lookup tables alongside explicit Boehm GC roots
// for BOTH the CustomBeatmapLevel instances AND their private C++ managed extension fields
// (_customLevelSaveDataV2, _customBeatmapLevelSaveDataV4, _beatmapLevelData).
// Every read path (GetLevelByPath, GetLevelByFunction, GetBeatmapLevelDataPinnedByLevelID)
// holds a shared_ptr copy while reading unlocked, preventing GC collection or torn reads.
struct PinnedLevelsSnapshot {
    std::vector<CustomBeatmapLevel*> allLevels;
    std::unordered_map<std::string, CustomBeatmapLevel*> pathsToLevels;
    std::unordered_map<std::string, CustomBeatmapLevel*> levelIdsToLevels;
    std::unordered_map<std::string, DiskSongIdentity> diskIdentities;
    SafePtr<System::Collections::Generic::List_1<CustomBeatmapLevel*>> pinnedLevels;
    SafePtr<System::Collections::Generic::List_1<System::Object*>> pinnedExtensions;
};

// Per-instance lifecycle, refresh-queue, and delete-coordination state kept outside
// shared/SongLoader/RuntimeSongLoader.hpp so class layout / binary ABI is 100% unchanged.
struct LoaderState {
    std::mutex mtx;
    std::condition_variable cv;
    bool disposed{false};
    // Lock-free mirror of `disposed` so commit paths holding s_levelsIndexMutex can fence
    // against Dispose() without ever nesting mtx and s_levelsIndexMutex.
    std::atomic<bool> disposedAtomic{false};
    bool initialLoadCompleted{false};
    // Shared across full refresh and standalone RefreshLevelPacks(): once any Repository
    // rollback fails, AreSongsLoaded MUST stay false (even if a concurrent refresh aborts)
    // until a subsequent full refresh publication succeeds cleanly.
    bool repoUnrecoverable{false};
    // Main-thread Repository transaction reentrancy guard (shared by RefreshSongs publish
    // and standalone RefreshLevelPacks). Reentrant calls during an active Repository
    // transaction coalesce into pendingPackRefresh and run on the next Unity main-thread tick
    // AFTER the outer transaction finishes, preventing nested Repository mutation or clobbered
    // rollback-failure degradation.
    bool repoTxActive{false};
    bool pendingPackRefresh{false};
    uint64_t cacheEpoch{0};
    bool refreshRunning{false};
    uint64_t runnerGeneration{0};
    bool pendingRefresh{false};
    bool pendingFullRefresh{false};
    std::shared_ptr<std::promise<void>> pendingPromise;
    std::shared_future<void> pendingFuture;
    int activeDeletes{0};
    std::unordered_set<std::string> activeDeletePaths;
    // Paths whose disk folder was removed and native snapshot committed, but whose managed
    // dictionary removal failed (e.g. OOM on main-thread scheduling); merged into evictedPaths
    // on the very next refresh (soft or full). Stored as std::list so splice() is noexcept/0-alloc.
    std::list<std::string> pendingDeletedPaths;
    // Protected solely by s_levelsIndexMutex (never nested with mtx).
    std::shared_ptr<PinnedLevelsSnapshot const> activeSnapshot;
};

// Thread-local handoff carrying pre-bound LoaderState + expected level identity into
// DeleteSong_internal() without changing its frozen ABI signature in shared/.
struct DeleteCallContext {
    std::shared_ptr<LoaderState> boundState;
    std::shared_ptr<SafePtr<CustomBeatmapLevel>> expectedLevelPin;
};

thread_local DeleteCallContext* tl_deleteCallContext = nullptr;

struct ScopedDeleteCallContext {
    DeleteCallContext ctx;
    DeleteCallContext* prev;
    ScopedDeleteCallContext(std::shared_ptr<LoaderState> st,
                            std::shared_ptr<SafePtr<CustomBeatmapLevel>> expectedPin)
        : ctx{std::move(st), std::move(expectedPin)}, prev(tl_deleteCallContext) {
        tl_deleteCallContext = &ctx;
    }
    ~ScopedDeleteCallContext() {
        tl_deleteCallContext = prev;
    }
    ScopedDeleteCallContext(ScopedDeleteCallContext const&) = delete;
    ScopedDeleteCallContext& operator=(ScopedDeleteCallContext const&) = delete;
};

std::mutex s_activeLoaderMutex;
std::shared_ptr<SafePtr<RuntimeSongLoader>> s_activeLoaderPin;

std::mutex s_loaderMapMutex;
std::unordered_map<RuntimeSongLoader const*, std::shared_ptr<LoaderState>> s_loaderStates;
std::shared_mutex s_levelsIndexMutex;

std::atomic<bool> s_refreshUiBusy{false};
UnorderedEventCallback<> s_internalRefreshAbortedEvent;

std::atomic<bool> s_mainThreadRecorded{false};
std::mutex s_mainThreadMutex;
std::thread::id s_mainThreadId{};

void RecordMainThread() {
    if (!s_mainThreadRecorded.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(s_mainThreadMutex);
        if (!s_mainThreadRecorded.load(std::memory_order_relaxed)) {
            s_mainThreadId = std::this_thread::get_id();
            s_mainThreadRecorded.store(true, std::memory_order_release);
        }
    }
}

bool IsOnMainThread() {
    if (!s_mainThreadRecorded.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lk(s_mainThreadMutex);
    return std::this_thread::get_id() == s_mainThreadId;
}

std::shared_ptr<LoaderState> CreateLoaderState(RuntimeSongLoader const* self) {
    auto st = std::make_shared<LoaderState>();
    std::lock_guard<std::mutex> lk(s_loaderMapMutex);
    s_loaderStates[self] = st;
    return st;
}

std::shared_ptr<LoaderState> LookupLoaderState(RuntimeSongLoader const* self) {
    std::lock_guard<std::mutex> lk(s_loaderMapMutex);
    auto it = s_loaderStates.find(self);
    return (it != s_loaderStates.end()) ? it->second : nullptr;
}

bool IsStateDisposed(std::shared_ptr<LoaderState> const& st) {
    if (!st) return true;
    std::lock_guard<std::mutex> lk(st->mtx);
    return st->disposed;
}

bool HasCompletedInitialLoad(std::shared_ptr<LoaderState> const& st) {
    if (!st) return false;
    std::lock_guard<std::mutex> lk(st->mtx);
    return st->initialLoadCompleted;
}

void MarkInitialLoadCompleted(std::shared_ptr<LoaderState> const& st) {
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mtx);
    if (!st->disposed) {
        st->initialLoadCompleted = true;
    }
}

uint64_t GetStateCacheEpoch(std::shared_ptr<LoaderState> const& st) {
    if (!st) return 0;
    std::lock_guard<std::mutex> lk(st->mtx);
    return st->cacheEpoch;
}

inline void DecrementAtomicClamped(std::atomic<size_t>& v) noexcept {
    size_t cur = v.load(std::memory_order_relaxed);
    while (cur > 0 && !v.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {}
}

struct ScopedDir {
    DIR* dir{nullptr};
    explicit ScopedDir(char const* path) noexcept : dir(::opendir(path)) {}
    ~ScopedDir() { if (dir) ::closedir(dir); }
    explicit operator bool() const noexcept { return dir != nullptr; }
    ScopedDir(ScopedDir const&) = delete;
    ScopedDir& operator=(ScopedDir const&) = delete;
};

std::shared_ptr<PinnedLevelsSnapshot const> BuildPinnedSnapshot(
    std::vector<CustomBeatmapLevel*> const& allLevels,
    std::unordered_map<std::string, CustomBeatmapLevel*> const& levelIdsToLevels,
    std::unordered_map<std::string, DiskSongIdentity> const& diskIdentities) {
    auto snap = std::make_shared<PinnedLevelsSnapshot>();
    auto* lvlList = System::Collections::Generic::List_1<CustomBeatmapLevel*>::New_ctor(
        static_cast<int>(allLevels.size() + 1));
    auto* extList = System::Collections::Generic::List_1<System::Object*>::New_ctor(
        static_cast<int>(allLevels.size() * 2 + 1));
    snap->pinnedLevels.emplace(lvlList);
    snap->pinnedExtensions.emplace(extList);
    snap->pathsToLevels.reserve(allLevels.size());
    for (auto* level : allLevels) {
        if (!level) continue;
        lvlList->Add(level);
        if (!level->customLevelPath.empty()) {
            snap->pathsToLevels.try_emplace(std::string(level->customLevelPath), level);
        }
        if (auto sd2 = level->standardLevelInfoSaveDataV2) {
            extList->Add(reinterpret_cast<System::Object*>(*sd2));
        }
        if (auto sd4 = level->beatmapLevelSaveDataV4) {
            extList->Add(reinterpret_cast<System::Object*>(*sd4));
        }
        if (auto* bld = level->beatmapLevelData) {
            extList->Add(reinterpret_cast<System::Object*>(bld));
        }
    }
    snap->allLevels = allLevels;
    snap->levelIdsToLevels = levelIdsToLevels;
    snap->diskIdentities = diskIdentities;
    return snap;
}

// Strict JSON root-object version scanner with full JSON string escape decoding
// (including \uXXXX escapes) and semantic version token validation.
bool IsV4InfoJson(std::string_view utf8) {
    if (utf8.size() >= 3 &&
        static_cast<uint8_t>(utf8[0]) == 0xEF &&
        static_cast<uint8_t>(utf8[1]) == 0xBB &&
        static_cast<uint8_t>(utf8[2]) == 0xBF) {
        utf8.remove_prefix(3);
    }

    size_t const n = utf8.size();
    size_t i = 0;

    auto skipWs = [&]() {
        while (i < n && (utf8[i] == ' ' || utf8[i] == '\t' || utf8[i] == '\r' || utf8[i] == '\n')) {
            ++i;
        }
    };

    auto hexDigit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };

    auto skipString = [&]() -> bool {
        if (i >= n || utf8[i] != '"') return false;
        ++i;
        while (i < n) {
            char c = utf8[i++];
            if (c == '\\') {
                if (i >= n) return false;
                if (utf8[i] == 'u') {
                    if (i + 4 >= n) return false;
                    i += 5;
                } else {
                    ++i;
                }
                continue;
            }
            if (c == '"') return true;
        }
        return false;
    };

    auto readDecodedAsciiString = [&](std::string& out) -> bool {
        out.clear();
        if (i >= n || utf8[i] != '"') return false;
        ++i;
        while (i < n) {
            char c = utf8[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= n) return false;
                char esc = utf8[i++];
                switch (esc) {
                    case '"': case '\\': case '/': out.push_back(esc); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (i + 4 > n) return false;
                        int h0 = hexDigit(utf8[i]);
                        int h1 = hexDigit(utf8[i + 1]);
                        int h2 = hexDigit(utf8[i + 2]);
                        int h3 = hexDigit(utf8[i + 3]);
                        if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
                        uint32_t cp = (h0 << 12) | (h1 << 8) | (h2 << 4) | h3;
                        i += 4;
                        if (cp < 0x80u) {
                            out.push_back(static_cast<char>(cp));
                        } else {
                            out.push_back('?');
                        }
                    } break;
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    };

    skipWs();
    if (i >= n || utf8[i] != '{') return false;
    ++i;

    int depth = 1;
    bool expectingKey = true;
    std::string keyBuf;
    std::string valBuf;

    while (i < n && depth > 0) {
        skipWs();
        if (i >= n) break;
        char c = utf8[i];

        if (depth == 1 && expectingKey) {
            if (c == '}') return false;
            if (!readDecodedAsciiString(keyBuf)) return false;
            skipWs();
            if (i >= n || utf8[i] != ':') return false;
            ++i;
            skipWs();

            if (keyBuf == "version" || keyBuf == "_version") {
                if (!readDecodedAsciiString(valBuf) || valBuf.empty()) return false;
                size_t k = 0;
                unsigned long major = 0;
                bool hasMajorDigits = false;
                while (k < valBuf.size() && std::isdigit(static_cast<unsigned char>(valBuf[k]))) {
                    hasMajorDigits = true;
                    if (major < 100000UL) {
                        major = major * 10UL + static_cast<unsigned long>(valBuf[k] - '0');
                    }
                    ++k;
                }
                if (!hasMajorDigits) return false;
                while (k < valBuf.size()) {
                    if (valBuf[k] != '.') return false;
                    ++k;
                    if (k >= valBuf.size() || !std::isdigit(static_cast<unsigned char>(valBuf[k]))) return false;
                    while (k < valBuf.size() && std::isdigit(static_cast<unsigned char>(valBuf[k]))) ++k;
                }
                return major >= 4;
            }
            expectingKey = false;
            continue;
        }

        if (c == '"') {
            if (!skipString()) return false;
        } else if (c == '{' || c == '[') {
            ++depth;
            ++i;
        } else if (c == '}' || c == ']') {
            --depth;
            ++i;
        } else if (c == ',' && depth == 1) {
            expectingKey = true;
            ++i;
        } else {
            ++i;
        }
    }

    return false;
}

bool HasInfoDatRegularFile(std::string const& dirPath, bool* outIoError = nullptr) {
    struct stat st{};
    std::string p = dirPath + "/info.dat";
    if (::stat(p.c_str(), &st) == 0) {
        if (S_ISREG(st.st_mode)) return true;
    } else if (outIoError && errno != ENOENT && errno != ENOTDIR) {
        *outIoError = true;
    }

    p[dirPath.size() + 1] = 'I';
    if (::stat(p.c_str(), &st) == 0) {
        if (S_ISREG(st.st_mode)) return true;
    } else if (outIoError && errno != ENOENT && errno != ENOTDIR) {
        *outIoError = true;
    }
    return false;
}

enum class DeleteDirSafety {
    SafeStandaloneSong,
    NotStandaloneOrHasChildSongs,
    IdentityMismatch,
    ScanError
};

// Recursively verifies that dirPath has NO descendant directory (at any depth up to 64)
// containing info.dat/Info.dat, no symlinked subdirectories, and zero I/O errors.
// Fails closed (returns ScanError) on ANY opendir/readdir/lstat/stat error or depth > 64.
DeleteDirSafety CheckDescendantsHaveNoSongs(std::string const& dirPath, int depth) {
    if (depth > 64) {
        return DeleteDirSafety::ScanError;
    }
    ScopedDir d(dirPath.c_str());
    if (!d) {
        return DeleteDirSafety::ScanError;
    }

    std::string prefix = dirPath;
    if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');

    while (true) {
        errno = 0;
        struct dirent* ent = ::readdir(d.dir);
        if (!ent) {
            if (errno != 0) return DeleteDirSafety::ScanError;
            break;
        }
        char const* name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        std::string child = prefix + name;
        struct stat lst{};
        if (::lstat(child.c_str(), &lst) != 0) {
            return DeleteDirSafety::ScanError;
        }

        if (S_ISLNK(lst.st_mode)) {
            struct stat tst{};
            // Fail closed on ANY stat error for symlinks inside the candidate deletion tree
            // as well as any symlink pointing to a directory.
            if (::stat(child.c_str(), &tst) != 0 || S_ISDIR(tst.st_mode)) {
                return DeleteDirSafety::ScanError;
            }
            continue;
        }

        if (S_ISDIR(lst.st_mode)) {
            bool infoIoErr = false;
            if (HasInfoDatRegularFile(child, &infoIoErr)) {
                return DeleteDirSafety::NotStandaloneOrHasChildSongs;
            }
            if (infoIoErr) {
                return DeleteDirSafety::ScanError;
            }
            auto sub = CheckDescendantsHaveNoSongs(child, depth + 1);
            if (sub != DeleteDirSafety::SafeStandaloneSong) {
                return sub;
            }
        }
    }
    return DeleteDirSafety::SafeStandaloneSong;
}

// Verifies BOTH structural standalone-song safety AND exact on-disk identity binding
// (directory st_dev/st_ino + exact info.dat/Info.dat mtime/size + EVERY dependent beatmap/audio
// file that determines levelID) so a replaced or modified song folder can NEVER be deleted.
DeleteDirSafety VerifySafeStandaloneSongDir(std::string const& dirPath,
                                            DiskSongIdentity const& expectedId,
                                            bool* outMissingInfoNoIoErr = nullptr) {
    if (outMissingInfoNoIoErr) *outMissingInfoNoIoErr = false;
    if (!expectedId.valid || expectedId.depFiles.empty()) {
        return DeleteDirSafety::IdentityMismatch;
    }

    struct stat rootLst{};
    if (::lstat(dirPath.c_str(), &rootLst) != 0) {
        return DeleteDirSafety::ScanError;
    }
    if (!S_ISDIR(rootLst.st_mode)) {
        return DeleteDirSafety::NotStandaloneOrHasChildSongs;
    }
    if (rootLst.st_dev != expectedId.dirDev || rootLst.st_ino != expectedId.dirIno) {
        return DeleteDirSafety::IdentityMismatch;
    }

    std::string expectedInfoPath = dirPath + (expectedId.infoIsCapitalized ? "/Info.dat" : "/info.dat");
    struct stat infoSt{};
    if (::stat(expectedInfoPath.c_str(), &infoSt) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            bool anyInfoIoErr = false;
            bool anyInfo = HasInfoDatRegularFile(dirPath, &anyInfoIoErr);
            if (anyInfoIoErr) return DeleteDirSafety::ScanError;
            if (!anyInfo) {
                if (outMissingInfoNoIoErr) *outMissingInfoNoIoErr = true;
                return DeleteDirSafety::NotStandaloneOrHasChildSongs;
            }
            return DeleteDirSafety::IdentityMismatch;
        }
        return DeleteDirSafety::ScanError;
    }
    if (!S_ISREG(infoSt.st_mode)) {
        return DeleteDirSafety::NotStandaloneOrHasChildSongs;
    }
    if (infoSt.st_mtim.tv_sec != expectedId.infoMtimeSec ||
        infoSt.st_mtim.tv_nsec != expectedId.infoMtimeNsec ||
        static_cast<uint64_t>(infoSt.st_size) != expectedId.infoSize) {
        return DeleteDirSafety::IdentityMismatch;
    }

    // Verify EVERY recorded dependent file (difficulties, AudioData, Lightshow, audio, cover)
    // that determines the song's SHA-1 / levelID still matches on disk.
    std::filesystem::path const dirFs(dirPath);
    for (auto const& dep : expectedId.depFiles) {
        std::filesystem::path depPath;
        if (!Utils::ResolveSongFile(dirFs, dep.relPath, depPath)) {
            return DeleteDirSafety::IdentityMismatch;
        }
        struct stat depSt{};
        if (::stat(depPath.c_str(), &depSt) != 0) {
            if (errno == ENOENT || errno == ENOTDIR) {
                return DeleteDirSafety::IdentityMismatch;
            }
            return DeleteDirSafety::ScanError;
        }
        if (!S_ISREG(depSt.st_mode) ||
            depSt.st_mtim.tv_sec != dep.mtimeSec ||
            depSt.st_mtim.tv_nsec != dep.mtimeNsec ||
            static_cast<uint64_t>(depSt.st_size) != dep.size) {
            return DeleteDirSafety::IdentityMismatch;
        }
    }

    return CheckDescendantsHaveNoSongs(dirPath, 0);
}

std::string NormalizeDeleteKey(std::string pathStr) {
    while (pathStr.size() > 1 && pathStr.back() == '/') {
        pathStr.pop_back();
    }
    return pathStr;
}

// POSIX directory traversal with complete I/O error reporting and info.dat presence check
// even on mtime-unchanged cached dirs (so a song dir converted into a song pack with
// preserved mtime immediately evicts stale cache and discovers child songs on soft refresh).
void CollectLevelsPosix(std::string const& rootDir, int depth, bool forceVerify,
                        uint64_t cacheEpoch,
                        std::vector<std::filesystem::path>& outPaths,
                        std::unordered_set<std::string>* outEvictedPaths,
                        bool& outIoError) {
    if (depth > 64) {
        outIoError = true;
        return;
    }
    ScopedDir d(rootDir.c_str());
    if (!d) {
        outIoError = true;
        return;
    }

    std::string prefix = rootDir;
    if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');

    auto evictPath = [&](std::string const& p) {
        if (Utils::HasFastCacheEntry(p)) {
            if (cacheEpoch != 0) {
                Utils::RemoveCachedInfoForEpoch(cacheEpoch, p);
            } else {
                Utils::RemoveCachedInfo(p);
            }
        }
        if (outEvictedPaths) outEvictedPaths->insert(p);
    };

    while (true) {
        errno = 0;
        struct dirent* ent = ::readdir(d.dir);
        if (!ent) {
            if (errno != 0) outIoError = true;
            break;
        }

        char const* name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        bool isSymlinkToDir = false;
        std::string child = prefix + name;

        if (ent->d_type == DT_DIR) {
            // real directory
        } else if (ent->d_type == DT_LNK) {
            struct stat st{};
            if (::stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                isSymlinkToDir = true;
            } else {
                if (errno != 0 && errno != ENOENT && errno != ENOTDIR) outIoError = true;
                continue;
            }
        } else if (ent->d_type == DT_UNKNOWN) {
            struct stat lst{};
            if (::lstat(child.c_str(), &lst) != 0) {
                if (errno != ENOENT && errno != ENOTDIR) outIoError = true;
                continue;
            }
            if (S_ISDIR(lst.st_mode)) {
                // real directory
            } else if (S_ISLNK(lst.st_mode)) {
                struct stat st{};
                if (::stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    isSymlinkToDir = true;
                } else {
                    if (errno != 0 && errno != ENOENT && errno != ENOTDIR) outIoError = true;
                    continue;
                }
            } else {
                continue;
            }
        } else {
            continue;
        }

        if (child.ends_with("autosaves")) continue;

        if (isSymlinkToDir) {
            bool infoIoErr = false;
            if (HasInfoDatRegularFile(child, &infoIoErr)) {
                outPaths.emplace_back(std::move(child));
            } else if (infoIoErr) {
                outIoError = true;
            } else {
                evictPath(child);
            }
            continue;
        }

        if (!forceVerify && Utils::IsFastCacheDirUnchanged(child)) {
            bool infoIoErr = false;
            if (HasInfoDatRegularFile(child, &infoIoErr)) {
                outPaths.emplace_back(std::move(child));
                continue;
            }
            if (infoIoErr) {
                outIoError = true;
                continue;
            }
            evictPath(child);
            CollectLevelsPosix(child, depth + 1, forceVerify, cacheEpoch, outPaths, outEvictedPaths, outIoError);
            continue;
        }

        bool infoIoErr = false;
        if (HasInfoDatRegularFile(child, &infoIoErr)) {
            outPaths.emplace_back(std::move(child));
            continue;
        }
        if (infoIoErr) {
            outIoError = true;
            continue;
        }
        evictPath(child);
        CollectLevelsPosix(child, depth + 1, forceVerify, cacheEpoch, outPaths, outEvictedPaths, outIoError);
    }
}

struct FastLoadResult {
    std::string path;
    bool isWip{false};
    DiskSongIdentity diskId{};
};

struct FastLoadGuard {
    Utils::FastLoadContext& ctx;
    explicit FastLoadGuard(Utils::FastLoadContext& c) : ctx(c) {}
    ~FastLoadGuard() {
        ctx.active = false;
        ctx.cacheHit = false;
        ctx.bypassCache = false;
        ctx.depStampMismatch = false;
        ctx.pinnedCacheEntry.reset();
        ctx.rawInfoUtf8.clear();
        ctx.rawInfoView = {};
        ctx.sha1.clear();
        ctx.depFiles.clear();
    }
};

// Execute fn synchronously if already on Unity main thread, else schedule and wait via promise/future.
// Propagates exceptions thrown on the main thread back to the caller.
template <typename Fn>
void RunOnMainThreadSyncThrowing(Fn&& fn) {
    if (IsOnMainThread()) {
        fn();
        return;
    }

    auto donePromise = std::make_shared<std::promise<void>>();
    auto doneFuture = donePromise->get_future();
    BSML::MainThreadScheduler::Schedule([donePromise, f = std::forward<Fn>(fn)]() mutable {
        struct DoneGuard {
            std::shared_ptr<std::promise<void>> p;
            bool resolved{false};
            ~DoneGuard() {
                if (p && !resolved) {
                    try { p->set_value(); } catch (...) {}
                }
            }
        } guard{donePromise};
        try {
            f();
            guard.resolved = true;
            donePromise->set_value();
        } catch (...) {
            guard.resolved = true;
            try {
                donePromise->set_exception(std::current_exception());
            } catch (...) {}
        }
    });
    doneFuture.get();
}

// Non-throwing variant for external event callbacks so third-party listeners cannot
// abort SongCore's internal state transitions.
template <typename Fn>
void RunOnMainThreadSyncNoThrow(Fn&& fn) {
    try {
        RunOnMainThreadSyncThrowing(std::forward<Fn>(fn));
    } catch (std::exception const& e) {
        ERROR("Exception in main-thread callback: {}", e.what());
    } catch (...) {
        ERROR("Unknown exception in main-thread callback");
    }
}

// Captures and GC-roots the exact pack lists & order of BOTH _customBeatmapLevelsRepository
// and _beatmapLevelsModel->_allLoadedBeatmapLevelsRepository so any failure in full refresh
// OR standalone RefreshLevelPacks() restores third-party playlist packs and custom ordering verbatim.
struct RepoPacksRollbackSnapshot {
    std::vector<GlobalNamespace::BeatmapLevelPack*> customPacks;
    SafePtr<System::Collections::Generic::List_1<GlobalNamespace::BeatmapLevelPack*>> customPin;
    std::vector<GlobalNamespace::BeatmapLevelPack*> allLoadedPacks;
    SafePtr<System::Collections::Generic::List_1<GlobalNamespace::BeatmapLevelPack*>> allLoadedPin;

    static RepoPacksRollbackSnapshot Capture(
        GlobalNamespace::BeatmapLevelsModel* beatmapLevelsModel,
        CustomBeatmapLevelsRepository* customRepo) {
        RepoPacksRollbackSnapshot snap;
        if (customRepo) {
            auto prevSpan = customRepo->BeatmapLevelPacks;
            snap.customPacks.assign(prevSpan.begin(), prevSpan.end());
            auto pinList = System::Collections::Generic::List_1<GlobalNamespace::BeatmapLevelPack*>::New_ctor(
                static_cast<int>(snap.customPacks.size()));
            for (auto* p : snap.customPacks) pinList->Add(p);
            snap.customPin.emplace(pinList);
        }
        if (beatmapLevelsModel && beatmapLevelsModel->_allLoadedBeatmapLevelsRepository) {
            auto allLoadedPrev = il2cpp_utils::cast<SongLoader::CustomBeatmapLevelsRepository>(
                beatmapLevelsModel->_allLoadedBeatmapLevelsRepository);
            auto prevAllSpan = allLoadedPrev->BeatmapLevelPacks;
            snap.allLoadedPacks.assign(prevAllSpan.begin(), prevAllSpan.end());
            auto pinList = System::Collections::Generic::List_1<GlobalNamespace::BeatmapLevelPack*>::New_ctor(
                static_cast<int>(snap.allLoadedPacks.size()));
            for (auto* p : snap.allLoadedPacks) pinList->Add(p);
            snap.allLoadedPin.emplace(pinList);
        }
        return snap;
    }

    bool Restore(
        GlobalNamespace::BeatmapLevelsModel* beatmapLevelsModel,
        CustomBeatmapLevelsRepository* customRepo) const noexcept {
        try {
            if (!beatmapLevelsModel || !beatmapLevelsModel->_allLoadedBeatmapLevelsRepository || !customRepo) {
                return false;
            }
            auto allLoaded = il2cpp_utils::cast<SongLoader::CustomBeatmapLevelsRepository>(
                beatmapLevelsModel->_allLoadedBeatmapLevelsRepository);
            customRepo->ClearLevelPacks();
            for (auto* pack : customPacks) {
                if (pack) customRepo->AddLevelPack(pack);
            }
            customRepo->FixBackingDictionaries();

            allLoaded->ClearLevelPacks();
            for (auto* pack : allLoadedPacks) {
                if (pack) allLoaded->AddLevelPack(pack);
            }
            allLoaded->FixBackingDictionaries();
            return true;
        } catch (...) {
            return false;
        }
    }
};

struct RepoTxGuard {
    RuntimeSongLoader* self;
    std::shared_ptr<LoaderState> st;
    bool& succeeded;

    RepoTxGuard(RuntimeSongLoader* s, std::shared_ptr<LoaderState> state, bool& ok) noexcept
        : self(s), st(std::move(state)), succeeded(ok) {}

    ~RepoTxGuard() noexcept {
        bool scheduleDeferred = false;
        try {
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->repoTxActive = false;
                if (st->pendingPackRefresh) {
                    st->pendingPackRefresh = false;
                    if (succeeded && !st->disposed && !st->repoUnrecoverable) {
                        scheduleDeferred = true;
                    }
                }
            }
            if (scheduleDeferred) {
                RuntimeSongLoader* target = self;
                auto pin = std::make_shared<SafePtr<RuntimeSongLoader>>(target);
                auto stCopy = st;
                BSML::MainThreadScheduler::ScheduleNextFrame([target, pin = std::move(pin), stCopy = std::move(stCopy)]() {
                    if (!pin || !static_cast<bool>(*pin)) return;
                    {
                        std::lock_guard<std::mutex> lk(stCopy->mtx);
                        if (stCopy->disposed || stCopy->repoUnrecoverable) return;
                    }
                    target->RefreshLevelPacks();
                });
            }
        } catch (...) {
        }
    }

    RepoTxGuard(RepoTxGuard const&) = delete;
    RepoTxGuard& operator=(RepoTxGuard const&) = delete;
};

// Performs BeatmapLevelsModel / CustomBeatmapLevelsRepository update directly on Unity main thread.
// External event subscribers are exception-isolated, while Repository / FixBackingDictionaries
// failures propagate to the caller so publication never reports false success.
void ExecuteRefreshLevelPacksOnMainThread(
    GlobalNamespace::BeatmapLevelsModel* beatmapLevelsModel,
    CustomBeatmapLevelsRepository* customRepo,
    CustomLevelPack* customLevelPack,
    CustomLevelPack* customWIPLevelPack,
    std::function<void()> const& invokeWillRefresh,
    std::function<void()> const& invokeRefreshed,
    bool* outTouchedRepo = nullptr) {
    if (!beatmapLevelsModel || !beatmapLevelsModel->_allLoadedBeatmapLevelsRepository || !customRepo) {
        throw std::runtime_error("RefreshLevelPacks missing repository or BeatmapLevelsModel");
    }
    auto allLoaded = il2cpp_utils::cast<SongLoader::CustomBeatmapLevelsRepository>(
        beatmapLevelsModel->_allLoadedBeatmapLevelsRepository);
    if (outTouchedRepo) *outTouchedRepo = true;
    for (auto pack : customRepo->BeatmapLevelPacks) {
        allLoaded->RemoveLevelPack(pack);
    }
    customRepo->ClearLevelPacks();

    customRepo->AddLevelPack(customLevelPack);
    customRepo->AddLevelPack(customWIPLevelPack);

    try {
        invokeWillRefresh();
    } catch (std::exception const& e) {
        ERROR("Exception in CustomLevelPacksWillRefresh listener: {}", e.what());
    } catch (...) {
        ERROR("Unknown exception in CustomLevelPacksWillRefresh listener");
    }

    customRepo->FixBackingDictionaries();

    for (auto pack : customRepo->BeatmapLevelPacks) {
        allLoaded->AddLevelPack(pack);
    }

    allLoaded->FixBackingDictionaries();

    try {
        invokeRefreshed();
    } catch (std::exception const& e) {
        ERROR("Exception in CustomLevelPacksRefreshed listener: {}", e.what());
    } catch (...) {
        ERROR("Unknown exception in CustomLevelPacksRefreshed listener");
    }
}

std::unordered_map<std::string, CustomBeatmapLevel*> SnapshotDictEntries(SongDict* dict) {
    std::unordered_map<std::string, CustomBeatmapLevel*> out;
    if (!dict) return out;
    out.reserve(dict->Count);
    auto enumerator = dict->GetEnumerator();
    while (enumerator->i___System__Collections__IEnumerator()->MoveNext()) {
        out.emplace(static_cast<std::string>(enumerator->Current.Key), enumerator->Current.Value);
    }
    enumerator->i___System__IDisposable()->Dispose();
    return out;
}

bool RestoreDictEntriesChecked(SongDict* dict, std::unordered_map<std::string, CustomBeatmapLevel*> const& entries) noexcept {
    if (!dict) return true;
    try {
        dict->Clear();
        for (auto const& [k, v] : entries) {
            if (!dict->TryAdd(k, v)) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

    RuntimeSongLoader* RuntimeSongLoader::_instance = nullptr;

    std::string lowerString(std::string_view str) {
        std::string result;
        result.resize(str.size());
        std::transform(str.begin(), str.end(), result.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return result;
    }

namespace Internal {
    std::shared_ptr<SafePtr<RuntimeSongLoader>> GetActiveLoaderPinned() {
        std::lock_guard<std::mutex> lk(s_activeLoaderMutex);
        if (s_activeLoaderPin && static_cast<bool>(*s_activeLoaderPin)) {
            return s_activeLoaderPin;
        }
        return nullptr;
    }

    void SetActiveLoader(RuntimeSongLoader* loader) {
        auto pin = loader ? std::make_shared<SafePtr<RuntimeSongLoader>>(loader) : nullptr;
        std::lock_guard<std::mutex> lk(s_activeLoaderMutex);
        s_activeLoaderPin = std::move(pin);
    }

    void ClearActiveLoader(RuntimeSongLoader* expected) {
        std::shared_ptr<SafePtr<RuntimeSongLoader>> oldPin;
        {
            std::lock_guard<std::mutex> lk(s_activeLoaderMutex);
            if (s_activeLoaderPin && static_cast<bool>(*s_activeLoaderPin) && s_activeLoaderPin->ptr() == expected) {
                oldPin = std::move(s_activeLoaderPin);
            }
        }
    }

    PinnedBeatmapLevelData GetBeatmapLevelDataPinnedByLevelID(std::string_view levelID) {
        auto loaderPin = GetActiveLoaderPinned();
        if (!loaderPin || !static_cast<bool>(*loaderPin)) return {};
        auto st = LookupLoaderState(loaderPin->ptr());
        if (!st) return {};
        std::shared_ptr<PinnedLevelsSnapshot const> snap;
        {
            std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
            snap = st->activeSnapshot;
        }
        if (!snap) return {};
        std::string idString(lowerString(levelID));
        auto itr = snap->levelIdsToLevels.find(idString);
        if (itr == snap->levelIdsToLevels.end() || !itr->second) return {};
        auto* data = itr->second->beatmapLevelData;
        if (!data) return {};
        return PinnedBeatmapLevelData{data, std::move(snap)};
    }

    GlobalNamespace::IBeatmapLevelData* GetBeatmapLevelDataByLevelID(std::string_view levelID) {
        return GetBeatmapLevelDataPinnedByLevelID(levelID).data;
    }

    size_t GetLoadedLevelCount(RuntimeSongLoader const* loader) {
        if (!loader) return 0;
        auto st = LookupLoaderState(loader);
        if (!st) return 0;
        std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
        return st->activeSnapshot ? st->activeSnapshot->allLevels.size() : 0;
    }

    bool IsRefreshUiBusy() {
        return s_refreshUiBusy.load(std::memory_order_acquire);
    }

    UnorderedEventCallback<>& GetInternalRefreshAbortedEvent() {
        return s_internalRefreshAbortedEvent;
    }
}  // namespace Internal

    void RuntimeSongLoader::ctor(GlobalNamespace::CustomLevelLoader* customLevelLoader, GlobalNamespace::BeatmapLevelsModel* beatmapLevelsModel, LevelLoader* levelLoader) {
        INVOKE_CTOR();
        RecordMainThread();

        _beatmapLevelsModel = beatmapLevelsModel;
        _customLevelLoader = customLevelLoader;
        _levelLoader = levelLoader;

        auto t = time(nullptr);
        auto localTime = *localtime(&t);
        auto evilTime = (localTime.tm_mday == 1 && localTime.tm_mon == 3);
        bool doEvil = evilTime || ((rand() % 20) == 0);

        _customLevelPack = CustomLevelPack::New(fmt::format("{}CustomLevels", CUSTOM_LEVEL_PACK_PREFIX_ID), "Custom Levels", BSML::Utilities::LoadSpriteRaw(doEvil ? Assets::Resources::CustomLevelsCoverEvil_png : Assets::Resources::CustomLevelsCover_png));
        _customWIPLevelPack = CustomLevelPack::New(fmt::format("{}CustomWIPLevels", CUSTOM_LEVEL_PACK_PREFIX_ID), "Custom WIP Levels", BSML::Utilities::LoadSpriteRaw(Assets::Resources::CustomWIPLevelsCover_png));
        _customBeatmapLevelsRepository = CustomBeatmapLevelsRepository::New_ctor();

        _customLevels = SongDict::New_ctor();
        _customWIPLevels = SongDict::New_ctor();

        CreateLoaderState(this);
    }

    void RuntimeSongLoader::Initialize() {
        DEBUG("RuntimeSongLoader Initialize");
        RecordMainThread();
        if (_instance || Internal::GetActiveLoaderPinned()) { return; }

        if (auto st = LookupLoaderState(this)) {
            uint64_t const epoch = Utils::AdvanceCacheEpoch();
            std::lock_guard<std::mutex> lk(st->mtx);
            st->cacheEpoch = epoch;
        }
        Internal::SetActiveLoader(this);
        _instance = this;

        RefreshSongs(true);
    }

    void RuntimeSongLoader::Dispose() {
        // Advance global cache epoch immediately so any lingering background runner from this
        // loader instance is fenced out from mutating, pruning, or saving FastSongCache.bin.
        Utils::AdvanceCacheEpoch();
        s_refreshUiBusy.store(false, std::memory_order_release);

        Internal::ClearActiveLoader(this);
        if (_instance == this) _instance = nullptr;

        auto st = LookupLoaderState(this);
        if (st) {
            std::shared_ptr<std::promise<void>> orphanPromise;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->disposed = true;
                st->disposedAtomic.store(true, std::memory_order_release);
                st->pendingRefresh = false;
                st->pendingFullRefresh = false;
                st->pendingPackRefresh = false;
                orphanPromise = std::move(st->pendingPromise);
                st->pendingFuture = {};
                st->cv.notify_all();
            }
            if (orphanPromise) {
                try { orphanPromise->set_value(); } catch (...) {}
            }
            std::lock_guard<std::mutex> mapLk(s_loaderMapMutex);
            s_loaderStates.erase(this);
        }

        std::shared_ptr<PinnedLevelsSnapshot const> oldSnap;
        {
            std::unique_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
            _allLoadedLevels.clear();
            _levelIdsToLevels.clear();
            _hashesToLevels.clear();
            if (st) {
                oldSnap = std::move(st->activeSnapshot);
            }
        }
        // oldSnap destroyed here AFTER native indices are cleared.

        if (_customLevels) _customLevels->Clear();
        if (_customWIPLevels) _customWIPLevels->Clear();
    }

    void RuntimeSongLoader::CollectLevels(std::filesystem::path const& root, bool isWip, std::set<LevelPathAndWip>& out) {
        std::vector<std::filesystem::path> found;
        found.reserve(4096);
        bool ioErr = false;
        CollectLevelsPosix(root.string(), 0, false, 0, found, nullptr, ioErr);
        for (auto& p : found) {
            out.emplace(std::move(p), isWip);
        }
    }

    void RuntimeSongLoader::CollectLevels(std::span<const std::filesystem::path> roots, bool isWip, std::set<LevelPathAndWip>& out) {
        for (auto& rootPath : roots) {
            struct stat st{};
            if (::stat(rootPath.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                WARNING("Attempted to load songs from folder '{}' but it did not exist! skipping...", rootPath.string());
                continue;
            }
            CollectLevels(rootPath, isWip, out);
        }
    }

    std::shared_future<void> RuntimeSongLoader::RefreshSongs(bool fullRefresh) {
        auto st = LookupLoaderState(this);
        if (!st) {
            std::promise<void> done;
            done.set_value();
            return done.get_future().share();
        }

        // Pre-allocate promise, shared_future, AND GC self-pin BEFORE acquiring st->mtx or
        // flipping any state flags so allocation/pin failures can never leave refreshRunning
        // or pendingRefresh permanently stuck at true, and the runner is pinned BEFORE launch.
        auto selfPin = std::make_shared<SafePtr<RuntimeSongLoader>>(this);
        auto newPromise = std::make_shared<std::promise<void>>();
        auto newFuture = newPromise->get_future().share();

        std::unique_lock<std::mutex> stateLock(st->mtx);
        if (st->disposed) {
            stateLock.unlock();
            newPromise->set_value();
            return newFuture;
        }

        if (st->refreshRunning) {
            INFO("Refresh was requested while songs were refreshing, queueing follow-up pass");
            if (!st->pendingRefresh) {
                st->pendingRefresh = true;
                st->pendingFullRefresh = fullRefresh;
                st->pendingPromise = std::move(newPromise);
                st->pendingFuture = newFuture;
            } else if (fullRefresh) {
                st->pendingFullRefresh = true;
            }
            return st->pendingFuture;
        }

        st->refreshRunning = true;
        uint64_t const myGen = ++st->runnerGeneration;

        std::shared_future<void> runnerFuture;
        try {
            runnerFuture = il2cpp_utils::il2cpp_async(
                std::launch::async,
                [this, selfPin = std::move(selfPin), st, myGen, initialFull = fullRefresh,
                 firstPromise = std::move(newPromise)]() mutable {
                    bool curFull = initialFull;
                    std::shared_ptr<std::promise<void>> activePromise = std::move(firstPromise);
                    bool transitionedToIdle = false;

                    struct AbnormalRunnerCleanup {
                        std::shared_ptr<LoaderState> st;
                        uint64_t myGen;
                        bool& transitionedToIdle;
                        std::shared_ptr<std::promise<void>>& activePromise;
                        ~AbnormalRunnerCleanup() {
                            std::shared_ptr<std::promise<void>> remPending;
                            if (!transitionedToIdle) {
                                std::lock_guard<std::mutex> lk(st->mtx);
                                if (st->refreshRunning && st->runnerGeneration == myGen) {
                                    st->refreshRunning = false;
                                    st->pendingRefresh = false;
                                    st->pendingFullRefresh = false;
                                    remPending = std::move(st->pendingPromise);
                                    st->pendingFuture = {};
                                    st->cv.notify_all();
                                }
                            }
                            if (activePromise) { try { activePromise->set_value(); } catch (...) {} }
                            if (remPending) { try { remPending->set_value(); } catch (...) {} }
                        }
                    } cleanup{st, myGen, transitionedToIdle, activePromise};

                    while (true) {
                        {
                            std::unique_lock<std::mutex> lk(st->mtx);
                            st->cv.wait(lk, [&]() { return st->disposed || st->activeDeletes == 0; });
                            if (st->disposed) {
                                std::shared_ptr<std::promise<void>> orphan;
                                if (st->runnerGeneration == myGen) {
                                    st->refreshRunning = false;
                                    st->pendingRefresh = false;
                                    st->pendingFullRefresh = false;
                                    orphan = std::move(st->pendingPromise);
                                    st->pendingFuture = {};
                                    transitionedToIdle = true;
                                    st->cv.notify_all();
                                }
                                lk.unlock();
                                if (activePromise) {
                                    try { activePromise->set_value(); } catch (...) {}
                                    activePromise.reset();
                                }
                                if (orphan) {
                                    try { orphan->set_value(); } catch (...) {}
                                }
                                break;
                            }
                        }

                        std::exception_ptr passException = nullptr;
                        try {
                            RefreshSongs_internal(curFull);
                        } catch (std::exception const& e) {
                            ERROR("RefreshSongs_internal failed with exception: {}", e.what());
                            passException = std::current_exception();
                        } catch (...) {
                            ERROR("RefreshSongs_internal failed with unknown exception");
                            passException = std::current_exception();
                        }

                        if (activePromise) {
                            try {
                                if (passException) {
                                    activePromise->set_exception(passException);
                                } else {
                                    activePromise->set_value();
                                }
                            } catch (...) {}
                            activePromise.reset();
                        }

                        // Single atomic state transition under st->mtx.
                        std::shared_ptr<std::promise<void>> orphanOnDispose;
                        bool shouldContinue = false;
                        {
                            std::lock_guard<std::mutex> lk(st->mtx);
                            if (st->disposed || !st->pendingRefresh) {
                                if (st->runnerGeneration == myGen) {
                                    st->refreshRunning = false;
                                    if (st->disposed) {
                                        st->pendingRefresh = false;
                                        st->pendingFullRefresh = false;
                                        orphanOnDispose = std::move(st->pendingPromise);
                                        st->pendingFuture = {};
                                    }
                                    transitionedToIdle = true;
                                    st->cv.notify_all();
                                }
                            } else {
                                curFull = st->pendingFullRefresh;
                                st->pendingRefresh = false;
                                st->pendingFullRefresh = false;
                                activePromise = std::move(st->pendingPromise);
                                st->pendingFuture = {};
                                shouldContinue = true;
                            }
                        }
                        if (orphanOnDispose) {
                            try { orphanOnDispose->set_value(); } catch (...) {}
                        }
                        if (!shouldContinue) {
                            break;
                        }
                    }
                });
        } catch (...) {
            st->refreshRunning = false;
            st->cv.notify_all();
            stateLock.unlock();
            throw;
        }

        {
            std::unique_lock<std::shared_mutex> curLock(_currentRefreshMutex);
            _currentlyLoadingFuture = runnerFuture;
        }
        return newFuture;
    }

    // Retained solely for binary ABI symbol compatibility; RefreshSongs() now uses the
    // single-lock runner loop above with zero self-wait risk.
    void RuntimeSongLoader::RefreshRequestedWhileRefreshing() {
    }

    void RuntimeSongLoader::RefreshSongs_internal(bool fullRefresh) {
        auto st = LookupLoaderState(this);
        if (IsStateDisposed(st)) return;

        uint64_t const cacheEpoch = GetStateCacheEpoch(st);
        bool const prevAreSongsLoaded = _areSongsLoaded.load();

        RunOnMainThreadSyncNoThrow([this, st]() {
            if (IsStateDisposed(st)) return;
            s_refreshUiBusy.store(true, std::memory_order_release);
            SongsWillRefresh.invoke();
            SongCore::API::Loading::GetSongsWillRefreshEvent().invoke();
        });
        if (IsStateDisposed(st)) return;

        // On abnormal abort after SongsWillRefresh while NOT disposed, clear s_refreshUiBusy
        // and fire ONLY the internal UI-unlock event (NEVER public SongsLoaded!) so
        // PlayButtonsUpdater unblocks without misreporting refresh success to ProgressBar or mods.
        bool emittedUiFinish = false;
        bool publishStateUnrecoverable = false;
        struct UiAbortGuard {
            RuntimeSongLoader* self;
            std::shared_ptr<LoaderState> st;
            bool prevLoaded;
            bool& emitted;
            bool& unrecoverable;
            ~UiAbortGuard() {
                if (!emitted && !IsStateDisposed(st)) {
                    RunOnMainThreadSyncNoThrow([this]() {
                        if (IsStateDisposed(st)) return;
                        bool repoInvalid = unrecoverable;
                        if (!repoInvalid) {
                            std::lock_guard<std::mutex> lk(st->mtx);
                            repoInvalid = st->repoUnrecoverable;
                        }
                        self->_areSongsLoaded = repoInvalid ? false : prevLoaded;
                        s_refreshUiBusy.store(false, std::memory_order_release);
                        s_internalRefreshAbortedEvent.invoke();
                    });
                }
            }
        } uiAbortGuard{this, st, prevAreSongsLoaded, emittedUiFinish, publishStateUnrecoverable};

        auto refreshStartTime = high_resolution_clock::now();
        bool const forceVerify = fullRefresh && HasCompletedInitialLoad(st);

        std::set<LevelPathAndWip> levels;
        std::unordered_set<std::string> evictedPaths;
        std::vector<std::string> pendingDeletedSnapshot;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            pendingDeletedSnapshot.assign(st->pendingDeletedPaths.begin(), st->pendingDeletedPaths.end());
        }
        for (auto const& dp : pendingDeletedSnapshot) {
            evictedPaths.insert(dp);
        }
        _areSongsLoaded = false;
        _loadedSongs = 0;

        auto collectStartTime = high_resolution_clock::now();
        bool scanHadIoError = false;
        auto customRoots = SnapshotRootCustomLevelPaths();
        auto wipRoots = SnapshotRootCustomWIPLevelPaths();

        auto collectRoots = [&](std::vector<std::filesystem::path> const& roots, bool isWip) {
            std::vector<std::filesystem::path> found;
            found.reserve(4096);
            for (auto const& rootPath : roots) {
                struct stat rootSt{};
                if (::stat(rootPath.c_str(), &rootSt) != 0) {
                    if (errno != ENOENT && errno != ENOTDIR) {
                        scanHadIoError = true;
                    }
                    WARNING("Attempted to load songs from folder '{}' but it did not exist! skipping...", rootPath.string());
                    continue;
                }
                if (!S_ISDIR(rootSt.st_mode)) {
                    WARNING("Song root '{}' is not a directory! skipping...", rootPath.string());
                    continue;
                }
                CollectLevelsPosix(rootPath.string(), 0, forceVerify, cacheEpoch, found, &evictedPaths, scanHadIoError);
            }
            for (auto& p : found) {
                levels.emplace(std::move(p), isWip);
            }
        };
        collectRoots(customRoots, false);
        collectRoots(wipRoots, true);
        auto collectMs = duration_cast<milliseconds>(high_resolution_clock::now() - collectStartTime).count();

        if (IsStateDisposed(st)) return;

        bool const effectiveFullClear = fullRefresh && !scanHadIoError;
        if (fullRefresh && scanHadIoError) {
            WARNING("Directory scan reported I/O errors during full refresh; preserving previously loaded dictionaries");
        }

        std::unordered_set<std::string> alreadyLoadedCustom;
        std::unordered_set<std::string> alreadyLoadedWip;
        if (!fullRefresh) {
            RunOnMainThreadSyncThrowing([this, st, &alreadyLoadedCustom, &alreadyLoadedWip, &evictedPaths]() {
                if (IsStateDisposed(st)) return;
                auto collectKeys = [&](SongDict* dict, std::unordered_set<std::string>& dst) {
                    if (!dict) return;
                    dst.reserve(dict->Count);
                    auto enumerator = dict->GetEnumerator();
                    while (enumerator->i___System__Collections__IEnumerator()->MoveNext()) {
                        std::string k = static_cast<std::string>(enumerator->Current.Key);
                        if (evictedPaths.find(k) == evictedPaths.end()) {
                            dst.emplace(std::move(k));
                        }
                    }
                    enumerator->i___System__IDisposable()->Dispose();
                };
                collectKeys(_customLevels, alreadyLoadedCustom);
                collectKeys(_customWIPLevels, alreadyLoadedWip);
            });
            if (IsStateDisposed(st)) return;
        }

        std::vector<LevelPathAndWip> levelVec;
        levelVec.reserve(levels.size());
        std::unordered_set<std::string> livePaths;
        livePaths.reserve(levels.size());
        for (auto const& item : levels) {
            auto const& [p, w] = item;
            (void)w;
            livePaths.insert(p.string());
            levelVec.push_back(item);
        }

        auto loadStartTime = high_resolution_clock::now();

        size_t const workerThreadCount = std::clamp<size_t>(levelVec.size(), 1, MAX_THREAD_COUNT);
        _totalSongs = levelVec.size();

        std::atomic<size_t> nextIdx{0};
        std::atomic<size_t> fastHits{0};
        std::atomic<size_t> fastMisses{0};
        std::atomic<size_t> failedLoads{0};

        std::vector<std::vector<FastLoadResult>> threadMeta(workerThreadCount);
        std::vector<std::vector<std::string>> threadEvicted(workerThreadCount);
        std::vector<std::vector<std::string>> threadTransientPreserve(workerThreadCount);
        std::vector<SafePtr<System::Collections::Generic::List_1<CustomBeatmapLevel*>>> threadLevels(workerThreadCount);
        std::vector<SafePtr<System::Collections::Generic::List_1<System::Object*>>> threadExts(workerThreadCount);
        std::vector<std::future<void>> songLoadFutures;
        songLoadFutures.reserve(workerThreadCount);

        INFO("Now going to load {} levels on {} threads (collect={}ms, fastCache={}, forceVerify={})",
             (int)_totalSongs, workerThreadCount, collectMs, Utils::GetFastCacheCount(), forceVerify);

        for (size_t ti = 0; ti < workerThreadCount; ++ti) {
            size_t cap = levelVec.size() / workerThreadCount + 16;
            threadMeta[ti].reserve(cap);
            threadLevels[ti].emplace(System::Collections::Generic::List_1<CustomBeatmapLevel*>::New_ctor(static_cast<int>(cap)));
            threadExts[ti].emplace(System::Collections::Generic::List_1<System::Object*>::New_ctor(static_cast<int>(cap * 2)));
            songLoadFutures.emplace_back(
                il2cpp_utils::il2cpp_async([this, st, ti, forceVerify, cacheEpoch, &levelVec, &nextIdx, &fastHits,
                                            &fastMisses, &failedLoads, &alreadyLoadedCustom, &alreadyLoadedWip,
                                            &threadMeta, &threadEvicted, &threadTransientPreserve,
                                            &threadLevels, &threadExts]() {
                    auto& outMeta = threadMeta[ti];
                    auto& outEvicted = threadEvicted[ti];
                    auto& outTransientPreserve = threadTransientPreserve[ti];
                    auto* outLevels = threadLevels[ti].ptr();
                    auto* outExts = threadExts[ti].ptr();
                    auto& ctx = Utils::GetFastLoadContext();
                    size_t const total = levelVec.size();

                    while (true) {
                        if (IsStateDisposed(st)) break;

                        size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= total) break;

                        auto const& [levelPath, isWip] = levelVec[idx];
                        if (levelPath.empty()) {
                            DecrementAtomicClamped(_totalSongs);
                            continue;
                        }

                        std::string pathStr = levelPath.string();
                        auto const& existingSet = isWip ? alreadyLoadedWip : alreadyLoadedCustom;
                        if (!existingSet.empty() && existingSet.find(pathStr) != existingSet.end()) {
                            _loadedSongs++;
                            continue;
                        }

                        // Per-song content/IO errors are isolated here; infrastructure container
                        // insertions (outEvicted / outTransientPreserve / diskId.depFiles / outExts /
                        // outMeta / outLevels) execute OUTSIDE this catch block so OOM / runtime
                        // infrastructure failures escape to workerExceptions and abort publication cleanly.
                        CustomBeatmapLevel* level = nullptr;
                        DiskSongIdentity diskId{};
                        std::shared_ptr<Utils::FastCachedSong const> hitCacheEntry;
                        std::vector<Utils::FastFileStamp> coldDepFiles;
                        bool evictPath = false;
                        bool transientPreservePath = false;
                        bool songSkippedOrFailed = false;
                        try {
                            FastLoadGuard guard(ctx);

                            std::shared_ptr<Utils::FastCachedSong const> cachedEntry;
                            if (Utils::TryLookupFastCache(pathStr, forceVerify, cachedEntry) && cachedEntry) {
                                struct stat hitDirLst{};
                                errno = 0;
                                bool const hitLstatOk = (::lstat(pathStr.c_str(), &hitDirLst) == 0);
                                int const hitLstatErr = errno;
                                if (!hitLstatOk) {
                                    if (hitLstatErr == ENOENT || hitLstatErr == ENOTDIR) {
                                        Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                        evictPath = true;
                                    } else {
                                        // Transient lstat() I/O error (e.g. EIO/EACCES): do NOT publish a
                                        // copy with diskId.valid == false; preserve prior song + identity.
                                        transientPreservePath = true;
                                    }
                                    failedLoads.fetch_add(1, std::memory_order_relaxed);
                                    DecrementAtomicClamped(_totalSongs);
                                    songSkippedOrFailed = true;
                                } else {
                                    if (S_ISDIR(hitDirLst.st_mode)) {
                                        diskId.dirDev = hitDirLst.st_dev;
                                        diskId.dirIno = hitDirLst.st_ino;
                                        diskId.infoMtimeSec = cachedEntry->infoMtimeSec;
                                        diskId.infoMtimeNsec = cachedEntry->infoMtimeNsec;
                                        diskId.infoSize = cachedEntry->infoSize;
                                        diskId.infoIsCapitalized = cachedEntry->infoIsCapitalized;
                                        diskId.valid = !cachedEntry->depFiles.empty();
                                        if (diskId.valid) {
                                            hitCacheEntry = cachedEntry;
                                        }
                                    }

                                    ctx.active = true;
                                    ctx.cacheHit = true;
                                    ctx.bypassCache = false;
                                    ctx.depStampMismatch = false;
                                    ctx.levelPath = pathStr;
                                    ctx.pinnedCacheEntry = cachedEntry;
                                    ctx.rawInfoView = cachedEntry->rawInfoUtf8;
                                    ctx.sha1 = cachedEntry->sha1;
                                    ctx.songDuration = cachedEntry->songDuration;
                                    ctx.hasDuration = true;
                                    ctx.verified = true;
                                    ctx.isV4 = (cachedEntry->isV4 != 0);

                                    try {
                                        std::string hash;
                                        if (!ctx.isV4) {
                                            auto saveData = _levelLoader->GetSaveDataFromV3(levelPath);
                                            if (saveData) {
                                                level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                                            }
                                        } else {
                                            auto saveData = _levelLoader->GetSaveDataFromV4(levelPath);
                                            if (saveData) {
                                                level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                                            }
                                        }
                                    } catch (std::bad_alloc const&) {
                                        throw;
                                    } catch (std::exception const& e) {
                                        WARNING("FastCache hit failed for '{}': {} — evicting and falling back to disk", pathStr, e.what());
                                        level = nullptr;
                                    } catch (...) {
                                        WARNING("FastCache hit threw unknown error for '{}' — evicting and falling back to disk", pathStr);
                                        level = nullptr;
                                    }

                                    if (level) {
                                        fastHits.fetch_add(1, std::memory_order_relaxed);
                                    } else {
                                        Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                        hitCacheEntry.reset();
                                        diskId = {};
                                        ctx.active = false;
                                        ctx.cacheHit = false;
                                        ctx.depStampMismatch = false;
                                        ctx.pinnedCacheEntry.reset();
                                        ctx.rawInfoView = {};
                                        ctx.sha1.clear();
                                        ctx.depFiles.clear();
                                    }
                                }
                            }

                            if (!level && !songSkippedOrFailed) {
                                fastMisses.fetch_add(1, std::memory_order_relaxed);

                                auto probeRegular = [](std::filesystem::path const& p, struct stat& stOut, bool& transientErr) -> bool {
                                    errno = 0;
                                    if (::stat(p.c_str(), &stOut) != 0) {
                                        if (errno != ENOENT && errno != ENOTDIR) {
                                            transientErr = true;
                                        }
                                        return false;
                                    }
                                    return S_ISREG(stOut.st_mode);
                                };

                                struct stat dirSt{};
                                struct stat dirLst{};
                                struct stat infoSt{};
                                uint8_t infoCap = 0;
                                std::filesystem::path infoPath;
                                bool transientInfoErr1 = false;
                                bool transientInfoErr2 = false;
                                if (!Utils::ResolveSongFile(levelPath, "info.dat", infoPath) || !probeRegular(infoPath, infoSt, transientInfoErr1)) {
                                    infoCap = 1;
                                    if (!Utils::ResolveSongFile(levelPath, "Info.dat", infoPath) || !probeRegular(infoPath, infoSt, transientInfoErr2)) {
                                        if (!transientInfoErr1 && !transientInfoErr2) {
                                            Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                            evictPath = true;
                                        } else {
                                            transientPreservePath = true;
                                        }
                                        failedLoads.fetch_add(1, std::memory_order_relaxed);
                                        DecrementAtomicClamped(_totalSongs);
                                        songSkippedOrFailed = true;
                                    }
                                }
                                if (!songSkippedOrFailed) {
                                    errno = 0;
                                    bool const dirStatOk = (::stat(pathStr.c_str(), &dirSt) == 0);
                                    int const dirStatErr = errno;
                                    if (!dirStatOk || !S_ISDIR(dirSt.st_mode)) {
                                        if ((dirStatOk && !S_ISDIR(dirSt.st_mode)) ||
                                            (!dirStatOk && (dirStatErr == ENOENT || dirStatErr == ENOTDIR))) {
                                            Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                            evictPath = true;
                                        } else {
                                            transientPreservePath = true;
                                        }
                                        failedLoads.fetch_add(1, std::memory_order_relaxed);
                                        DecrementAtomicClamped(_totalSongs);
                                        songSkippedOrFailed = true;
                                    }
                                }
                                if (!songSkippedOrFailed) {
                                    bool infoChangedOrMissing = false;
                                    bool const infoReadOk = Utils::ReadFileUtf8Checked(
                                        infoPath, ctx.rawInfoUtf8, Utils::kMaxInfoDatBytes, &infoChangedOrMissing);
                                    if (!infoReadOk || ctx.rawInfoUtf8.empty()) {
                                        if (infoChangedOrMissing || (infoReadOk && ctx.rawInfoUtf8.empty())) {
                                            Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                            evictPath = true;
                                        } else {
                                            transientPreservePath = true;
                                        }
                                        failedLoads.fetch_add(1, std::memory_order_relaxed);
                                        DecrementAtomicClamped(_totalSongs);
                                        songSkippedOrFailed = true;
                                    }
                                }

                                if (!songSkippedOrFailed) {
                                    errno = 0;
                                    bool const lstatOk = (::lstat(pathStr.c_str(), &dirLst) == 0);
                                    int const lstatErr = errno;
                                    if (!lstatOk) {
                                        if (lstatErr == ENOENT || lstatErr == ENOTDIR) {
                                            Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                            evictPath = true;
                                        } else {
                                            // Transient lstat() I/O error (e.g. EIO/EACCES): do NOT publish a
                                            // copy with diskId.valid == false that strips delete identity;
                                            // preserve previously loaded song + verified DiskSongIdentity.
                                            transientPreservePath = true;
                                        }
                                        failedLoads.fetch_add(1, std::memory_order_relaxed);
                                        DecrementAtomicClamped(_totalSongs);
                                        songSkippedOrFailed = true;
                                    } else if (S_ISDIR(dirLst.st_mode)) {
                                        diskId.dirDev = dirLst.st_dev;
                                        diskId.dirIno = dirLst.st_ino;
                                        diskId.infoMtimeSec = infoSt.st_mtim.tv_sec;
                                        diskId.infoMtimeNsec = infoSt.st_mtim.tv_nsec;
                                        diskId.infoSize = static_cast<uint64_t>(ctx.rawInfoUtf8.size());
                                        diskId.infoIsCapitalized = infoCap;
                                        diskId.valid = true;
                                    }
                                }

                                if (!songSkippedOrFailed) {

                                    bool const isV4 = IsV4InfoJson(ctx.rawInfoUtf8);

                                    ctx.active = true;
                                    ctx.cacheHit = false;
                                    ctx.bypassCache = forceVerify;
                                    ctx.depStampMismatch = false;
                                    ctx.levelPath = pathStr;
                                    ctx.pinnedCacheEntry.reset();
                                    ctx.rawInfoView = ctx.rawInfoUtf8;
                                    ctx.sha1.clear();
                                    ctx.songDuration = 0.0f;
                                    ctx.hasDuration = false;
                                    ctx.verified = false;
                                    ctx.isV4 = isV4;
                                    ctx.dirMtimeSec = dirSt.st_mtim.tv_sec;
                                    ctx.dirMtimeNsec = dirSt.st_mtim.tv_nsec;
                                    ctx.infoMtimeSec = infoSt.st_mtim.tv_sec;
                                    ctx.infoMtimeNsec = infoSt.st_mtim.tv_nsec;
                                    ctx.infoSize = static_cast<uint64_t>(ctx.rawInfoUtf8.size());
                                    ctx.infoIsCapitalized = infoCap;
                                    ctx.depFiles.clear();

                                    std::string hash;
                                    if (!isV4) {
                                        auto saveData = _levelLoader->GetSaveDataFromV3(levelPath);
                                        if (saveData) {
                                            level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                                        }
                                    } else {
                                        auto saveData = _levelLoader->GetSaveDataFromV4(levelPath);
                                        if (saveData) {
                                            level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                                        }
                                    }

                                    if (level) {
                                        // Re-verify directory, info.dat, AND every recorded dependency file
                                        // before publishing OR caching so a song modified mid-load is NEVER
                                        // published with stale hash/metadata! Distinguish confirmed changes/
                                        // missing files (which evict old entries) from transient stat EIO.
                                        bool stampsStable = !ctx.depStampMismatch;
                                        bool confirmedChangedOrMissing = ctx.depStampMismatch;

                                        if (stampsStable) {
                                            struct stat postDirSt{};
                                            errno = 0;
                                            if (::stat(pathStr.c_str(), &postDirSt) != 0) {
                                                stampsStable = false;
                                                if (errno == ENOENT || errno == ENOTDIR) {
                                                    confirmedChangedOrMissing = true;
                                                }
                                            } else if (!S_ISDIR(postDirSt.st_mode) ||
                                                       postDirSt.st_mtim.tv_sec != ctx.dirMtimeSec ||
                                                       postDirSt.st_mtim.tv_nsec != ctx.dirMtimeNsec) {
                                                stampsStable = false;
                                                confirmedChangedOrMissing = true;
                                            }
                                        }

                                        if (stampsStable) {
                                            struct stat postInfoSt{};
                                            errno = 0;
                                            if (::stat(infoPath.c_str(), &postInfoSt) != 0) {
                                                stampsStable = false;
                                                if (errno == ENOENT || errno == ENOTDIR) {
                                                    confirmedChangedOrMissing = true;
                                                }
                                            } else if (!S_ISREG(postInfoSt.st_mode) ||
                                                       postInfoSt.st_mtim.tv_sec != ctx.infoMtimeSec ||
                                                       postInfoSt.st_mtim.tv_nsec != ctx.infoMtimeNsec ||
                                                       static_cast<uint64_t>(postInfoSt.st_size) != ctx.infoSize) {
                                                stampsStable = false;
                                                confirmedChangedOrMissing = true;
                                            }
                                        }

                                        if (stampsStable) {
                                            for (auto const& dep : ctx.depFiles) {
                                                std::filesystem::path depPath;
                                                if (!Utils::ResolveSongFile(levelPath, dep.relPath, depPath)) {
                                                    stampsStable = false;
                                                    confirmedChangedOrMissing = true;
                                                    break;
                                                }
                                                struct stat postDepSt{};
                                                errno = 0;
                                                if (::stat(depPath.c_str(), &postDepSt) != 0) {
                                                    stampsStable = false;
                                                    if (errno == ENOENT || errno == ENOTDIR) {
                                                        confirmedChangedOrMissing = true;
                                                    }
                                                    break;
                                                }
                                                if (!S_ISREG(postDepSt.st_mode) ||
                                                    postDepSt.st_mtim.tv_sec != dep.mtimeSec ||
                                                    postDepSt.st_mtim.tv_nsec != dep.mtimeNsec ||
                                                    static_cast<uint64_t>(postDepSt.st_size) != dep.size) {
                                                    stampsStable = false;
                                                    confirmedChangedOrMissing = true;
                                                    break;
                                                }
                                            }
                                        }

                                        if (!stampsStable) {
                                            if (confirmedChangedOrMissing) {
                                                WARNING("Concurrent modification/missing file detected while loading '{}'; discarding stale song result and evicting old entry", pathStr);
                                                Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                                evictPath = true;
                                            } else {
                                                WARNING("Transient I/O error during post-load stamp verification for '{}'; discarding unverified reload and preserving previous entry if any", pathStr);
                                                transientPreservePath = true;
                                            }
                                            level = nullptr;
                                        } else {
                                            if (ctx.verified && !ctx.sha1.empty() && ctx.hasDuration && !ctx.depFiles.empty()) {
                                                // Isolate optional cache-store allocations (copying ctx.depFiles so
                                                // ctx.depFiles remains intact for noexcept handoff to coldDepFiles).
                                                try {
                                                    Utils::FastCachedSong newEntry;
                                                    newEntry.path = pathStr;
                                                    newEntry.dirMtimeSec = ctx.dirMtimeSec;
                                                    newEntry.dirMtimeNsec = ctx.dirMtimeNsec;
                                                    newEntry.infoMtimeSec = ctx.infoMtimeSec;
                                                    newEntry.infoMtimeNsec = ctx.infoMtimeNsec;
                                                    newEntry.infoSize = ctx.infoSize;
                                                    newEntry.infoIsCapitalized = ctx.infoIsCapitalized;
                                                    newEntry.isV4 = isV4 ? 1 : 0;
                                                    newEntry.verified = 1;
                                                    newEntry.sha1 = ctx.sha1;
                                                    newEntry.songDuration = ctx.songDuration;
                                                    newEntry.rawInfoUtf8 = std::move(ctx.rawInfoUtf8);
                                                    newEntry.depFiles = ctx.depFiles;
                                                    Utils::StoreFastCacheEntryForEpoch(cacheEpoch, std::move(newEntry));
                                                } catch (std::exception const& ce) {
                                                    WARNING("FastCache store skipped for '{}' due to exception: {}", pathStr, ce.what());
                                                } catch (...) {
                                                    WARNING("FastCache store skipped for '{}' due to unknown exception", pathStr);
                                                }
                                            }
                                            // Noexcept zero-alloc transfer of verified depFiles outside per-song catch.
                                            coldDepFiles = std::move(ctx.depFiles);
                                            if (!diskId.valid || coldDepFiles.empty()) {
                                                diskId.valid = false;
                                            }
                                        }
                                    } else if (ctx.depStampMismatch) {
                                        // BasicVerifyMap / GetCustomLevelHash / parse / zero-valid-diffs confirmed
                                        // missing/invalid/concurrently-modified song files; evict stale previous
                                        // entry even when scanHadIoError preserves other folders.
                                        Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                                        evictPath = true;
                                    } else {
                                        // Load returned null without confirmed content/file invalidity
                                        // (e.g. transient EIO/EACCES in BasicVerifyMap or FastSHA1::UpdateFile):
                                        // preserve previous valid entry if one existed even during full refresh.
                                        transientPreservePath = true;
                                    }
                                }
                            }
                        } catch (std::bad_alloc const&) {
                            // Infrastructure OOM during required parsing or dependency-identity recording
                            // must abort the worker and publication rather than silently dropping valid songs.
                            throw;
                        } catch (std::exception const& e) {
                            failedLoads.fetch_add(1, std::memory_order_relaxed);
                            ERROR("Caught exception of type {} while loading song @ path '{}', song will be skipped! what: {}", typeid(e).name(), pathStr, e.what());
                            DecrementAtomicClamped(_totalSongs);
                            songSkippedOrFailed = true;
                            level = nullptr;
                        } catch (...) {
                            failedLoads.fetch_add(1, std::memory_order_relaxed);
                            ERROR("Caught exception of unknown type (current_exception typeid: {}) while loading song @ path '{}', song will be skipped!", typeid(std::current_exception()).name(), pathStr);
                            DecrementAtomicClamped(_totalSongs);
                            songSkippedOrFailed = true;
                            level = nullptr;
                        }

                        if (evictPath) {
                            outEvicted.push_back(pathStr);
                        } else if (transientPreservePath) {
                            outTransientPreserve.push_back(pathStr);
                        }
                        if (songSkippedOrFailed) continue;

                        if (level) {
                            // Infrastructure metadata & GC-rooting OUTSIDE per-song catch: OOM here
                            // fails the worker cleanly instead of silently dropping valid songs.
                            if (diskId.valid) {
                                if (hitCacheEntry) {
                                    diskId.depFiles = hitCacheEntry->depFiles;
                                } else {
                                    diskId.depFiles = std::move(coldDepFiles);
                                }
                                if (diskId.depFiles.empty()) {
                                    diskId.valid = false;
                                } else if (level->levelID) {
                                    diskId.levelId = lowerString(static_cast<std::string>(level->levelID));
                                }
                            }
                            if (auto sd2 = level->standardLevelInfoSaveDataV2) {
                                outExts->Add(reinterpret_cast<System::Object*>(*sd2));
                            }
                            if (auto sd4 = level->beatmapLevelSaveDataV4) {
                                outExts->Add(reinterpret_cast<System::Object*>(*sd4));
                            }
                            if (auto* bld = level->beatmapLevelData) {
                                outExts->Add(reinterpret_cast<System::Object*>(bld));
                            }
                            outMeta.push_back({std::move(pathStr), isWip, std::move(diskId)});
                            try {
                                outLevels->Add(level);
                            } catch (...) {
                                outMeta.pop_back();
                                throw;
                            }
                            _loadedSongs++;
                        } else {
                            failedLoads.fetch_add(1, std::memory_order_relaxed);
                            DecrementAtomicClamped(_totalSongs);
                            WARNING("Somehow failed to load song at path {}", pathStr);
                        }
                    }
                })
            );
        }

        size_t workerExceptions = 0;
        for (auto& t : songLoadFutures) {
            try {
                t.get();
            } catch (std::exception const& e) {
                ++workerExceptions;
                ERROR("Song loader worker thread failed with exception: {}", e.what());
            } catch (...) {
                ++workerExceptions;
                ERROR("Song loader worker thread failed with unknown exception");
            }
        }

        if (IsStateDisposed(st)) {
            for (auto& holder : threadLevels) holder.clear();
            for (auto& holder : threadExts) holder.clear();
            return;
        }

        if (workerExceptions > 0) {
            for (auto& holder : threadLevels) holder.clear();
            for (auto& holder : threadExts) holder.clear();
            throw std::runtime_error(fmt::format("Song loader aborted: {} worker thread(s) failed", workerExceptions));
        }

        for (auto const& evVec : threadEvicted) {
            for (auto const& p : evVec) {
                evictedPaths.insert(p);
            }
        }
        std::unordered_set<std::string> transientPreservePaths;
        for (auto const& tpVec : threadTransientPreserve) {
            for (auto const& p : tpVec) {
                if (evictedPaths.find(p) == evictedPaths.end()) {
                    transientPreservePaths.insert(p);
                }
            }
        }

        auto loadMs = duration_cast<milliseconds>(high_resolution_clock::now() - loadStartTime).count();
        auto collectionUpdateStartTime = high_resolution_clock::now();

        // Transactional Unity main-thread publication:
        // 1. Stage next maps, native indices, diskIdentities, and PinnedLevelsSnapshot FIRST
        //    with zero visible mutation.
        // 2. Capture prevCustom/prevWip/prevSnap BEFORE mutating anything.
        // 3. Apply dicts, packs, native indices/snapshot, and Repository update; on ANY exception,
        //    roll back dicts, packs, indices, and activeSnapshot to prevSnap while keeping prevSnap
        //    GC-rooted, and propagate the exception (without emitting public SongsLoaded!).
        bool published = false;
        size_t insertedCount = 0;
        size_t actualCount = 0;
        RunOnMainThreadSyncThrowing([this, st, effectiveFullClear, workerThreadCount,
                                     &published, &emittedUiFinish, &publishStateUnrecoverable,
                                     &insertedCount, &actualCount,
                                     &evictedPaths, &transientPreservePaths,
                                     &threadMeta, &threadLevels]() {
            if (IsStateDisposed(st)) return;

            auto prevCustomEntries = SnapshotDictEntries(_customLevels);
            auto prevWipEntries = SnapshotDictEntries(_customWIPLevels);
            std::shared_ptr<PinnedLevelsSnapshot const> prevSnap;
            std::vector<CustomBeatmapLevel*> prevAllLevels;
            std::unordered_map<std::string, CustomBeatmapLevel*> prevLevelIds;
            std::unordered_map<std::string, CustomBeatmapLevel*> prevHashes;
            {
                std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                prevSnap = st->activeSnapshot;
                prevAllLevels = _allLoadedLevels;
                prevLevelIds = _levelIdsToLevels;
                prevHashes = _hashesToLevels;
            }

            // Stage complete next state purely in native C++ containers before touching any
            // game-visible managed dictionary, pack, index, or repository.
            std::unordered_map<std::string, CustomBeatmapLevel*> nextCustomEntries;
            std::unordered_map<std::string, CustomBeatmapLevel*> nextWipEntries;
            std::unordered_map<std::string, DiskSongIdentity> nextDiskIds;

            if (!effectiveFullClear) {
                nextCustomEntries = prevCustomEntries;
                nextWipEntries = prevWipEntries;
                if (prevSnap) {
                    nextDiskIds = prevSnap->diskIdentities;
                }
                for (auto const& evPath : evictedPaths) {
                    nextCustomEntries.erase(evPath);
                    nextWipEntries.erase(evPath);
                    nextDiskIds.erase(evPath);
                }
            }

            size_t localInserted = 0;
            for (size_t ti = 0; ti < workerThreadCount; ++ti) {
                auto const& metaVec = threadMeta[ti];
                auto* lvlList = threadLevels[ti].ptr();
                if (metaVec.size() != static_cast<size_t>(lvlList->get_Count())) {
                    throw std::runtime_error(fmt::format(
                        "Worker {} metadata/level count mismatch ({} vs {})",
                        ti, metaVec.size(), lvlList->get_Count()));
                }
                size_t const n = metaVec.size();
                for (size_t i = 0; i < n; ++i) {
                    auto const& r = metaVec[i];
                    auto* lvl = lvlList->get_Item(static_cast<int>(i));
                    auto& targetMap = r.isWip ? nextWipEntries : nextCustomEntries;
                    auto [it, ins] = targetMap.emplace(r.path, lvl);
                    if (ins) {
                        ++localInserted;
                    } else if (!effectiveFullClear) {
                        it->second = lvl;
                    }
                    if (r.diskId.valid) {
                        nextDiskIds[r.path] = r.diskId;
                    } else {
                        nextDiskIds.erase(r.path);
                    }
                }
            }

            if (effectiveFullClear && !transientPreservePaths.empty()) {
                // Inherit previously valid songs (and their verified diskIdentities) ONLY for paths
                // that encountered transient I/O errors (e.g. stat EIO/EACCES) without confirmed
                // deletion/invalidation, never resurrecting evicted or pending-deleted paths.
                for (auto const& tp : transientPreservePaths) {
                    if (evictedPaths.find(tp) != evictedPaths.end()) continue;
                    if (nextCustomEntries.find(tp) != nextCustomEntries.end() ||
                        nextWipEntries.find(tp) != nextWipEntries.end()) {
                        continue;
                    }
                    auto cit = prevCustomEntries.find(tp);
                    if (cit != prevCustomEntries.end()) {
                        nextCustomEntries.emplace(tp, cit->second);
                        if (prevSnap) {
                            auto dit = prevSnap->diskIdentities.find(tp);
                            if (dit != prevSnap->diskIdentities.end()) {
                                nextDiskIds[tp] = dit->second;
                            }
                        }
                        continue;
                    }
                    auto wit = prevWipEntries.find(tp);
                    if (wit != prevWipEntries.end()) {
                        nextWipEntries.emplace(tp, wit->second);
                        if (prevSnap) {
                            auto dit = prevSnap->diskIdentities.find(tp);
                            if (dit != prevSnap->diskIdentities.end()) {
                                nextDiskIds[tp] = dit->second;
                            }
                        }
                    }
                }
            }

            std::vector<CustomBeatmapLevel*> customLevelValues;
            customLevelValues.reserve(nextCustomEntries.size());
            for (auto const& [k, v] : nextCustomEntries) customLevelValues.push_back(v);

            std::vector<CustomBeatmapLevel*> customWIPLevelValues;
            customWIPLevelValues.reserve(nextWipEntries.size());
            for (auto const& [k, v] : nextWipEntries) customWIPLevelValues.push_back(v);

            size_t const localActualCount = customLevelValues.size() + customWIPLevelValues.size();

            // Unified first-wins priority: normal CustomLevels ALWAYS precede CustomWIPLevels.
            std::vector<CustomBeatmapLevel*> allLevels;
            allLevels.reserve(localActualCount);
            allLevels.insert(allLevels.end(), customLevelValues.begin(), customLevelValues.end());
            allLevels.insert(allLevels.end(), customWIPLevelValues.begin(), customWIPLevelValues.end());

            std::unordered_map<std::string, CustomBeatmapLevel*> levelIdsToLevels;
            std::unordered_map<std::string, CustomBeatmapLevel*> hashesToLevels;
            levelIdsToLevels.reserve(allLevels.size());
            hashesToLevels.reserve(allLevels.size());

            for (auto const level : allLevels) {
                if (!level || !level->levelID) continue;
                std::string levelID = lowerString(static_cast<std::string>(level->levelID));
                levelIdsToLevels.try_emplace(levelID, level);
                hashesToLevels.try_emplace(std::string(GetHashFromLevelID(levelID)), level);
            }

            // Build newSnapshot BEFORE any visible mutation so BOTH prevSnap AND newSnapshot
            // stay explicitly GC-rooted throughout SetLevels/SortLevels/Repository updates.
            auto newSnapshot = BuildPinnedSnapshot(allLevels, levelIdsToLevels, nextDiskIds);

            // Snapshot & GC-root the EXACT previous song sequences of _customLevelPack and
            // _customWIPLevelPack (preserving any third-party custom SortLevels / SetLevels order).
            std::vector<GlobalNamespace::BeatmapLevel*> prevCustomPackLevels;
            SafePtr<System::Object> prevCustomPackArrPin;
            if (_customLevelPack && _customLevelPack->_beatmapLevels) {
                auto arr = _customLevelPack->_beatmapLevels;
                prevCustomPackArrPin.emplace(reinterpret_cast<System::Object*>(arr.convert()));
                prevCustomPackLevels.assign(arr.begin(), arr.end());
            }
            std::vector<GlobalNamespace::BeatmapLevel*> prevWipPackLevels;
            SafePtr<System::Object> prevWipPackArrPin;
            if (_customWIPLevelPack && _customWIPLevelPack->_beatmapLevels) {
                auto arr = _customWIPLevelPack->_beatmapLevels;
                prevWipPackArrPin.emplace(reinterpret_cast<System::Object*>(arr.convert()));
                prevWipPackLevels.assign(arr.begin(), arr.end());
            }

            // Snapshot & GC-root the EXACT previous pack lists and ordering of BOTH custom and
            // global BeatmapLevelsRepositories BEFORE any mutation so rollback restores third-party
            // playlist packs, custom pack ordering, and mod pack removals verbatim.
            auto prevRepos = RepoPacksRollbackSnapshot::Capture(_beatmapLevelsModel, _customBeatmapLevelsRepository);

            // Guard the entire publish transaction (including CustomLevelPacksWillRefresh,
            // CustomLevelPacksRefreshed, repoUnrecoverable reset, _areSongsLoaded=true, and
            // SongsLoaded) against synchronous main-thread RefreshLevelPacks() reentrancy.
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                if (st->disposed) return;
                st->repoTxActive = true;
            }
            bool publishTxSucceeded = false;
            RepoTxGuard publishTxGuard{this, st, publishTxSucceeded};

            bool touchedDicts = false;
            bool touchedPacks = false;
            bool touchedIndices = false;
            bool touchedRepo = false;

            try {
                touchedDicts = true;
                if (effectiveFullClear) {
                    _customLevels->Clear();
                    _customWIPLevels->Clear();
                    for (auto const& [k, v] : nextCustomEntries) _customLevels->TryAdd(k, v);
                    for (auto const& [k, v] : nextWipEntries) _customWIPLevels->TryAdd(k, v);
                } else {
                    for (auto const& evPath : evictedPaths) {
                        StringW csEv(evPath);
                        _customLevels->System_Collections_Generic_IDictionary_TKey_TValue__Remove(csEv);
                        _customWIPLevels->System_Collections_Generic_IDictionary_TKey_TValue__Remove(csEv);
                    }
                    for (auto const& [k, v] : nextCustomEntries) {
                        if (!_customLevels->TryAdd(k, v)) _customLevels->set_Item(k, v);
                    }
                    for (auto const& [k, v] : nextWipEntries) {
                        if (!_customWIPLevels->TryAdd(k, v)) _customWIPLevels->set_Item(k, v);
                    }
                }

                touchedPacks = true;
                _customLevelPack->SetLevels(customLevelValues);
                _customLevelPack->SortLevels();

                _customWIPLevelPack->SetLevels(customWIPLevelValues);
                _customWIPLevelPack->SortLevels();

                touchedIndices = true;
                {
                    std::unique_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                    st->activeSnapshot = std::move(newSnapshot);
                    _allLoadedLevels = std::move(allLevels);
                    _levelIdsToLevels = std::move(levelIdsToLevels);
                    _hashesToLevels = std::move(hashesToLevels);
                }

                ExecuteRefreshLevelPacksOnMainThread(
                    _beatmapLevelsModel,
                    _customBeatmapLevelsRepository,
                    _customLevelPack,
                    _customWIPLevelPack,
                    [this]() {
                        CustomLevelPacksWillRefresh.invoke(_customBeatmapLevelsRepository);
                        SongCore::API::Loading::GetCustomLevelPacksWillRefreshEvent().invoke(_customBeatmapLevelsRepository);
                    },
                    [this]() {
                        CustomLevelPacksRefreshed.invoke(_customBeatmapLevelsRepository);
                        SongCore::API::Loading::GetCustomLevelPacksRefreshedEvent().invoke(_customBeatmapLevelsRepository);
                    },
                    &touchedRepo);
            } catch (...) {
                // Roll back visible dictionaries, exact previous pack song sequences, native indices/
                // snapshot, AND both Custom + global BeatmapLevelsRepositories verbatim while
                // prevSnap, prev*PackArrPin, and prevRepos pins stay GC-rooted.
                bool rollbackClean = true;
                if (touchedIndices) {
                    std::unique_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                    st->activeSnapshot = prevSnap;
                    _allLoadedLevels = std::move(prevAllLevels);
                    _levelIdsToLevels = std::move(prevLevelIds);
                    _hashesToLevels = std::move(prevHashes);
                }
                if (touchedPacks) {
                    try {
                        _customLevelPack->SetLevels(std::span<GlobalNamespace::BeatmapLevel* const>(prevCustomPackLevels));
                        _customWIPLevelPack->SetLevels(std::span<GlobalNamespace::BeatmapLevel* const>(prevWipPackLevels));
                    } catch (...) {
                        rollbackClean = false;
                    }
                }
                if (touchedDicts) {
                    if (!RestoreDictEntriesChecked(_customLevels, prevCustomEntries)) rollbackClean = false;
                    if (!RestoreDictEntriesChecked(_customWIPLevels, prevWipEntries)) rollbackClean = false;
                }
                if (touchedRepo) {
                    if (!prevRepos.Restore(_beatmapLevelsModel, _customBeatmapLevelsRepository)) {
                        rollbackClean = false;
                    }
                }
                if (!rollbackClean) {
                    publishStateUnrecoverable = true;
                    std::lock_guard<std::mutex> lk(st->mtx);
                    st->repoUnrecoverable = true;
                }
                throw;
            }

            if (IsStateDisposed(st)) return;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->repoUnrecoverable = false;
            }
            insertedCount = localInserted;
            actualCount = localActualCount;
            _areSongsLoaded = true;
            s_refreshUiBusy.store(false, std::memory_order_release);
            published = true;
            emittedUiFinish = true;
            InvokeSongsLoaded(_allLoadedLevels);
            publishTxSucceeded = true;
            // prevSnap & prev*RepoPacksPin drop ONLY NOW after every visible collection & Repository switched.
        });

        for (auto& holder : threadLevels) holder.clear();
        for (auto& holder : threadExts) holder.clear();

        if (!published || IsStateDisposed(st)) return;

        if (!pendingDeletedSnapshot.empty()) {
            std::lock_guard<std::mutex> lk(st->mtx);
            for (auto const& dp : pendingDeletedSnapshot) {
                st->pendingDeletedPaths.remove(dp);
            }
        }

        // Post-publish optional telemetry + epoch-fenced cache prune/save:
        // Isolate ALL post-publish optional work (including log formatting and cache persistence)
        // so OOM here can NEVER fault the refresh future after SongsLoaded and AreSongsLoaded=true succeeded.
        try {
            INFO("Loaded {} discovered -> {} active songs in {}ms (inserted={}, failed={}, fastHits={}, misses={})",
                 levelVec.size(), actualCount, loadMs, insertedCount, failedLoads.load(),
                 fastHits.load(), fastMisses.load());

            if (!scanHadIoError && transientPreservePaths.empty()) {
                Utils::PruneCacheNotInForEpoch(cacheEpoch, livePaths);
                MarkInitialLoadCompleted(st);
            } else {
                WARNING("Skipping cache prune and initialLoadCompleted (scanHadIoError={}, transientPreserve={})",
                        scanHadIoError, transientPreservePaths.size());
            }
            Utils::SaveSongInfoCacheForEpoch(cacheEpoch);

            INFO("Updated collections after load in {}ms", duration_cast<milliseconds>(high_resolution_clock::now() - collectionUpdateStartTime).count());
            INFO("Refresh performed in {}ms (collect={}ms, load={}ms)",
                 duration_cast<milliseconds>(high_resolution_clock::now() - refreshStartTime).count(),
                 collectMs, loadMs);
        } catch (std::exception const& ce) {
            try { WARNING("Post-publish FastSongCache/logging skipped due to exception: {}", ce.what()); } catch (...) {}
        } catch (...) {
            try { WARNING("Post-publish FastSongCache/logging skipped due to unknown exception"); } catch (...) {}
        }
    }

    // Kept for binary ABI symbol compatibility; loop check now holds levelsItrMutex cleanly.
    void RuntimeSongLoader::RefreshSongWorkerThread(std::mutex* levelsItrMutex, std::set<LevelPathAndWip>::const_iterator* levelsItr, std::set<LevelPathAndWip>::const_iterator* levelsEnd) {
        auto NextLevel = [](std::mutex& mtx, std::set<LevelPathAndWip>::const_iterator& itr,
                            std::set<LevelPathAndWip>::const_iterator& end, LevelPathAndWip& out) -> bool {
            std::lock_guard<std::mutex> lock(mtx);
            if (itr != end) {
                out = *itr;
                ++itr;
                return true;
            }
            return false;
        };

        LevelPathAndWip item;
        while (NextLevel(*levelsItrMutex, *levelsItr, *levelsEnd, item)) {
            auto const& [levelPath, isWip] = item;
            if (levelPath.empty()) {
                DecrementAtomicClamped(_totalSongs);
                continue;
            }

            try {
                CustomBeatmapLevel* level = nullptr;
                StringW csLevelPath(levelPath.string());
                auto targetDict = isWip ? _customWIPLevels : _customLevels;

                if (targetDict->ContainsKey(csLevelPath)) {
                    level = targetDict->get_Item(levelPath.string());
                }

                if (!level) {
                    static Version v4(4);
                    std::filesystem::path infoPath;
                    if (!Utils::ResolveSongFile(levelPath, "info.dat", infoPath) || !Utils::IsRegularFile(infoPath)) {
                        Utils::ResolveSongFile(levelPath, "Info.dat", infoPath);
                    }
                    auto v = VersionFromFilePath(infoPath);
                    if (v < v4) {
                        auto saveData = _levelLoader->GetSaveDataFromV3(levelPath);
                        if (saveData) {
                            std::string hash;
                            level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                        }
                    } else {
                        auto saveData = _levelLoader->GetSaveDataFromV4(levelPath);
                        if (saveData) {
                            std::string hash;
                            level = _levelLoader->LoadCustomBeatmapLevel(levelPath, isWip, saveData, hash);
                        }
                    }
                }

                if (level) {
                    targetDict->TryAdd(levelPath.string(), level);
                    _loadedSongs++;
                } else {
                    DecrementAtomicClamped(_totalSongs);
                    WARNING("Somehow failed to load song at path {}", levelPath.string());
                }
            } catch (std::exception const& e) {
                ERROR("Caught exception of type {} while loading song @ path '{}', song will be skipped! what: {}", typeid(e).name(), levelPath.string(), e.what());
                DecrementAtomicClamped(_totalSongs);
            } catch (...) {
                ERROR("Caught exception of unknown type (current_exception typeid: {}) while loading song @ path '{}', song will be skipped!", typeid(std::current_exception()).name(), levelPath.string());
                DecrementAtomicClamped(_totalSongs);
            }
        }
    }

    void RuntimeSongLoader::RefreshLevelPacks() {
        auto selfPin = std::make_shared<SafePtr<RuntimeSongLoader>>(this);
        auto st = LookupLoaderState(this);
        if (!st || IsStateDisposed(st)) return;

        RunOnMainThreadSyncNoThrow([this, selfPin = std::move(selfPin), st = std::move(st)]() {
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                if (st->disposed) return;
                if (st->repoTxActive) {
                    // Defer reentrant RefreshLevelPacks() invoked from inside a Repository
                    // transaction callback (e.g. CustomLevelPacksWillRefresh / Refreshed / SongsLoaded)
                    // until the outer transaction finishes cleanly, avoiding nested mutation or
                    // outer state overwriting inner rollback failure.
                    st->pendingPackRefresh = true;
                    return;
                }
                st->repoTxActive = true;
            }
            bool standaloneTxSucceeded = false;
            RepoTxGuard standaloneTxGuard{this, st, standaloneTxSucceeded};

            auto prevRepos = RepoPacksRollbackSnapshot::Capture(_beatmapLevelsModel, _customBeatmapLevelsRepository);
            bool touchedRepo = false;
            try {
                ExecuteRefreshLevelPacksOnMainThread(
                    _beatmapLevelsModel,
                    _customBeatmapLevelsRepository,
                    _customLevelPack,
                    _customWIPLevelPack,
                    [this]() {
                        CustomLevelPacksWillRefresh.invoke(_customBeatmapLevelsRepository);
                        SongCore::API::Loading::GetCustomLevelPacksWillRefreshEvent().invoke(_customBeatmapLevelsRepository);
                    },
                    [this]() {
                        CustomLevelPacksRefreshed.invoke(_customBeatmapLevelsRepository);
                        SongCore::API::Loading::GetCustomLevelPacksRefreshedEvent().invoke(_customBeatmapLevelsRepository);
                    },
                    &touchedRepo);
                standaloneTxSucceeded = true;
            } catch (std::exception const& e) {
                if (touchedRepo && !prevRepos.Restore(_beatmapLevelsModel, _customBeatmapLevelsRepository)) {
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        st->repoUnrecoverable = true;
                    }
                    _areSongsLoaded = false;
                    try {
                        ERROR("RefreshLevelPacks rollback failed; marked repoUnrecoverable & AreSongsLoaded=false (cause: {})", e.what());
                    } catch (...) {}
                } else {
                    try {
                        ERROR("RefreshLevelPacks failed (rolled back): {}", e.what());
                    } catch (...) {}
                }
            } catch (...) {
                if (touchedRepo && !prevRepos.Restore(_beatmapLevelsModel, _customBeatmapLevelsRepository)) {
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        st->repoUnrecoverable = true;
                    }
                    _areSongsLoaded = false;
                    try {
                        ERROR("RefreshLevelPacks rollback failed; marked repoUnrecoverable & AreSongsLoaded=false (unknown exception)");
                    } catch (...) {}
                } else {
                    try {
                        ERROR("RefreshLevelPacks failed with unknown exception (rolled back)");
                    } catch (...) {}
                }
            }
        });
    }

    void RuntimeSongLoader::DeleteSong_internal(std::filesystem::path levelPath) {
        std::shared_ptr<LoaderState> st;
        std::shared_ptr<SafePtr<CustomBeatmapLevel>> expectedLevelPin;
        std::shared_ptr<SafePtr<RuntimeSongLoader>> fallbackSelfPin;

        if (tl_deleteCallContext) {
            st = tl_deleteCallContext->boundState;
            expectedLevelPin = tl_deleteCallContext->expectedLevelPin;
        } else {
            fallbackSelfPin = std::make_shared<SafePtr<RuntimeSongLoader>>(this);
            st = LookupLoaderState(this);
        }
        if (!st || IsStateDisposed(st)) return;

        uint64_t const cacheEpoch = GetStateCacheEpoch(st);
        std::string const pathStr = levelPath.string();
        std::string const deleteKey = NormalizeDeleteKey(pathStr);

        bool deleted = false;
        {
            // Construct DeleteGuard (including std::string key allocation) BEFORE mutating
            // activeDeletePaths or activeDeletes so allocation exceptions can NEVER leak
            // activeDeletes and deadlock future refreshes.
            struct DeleteGuard {
                std::shared_ptr<LoaderState> st;
                std::string key;
                bool active{false};
                ~DeleteGuard() {
                    if (!active) return;
                    std::lock_guard<std::mutex> gLk(st->mtx);
                    st->activeDeletePaths.erase(key);
                    --st->activeDeletes;
                    st->cv.notify_all();
                }
            } delGuard{st, deleteKey, false};

            {
                std::unique_lock<std::mutex> lk(st->mtx);
                // Serialize deletes strictly (activeDeletes == 0) alongside !refreshRunning so
                // pre-staging the post-delete snapshot BEFORE remove_all() and committing via
                // noexcept swap AFTER remove_all() cannot race with any concurrent mutation.
                st->cv.wait(lk, [&]() {
                    return st->disposed || (!st->refreshRunning && st->activeDeletes == 0);
                });
                if (st->disposed) return;
                st->activeDeletePaths.insert(deleteKey);
                ++st->activeDeletes;
                delGuard.active = true;
            }

            INFO("Deleting song @ path {}", pathStr);
            bool foundInDict = false;
            bool isWipDict = false;
            bool wasNullEntry = false;
            bool identityMismatch = false;
            SafePtr<CustomBeatmapLevel> levelPin;
            DiskSongIdentity recordedDiskId{};

            RunOnMainThreadSyncThrowing([this, st, &pathStr, &expectedLevelPin,
                                         &foundInDict, &isWipDict, &wasNullEntry,
                                         &identityMismatch, &levelPin, &recordedDiskId]() {
                if (IsStateDisposed(st)) return;
                auto csPath = StringW(pathStr);
                SongDict* targetDict = nullptr;
                CustomBeatmapLevel* level = nullptr;

                if (_customLevels && _customLevels->ContainsKey(csPath)) {
                    targetDict = _customLevels;
                    isWipDict = false;
                    level = _customLevels->get_Item(csPath);
                } else if (_customWIPLevels && _customWIPLevels->ContainsKey(csPath)) {
                    targetDict = _customWIPLevels;
                    isWipDict = true;
                    level = _customWIPLevels->get_Item(csPath);
                }

                if (!targetDict) return;
                foundInDict = true;

                if (!level) {
                    wasNullEntry = true;
                    targetDict->System_Collections_Generic_IDictionary_TKey_TValue__Remove(csPath);
                    return;
                }

                if (expectedLevelPin) {
                    if (!static_cast<bool>(*expectedLevelPin) || level != expectedLevelPin->ptr()) {
                        identityMismatch = true;
                        return;
                    }
                }

                // Retrieve the recorded on-disk identity (dirDev, dirIno, info.dat stamp, levelId)
                // from the active snapshot to bind the managed object to its exact disk folder.
                std::shared_ptr<PinnedLevelsSnapshot const> snap;
                {
                    std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                    snap = st->activeSnapshot;
                }
                if (snap) {
                    auto dit = snap->diskIdentities.find(pathStr);
                    if (dit != snap->diskIdentities.end() && dit->second.valid) {
                        std::string levelIdLower = level->levelID ? lowerString(static_cast<std::string>(level->levelID)) : std::string();
                        if (dit->second.levelId.empty() || dit->second.levelId == levelIdLower) {
                            recordedDiskId = dit->second;
                        }
                    }
                }

                levelPin.emplace(level);
            });

            if (IsStateDisposed(st)) return;

            if (!foundInDict) {
                WARNING("Level with path {} was attempted to be deleted, but it couldn't be found in the songloader dictionaries! returning...", pathStr);
                return;
            }
            if (wasNullEntry) {
                WARNING("Somehow the stored beatmap level was null, just removing from the dictionary and nothing else...");
                Utils::RemoveCachedInfoForEpoch(cacheEpoch, levelPath);
                return;
            }
            if (identityMismatch || !static_cast<bool>(levelPin)) {
                ERROR("Refusing deletion of '{}': dictionary entry no longer matches requested CustomBeatmapLevel identity", pathStr);
                return;
            }
            if (!recordedDiskId.valid) {
                ERROR("Refusing deletion of '{}': missing verified on-disk song identity binding", pathStr);
                return;
            }

            // Recursive data-loss + on-disk identity guard (dirDev/dirIno + info.dat stamp +
            // zero child songs at any depth + fail-closed on any scan error).
            bool missingInfoNoIoErr = false;
            auto safety = VerifySafeStandaloneSongDir(pathStr, recordedDiskId, &missingInfoNoIoErr);
            if (safety != DeleteDirSafety::SafeStandaloneSong) {
                ERROR("Refusing recursive deletion of '{}': failed standalone song / disk identity check (status={})",
                      pathStr, static_cast<int>(safety));
                if (safety == DeleteDirSafety::NotStandaloneOrHasChildSongs && missingInfoNoIoErr) {
                    Utils::RemoveCachedInfoForEpoch(cacheEpoch, levelPath);
                }
                return;
            }

            InvokeSongWillBeDeleted(levelPin.ptr());
            if (IsStateDisposed(st)) return;

            // Re-verify BOTH dictionary object identity AND on-disk directory/info.dat identity
            // AFTER external SongWillBeDeleted listeners return (closes TOCTOU window).
            bool stillSameIdentity = false;
            RunOnMainThreadSyncThrowing([this, st, isWipDict, &pathStr, &levelPin, &stillSameIdentity]() {
                if (IsStateDisposed(st)) return;
                auto* targetDict = isWipDict ? _customWIPLevels : _customLevels;
                if (!targetDict) return;
                auto csPath = StringW(pathStr);
                CustomBeatmapLevel* current = nullptr;
                if (targetDict->TryGetValue(csPath, byref(current)) && current == levelPin.ptr()) {
                    stillSameIdentity = true;
                }
            });

            if (!stillSameIdentity) {
                WARNING("Aborting deletion of '{}': target song identity changed during SongWillBeDeleted", pathStr);
                return;
            }
            if (VerifySafeStandaloneSongDir(pathStr, recordedDiskId) != DeleteDirSafety::SafeStandaloneSong) {
                ERROR("Aborting deletion of '{}': directory failed post-event disk identity / safety check", pathStr);
                return;
            }

            // Pre-stage ALL fallible allocations (post-delete vectors, maps, managed StringW key,
            // new PinnedLevelsSnapshot, AND recovery node for pendingDeletedPaths) BEFORE executing
            // irreversible std::filesystem::remove_all(). If staging throws OOM, abort cleanly
            // with disk, dicts, and indices 100% untouched.
            std::list<std::string> recoveryPathNode;
            recoveryPathNode.push_back(pathStr);

            std::vector<CustomBeatmapLevel*> preparedLevels;
            std::unordered_map<std::string, CustomBeatmapLevel*> preparedLevelIds;
            std::unordered_map<std::string, CustomBeatmapLevel*> preparedHashes;
            std::shared_ptr<PinnedLevelsSnapshot const> preparedSnap;
            SafePtr<Il2CppString> preparedCsPathPin;
            bool stagedOk = false;

            RunOnMainThreadSyncThrowing([this, st, isWipDict, &pathStr, &levelPin,
                                         &preparedLevels, &preparedLevelIds, &preparedHashes,
                                         &preparedSnap, &preparedCsPathPin, &stagedOk]() {
                if (IsStateDisposed(st)) return;

                auto* targetDict = isWipDict ? _customWIPLevels : _customLevels;
                if (!targetDict) return;
                auto csPath = StringW(pathStr);
                CustomBeatmapLevel* current = nullptr;
                if (!targetDict->TryGetValue(csPath, byref(current)) || current != levelPin.ptr()) {
                    return;
                }

                preparedCsPathPin.emplace(static_cast<Il2CppString*>(csPath));

                CustomBeatmapLevel* const deletedLevel = levelPin.ptr();
                std::unordered_map<std::string, DiskSongIdentity> updatedDiskIds;
                {
                    std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                    preparedLevels = st->activeSnapshot ? st->activeSnapshot->allLevels : _allLoadedLevels;
                    preparedLevelIds = _levelIdsToLevels;
                    preparedHashes = _hashesToLevels;
                    if (st->activeSnapshot) {
                        updatedDiskIds = st->activeSnapshot->diskIdentities;
                    }
                }

                preparedLevels.erase(
                    std::remove(preparedLevels.begin(), preparedLevels.end(), deletedLevel),
                    preparedLevels.end());
                updatedDiskIds.erase(pathStr);

                if (deletedLevel && deletedLevel->levelID) {
                    std::string const lid = lowerString(static_cast<std::string>(deletedLevel->levelID));
                    auto lit = preparedLevelIds.find(lid);
                    if (lit != preparedLevelIds.end() && lit->second == deletedLevel) {
                        preparedLevelIds.erase(lit);
                        for (auto* cand : preparedLevels) {
                            if (cand && cand->levelID &&
                                lowerString(static_cast<std::string>(cand->levelID)) == lid) {
                                preparedLevelIds.emplace(lid, cand);
                                break;
                            }
                        }
                    }

                    std::string const h = std::string(GetHashFromLevelID(lid));
                    auto hit = preparedHashes.find(h);
                    if (hit != preparedHashes.end() && hit->second == deletedLevel) {
                        preparedHashes.erase(hit);
                        for (auto* cand : preparedLevels) {
                            if (cand && cand->levelID) {
                                std::string candLid = lowerString(static_cast<std::string>(cand->levelID));
                                if (GetHashFromLevelID(candLid) == h) {
                                    preparedHashes.emplace(h, cand);
                                    break;
                                }
                            }
                        }
                    }
                }

                preparedSnap = BuildPinnedSnapshot(preparedLevels, preparedLevelIds, updatedDiskIds);
                stagedOk = true;
            });

            if (!stagedOk || IsStateDisposed(st)) return;

            // Final disk identity & recursive safety re-verification AFTER all main-thread
            // pre-staging completes and IMMEDIATELY BEFORE irreversible std::filesystem::remove_all().
            if (VerifySafeStandaloneSongDir(pathStr, recordedDiskId) != DeleteDirSafety::SafeStandaloneSong) {
                ERROR("Aborting deletion of '{}': directory failed final post-staging disk identity / safety check", pathStr);
                return;
            }

            std::error_code removeEc;
            std::uintmax_t removedCount = 0;
            std::error_code existsEc;
            bool stillExists = true;
            bool removeThrew = false;
            try {
                removedCount = std::filesystem::remove_all(levelPath, removeEc);
                stillExists = std::filesystem::exists(levelPath, existsEc);
            } catch (...) {
                removeThrew = true;
            }

            if (removeThrew || removeEc || existsEc || stillExists || removedCount == 0) {
                // 1. FIRST execute 100% noexcept zero-allocation cache eviction & recovery-queue
                //    splice BEFORE constructing any std::string / error_code::message() log!
                Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);
                {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    st->pendingDeletedPaths.splice(st->pendingDeletedPaths.end(), recoveryPathNode);
                }
                // 2. ONLY AFTER durable recovery registration, emit best-effort diagnostic logging.
                try {
                    if (removeThrew) {
                        ERROR("Exception during remove_all/exists for song folder '{}'; queued path for forced reconciliation on next refresh without emitting SongDeleted",
                              pathStr);
                    } else {
                        ERROR("Failed to confirm removal of song folder '{}' (removed={}, removeEc='{}', existsEc='{}', stillExists={}); queued path for forced reconciliation on next refresh without emitting SongDeleted",
                              pathStr, removedCount, removeEc.message(), existsEc.message(), stillExists);
                    }
                } catch (...) {
                }
                return;
            }

            // 1. Commit pre-staged locked native snapshot & ID/hash indices immediately via noexcept
            //    zero-allocation move-swap (fenced against concurrent Dispose() via disposedAtomic).
            //    _allLoadedLevels is intentionally committed on the Unity main thread in Step 3 so
            //    main-thread readers of the frozen inline AllLevels span getter can NEVER data-race
            //    with background writes!
            std::shared_ptr<PinnedLevelsSnapshot const> oldSnap;
            bool disposedBeforeCommit = false;
            {
                std::unique_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                if (st->disposedAtomic.load(std::memory_order_acquire)) {
                    disposedBeforeCommit = true;
                } else {
                    oldSnap = std::move(st->activeSnapshot);
                    st->activeSnapshot = std::move(preparedSnap);
                    _levelIdsToLevels = std::move(preparedLevelIds);
                    _hashesToLevels = std::move(preparedHashes);
                }
            }

            // 2. Evict FastSongCache entry via noexcept zero-allocation string overload.
            Utils::RemoveCachedInfoForEpoch(cacheEpoch, pathStr);

            if (disposedBeforeCommit) {
                return;
            }

            // 3. Commit _allLoadedLevels (main-thread-only vector) and managed dictionary removal
            //    on Unity main thread with explicit success tracking; if scheduling or removal fails,
            //    zero-alloc splice pathStr into pendingDeletedPaths so the very next refresh (even soft)
            //    purges both the dictionary and _allLoadedLevels, and do NOT emit SongDeleted.
            bool dictCommitted = false;
            bool mainThreadCommitThrew = false;
            try {
                RunOnMainThreadSyncThrowing([this, st, isWipDict, &pathStr,
                                             &preparedLevels, &preparedCsPathPin, &dictCommitted]() {
                    if (IsStateDisposed(st)) return;
                    {
                        std::unique_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
                        if (st->disposedAtomic.load(std::memory_order_acquire)) return;
                        _allLoadedLevels = std::move(preparedLevels);
                    }
                    auto* targetDict = isWipDict ? _customWIPLevels : _customLevels;
                    if (!targetDict || !static_cast<bool>(preparedCsPathPin)) return;
                    StringW csKey(preparedCsPathPin.ptr());
                    if (targetDict->System_Collections_Generic_IDictionary_TKey_TValue__Remove(csKey) ||
                        !targetDict->ContainsKey(csKey)) {
                        dictCommitted = true;
                    } else {
                        WARNING("Failed to remove beatmap for {} from dictionary!", pathStr);
                    }
                });
            } catch (...) {
                mainThreadCommitThrew = true;
            }

            if (dictCommitted) {
                deleted = true;
            } else {
                // 1. FIRST execute 100% noexcept zero-allocation splice into pendingDeletedPaths
                //    BEFORE any diagnostic logging!
                {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    st->pendingDeletedPaths.splice(st->pendingDeletedPaths.end(), recoveryPathNode);
                }
                // 2. Best-effort diagnostic logging only after recovery node is safely registered.
                try {
                    ERROR("Post-delete managed dictionary commit incomplete for '{}' (threw={}); queued for forced eviction on next refresh and suppressing SongDeleted",
                          pathStr, mainThreadCommitThrew);
                } catch (...) {
                }
            }
        }

        if (deleted && !IsStateDisposed(st)) {
            InvokeSongDeleted();
        }
    }

    // Path-based overload resolves whichever song currently resides at levelPath when the
    // serialized delete executes (after any in-flight refresh finishes).
    std::future<void> RuntimeSongLoader::DeleteSong(std::filesystem::path const& levelPath) {
        auto selfPin = std::make_shared<SafePtr<RuntimeSongLoader>>(this);
        auto st = LookupLoaderState(this);
        return il2cpp_utils::il2cpp_async(
            std::launch::async,
            [this, selfPin = std::move(selfPin), st = std::move(st), levelPath]() mutable {
                ScopedDeleteCallContext ctxGuard(std::move(st), nullptr);
                DeleteSong_internal(std::move(levelPath));
            });
    }

    std::future<void> RuntimeSongLoader::DeleteSong(CustomBeatmapLevel* beatmapLevel) {
        if (!beatmapLevel || beatmapLevel->customLevelPath.empty()) return std::future<void>();
        auto selfPin = std::make_shared<SafePtr<RuntimeSongLoader>>(this);
        auto st = LookupLoaderState(this);
        auto expectedLevelPin = std::make_shared<SafePtr<CustomBeatmapLevel>>(beatmapLevel);
        std::filesystem::path levelPath(std::string(beatmapLevel->customLevelPath));
        return il2cpp_utils::il2cpp_async(
            std::launch::async,
            [this, selfPin = std::move(selfPin), st = std::move(st),
             expectedLevelPin = std::move(expectedLevelPin), levelPath = std::move(levelPath)]() mutable {
                ScopedDeleteCallContext ctxGuard(std::move(st), std::move(expectedLevelPin));
                DeleteSong_internal(std::move(levelPath));
            });
    }

    CustomBeatmapLevel* RuntimeSongLoader::GetLevelByPath(std::filesystem::path const& levelPath) {
        // Query ONLY the atomically-swapped immutable PinnedLevelsSnapshot (never falls back to
        // half-populated live dictionaries during first publish or after Dispose).
        auto st = LookupLoaderState(this);
        if (!st) return nullptr;
        std::shared_ptr<PinnedLevelsSnapshot const> snap;
        {
            std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
            snap = st->activeSnapshot;
        }
        if (!snap) return nullptr;
        auto it = snap->pathsToLevels.find(levelPath.string());
        return (it != snap->pathsToLevels.end()) ? it->second : nullptr;
    }

    CustomBeatmapLevel* RuntimeSongLoader::GetLevelByLevelID(std::string_view levelID) {
        std::string idString(lowerString(levelID));
        std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
        auto itr = _levelIdsToLevels.find(idString);
        if (itr != _levelIdsToLevels.end()) return itr->second;
        return nullptr;
    }

    CustomBeatmapLevel* RuntimeSongLoader::GetLevelByHash(std::string_view hash_view) {
        std::string hashString = lowerString(hash_view);
        std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
        auto itr = _hashesToLevels.find(hashString);
        if (itr != _hashesToLevels.end()) return itr->second;
        return nullptr;
    }

    CustomBeatmapLevel* RuntimeSongLoader::GetLevelByFunction(std::function<bool(CustomBeatmapLevel*)> searchFunction) {
        if (!searchFunction) return nullptr;
        // Always hold an immutable PinnedLevelsSnapshot (explicitly GC-rooting BOTH levels AND
        // their private SaveData/BeatmapLevelData extensions); never falls back to unrooted raw
        // pointer copies when disposed or before initial publish.
        auto st = LookupLoaderState(this);
        if (!st) return nullptr;
        std::shared_ptr<PinnedLevelsSnapshot const> snap;
        {
            std::shared_lock<std::shared_mutex> idxLock(s_levelsIndexMutex);
            snap = st->activeSnapshot;
        }
        if (!snap) return nullptr;
        auto levelItr = std::find_if(snap->allLevels.begin(), snap->allLevels.end(), searchFunction);
        if (levelItr == snap->allLevels.end()) return nullptr;
        return *levelItr;
    }

    std::filesystem::path RuntimeSongLoader::get_SongPath() const {
        return SongCore::API::Loading::GetPreferredCustomLevelPath();
    }

    std::filesystem::path RuntimeSongLoader::get_WIPSongPath() const {
        return SongCore::API::Loading::GetPreferredCustomWIPLevelPath();
    }

    std::string_view RuntimeSongLoader::GetHashFromLevelID(std::string_view levelid) {
        if (!levelid.starts_with("custom_level_")) return levelid;
        levelid = levelid.substr(13);
        return levelid.substr(0, levelid.find(' '));
    }

    std::u16string_view RuntimeSongLoader::GetHashFromLevelID(std::u16string_view levelid) {
        if (!levelid.starts_with(u"custom_level_")) return levelid;
        levelid = levelid.substr(13);
        return levelid.substr(0, levelid.find(u' '));
    }

#define EVENT_MAIN_THREAD_INVOKE_WRAPPER(event, ...) do { \
    auto eventState = LookupLoaderState(this); \
    if (!eventState || IsStateDisposed(eventState)) break; \
    RunOnMainThreadSyncNoThrow([this, eventState = std::move(eventState) __VA_OPT__(, __VA_ARGS__)]() { \
        if (IsStateDisposed(eventState)) return; \
        event.invoke(__VA_ARGS__); \
        SongCore::API::Loading::Get##event##Event().invoke(__VA_ARGS__); \
    }); \
} while (0)

    void RuntimeSongLoader::InvokeSongsWillRefresh() const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(SongsWillRefresh);
    }

    void RuntimeSongLoader::InvokeSongsLoaded(std::span<CustomBeatmapLevel* const> levels) const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(SongsLoaded, levels);
    }

    void RuntimeSongLoader::InvokeCustomLevelPacksWillRefresh(SongCore::SongLoader::CustomBeatmapLevelsRepository* customLevelsRepository) const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(CustomLevelPacksWillRefresh, customLevelsRepository);
    }

    void RuntimeSongLoader::InvokeCustomLevelPacksRefreshed(SongCore::SongLoader::CustomBeatmapLevelsRepository* customLevelsRepository) const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(CustomLevelPacksRefreshed, customLevelsRepository);
    }

    void RuntimeSongLoader::InvokeSongWillBeDeleted(CustomBeatmapLevel* level) const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(SongWillBeDeleted, level);
    }

    void RuntimeSongLoader::InvokeSongDeleted() const {
        EVENT_MAIN_THREAD_INVOKE_WRAPPER(SongDeleted);
    }
}
