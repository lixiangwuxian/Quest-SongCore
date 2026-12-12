#include "config.hpp"
#include "logging.hpp"
#include "beatsaber-hook/shared/config/config-utils.hpp"
#include "beatsaber-hook/shared/config/rapidjson-utils.hpp"
#include <mutex>
#include <string>

Config config;

namespace {
    // Lock hierarchy: s_configFileMutex -> s_configPathsMutex (never reversed).
    std::mutex s_configFileMutex;
    std::mutex s_configPathsMutex;
}

std::mutex& GetConfigPathsMutex() {
    return s_configPathsMutex;
}

std::vector<std::filesystem::path> SnapshotRootCustomLevelPaths() {
    std::lock_guard<std::mutex> lock(s_configPathsMutex);
    return config.RootCustomLevelPaths;
}

std::vector<std::filesystem::path> SnapshotRootCustomWIPLevelPaths() {
    std::lock_guard<std::mutex> lock(s_configPathsMutex);
    return config.RootCustomWIPLevelPaths;
}

Configuration& get_config() {
    static Configuration config({MOD_ID, VERSION, 0});
    config.Load();
    return config;
}

#define SET(name) doc.AddMember(#name, config.name.load(std::memory_order_relaxed), allocator)

void SaveConfig() {
    std::lock_guard<std::mutex> fileLock(s_configFileMutex);
    std::vector<std::filesystem::path> customPathsSnapshot;
    std::vector<std::filesystem::path> wipPathsSnapshot;
    {
        std::lock_guard<std::mutex> pathsLock(s_configPathsMutex);
        customPathsSnapshot = config.RootCustomLevelPaths;
        wipPathsSnapshot = config.RootCustomWIPLevelPaths;
    }

    INFO("Saving Config...");
    rapidjson::Document& doc = get_config().config;
    doc.RemoveAllMembers();
    doc.SetObject();
    auto& allocator = doc.GetAllocator();

    SET(customSongNoteColors);
    SET(customSongObstacleColors);
    SET(customSongEnvironmentColors);
    SET(disableOneSaberOverride);
    SET(dontShowSongloaderWarningAgain);

    rapidjson::Value rootCustomLevelPaths;
    rootCustomLevelPaths.SetArray();
    for (auto const& path : customPathsSnapshot) {
        auto pathString = path.string();
        rootCustomLevelPaths.PushBack(rapidjson::Value(pathString.c_str(), pathString.length(), allocator), allocator);
    }
    doc.AddMember("RootCustomLevelPaths", rootCustomLevelPaths, allocator);

    rapidjson::Value rootCustomWIPLevelPaths;
    rootCustomWIPLevelPaths.SetArray();
    for (auto const& path : wipPathsSnapshot) {
        auto pathString = path.string();
        rootCustomWIPLevelPaths.PushBack(rapidjson::Value(pathString.c_str(), pathString.length(), allocator), allocator);
    }
    doc.AddMember("RootCustomWIPLevelPaths", rootCustomWIPLevelPaths, allocator);

    get_config().Write();
    INFO("Config Saved!");
}

#define GET(name) \
if (auto name##_itr = doc.FindMember(#name); name##_itr != doc.MemberEnd() && name##_itr->value.IsBool()) { \
    config.name.store(name##_itr->value.GetBool(), std::memory_order_relaxed);    \
} else {                                                                          \
    foundEverything = false;                                                      \
}

bool LoadConfig() {
    std::lock_guard<std::mutex> fileLock(s_configFileMutex);
    INFO("Loading Config...");
    bool foundEverything = true;
    rapidjson::Document& doc = get_config().config;

    GET(customSongNoteColors);
    GET(customSongObstacleColors);
    GET(customSongEnvironmentColors);
    GET(disableOneSaberOverride);
    GET(dontShowSongloaderWarningAgain);

    std::lock_guard<std::mutex> pathsLock(s_configPathsMutex);
    auto RootCustomLevelPathsItr = doc.FindMember("RootCustomLevelPaths");
    if (RootCustomLevelPathsItr != doc.MemberEnd() && RootCustomLevelPathsItr->value.IsArray()) {
        config.RootCustomLevelPaths.clear();
        auto arr = RootCustomLevelPathsItr->value.GetArray();
        for (auto itr = arr.Begin(); itr != arr.End(); itr++) {
            config.RootCustomLevelPaths.emplace_back(itr->Get<std::string>());
        }
    } else {
        foundEverything = false;
    }

    auto RootCustomWIPLevelPathsItr = doc.FindMember("RootCustomWIPLevelPaths");
    if (RootCustomWIPLevelPathsItr != doc.MemberEnd() && RootCustomWIPLevelPathsItr->value.IsArray()) {
        config.RootCustomWIPLevelPaths.clear();
        auto arr = RootCustomWIPLevelPathsItr->value.GetArray();
        for (auto itr = arr.Begin(); itr != arr.End(); itr++) {
            config.RootCustomWIPLevelPaths.emplace_back(itr->Get<std::string>());
        }
    } else {
        foundEverything = false;
    }

    if (foundEverything)
        INFO("Config Loaded!");

    return foundEverything;
}
