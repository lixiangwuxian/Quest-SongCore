#include "SongLoader/LevelLoader.hpp"
#include "BeatmapLevelSaveDataVersion4/AudioSaveData.hpp"
#include "BeatmapLevelSaveDataVersion4/BeatmapLevelSaveData.hpp"
#include "CustomJSONData.hpp"
#include "GlobalNamespace/ColorScheme.hpp"
#include "SongCore.hpp"
#include "SongLoader/RuntimeSongLoader.hpp"
#include "SongLoader/RuntimeSongLoaderInternal.hpp"
#include "UnityEngine/Color.hpp"
#include "Utils/WavRiff.hpp"
#include "logging.hpp"
#include "Utils/Hashing.hpp"
#include "Utils/File.hpp"
#include "Utils/OggVorbis.hpp"
#include "Utils/Cache.hpp"
#include "Utils/Errors.hpp"

#include "bsml/shared/Helpers/utilities.hpp"
#include "GlobalNamespace/BeatmapDifficultySerializedMethods.hpp"
#include "GlobalNamespace/BeatmapCharacteristicSO.hpp"
#include "GlobalNamespace/BeatmapLevelColorSchemeSaveData.hpp"
#include "GlobalNamespace/PlayerSaveData.hpp"
#include "GlobalNamespace/EnvironmentName.hpp"
#include "GlobalNamespace/BeatmapBasicData.hpp"
#include "GlobalNamespace/BpmTimeProcessor.hpp"
#include "UnityEngine/JsonUtility.hpp"
#include "BeatmapSaveDataVersion3/BeatmapSaveData.hpp"
#include "BeatmapSaveDataVersion3/BeatmapSaveDataItem.hpp"
#include "BeatmapSaveDataVersion4/BeatmapSaveData.hpp"
#include "BeatmapSaveDataVersion4/LightshowSaveData.hpp"
#include "BeatmapSaveDataVersion4/BeatIndex.hpp"
#include "BeatmapSaveDataVersion4/BeatmapBeatIndex.hpp"
#include "Newtonsoft/Json/JsonConvert.hpp"
#include "utf8.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <limits>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <sys/stat.h>
#include "beatsaber-hook/shared/rapidjson/include/rapidjson/error/en.h"

DEFINE_TYPE(SongCore::SongLoader, LevelLoader);

namespace SongCore::SongLoader {

namespace {

// Thread-safe empty StringW: perform the lazy ConstString -> Il2CppString* conversion
// (which initializes ConstString::klass) strictly ONCE inside the C++11 guard-protected
// local static initializer so concurrent worker threads have zero data race.
inline StringW EmptyStringLocal() {
    static ConstString empty("");
    static Il2CppString* const ptr = static_cast<Il2CppString*>(empty);
    return StringW(ptr);
}

// Write barrier helper for managed reference-type ArrayW element assignments
// (prevents missing barrier updates under incremental Boehm GC).
template <typename T>
inline void SetArrayRef(ArrayW<T>& arr, size_t idx, T value) {
    void* rawVal = nullptr;
    if constexpr (std::is_pointer_v<T>) {
        rawVal = static_cast<void*>(value);
    } else {
        rawVal = value.convert();
    }
    il2cpp_functions::gc_wbarrier_set_field(
        reinterpret_cast<Il2CppObject*>(arr.convert()),
        reinterpret_cast<void**>(&arr[idx]),
        rawVal);
}

inline StringW MakeStringW(SongCore::CustomJSONData::ValueUTF16 const& v) {
    if (!v.IsString()) return EmptyStringLocal();
    auto len = v.GetStringLength();
    if (len == 0) return EmptyStringLocal();
    return StringW(std::u16string_view(v.GetString(), len));
}

inline StringW ReadJsonString(SongCore::CustomJSONData::ValueUTF16 const& obj, char16_t const* key) {
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsString()) return EmptyStringLocal();
    auto len = it->value.GetStringLength();
    if (len == 0) return EmptyStringLocal();
    return StringW(std::u16string_view(it->value.GetString(), len));
}

inline float ReadJsonFloat(SongCore::CustomJSONData::ValueUTF16 const& obj, char16_t const* key, float fallback = 0.0f) {
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsNumber()) return fallback;
    double d = it->value.GetDouble();
    if (!std::isfinite(d) ||
        d < static_cast<double>(std::numeric_limits<float>::lowest()) ||
        d > static_cast<double>(std::numeric_limits<float>::max())) {
        return fallback;
    }
    return static_cast<float>(d);
}

inline int ReadJsonInt(SongCore::CustomJSONData::ValueUTF16 const& obj, char16_t const* key, int fallback = 0) {
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsNumber()) return fallback;
    if (it->value.IsInt()) return it->value.GetInt();
    if (it->value.IsInt64()) {
        int64_t v = it->value.GetInt64();
        if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return fallback;
        return static_cast<int>(v);
    }
    if (it->value.IsUint64()) {
        uint64_t v = it->value.GetUint64();
        if (v > static_cast<uint64_t>(std::numeric_limits<int>::max())) return fallback;
        return static_cast<int>(v);
    }
    double d = it->value.GetDouble();
    if (!std::isfinite(d) ||
        d < static_cast<double>(std::numeric_limits<int>::min()) ||
        d > static_cast<double>(std::numeric_limits<int>::max())) {
        return fallback;
    }
    return static_cast<int>(d);
}

inline bool ReadJsonBool(SongCore::CustomJSONData::ValueUTF16 const& obj, char16_t const* key, bool fallback = false) {
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsBool()) return fallback;
    return it->value.GetBool();
}

inline UnityEngine::Color ReadJsonColor(SongCore::CustomJSONData::ValueUTF16 const& obj, char16_t const* key) {
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsObject()) return {0.0f, 0.0f, 0.0f, 0.0f};
    auto const& c = it->value;
    return {
        ReadJsonFloat(c, u"r", 0.0f),
        ReadJsonFloat(c, u"g", 0.0f),
        ReadJsonFloat(c, u"b", 0.0f),
        ReadJsonFloat(c, u"a", 0.0f)
    };
}

// Validate every DOM structural invariant assumed by SongCore::CustomJSONData::
// BasicCustomLevelDetails::DeserializeV3 / BasicCustomDifficultyBeatmapDetailsSet::DeserializeV3
// before publishing CustomLevelInfoSaveDataV2 so selecting a malformed map never crashes.
bool ValidateV3SaveDataDom(SongCore::CustomJSONData::DocumentUTF16 const& doc) {
    if (!doc.IsObject()) return false;

    auto setsIt = doc.FindMember(u"_difficultyBeatmapSets");
    if (setsIt == doc.MemberEnd() || !setsIt->value.IsArray()) return false;

    for (auto const& setVal : setsIt->value.GetArray()) {
        if (!setVal.IsObject()) return false;

        auto charIt = setVal.FindMember(u"_beatmapCharacteristicName");
        if (charIt == setVal.MemberEnd() || !charIt->value.IsString()) return false;

        auto setCdIt = setVal.FindMember(u"_customData");
        if (setCdIt != setVal.MemberEnd() && setCdIt->value.IsObject()) {
            auto const& scd = setCdIt->value;
            auto lblIt = scd.FindMember(u"_characteristicLabel");
            if (lblIt != scd.MemberEnd() && !lblIt->value.IsString()) return false;
            auto iconIt = scd.FindMember(u"_characteristicIconImageFilename");
            if (iconIt != scd.MemberEnd() && !iconIt->value.IsString()) return false;
        }

        auto diffsIt = setVal.FindMember(u"_difficultyBeatmaps");
        if (diffsIt == setVal.MemberEnd() || !diffsIt->value.IsArray()) return false;

        for (auto const& diffVal : diffsIt->value.GetArray()) {
            if (!diffVal.IsObject()) return false;
            auto dIt = diffVal.FindMember(u"_difficulty");
            if (dIt == diffVal.MemberEnd() || !dIt->value.IsString()) return false;
            auto fIt = diffVal.FindMember(u"_beatmapFilename");
            if (fIt == diffVal.MemberEnd() || !fIt->value.IsString()) return false;
        }
    }

    auto rootCdIt = doc.FindMember(u"_customData");
    if (rootCdIt != doc.MemberEnd() && rootCdIt->value.IsObject()) {
        auto contribIt = rootCdIt->value.FindMember(u"_contributors");
        if (contribIt != rootCdIt->value.MemberEnd() && contribIt->value.IsArray()) {
            for (auto const& c : contribIt->value.GetArray()) {
                if (!c.IsObject()) return false;
                auto nIt = c.FindMember(u"_name");
                if (nIt != c.MemberEnd() && !nIt->value.IsString()) return false;
                auto rIt = c.FindMember(u"_role");
                if (rIt != c.MemberEnd() && !rIt->value.IsString()) return false;
                auto iIt = c.FindMember(u"_iconPath");
                if (iIt != c.MemberEnd() && !iIt->value.IsString()) return false;
            }
        }
    }

    return true;
}

// Thread-safe GC-rooted lookup caches for EnvironmentsListModel and BeatmapCharacteristicCollection.
struct CachedEnvEntry {
    bool isNegative{false};
    SafePtrUnity<GlobalNamespace::EnvironmentInfoSO> ptr;
};

std::shared_mutex g_lookupCacheMutex;
GlobalNamespace::EnvironmentsListModel* g_cachedEnvModel = nullptr;
std::unordered_map<std::string, SafePtrUnity<GlobalNamespace::EnvironmentInfoSO>> g_envCacheNormal;
std::unordered_map<std::string, SafePtrUnity<GlobalNamespace::EnvironmentInfoSO>> g_envCacheCircle;
std::unordered_map<std::string, CachedEnvEntry> g_envCacheExact;

GlobalNamespace::BeatmapCharacteristicCollection* g_cachedCharColl = nullptr;
std::unordered_map<std::string, SafePtrUnity<GlobalNamespace::BeatmapCharacteristicSO>> g_charCache;
std::atomic<uint64_t> g_charCacheGen{0};
std::mutex g_characteristicsSyncMutex;

void ResetEnvCachesIfModelChangedUnlocked(GlobalNamespace::EnvironmentsListModel* model) {
    if (g_cachedEnvModel != model) {
        g_cachedEnvModel = model;
        g_envCacheNormal.clear();
        g_envCacheCircle.clear();
        g_envCacheExact.clear();
    }
}

void StoreUnityCacheEntry(
    std::unordered_map<std::string, SafePtrUnity<GlobalNamespace::EnvironmentInfoSO>>& map,
    std::string const& key,
    GlobalNamespace::EnvironmentInfoSO* val) {
    auto it = map.find(key);
    if (it != map.end()) {
        if (val) it->second.emplace(val);
        else it->second.clear();
    } else if (val) {
        map.emplace(key, val);
    } else {
        map.emplace(key, SafePtrUnity<GlobalNamespace::EnvironmentInfoSO>{});
    }
}

void StoreExactEnvCacheEntry(std::string const& key, GlobalNamespace::EnvironmentInfoSO* val) {
    auto& entry = g_envCacheExact[key];
    if (val) {
        entry.isNegative = false;
        entry.ptr.emplace(val);
    } else {
        entry.isNegative = true;
        entry.ptr.clear();
    }
}

inline bool TryParseDifficultyFast(StringW diffStr, GlobalNamespace::BeatmapDifficulty& outDiff) {
    if (!diffStr) return false;
    std::u16string_view sv(diffStr);
    if (sv == u"ExpertPlus") { outDiff = GlobalNamespace::BeatmapDifficulty::ExpertPlus; return true; }
    if (sv == u"Expert")     { outDiff = GlobalNamespace::BeatmapDifficulty::Expert;     return true; }
    if (sv == u"Hard")       { outDiff = GlobalNamespace::BeatmapDifficulty::Hard;       return true; }
    if (sv == u"Normal")     { outDiff = GlobalNamespace::BeatmapDifficulty::Normal;     return true; }
    if (sv == u"Easy")       { outDiff = GlobalNamespace::BeatmapDifficulty::Easy;       return true; }
    return GlobalNamespace::BeatmapDifficultySerializedMethods::BeatmapDifficultyFromSerializedName(
        diffStr, byref(outDiff));
}

GlobalNamespace::BeatmapCharacteristicSO* GetCharacteristicCached(
    GlobalNamespace::BeatmapCharacteristicCollection* coll, StringW name) {
    if (!coll || !name) return nullptr;
    std::string key(name);
    {
        std::shared_lock<std::shared_mutex> rlock(g_lookupCacheMutex);
        if (g_cachedCharColl == coll) {
            auto it = g_charCache.find(key);
            if (it != g_charCache.end() && it->second.isAlive()) {
                return it->second.ptr();
            }
        }
    }

    // Serialize cache-miss collection reads against Characteristics::Add/RemoveCharacteristicToCollection
    // (which also calls InvalidateCharacteristicCache() under this exact mutex AFTER mutating).
    std::lock_guard<std::mutex> charSyncLock(g_characteristicsSyncMutex);
    uint64_t const genBefore = g_charCacheGen.load(std::memory_order_acquire);
    {
        std::shared_lock<std::shared_mutex> rlock(g_lookupCacheMutex);
        if (g_cachedCharColl == coll) {
            auto it = g_charCache.find(key);
            if (it != g_charCache.end() && it->second.isAlive()) {
                return it->second.ptr();
            }
        }
    }

    auto res = coll->GetBeatmapCharacteristicBySerializedName(name);
    auto* rawPtr = res.isAlive() ? res.unsafePtr() : nullptr;
    if (rawPtr != nullptr) {
        // Never cache the MissingCharacteristic fallback for an unknown characteristic name,
        // so dynamically registered custom characteristics take effect immediately.
        bool isMissingFallback = false;
        if (key != "MissingCharacteristic" && rawPtr->serializedName) {
            std::string actualName(rawPtr->serializedName);
            isMissingFallback = (actualName == "MissingCharacteristic");
        }
        if (!isMissingFallback) {
            std::unique_lock<std::shared_mutex> wlock(g_lookupCacheMutex);
            if (g_charCacheGen.load(std::memory_order_acquire) == genBefore) {
                if (g_cachedCharColl != coll) {
                    g_cachedCharColl = coll;
                    g_charCache.clear();
                }
                auto it = g_charCache.find(key);
                if (it != g_charCache.end()) {
                    it->second.emplace(rawPtr);
                } else {
                    g_charCache.emplace(key, rawPtr);
                }
            }
        }
    }
    return rawPtr;
}

bool VerifyAndRecordDepFile(std::filesystem::path const& levelPath,
                            std::string const& fileName,
                            bool recordDep,
                            std::unordered_set<std::string>& seenDeps,
                            std::vector<Utils::FastFileStamp>& depOut,
                            bool& outConfirmedInvalid) {
    // Check seenDeps BEFORE calling stat() so shared filenames across difficulties only stat once.
    if (seenDeps.find(fileName) != seenDeps.end()) {
        return true;
    }
    std::filesystem::path resolved;
    if (!Utils::ResolveSongFile(levelPath, fileName, resolved)) {
        outConfirmedInvalid = true;
        return false;
    }
    errno = 0;
    struct stat st{};
    if (::stat(resolved.c_str(), &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            outConfirmedInvalid = true;
        }
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        outConfirmedInvalid = true;
        return false;
    }
    seenDeps.insert(fileName);
    if (recordDep) {
        depOut.push_back({
            fileName,
            static_cast<int64_t>(st.st_mtim.tv_sec),
            static_cast<int64_t>(st.st_mtim.tv_nsec),
            static_cast<uint64_t>(st.st_size)
        });
    }
    return true;
}

}  // namespace

namespace Internal {
    std::mutex& GetCharacteristicsSyncMutex() {
        return g_characteristicsSyncMutex;
    }

    void InvalidateCharacteristicCache() {
        std::unique_lock<std::shared_mutex> wlock(g_lookupCacheMutex);
        g_charCacheGen.fetch_add(1, std::memory_order_acq_rel);
        g_charCache.clear();
    }
}

    void LevelLoader::ctor(GlobalNamespace::SpriteAsyncLoader* spriteAsyncLoader, GlobalNamespace::BeatmapCharacteristicCollection* beatmapCharacteristicCollection, GlobalNamespace::IAdditionalContentModel* additionalContentModel, GlobalNamespace::EnvironmentsListModel* environmentsListModel) {
        INVOKE_CTOR();
        _spriteAsyncLoader = spriteAsyncLoader;
        _beatmapCharacteristicCollection = beatmapCharacteristicCollection;
        _additionalContentModel = il2cpp_utils::try_cast<GlobalNamespace::AdditionalContentModel>(additionalContentModel).value_or(nullptr);
        _environmentsListModel = environmentsListModel;
        _clipLoader = GlobalNamespace::AudioClipAsyncLoader::CreateDefault();

        // Warm empty StringW static initialization on main thread before workers spawn.
        (void)EmptyStringLocal();

        std::lock_guard<std::mutex> charSyncLock(g_characteristicsSyncMutex);
        std::unique_lock<std::shared_mutex> wlock(g_lookupCacheMutex);
        g_cachedEnvModel = environmentsListModel;
        g_envCacheNormal.clear();
        g_envCacheCircle.clear();
        g_envCacheExact.clear();
        g_cachedCharColl = beatmapCharacteristicCollection;
        g_charCacheGen.fetch_add(1, std::memory_order_acq_rel);
        g_charCache.clear();
    }

    SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* LevelLoader::GetStandardSaveData(std::filesystem::path const& path) {
        return GetSaveDataFromV3(path);
    }

    SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* LevelLoader::GetSaveDataFromV3(std::filesystem::path const& path) {
        if (path.empty()) {
            ERROR("Provided path was empty!");
            return nullptr;
        }

        std::string pathStr = path.string();
        std::string localRawUtf8;
        std::string_view rawView;
        auto& ctx = Utils::GetFastLoadContext();
        if (ctx.active && ctx.levelPath == pathStr && !ctx.rawInfoView.empty()) {
            rawView = ctx.rawInfoView;
        } else {
            std::filesystem::path infoPath;
            if (!Utils::ResolveSongFile(path, "info.dat", infoPath) || !Utils::IsRegularFile(infoPath)) {
                if (!Utils::ResolveSongFile(path, "Info.dat", infoPath) || !Utils::IsRegularFile(infoPath)) {
                    ERROR("no info.dat found for song @ '{}', returning null!", pathStr);
                    return nullptr;
                }
            }
            if (!Utils::ReadFileUtf8Checked(infoPath, localRawUtf8, Utils::kMaxInfoDatBytes) || localRawUtf8.empty()) {
                ERROR("failed reading info.dat for song @ '{}'!", pathStr);
                return nullptr;
            }
            rawView = localRawUtf8;
        }

        // Reject raw embedded NUL bytes so NUL-terminated parsing never truncates relative to SHA-1 bytes.
        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);
        if (rawView.find('\0') != std::string_view::npos) {
            if (managedByLoader) ctx.depStampMismatch = true;
            ERROR("GetSaveDataFromV3 rejected embedded NUL byte in info.dat @ '{}'!", pathStr);
            return nullptr;
        }

        try {
            std::u16string text = Utils::Utf8ToUtf16(rawView);

            // Single-pass RapidJSON parse with strict schema validation matching CustomJSONData consumers.
            auto sharedDoc = std::make_shared<SongCore::CustomJSONData::DocumentUTF16>();
            auto& doc = *sharedDoc;
            doc.Parse(text.c_str());
            if (doc.HasParseError()) {
                if (managedByLoader) ctx.depStampMismatch = true;
                Utils::PrintJSONError<rapidjson::UTF16<char16_t>>(doc, "loading custom level info v2", std::u16string_view(text));
                return nullptr;
            }
            if (!ValidateV3SaveDataDom(doc)) {
                if (managedByLoader) ctx.depStampMismatch = true;
                ERROR("GetSaveDataFromV3 rejected malformed info.dat schema @ '{}'!", pathStr);
                return nullptr;
            }

            ArrayW<StringW> environmentNames;
            auto envNamesIt = doc.FindMember(u"_environmentNames");
            if (envNamesIt != doc.MemberEnd() && envNamesIt->value.IsArray() && envNamesIt->value.Size() > 0) {
                auto const& arr = envNamesIt->value;
                environmentNames = ArrayW<StringW>(il2cpp_array_size_t(arr.Size()));
                for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
                    SetArrayRef(environmentNames, i, MakeStringW(arr[i]));
                }
            } else {
                environmentNames = ArrayW<StringW>::Empty();
            }

            ArrayW<GlobalNamespace::BeatmapLevelColorSchemeSaveData*> colorSchemes;
            auto csIt = doc.FindMember(u"_colorSchemes");
            if (csIt != doc.MemberEnd() && csIt->value.IsArray() && csIt->value.Size() > 0) {
                auto const& arr = csIt->value;
                colorSchemes = ArrayW<GlobalNamespace::BeatmapLevelColorSchemeSaveData*>(il2cpp_array_size_t(arr.Size()));
                for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
                    auto* entry = GlobalNamespace::BeatmapLevelColorSchemeSaveData::New_ctor();
                    if (arr[i].IsObject()) {
                        entry->useOverride = ReadJsonBool(arr[i], u"useOverride", false);
                        auto schemeIt = arr[i].FindMember(u"colorScheme");
                        if (schemeIt != arr[i].MemberEnd() && schemeIt->value.IsObject()) {
                            auto const& sc = schemeIt->value;
                            entry->colorScheme = GlobalNamespace::PlayerSaveData::ColorScheme::New_ctor(
                                ReadJsonString(sc, u"colorSchemeId"),
                                ReadJsonColor(sc, u"saberAColor"),
                                ReadJsonColor(sc, u"saberBColor"),
                                ReadJsonColor(sc, u"obstaclesColor"),
                                ReadJsonColor(sc, u"environmentColor0"),
                                ReadJsonColor(sc, u"environmentColor1"),
                                ReadJsonColor(sc, u"environmentColor0Boost"),
                                ReadJsonColor(sc, u"environmentColor1Boost")
                            );
                        }
                    }
                    SetArrayRef(colorSchemes, i, entry);
                }
            } else {
                colorSchemes = ArrayW<GlobalNamespace::BeatmapLevelColorSchemeSaveData*>::Empty();
            }

            auto const& beatmapSetsArr = doc.FindMember(u"_difficultyBeatmapSets")->value;
            auto customBeatmapSets = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*>(
                il2cpp_array_size_t(beatmapSetsArr.Size()));

            for (rapidjson::SizeType i = 0; i < beatmapSetsArr.Size(); ++i) {
                auto const& beatmapSetJson = beatmapSetsArr[i];
                StringW charName = ReadJsonString(beatmapSetJson, u"_beatmapCharacteristicName");

                auto const& diffsArr = beatmapSetJson.FindMember(u"_difficultyBeatmaps")->value;
                ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*> customBeatmaps;
                if (diffsArr.Size() > 0) {
                    customBeatmaps = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*>(
                        il2cpp_array_size_t(diffsArr.Size()));
                    for (rapidjson::SizeType j = 0; j < diffsArr.Size(); ++j) {
                        auto const& dJson = diffsArr[j];
                        auto* customBeatmap = SongCore::CustomJSONData::CustomDifficultyBeatmap::New_ctor(
                            ReadJsonString(dJson, u"_difficulty"),
                            ReadJsonInt(dJson, u"_difficultyRank", 0),
                            ReadJsonString(dJson, u"_beatmapFilename"),
                            ReadJsonFloat(dJson, u"_noteJumpMovementSpeed", 0.0f),
                            ReadJsonFloat(dJson, u"_noteJumpStartBeatOffset", 0.0f),
                            ReadJsonInt(dJson, u"_beatmapColorSchemeIdx", 0),
                            ReadJsonInt(dJson, u"_environmentNameIdx", 0)
                        );
                        auto cdIt = dJson.FindMember(u"_customData");
                        if (cdIt != dJson.MemberEnd()) {
                            customBeatmap->customData = cdIt->value;
                        }
                        SetArrayRef<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*>(customBeatmaps, j, customBeatmap);
                    }
                } else {
                    customBeatmaps = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*>::Empty();
                }

                auto* customSet = SongCore::CustomJSONData::CustomDifficultyBeatmapSet::New_ctor(charName, customBeatmaps);
                auto cdIt = beatmapSetJson.FindMember(u"_customData");
                if (cdIt != beatmapSetJson.MemberEnd()) {
                    customSet->customData = cdIt->value;
                }
                SetArrayRef<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*>(customBeatmapSets, i, customSet);
            }

            auto* customSaveData = SongCore::CustomJSONData::CustomLevelInfoSaveDataV2::New_ctor(
                ReadJsonString(doc, u"_songName"),
                ReadJsonString(doc, u"_songSubName"),
                ReadJsonString(doc, u"_songAuthorName"),
                ReadJsonString(doc, u"_levelAuthorName"),
                ReadJsonFloat(doc, u"_beatsPerMinute", 0.0f),
                ReadJsonFloat(doc, u"_songTimeOffset", 0.0f),
                ReadJsonFloat(doc, u"_shuffle", 0.0f),
                ReadJsonFloat(doc, u"_shufflePeriod", 0.0f),
                ReadJsonFloat(doc, u"_previewStartTime", 0.0f),
                ReadJsonFloat(doc, u"_previewDuration", 0.0f),
                ReadJsonString(doc, u"_songFilename"),
                ReadJsonString(doc, u"_coverImageFilename"),
                ReadJsonString(doc, u"_environmentName"),
                ReadJsonString(doc, u"_allDirectionsEnvironmentName"),
                environmentNames,
                colorSchemes,
                customBeatmapSets
            );

            customSaveData->_customSaveDataInfo = SongCore::CustomJSONData::CustomSaveDataInfo();
            customSaveData->_customSaveDataInfo->saveDataVersion = SongCore::CustomJSONData::CustomSaveDataInfo::SaveDataVersion::V3;
            customSaveData->_customSaveDataInfo->doc = sharedDoc;
            auto cdIt = doc.FindMember(u"_customData");
            if (cdIt != doc.MemberEnd()) {
                customSaveData->_customSaveDataInfo->customData = cdIt->value;
            }
            return customSaveData;
        } catch (std::bad_alloc const&) {
            throw;
        } catch (std::runtime_error& e) {
            ERROR("GetSaveDataFromV3 can't Load File {}: {}!", pathStr, e.what());
        } catch (...) {
            ERROR("GetSaveDataFromV3 can't Load File {}: Unknown error, may be invalid JSON!", pathStr);
        }

        return nullptr;
    }

    SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4* LevelLoader::GetSaveDataFromV4(std::filesystem::path const& path) {
        if (path.empty()) {
            ERROR("Provided path was empty!");
            return nullptr;
        }

        std::string pathStr = path.string();
        std::string localRawUtf8;
        std::string_view rawView;
        auto& ctx = Utils::GetFastLoadContext();
        if (ctx.active && ctx.levelPath == pathStr && !ctx.rawInfoView.empty()) {
            rawView = ctx.rawInfoView;
        } else {
            std::filesystem::path infoPath;
            if (!Utils::ResolveSongFile(path, "info.dat", infoPath) || !Utils::IsRegularFile(infoPath)) {
                if (!Utils::ResolveSongFile(path, "Info.dat", infoPath) || !Utils::IsRegularFile(infoPath)) {
                    ERROR("no info.dat found for song @ '{}', returning null!", pathStr);
                    return nullptr;
                }
            }
            if (!Utils::ReadFileUtf8Checked(infoPath, localRawUtf8, Utils::kMaxInfoDatBytes) || localRawUtf8.empty()) {
                ERROR("failed reading V4 info.dat for song @ '{}'!", pathStr);
                return nullptr;
            }
            rawView = localRawUtf8;
        }

        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);
        if (rawView.find('\0') != std::string_view::npos) {
            if (managedByLoader) ctx.depStampMismatch = true;
            ERROR("GetSaveDataFromV4 rejected embedded NUL byte in info.dat @ '{}'!", pathStr);
            return nullptr;
        }

        try {
            auto infoText = Utils::Utf8ToUtf16(rawView);
            BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData* rawV4 = nullptr;
            try {
                rawV4 = Newtonsoft::Json::JsonConvert::DeserializeObject<BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData*>(infoText);
            } catch (std::bad_alloc const&) {
                throw;
            } catch (std::runtime_error& e) {
                if (managedByLoader) ctx.depStampMismatch = true;
                ERROR("GetSaveDataFromV4 JSON deserialize failed for {}: {}!", pathStr, e.what());
                return nullptr;
            } catch (...) {
                if (managedByLoader) ctx.depStampMismatch = true;
                ERROR("GetSaveDataFromV4 JSON deserialize threw unknown error for {}!", pathStr);
                return nullptr;
            }

            auto beatmapLevelSaveData = LoadCustomSaveData(rawV4, infoText);

            if (!beatmapLevelSaveData) {
                if (managedByLoader) ctx.depStampMismatch = true;
                ERROR("Cannot load file from path: {}!", pathStr);
                return nullptr;
            }

            auto opt = il2cpp_utils::try_cast<SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4>(beatmapLevelSaveData);
            if (!opt.has_value()) {
                if (managedByLoader) ctx.depStampMismatch = true;
                ERROR("Cannot load file {} as CustomBeatmapLevelSaveDataV4!", pathStr);
                return nullptr;
            }

            return opt.value();
        } catch (std::bad_alloc const&) {
            throw;
        } catch (std::runtime_error& e) {
            ERROR("GetSaveDataFromV4 can't Load File {}: {}!", pathStr, e.what());
        } catch (...) {
            ERROR("GetSaveDataFromV4 can't Load File {}: Unknown error, may be invalid JSON!", pathStr);
        }

        return nullptr;
    }

    StringW EmptyString() {
        return EmptyStringLocal();
    }

    #define FixEmptyString(name) \
    if (!name) { \
        name = EmptyString(); \
    }

    CustomBeatmapLevel* LevelLoader::LoadCustomBeatmapLevel(std::filesystem::path const& levelPath, bool wip, SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* saveData, std::string& hashOut) {
        if (!saveData) {
            #ifdef THROW_ON_MISSING_DATA
            throw std::runtime_error(fmt::format("saveData was null for level @ {}", levelPath.string()));
            #else
            WARNING("saveData was null for level @ {}", levelPath.string());
            return nullptr;
            #endif
        }

        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        bool const fastHit = (ctx.active && ctx.cacheHit && ctx.verified && ctx.levelPath == pathStr);

        if (!fastHit) {
            if (!BasicVerifyMap(levelPath, saveData)) {
                #ifdef THROW_ON_MISSING_DATA
                throw std::runtime_error(fmt::format("Map {} was missing files!", pathStr));
                #else
                WARNING("Map {} was missing files!", pathStr);
                return nullptr;
                #endif
            }
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.verified = true;
            }
        }

        if (fastHit && !ctx.sha1.empty()) {
            hashOut = ctx.sha1;
        } else {
            auto hashOpt = Utils::GetCustomLevelHash(levelPath, saveData);
            if (!hashOpt.has_value()) return nullptr;
            hashOut = *hashOpt;
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.sha1 = hashOut;
            }
        }

        std::string levelId;
        levelId.reserve(RuntimeSongLoader::CUSTOM_LEVEL_PREFIX_ID.size() + hashOut.size() + (wip ? 4 : 0));
        levelId.append(RuntimeSongLoader::CUSTOM_LEVEL_PREFIX_ID);
        levelId.append(hashOut);
        if (wip) levelId.append(" WIP");

        auto songName = saveData->songName;
        FixEmptyString(songName)
        auto songSubName = saveData->songSubName;
        FixEmptyString(songSubName);
        auto songAuthorName = saveData->songAuthorName;
        FixEmptyString(songAuthorName);
        auto levelAuthorName = saveData->levelAuthorName;
        FixEmptyString(levelAuthorName);

        auto bpm = saveData->beatsPerMinute;
        auto songTimeOffset = saveData->songTimeOffset;
        auto previewStartTime = saveData->previewStartTime;
        auto previewDuration = saveData->previewDuration;

        if (!saveData->environmentName) saveData->_environmentName = EmptyString();
        auto environmentInfo = GetEnvironmentInfo(saveData->environmentName, false);
        if (!saveData->allDirectionsEnvironmentName) saveData->_allDirectionsEnvironmentName = EmptyString();
        auto allDirectionsEnvironmentInfo = GetEnvironmentInfo(saveData->allDirectionsEnvironmentName, true);
        if (!saveData->environmentNames) saveData->_environmentNames = ArrayW<StringW>::Empty();
        if (!saveData->colorSchemes) saveData->_colorSchemes = ArrayW<GlobalNamespace::BeatmapLevelColorSchemeSaveData*>::Empty();
        auto colorSchemes = GetColorSchemes(saveData->colorSchemes);
        if (!saveData->difficultyBeatmapSets) saveData->_difficultyBeatmapSets = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*>::Empty();

        float songDuration = 0.0f;
        if (fastHit && ctx.hasDuration) {
            songDuration = ctx.songDuration;
        } else {
            songDuration = GetLengthForLevel(levelPath, saveData);
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.songDuration = songDuration;
                ctx.hasDuration = true;
            }
        }

        GlobalNamespace::EnvironmentName defaultNormalEnv = environmentInfo
            ? GlobalNamespace::EnvironmentName(environmentInfo->serializedName)
            : GlobalNamespace::EnvironmentName(EmptyString());
        GlobalNamespace::EnvironmentName defaultCircleEnv = allDirectionsEnvironmentInfo
            ? GlobalNamespace::EnvironmentName(allDirectionsEnvironmentInfo->serializedName)
            : defaultNormalEnv;

        std::vector<GlobalNamespace::EnvironmentName> environmentNameList;
        if (saveData->environmentNames.size() == 0) {
            environmentNameList.reserve(2);
            environmentNameList.emplace_back(defaultNormalEnv);
            environmentNameList.emplace_back(defaultCircleEnv);
        } else {
            // Preserve exact index alignment with difficultyBeatmap->environmentNameIdx by
            // substituting defaultNormalEnv for unresolved entries instead of compacting.
            environmentNameList.reserve(saveData->environmentNames.size());
            for (StringW name : saveData->environmentNames) {
                auto* resolved = GetEnvironmentInfo(name, false);
                environmentNameList.emplace_back(
                    resolved ? GlobalNamespace::EnvironmentName(resolved->serializedName) : defaultNormalEnv);
            }
        }

        auto allMappers = ArrayW<StringW>(il2cpp_array_size_t(1));
        SetArrayRef(allMappers, 0, levelAuthorName);
        auto allLighters = ArrayW<StringW>::Empty();

        auto previewMediaData = GetPreviewMediaData(levelPath, saveData->coverImageFilename, saveData->songFilename);
        auto [beatmapLevelData, beatmapBasicData] = GetBeatmapLevelAndBasicData(levelPath, levelId, environmentNameList, colorSchemes, saveData);

        if (beatmapBasicData->Count == 0) {
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.depStampMismatch = true;
            }
            return nullptr;
        }

        auto result = CustomBeatmapLevel::New(
            pathStr,
            saveData,
            nullptr,
            beatmapLevelData->i___GlobalNamespace__IBeatmapLevelData(),
            false,
            levelId,
            songName,
            songSubName,
            songAuthorName,
            allMappers,
            allLighters,
            bpm,
            -6.0f,
            songTimeOffset,
            previewStartTime,
            previewDuration,
            songDuration,
            GlobalNamespace::PlayerSensitivityFlag::Safe,
            previewMediaData->i___GlobalNamespace__IPreviewMediaData(),
            beatmapBasicData
        );

        return result;
    }

    // LevelLoader.CreateBeatmapLevelFromV4
    CustomBeatmapLevel* LevelLoader::LoadCustomBeatmapLevel(std::filesystem::path const& levelPath, bool wip, SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData, std::string& hashOut) {
        if (!saveData) {
            WARNING("saveData was null for level @ {}", levelPath.string());
            #ifdef THROW_ON_MISSING_DATA
            throw std::runtime_error(fmt::format("saveData was null for level @ {}", levelPath.string()));
            #else
            return nullptr;
            #endif
        }

        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        bool const fastHit = (ctx.active && ctx.cacheHit && ctx.verified && ctx.levelPath == pathStr);

        if (!fastHit) {
            if (!BasicVerifyMap(levelPath, saveData)) {
                WARNING("Map {} was missing files!", pathStr);
                #ifdef THROW_ON_MISSING_DATA
                throw std::runtime_error(fmt::format("Map {} was missing files!", pathStr));
                #else
                return nullptr;
                #endif
            }
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.verified = true;
            }
        }

        if (fastHit && !ctx.sha1.empty()) {
            hashOut = ctx.sha1;
        } else {
            auto hashOpt = Utils::GetCustomLevelHash(levelPath, saveData);
            if (!hashOpt.has_value()) return nullptr;
            hashOut = *hashOpt;
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.sha1 = hashOut;
            }
        }

        std::string levelId;
        levelId.reserve(RuntimeSongLoader::CUSTOM_LEVEL_PREFIX_ID.size() + hashOut.size() + (wip ? 4 : 0));
        levelId.append(RuntimeSongLoader::CUSTOM_LEVEL_PREFIX_ID);
        levelId.append(hashOut);
        if (wip) levelId.append(" WIP");

        auto [songName, songSubName, songAuthorName] = saveData->song;
        FixEmptyString(songName)
        FixEmptyString(songSubName);
        FixEmptyString(songAuthorName);

        auto bpm = saveData->audio.bpm;
        auto lufs = (saveData->audio.lufs != 0.0f) ? saveData->audio.lufs : (-6.0f);
        auto previewStartTime = saveData->audio.previewStartTime;
        auto previewDuration = saveData->audio.previewDuration;

        float songDuration = 0.0f;
        if (fastHit && ctx.hasDuration) {
            songDuration = ctx.songDuration;
        } else {
            songDuration = GetLengthForLevel(levelPath, saveData);
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.songDuration = songDuration;
                ctx.hasDuration = true;
            }
        }

        auto previewMediaData = GetPreviewMediaData(levelPath, saveData->coverImageFilename, saveData->audio.songFilename);
        auto [beatmapLevelData, beatmapBasicData] = GetBeatmapLevelAndBasicData(levelPath, levelId, saveData);

        if (beatmapBasicData->Count == 0) {
            if (ctx.active && ctx.levelPath == pathStr) {
                ctx.depStampMismatch = true;
            }
            return nullptr;
        }

        auto allMappers = ListW<StringW>::New();
        auto allLighters = ListW<StringW>::New();

        if (saveData->difficultyBeatmaps) {
            for (auto diffBeatmap : saveData->difficultyBeatmaps) {
                if (!diffBeatmap) continue;
                if (diffBeatmap->beatmapAuthors.mappers) {
                    for (auto author : diffBeatmap->beatmapAuthors.mappers) {
                        allMappers->Add(author);
                    }
                }
                if (diffBeatmap->beatmapAuthors.lighters) {
                    for (auto author : diffBeatmap->beatmapAuthors.lighters) {
                        allLighters->Add(author);
                    }
                }
            }
        }

        auto result = CustomBeatmapLevel::New(
            pathStr,
            nullptr,
            saveData,
            beatmapLevelData->i___GlobalNamespace__IBeatmapLevelData(),
            false,
            levelId,
            songName,
            songSubName,
            songAuthorName,
            allMappers.to_array(),
            allLighters.to_array(),
            bpm,
            lufs,
            0.0f,
            previewStartTime,
            previewDuration,
            songDuration,
            GlobalNamespace::PlayerSensitivityFlag::Safe,
            previewMediaData->i___GlobalNamespace__IPreviewMediaData(),
            beatmapBasicData
        );

        return result;
    }

    // V2 | V3
    std::pair<GlobalNamespace::FileSystemBeatmapLevelData*, LevelLoader::BeatmapBasicDataDict*> LevelLoader::GetBeatmapLevelAndBasicData(std::filesystem::path const& levelPath, std::string_view levelID, std::span<GlobalNamespace::EnvironmentName const> environmentNames, std::span<GlobalNamespace::ColorScheme* const> colorSchemes, CustomJSONData::CustomLevelInfoSaveDataV2* saveData) {
        auto fileDifficultyBeatmapsDict = System::Collections::Generic::Dictionary_2<CharacteristicDifficultyPair, GlobalNamespace::FileDifficultyBeatmap*>::New_ctor();
        auto basicDataDict = LevelLoader::BeatmapBasicDataDict::New_ctor();
        bool saveDataHadEnvNames = saveData->environmentNames && saveData->environmentNames.size() > 0;

        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        // Skip redundant per-diff stat(): BasicVerifyMap verified every diff on misses,
        // and TryLookupFastCache stat-verified every depFile on cache hits!
        bool const skipDiffStat = (ctx.active && ctx.verified && ctx.levelPath == pathStr);

        for (auto beatmapSet : saveData->difficultyBeatmapSets) {
            if (!beatmapSet || !beatmapSet->difficultyBeatmaps) continue;
            auto characteristic = GetCharacteristicCached(_beatmapCharacteristicCollection, beatmapSet->beatmapCharacteristicName);
            if (!characteristic) {
                #ifdef THROW_ON_MISSING_DATA
                    throw std::runtime_error(fmt::format("Got null characteristic for characteristic name {}", beatmapSet->beatmapCharacteristicName));
                #else
                    WARNING("Got null characteristic for characteristic name {}, skipping...", beatmapSet->beatmapCharacteristicName);
                    continue;
                #endif
            }

            for (auto difficultyBeatmap : beatmapSet->difficultyBeatmaps) {
                if (!difficultyBeatmap) continue;
                GlobalNamespace::BeatmapDifficulty difficulty;
                if (!TryParseDifficultyFast(difficultyBeatmap->difficulty, difficulty)) {
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Failed to parse a diff string: {}", difficultyBeatmap->difficulty));
                    #else
                        WARNING("Failed to parse a diff string: {}, skipping...", difficultyBeatmap->difficulty);
                        continue;
                    #endif
                }

                std::string fileName = difficultyBeatmap->beatmapFilename
                    ? static_cast<std::string>(difficultyBeatmap->beatmapFilename)
                    : std::string();
                std::filesystem::path beatmapPath;
                if (!Utils::ResolveSongFile(levelPath, fileName, beatmapPath) ||
                    (!skipDiffStat && !Utils::IsRegularFile(beatmapPath))) {
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Diff file '{}' does not exist", beatmapPath.string()));
                    #else
                        WARNING("Diff file '{}' does not exist, skipping...", beatmapPath.string());
                        continue;
                    #endif
                }

                auto const dictKey = CharacteristicDifficultyPair(characteristic, difficulty);
                if (fileDifficultyBeatmapsDict->ContainsKey(dictKey)) {
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Duplicate characteristic/difficulty: {}/{}", characteristic->_serializedName, (int) difficulty));
                    #else
                        WARNING("Duplicate characteristic/difficulty: {}/{}", characteristic->_serializedName, (int) difficulty);
                        continue;
                    #endif
                }

                fileDifficultyBeatmapsDict->Add(
                    dictKey,
                    GlobalNamespace::FileDifficultyBeatmap::New_ctor(
                        beatmapPath.string(),
                        EmptyString()
                    )
                );

                int envNameIndex = saveDataHadEnvNames ? difficultyBeatmap->environmentNameIdx : characteristic->containsRotationEvents ? 1 : 0;
                envNameIndex = std::clamp<int>(envNameIndex, 0, static_cast<int>(environmentNames.size()) - 1);
                int colorSchemeIndex = difficultyBeatmap->beatmapColorSchemeIdx;
                auto colorScheme = (colorSchemeIndex >= 0 && colorSchemeIndex < static_cast<int>(colorSchemes.size())) ? colorSchemes[colorSchemeIndex] : nullptr;

                basicDataDict->Add(
                    dictKey,
                    GlobalNamespace::BeatmapBasicData::New_ctor(
                        difficultyBeatmap->noteJumpMovementSpeed,
                        difficultyBeatmap->noteJumpStartBeatOffset,
                        environmentNames[envNameIndex],
                        colorScheme,
                        0,
                        0,
                        0,
                        0,
                        ArrayW<StringW>::Empty(),
                        ArrayW<StringW>::Empty()
                    )
                );
            }
        }

        std::filesystem::path songPath;
        std::string songFileName = saveData->songFilename ? static_cast<std::string>(saveData->songFilename) : std::string();
        std::string songPathStr = Utils::ResolveSongFile(levelPath, songFileName, songPath)
            ? songPath.string()
            : (levelPath / songFileName).string();

        return {
            GlobalNamespace::FileSystemBeatmapLevelData::New_ctor(
                levelID,
                songPathStr,
                EmptyString(),
                fileDifficultyBeatmapsDict
            ),
            basicDataDict
        };
    }

    // V4
    std::pair<GlobalNamespace::FileSystemBeatmapLevelData*, LevelLoader::BeatmapBasicDataDict*> LevelLoader::GetBeatmapLevelAndBasicData(std::filesystem::path const& levelPath, std::string_view levelID, CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) {
        auto fileDifficultyBeatmapsDict = System::Collections::Generic::Dictionary_2<CharacteristicDifficultyPair, GlobalNamespace::FileDifficultyBeatmap*>::New_ctor();
        auto basicDataDict = LevelLoader::BeatmapBasicDataDict::New_ctor();

        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        bool const skipDiffStat = (ctx.active && ctx.verified && ctx.levelPath == pathStr);

        auto* defaultEnv = GetEnvironmentInfo(EmptyString(), false);
        GlobalNamespace::EnvironmentName defaultEnvName = defaultEnv
            ? GlobalNamespace::EnvironmentName(defaultEnv->serializedName)
            : GlobalNamespace::EnvironmentName(EmptyString());

        std::vector<GlobalNamespace::EnvironmentName> environmentNames;
        if (saveData->environmentNames && saveData->environmentNames.size() > 0) {
            // Preserve exact original index alignment for difficultyBeatmap->environmentNameIdx.
            environmentNames.reserve(saveData->environmentNames.size());
            for (StringW name : saveData->environmentNames) {
                auto* envInfo = GetEnvironmentInfo(name, false);
                environmentNames.emplace_back(
                    envInfo ? GlobalNamespace::EnvironmentName(envInfo->serializedName) : defaultEnvName);
            }
        }
        if (environmentNames.empty()) {
            environmentNames.emplace_back(defaultEnvName);
        }

        auto colorSchemes = ListW<GlobalNamespace::ColorScheme*>::New();
        static auto ConvertHTMLStringToColor = [](std::string colorHtmlString) {
            if (!colorHtmlString.starts_with('#')) colorHtmlString = fmt::format("#{}", colorHtmlString);
            auto color = BSML::Utilities::ParseHTMLColorOpt(colorHtmlString);
            if (!color)
                return UnityEngine::Color::get_black();
            return color.value();
        };
        if (saveData->colorSchemes) {
            for (int i = 0; i < static_cast<int>(saveData->colorSchemes.size()); i++) {
                auto colorScheme = saveData->colorSchemes[i];
                if (!colorScheme) {
                    // Preserve original index alignment for beatmapColorSchemeIdx.
                    colorSchemes->Add(nullptr);
                    continue;
                }
                auto name = colorScheme->colorSchemeName;
                bool nonLocalized = true;
                bool editable = false;
                auto saberAColor = ConvertHTMLStringToColor(colorScheme->saberAColor);
                auto saberBColor = ConvertHTMLStringToColor(colorScheme->saberBColor);
                auto obstaclesColor = ConvertHTMLStringToColor(colorScheme->obstaclesColor);
                auto envColor0 = ConvertHTMLStringToColor(colorScheme->environmentColor0);
                auto envColor1 = ConvertHTMLStringToColor(colorScheme->environmentColor1);
                auto envColor0Boost = ConvertHTMLStringToColor(colorScheme->environmentColor0Boost);
                auto envColor1Boost = ConvertHTMLStringToColor(colorScheme->environmentColor1Boost);

                auto scheme = GlobalNamespace::ColorScheme::New_ctor(
                    name,
                    name,
                    nonLocalized,
                    name,
                    editable,
                    true,
                    saberAColor,
                    saberBColor,
                    true,
                    envColor0,
                    envColor1,
                    {1, 1, 1, 1},
                    true,
                    envColor0Boost,
                    envColor1Boost,
                    {1, 1, 1, 1},
                    obstaclesColor
                );
                colorSchemes->Add(scheme);
            }
        }

        if (saveData->difficultyBeatmaps) {
            for (auto diffBeatmap : saveData->difficultyBeatmaps) {
                if (!diffBeatmap) continue;
                auto characteristic = GetCharacteristicCached(_beatmapCharacteristicCollection, diffBeatmap->characteristic);
                if (!characteristic) {
                    WARNING("Got null characteristic for characteristic name {}, skipping...", diffBeatmap->characteristic);
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Got null characteristic for characteristic name {}", diffBeatmap->characteristic));
                    #else
                        continue;
                    #endif
                }

                GlobalNamespace::BeatmapDifficulty difficulty;
                if (!TryParseDifficultyFast(diffBeatmap->difficulty, difficulty)) {
                    WARNING("Failed to parse a diff string: {}, skipping...", diffBeatmap->difficulty);
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Failed to parse a diff string: {}", diffBeatmap->difficulty));
                    #else
                        continue;
                    #endif
                }

                std::string beatmapFile = diffBeatmap->beatmapDataFilename
                    ? static_cast<std::string>(diffBeatmap->beatmapDataFilename)
                    : std::string();
                std::filesystem::path beatmapPath;
                if (!Utils::ResolveSongFile(levelPath, beatmapFile, beatmapPath) ||
                    (!skipDiffStat && !Utils::IsRegularFile(beatmapPath))) {
                    WARNING("Diff file '{}' does not exist, skipping...", beatmapPath.string());
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Diff file '{}' does not exist", beatmapPath.string()));
                    #else
                        continue;
                    #endif
                }

                std::string lightFile = diffBeatmap->lightshowDataFilename
                    ? static_cast<std::string>(diffBeatmap->lightshowDataFilename)
                    : std::string();
                std::string lightingPathStr;
                if (!lightFile.empty()) {
                    std::filesystem::path lightingPath;
                    if (!Utils::ResolveSongFile(levelPath, lightFile, lightingPath) ||
                        (!skipDiffStat && !Utils::IsRegularFile(lightingPath))) {
                        WARNING("Diff Lighting file '{}' does not exist, skipping...", lightingPath.string());
                        #ifdef THROW_ON_MISSING_DATA
                            throw std::runtime_error(fmt::format("Diff Lighting file '{}' does not exist", lightingPath.string()));
                        #else
                            continue;
                        #endif
                    }
                    lightingPathStr = lightingPath.string();
                }

                auto const dictKey = CharacteristicDifficultyPair(characteristic, difficulty);
                if (fileDifficultyBeatmapsDict->ContainsKey(dictKey)) {
                    #ifdef THROW_ON_MISSING_DATA
                        throw std::runtime_error(fmt::format("Duplicate characteristic/difficulty: {}/{}", characteristic->_serializedName, (int) difficulty));
                    #else
                        WARNING("Duplicate characteristic/difficulty: {}/{}", characteristic->_serializedName, (int) difficulty);
                        continue;
                    #endif
                }

                fileDifficultyBeatmapsDict->Add(
                    dictKey,
                    GlobalNamespace::FileDifficultyBeatmap::New_ctor(
                        beatmapPath.string(),
                        lightingPathStr.empty() ? EmptyString() : StringW(lightingPathStr))
                );

                ArrayW<StringW> mappersArr = ArrayW<StringW>::Empty();
                if (diffBeatmap->beatmapAuthors.mappers && diffBeatmap->beatmapAuthors.mappers.size() > 0) {
                    auto const src = diffBeatmap->beatmapAuthors.mappers;
                    mappersArr = ArrayW<StringW>(il2cpp_array_size_t(src.size()));
                    for (size_t k = 0; k < src.size(); ++k) {
                        SetArrayRef(mappersArr, k, src[k]);
                    }
                }
                ArrayW<StringW> lightersArr = ArrayW<StringW>::Empty();
                if (diffBeatmap->beatmapAuthors.lighters && diffBeatmap->beatmapAuthors.lighters.size() > 0) {
                    auto const src = diffBeatmap->beatmapAuthors.lighters;
                    lightersArr = ArrayW<StringW>(il2cpp_array_size_t(src.size()));
                    for (size_t k = 0; k < src.size(); ++k) {
                        SetArrayRef(lightersArr, k, src[k]);
                    }
                }

                int envIdx = std::clamp<int>(diffBeatmap->environmentNameIdx, 0, static_cast<int>(environmentNames.size()) - 1);
                auto environmentName = environmentNames[envIdx];
                auto colorScheme = ((diffBeatmap->beatmapColorSchemeIdx >= 0 && diffBeatmap->beatmapColorSchemeIdx < static_cast<int>(colorSchemes.size()))
                    ? colorSchemes[diffBeatmap->beatmapColorSchemeIdx]
                    : nullptr);

                basicDataDict->Add(
                    dictKey,
                    GlobalNamespace::BeatmapBasicData::New_ctor(
                        diffBeatmap->noteJumpMovementSpeed,
                        diffBeatmap->noteJumpStartBeatOffset,
                        environmentName,
                        colorScheme,
                        0,
                        0,
                        0,
                        0,
                        mappersArr,
                        lightersArr
                    )
                );
            }
        }

        std::filesystem::path songPath;
        std::filesystem::path audioDataPath;
        std::string songFile = saveData->audio.songFilename ? static_cast<std::string>(saveData->audio.songFilename) : std::string();
        std::string audioDataFile = saveData->audio.audioDataFilename ? static_cast<std::string>(saveData->audio.audioDataFilename) : std::string();
        std::string songPathStr = Utils::ResolveSongFile(levelPath, songFile, songPath)
            ? songPath.string()
            : (levelPath / songFile).string();
        std::string audioDataPathStr = Utils::ResolveSongFile(levelPath, audioDataFile, audioDataPath)
            ? audioDataPath.string()
            : (levelPath / audioDataFile).string();

        return {
            GlobalNamespace::FileSystemBeatmapLevelData::New_ctor(
                levelID,
                songPathStr,
                audioDataPathStr,
                fileDifficultyBeatmapsDict
            ),
            basicDataDict
        };
    }

    GlobalNamespace::FileSystemPreviewMediaData* LevelLoader::GetPreviewMediaData(std::filesystem::path const& levelPath, StringW coverImageFilename, StringW songFilename) {
        return GlobalNamespace::FileSystemPreviewMediaData::New_ctor(
            _spriteAsyncLoader,
            _clipLoader,
            levelPath.string(),
            coverImageFilename,
            songFilename
        );
    }

    GlobalNamespace::EnvironmentInfoSO* LevelLoader::GetEnvironmentInfo(StringW environmentName, bool allDirections) {
        std::string key = environmentName ? static_cast<std::string>(environmentName) : std::string();
        {
            std::shared_lock<std::shared_mutex> rlock(g_lookupCacheMutex);
            if (g_cachedEnvModel == _environmentsListModel) {
                auto const& map = allDirections ? g_envCacheCircle : g_envCacheNormal;
                auto it = map.find(key);
                if (it != map.end() && it->second.isAlive()) return it->second.ptr();
            }
        }

        auto env = _environmentsListModel->GetEnvironmentInfoBySerializedName(environmentName);
        if (!env)
            env = _environmentsListModel->GetFirstEnvironmentInfoWithType(allDirections ? GlobalNamespace::EnvironmentType::Circle : GlobalNamespace::EnvironmentType::Normal);

        auto* envPtr = env.isAlive() ? env.unsafePtr() : nullptr;
        if (envPtr) {
            std::unique_lock<std::shared_mutex> wlock(g_lookupCacheMutex);
            ResetEnvCachesIfModelChangedUnlocked(_environmentsListModel);
            auto& map = allDirections ? g_envCacheCircle : g_envCacheNormal;
            StoreUnityCacheEntry(map, key, envPtr);
        }
        return envPtr;
    }

    ArrayW<GlobalNamespace::EnvironmentInfoSO*> LevelLoader::GetEnvironmentInfos(std::span<StringW const> environmentsNames) {
        if (environmentsNames.empty()) return ArrayW<GlobalNamespace::EnvironmentInfoSO*>::Empty();
        auto envs = ListW<GlobalNamespace::EnvironmentInfoSO*>::New();

        for (auto environmentName : environmentsNames) {
            std::string key = environmentName ? static_cast<std::string>(environmentName) : std::string();
            GlobalNamespace::EnvironmentInfoSO* exact = nullptr;
            bool hit = false;
            {
                std::shared_lock<std::shared_mutex> rlock(g_lookupCacheMutex);
                if (g_cachedEnvModel == _environmentsListModel) {
                    auto it = g_envCacheExact.find(key);
                    if (it != g_envCacheExact.end()) {
                        if (it->second.isNegative) {
                            exact = nullptr;
                            hit = true;
                        } else if (it->second.ptr.isAlive()) {
                            exact = it->second.ptr.ptr();
                            hit = true;
                        }
                        // If a previously-alive Unity Object was destroyed, fall through to re-query!
                    }
                }
            }
            if (!hit) {
                auto found = _environmentsListModel->GetEnvironmentInfoBySerializedName(environmentName);
                exact = found.isAlive() ? found.unsafePtr() : nullptr;
                std::unique_lock<std::shared_mutex> wlock(g_lookupCacheMutex);
                ResetEnvCachesIfModelChangedUnlocked(_environmentsListModel);
                StoreExactEnvCacheEntry(key, exact);
            }
            if (exact) envs->Add(exact);
        }

        return envs->ToArray();
    }

    ArrayW<GlobalNamespace::ColorScheme*> LevelLoader::GetColorSchemes(std::span<GlobalNamespace::BeatmapLevelColorSchemeSaveData* const> colorSchemeDatas) {
        if (colorSchemeDatas.empty()) return ArrayW<GlobalNamespace::ColorScheme*>::Empty();

        auto colorSchemes = ListW<GlobalNamespace::ColorScheme*>::New();
        for (auto saveData : colorSchemeDatas) {
            if (!saveData || !saveData->colorScheme) {
                // Preserve original index alignment for difficultyBeatmap->beatmapColorSchemeIdx.
                colorSchemes->Add(nullptr);
                continue;
            }
            auto colorScheme = saveData->colorScheme;
            colorSchemes->Add(
                GlobalNamespace::ColorScheme::New_ctor(
                    colorScheme->colorSchemeId,
                    "",
                    false,
                    "",
                    false,
                    true,
                    colorScheme->saberAColor,
                    colorScheme->saberBColor,
                    true,
                    colorScheme->environmentColor0,
                    colorScheme->environmentColor1,
                    {1, 1, 1, 1},
                    true,
                    colorScheme->environmentColor0Boost,
                    colorScheme->environmentColor1Boost,
                    {1, 1, 1, 1},
                    colorScheme->obstaclesColor
                )
            );
        }
        return colorSchemes->ToArray();
    }

    float LevelLoader::GetLengthForLevel(std::filesystem::path const& levelPath, CustomJSONData::CustomLevelInfoSaveDataV2* saveData) {
        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);

        std::optional<Utils::CachedSongData> cachedInfoOpt;
        if (!managedByLoader && !ctx.bypassCache) {
            cachedInfoOpt = Utils::GetCachedInfo(levelPath);
            if (cachedInfoOpt.has_value() && cachedInfoOpt->songDuration.has_value()) {
                return cachedInfoOpt->songDuration.value();
            }
        }

        float songDuration = 0.0f;
        bool computed = false;
        std::string songFileName = saveData->songFilename ? static_cast<std::string>(saveData->songFilename) : std::string();
        std::filesystem::path songFilePath;
        if (Utils::ResolveSongFile(levelPath, songFileName, songFilePath) && Utils::IsRegularFile(songFilePath)) {
            float oggDur = Utils::GetLengthFromOggVorbis(songFilePath);
            if (oggDur >= 0.0f && std::isfinite(oggDur)) {
                songDuration = oggDur;
                computed = true;
            } else {
                float wavDur = Utils::GetLengthFromWavRiff(songFilePath);
                if (wavDur >= 0.0f && std::isfinite(wavDur)) {
                    songDuration = wavDur;
                    computed = true;
                }
            }
        }
        if (!computed) {
            songDuration = GetLengthFromMap(levelPath, saveData);
            if (!std::isfinite(songDuration) || songDuration < 0.0f) songDuration = 0.0f;
        }

        if (cachedInfoOpt.has_value()) {
            cachedInfoOpt->songDuration = songDuration;
            Utils::SetCachedInfo(levelPath, *cachedInfoOpt);
        }
        return songDuration;
    }

    float LevelLoader::GetLengthForLevel(std::filesystem::path const& levelPath, CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) {
        std::string pathStr = levelPath.string();
        auto& ctx = Utils::GetFastLoadContext();
        bool const managedByLoader = (ctx.active && ctx.levelPath == pathStr);

        std::optional<Utils::CachedSongData> cachedInfoOpt;
        if (!managedByLoader && !ctx.bypassCache) {
            cachedInfoOpt = Utils::GetCachedInfo(levelPath);
            if (cachedInfoOpt.has_value() && cachedInfoOpt->songDuration.has_value()) {
                return cachedInfoOpt->songDuration.value();
            }
        }

        float songDuration = 0.0f;
        bool computed = false;
        std::string songFileName = saveData->audio.songFilename ? static_cast<std::string>(saveData->audio.songFilename) : std::string();
        std::filesystem::path songFilePath;
        if (Utils::ResolveSongFile(levelPath, songFileName, songFilePath) && Utils::IsRegularFile(songFilePath)) {
            float oggDur = Utils::GetLengthFromOggVorbis(songFilePath);
            if (oggDur >= 0.0f && std::isfinite(oggDur)) {
                songDuration = oggDur;
                computed = true;
            } else {
                float wavDur = Utils::GetLengthFromWavRiff(songFilePath);
                if (wavDur >= 0.0f && std::isfinite(wavDur)) {
                    songDuration = wavDur;
                    computed = true;
                }
            }
        }
        if (!computed) {
            songDuration = GetLengthFromMap(levelPath, saveData);
            if (!std::isfinite(songDuration) || songDuration < 0.0f) songDuration = 0.0f;
        }

        if (cachedInfoOpt.has_value()) {
            cachedInfoOpt->songDuration = songDuration;
            Utils::SetCachedInfo(levelPath, *cachedInfoOpt);
        }
        return songDuration;
    }

    float LevelLoader::GetLengthFromMap(std::filesystem::path const& levelPath, CustomJSONData::CustomLevelInfoSaveDataV2* saveData) {
        try {
            static auto GetFirstAvailableDiffFile = [](std::filesystem::path const& levelPath, CustomJSONData::CustomLevelInfoSaveDataV2* saveData) -> GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap* {
                if (!saveData->difficultyBeatmapSets) return nullptr;
                for (auto set : saveData->difficultyBeatmapSets) {
                    if (!set || !set->difficultyBeatmaps) continue;
                    auto beatmaps = set->difficultyBeatmaps;
                    for (auto itr = beatmaps.rbegin(); itr != beatmaps.rend(); itr++) {
                        if (!(*itr) || !(*itr)->beatmapFilename) continue;
                        std::string fileName((*itr)->beatmapFilename);
                        std::filesystem::path p;
                        if (Utils::ResolveSongFile(levelPath, fileName, p) && Utils::IsRegularFile(p)) {
                            return *itr;
                        }
                    }
                }
                return nullptr;
            };

            auto diff = GetFirstAvailableDiffFile(levelPath, saveData);
            if (!diff) {
                WARNING("No diff files were found for level {} to get beatmap length", levelPath.string());
                return 0;
            }

            std::filesystem::path beatmapFilePath;
            if (!Utils::ResolveSongFile(levelPath, std::string(diff->beatmapFilename), beatmapFilePath)) return 0;
            auto saveDataString = Utils::ReadText(beatmapFilePath);
            auto beatmapSaveData = UnityEngine::JsonUtility::FromJson<BeatmapSaveDataVersion3::BeatmapSaveData*>(saveDataString);

            if (!beatmapSaveData) {
                WARNING("Could not parse beatmap savedata for time from savedata string");
                return 0;
            }

            float highestBeat = 0.0f;
            if (beatmapSaveData->colorNotes && beatmapSaveData->colorNotes->Count > 0) {
                for (auto note : ListW<::BeatmapSaveDataVersion3::ColorNoteData*>(beatmapSaveData->colorNotes)) {
                    auto beat = note->beat;
                    if (beat > highestBeat) highestBeat = beat;
                }
            }

            if (beatmapSaveData->basicBeatmapEvents && beatmapSaveData->basicBeatmapEvents->Count > 0) {
                for (auto event : ListW<::BeatmapSaveDataVersion3::BasicEventData*>(beatmapSaveData->basicBeatmapEvents)) {
                    auto beat = event->beat;
                    if (beat > highestBeat) highestBeat = beat;
                }
            }

            auto bmpInTimeProcessor = GlobalNamespace::BpmTimeProcessor::New_ctor(saveData->beatsPerMinute, beatmapSaveData->bpmEvents->i___System__Collections__Generic__IReadOnlyList_1_T_());
            return bmpInTimeProcessor->ConvertBeatToTime(highestBeat);
        } catch (std::exception const& e) {
            ERROR("While determining length from map, caught exception {}: {}", typeid(e).name(), e.what());
        } catch (...) {
            ERROR("While determining length from map, caught error {} with no known what()!", typeid(std::current_exception()).name());
        }

        WARNING("Getting length from map failed, so duration will be 0");
        return 0;
    }

    float LevelLoader::GetLengthFromMap(std::filesystem::path const& levelPath, CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) {
        try {
            static auto GetFirstAvailableDiffFile = [](std::filesystem::path const& levelPath, CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) -> BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData::DifficultyBeatmap* {
                if (!saveData->difficultyBeatmaps) return nullptr;
                for (auto beatmap : saveData->difficultyBeatmaps) {
                    if (!beatmap || !beatmap->beatmapDataFilename) continue;
                    std::string fileName(beatmap->beatmapDataFilename);
                    std::filesystem::path p;
                    if (Utils::ResolveSongFile(levelPath, fileName, p) && Utils::IsRegularFile(p)) {
                        return beatmap;
                    }
                }
                return nullptr;
            };

            auto diff = GetFirstAvailableDiffFile(levelPath, saveData);
            if (!diff) {
                WARNING("No diff files were found for level {} to get beatmap length", levelPath.string());
                return 0;
            }

            std::filesystem::path beatmapFilePath;
            if (!Utils::ResolveSongFile(levelPath, std::string(diff->beatmapDataFilename), beatmapFilePath)) return 0;
            auto saveDataString = Utils::ReadText(beatmapFilePath);
            auto beatmapSaveData = UnityEngine::JsonUtility::FromJson<BeatmapSaveDataVersion4::BeatmapSaveData*>(saveDataString);

            std::filesystem::path lightshowFilePath;
            BeatmapSaveDataVersion4::LightshowSaveData* lightshowSaveData = nullptr;
            if (diff->lightshowDataFilename && Utils::ResolveSongFile(levelPath, std::string(diff->lightshowDataFilename), lightshowFilePath)) {
                auto lightshowSaveDataString = Utils::ReadText(lightshowFilePath);
                lightshowSaveData = UnityEngine::JsonUtility::FromJson<BeatmapSaveDataVersion4::LightshowSaveData*>(lightshowSaveDataString);
            }

            if (!beatmapSaveData) {
                WARNING("Could not parse beatmap savedata for time");
                return 0;
            }

            float highestBeat = 0.0f;
            if (beatmapSaveData->colorNotes && beatmapSaveData->colorNotes->get_Length() > 0) {
                for (auto note : ListW<::BeatmapSaveDataVersion4::BeatmapBeatIndex*>(beatmapSaveData->colorNotes)) {
                    auto beat = note->beat;
                    highestBeat = std::max(beat, highestBeat);
                }
            }
            if (lightshowSaveData && lightshowSaveData->basicEvents && lightshowSaveData->basicEvents->get_Length() > 0) {
                for (auto event : ListW<::BeatmapSaveDataVersion4::BeatIndex*>(lightshowSaveData->basicEvents)) {
                    auto beat = event->beat;
                    highestBeat = std::max(beat, highestBeat);
                }
            }

            std::filesystem::path audioFilePath;
            if (!saveData->audio.audioDataFilename || !Utils::ResolveSongFile(levelPath, std::string(saveData->audio.audioDataFilename), audioFilePath)) return 0;
            auto audioSaveDataString = Utils::ReadText(audioFilePath);
            auto audioSaveData = UnityEngine::JsonUtility::FromJson<BeatmapLevelSaveDataVersion4::AudioSaveData*>(audioSaveDataString);

            auto bmpInTimeProcessor = GlobalNamespace::BpmTimeProcessor::New_ctor(audioSaveData);
            return bmpInTimeProcessor->ConvertBeatToTime(highestBeat);
        } catch (std::exception const& e) {
            ERROR("While determining length from map, caught exception {}: {}", typeid(e).name(), e.what());
        } catch (...) {
            ERROR("While determining length from map, caught error {} with no known what()!", typeid(std::current_exception()).name());
        }

        WARNING("Getting length from map failed, so duration will be 0");
        return 0;
    }

    bool LevelLoader::BasicVerifyMap(std::filesystem::path const& levelPath, CustomJSONData::CustomLevelInfoSaveDataV2* saveData) {
        auto& ctx = Utils::GetFastLoadContext();
        bool const recordDep = (ctx.active && ctx.levelPath == levelPath.string());
        if (!saveData || !saveData->songFilename || !saveData->difficultyBeatmapSets) {
            if (recordDep) ctx.depStampMismatch = true;
            return false;
        }

        std::unordered_set<std::string> seenDeps;
        if (recordDep) ctx.depFiles.clear();

        bool confirmedInvalid = false;
        auto checkDep = [&](std::string const& fn) -> bool {
            if (VerifyAndRecordDepFile(levelPath, fn, recordDep, seenDeps, ctx.depFiles, confirmedInvalid)) {
                return true;
            }
            if (recordDep && confirmedInvalid) ctx.depStampMismatch = true;
            return false;
        };

        std::string songFile(saveData->songFilename);
        std::string coverFile = saveData->coverImageFilename ? static_cast<std::string>(saveData->coverImageFilename) : std::string();

        if (!checkDep(songFile)) return false;
        // Cover image is optional in Beat Saber maps (empty string uses default cover).
        if (!coverFile.empty() && !checkDep(coverFile)) return false;

        for (auto set : saveData->difficultyBeatmapSets) {
            if (!set || !set->difficultyBeatmaps) {
                if (recordDep) ctx.depStampMismatch = true;
                return false;
            }
            for (auto diff : set->difficultyBeatmaps) {
                if (!diff || !diff->beatmapFilename) {
                    if (recordDep) ctx.depStampMismatch = true;
                    return false;
                }
                std::string diffFile(diff->beatmapFilename);
                if (!checkDep(diffFile)) return false;
            }
        }
        return true;
    }

    bool LevelLoader::BasicVerifyMap(std::filesystem::path const& levelPath, CustomJSONData::CustomBeatmapLevelSaveDataV4* saveData) {
        auto& ctx = Utils::GetFastLoadContext();
        bool const recordDep = (ctx.active && ctx.levelPath == levelPath.string());
        if (!saveData || !saveData->audio.songFilename ||
            !saveData->audio.audioDataFilename || !saveData->difficultyBeatmaps) {
            if (recordDep) ctx.depStampMismatch = true;
            return false;
        }

        std::unordered_set<std::string> seenDeps;
        if (recordDep) ctx.depFiles.clear();

        bool confirmedInvalid = false;
        auto checkDep = [&](std::string const& fn) -> bool {
            if (VerifyAndRecordDepFile(levelPath, fn, recordDep, seenDeps, ctx.depFiles, confirmedInvalid)) {
                return true;
            }
            if (recordDep && confirmedInvalid) ctx.depStampMismatch = true;
            return false;
        };

        std::string songFile(saveData->audio.songFilename);
        std::string coverFile = saveData->coverImageFilename ? static_cast<std::string>(saveData->coverImageFilename) : std::string();
        std::string audioFile(saveData->audio.audioDataFilename);

        if (!checkDep(songFile)) return false;
        if (!coverFile.empty() && !checkDep(coverFile)) return false;
        if (!checkDep(audioFile)) return false;

        for (auto diff : saveData->difficultyBeatmaps) {
            if (!diff || !diff->beatmapDataFilename) {
                if (recordDep) ctx.depStampMismatch = true;
                return false;
            }
            std::string diffFile(diff->beatmapDataFilename);
            std::string lightFile = diff->lightshowDataFilename ? static_cast<std::string>(diff->lightshowDataFilename) : std::string();
            if (!checkDep(diffFile)) return false;
            if (!lightFile.empty() && !checkDep(lightFile)) return false;
        }
        return true;
    }

    SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* LevelLoader::LoadCustomSaveData(GlobalNamespace::StandardLevelInfoSaveData* saveData, std::u16string_view stringData) {
        if (!saveData) {
            WARNING("Save Data is not valid!");
            return nullptr;
        }
        if (!saveData->difficultyBeatmapSets) {
            WARNING("Save Data has no difficulty beatmaps!");
            return nullptr;
        }

        auto sharedDoc = std::make_shared<SongCore::CustomJSONData::DocumentUTF16>();
        rapidjson::GenericDocument<rapidjson::UTF16<char16_t>>& doc = *sharedDoc;
        doc.Parse(stringData.data());
        if (doc.HasParseError() || !ValidateV3SaveDataDom(doc)) {
            Utils::PrintJSONError<rapidjson::UTF16<char16_t>>(doc, "loading custom level info v2", stringData);
            return nullptr;
        }

        auto const& beatmapSetsArr = doc.FindMember(u"_difficultyBeatmapSets")->value;
        if (beatmapSetsArr.Size() != saveData->difficultyBeatmapSets.size()) {
            WARNING("DifficultyBeatmapSets count mismatch!");
            return nullptr;
        }

        auto customBeatmapSets = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*>(il2cpp_array_size_t(saveData->difficultyBeatmapSets.size()));

        SongCore::CustomJSONData::CustomLevelInfoSaveDataV2* customSaveData =
            SongCore::CustomJSONData::CustomLevelInfoSaveDataV2::New_ctor(
                saveData->songName,
                saveData->songSubName,
                saveData->songAuthorName,
                saveData->levelAuthorName,
                saveData->beatsPerMinute,
                saveData->songTimeOffset,
                saveData->shuffle,
                saveData->shufflePeriod,
                saveData->previewStartTime,
                saveData->previewDuration,
                saveData->songFilename,
                saveData->coverImageFilename,
                saveData->environmentName,
                saveData->allDirectionsEnvironmentName,
                saveData->environmentNames,
                saveData->colorSchemes,
                customBeatmapSets
            );

        customSaveData->_customSaveDataInfo = SongCore::CustomJSONData::CustomSaveDataInfo();
        customSaveData->_customSaveDataInfo->saveDataVersion = SongCore::CustomJSONData::CustomSaveDataInfo::SaveDataVersion::V3;
        customSaveData->_customSaveDataInfo->doc = sharedDoc;

        auto dataItr = doc.FindMember(u"_customData");
        if (dataItr != doc.MemberEnd()) {
            customSaveData->_customSaveDataInfo->customData = dataItr->value;
        }

        for (rapidjson::SizeType i = 0; i < beatmapSetsArr.Size(); i++) {
            SongCore::CustomJSONData::ValueUTF16 const& beatmapSetJson = beatmapSetsArr[i];
            auto originalBeatmapSet = saveData->difficultyBeatmapSets[i];
            auto const& difficultyBeatmaps = beatmapSetJson.FindMember(u"_difficultyBeatmaps")->value;
            if (!originalBeatmapSet || !originalBeatmapSet->difficultyBeatmaps ||
                difficultyBeatmaps.Size() != originalBeatmapSet->difficultyBeatmaps.size()) {
                return nullptr;
            }

            auto customBeatmaps = ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*>(originalBeatmapSet->difficultyBeatmaps.size());

            for (rapidjson::SizeType j = 0; j < originalBeatmapSet->difficultyBeatmaps.size(); j++) {
                SongCore::CustomJSONData::ValueUTF16 const& difficultyBeatmapJson = difficultyBeatmaps[j];
                auto originalBeatmap = originalBeatmapSet->difficultyBeatmaps[j];

                auto customBeatmap =
                    SongCore::CustomJSONData::CustomDifficultyBeatmap::New_ctor(
                        originalBeatmap->difficulty,
                        originalBeatmap->difficultyRank,
                        originalBeatmap->beatmapFilename,
                        originalBeatmap->noteJumpMovementSpeed,
                        originalBeatmap->noteJumpStartBeatOffset,
                        originalBeatmap->beatmapColorSchemeIdx,
                        originalBeatmap->environmentNameIdx
                    );

                auto customDataItr = difficultyBeatmapJson.FindMember(u"_customData");
                if (customDataItr != difficultyBeatmapJson.MemberEnd()) {
                    customBeatmap->customData = customDataItr->value;
                }

                SetArrayRef<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*>(customBeatmaps, j, customBeatmap);
            }

            auto customBeatmapSet = SongCore::CustomJSONData::CustomDifficultyBeatmapSet::New_ctor(
                originalBeatmapSet->beatmapCharacteristicName,
                customBeatmaps
            );

            auto customDataItr = beatmapSetJson.FindMember(u"_customData");
            if (customDataItr != beatmapSetJson.MemberEnd()) {
                customBeatmapSet->customData = customDataItr->value;
            }

            SetArrayRef<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*>(customBeatmapSets, i, customBeatmapSet);
        }
        return customSaveData;
    }

    SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4* LevelLoader::LoadCustomSaveData(BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData* saveData, std::u16string_view stringData) {
        if (!saveData) {
            WARNING("Save Data is not valid!");
            return nullptr;
        }
        if (!saveData->difficultyBeatmaps) {
            WARNING("Save Data has no difficulty beatmaps!");
            return nullptr;
        }

        auto sharedDoc = std::make_shared<SongCore::CustomJSONData::DocumentUTF16>();
        rapidjson::GenericDocument<rapidjson::UTF16<char16_t>>& doc = *sharedDoc;
        doc.Parse(stringData.data());
        if (doc.HasParseError() || !doc.IsObject()) {
            Utils::PrintJSONError(doc, "loading custom level info v4", stringData);
            return nullptr;
        }

        auto beatmapsIt = doc.FindMember(u"difficultyBeatmaps");
        if (beatmapsIt == doc.MemberEnd() || !beatmapsIt->value.IsArray() ||
            beatmapsIt->value.Size() != saveData->difficultyBeatmaps.size()) {
            WARNING("V4 difficultyBeatmaps missing or size mismatch!");
            return nullptr;
        }

        auto customDiffBeatmaps = ArrayW<BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData::DifficultyBeatmap*>(il2cpp_array_size_t(saveData->difficultyBeatmaps.size()));

        SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4* customSaveData =
            SongCore::CustomJSONData::CustomBeatmapLevelSaveDataV4::New_ctor();
        customSaveData->song = saveData->song;
        customSaveData->audio = saveData->audio;
        customSaveData->colorSchemes = saveData->colorSchemes;
        customSaveData->difficultyBeatmaps = customDiffBeatmaps;
        customSaveData->coverImageFilename = saveData->coverImageFilename;
        customSaveData->songPreviewFilename = saveData->songPreviewFilename;
        customSaveData->environmentNames = saveData->environmentNames;
        customSaveData->version = saveData->version;

        customSaveData->_customSaveDataInfo = SongCore::CustomJSONData::CustomSaveDataInfo();
        customSaveData->_customSaveDataInfo->saveDataVersion = SongCore::CustomJSONData::CustomSaveDataInfo::SaveDataVersion::V4;
        customSaveData->_customSaveDataInfo->doc = sharedDoc;

        auto dataItr = doc.FindMember(u"customData");
        if (dataItr != doc.MemberEnd()) {
            customSaveData->_customSaveDataInfo->customData = dataItr->value;
        }

        SongCore::CustomJSONData::ValueUTF16 const& beatmapsArr = beatmapsIt->value;

        for (rapidjson::SizeType i = 0; i < beatmapsArr.Size(); i++) {
            SongCore::CustomJSONData::ValueUTF16 const& diffBeatmapJson = beatmapsArr[i];
            if (!diffBeatmapJson.IsObject()) return nullptr;

            auto originalDiffBeatmap = saveData->difficultyBeatmaps[i];
            if (!originalDiffBeatmap) return nullptr;
            auto customDiffBeatmap = SongCore::CustomJSONData::CustomDifficultyBeatmapV4::New_ctor(
                originalDiffBeatmap->beatmapAuthors,
                originalDiffBeatmap->beatmapColorSchemeIdx,
                originalDiffBeatmap->beatmapDataFilename,
                originalDiffBeatmap->characteristic,
                originalDiffBeatmap->difficulty,
                originalDiffBeatmap->environmentNameIdx,
                originalDiffBeatmap->lightshowDataFilename,
                originalDiffBeatmap->noteJumpMovementSpeed,
                originalDiffBeatmap->noteJumpStartBeatOffset
            );

            auto customDataItr = diffBeatmapJson.FindMember(u"customData");
            if (customDataItr != diffBeatmapJson.MemberEnd()) {
                customDiffBeatmap->customData = customDataItr->value;
            }

            SetArrayRef<BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData::DifficultyBeatmap*>(customDiffBeatmaps, i, customDiffBeatmap);
        }
        return customSaveData;
    }
}
