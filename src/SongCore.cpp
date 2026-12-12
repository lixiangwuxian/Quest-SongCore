#include "SongCore.hpp"
#include "SongLoader/RuntimeSongLoader.hpp"
#include "SongLoader/RuntimeSongLoaderInternal.hpp"
#include "logging.hpp"
#include "config.hpp"

#include "UnityEngine/HideFlags.hpp"
#include "UnityEngine/Sprite.hpp"
#include "UnityEngine/Texture.hpp"
#include "UnityEngine/Texture2D.hpp"
#include "UnityEngine/TextureWrapMode.hpp"

static inline UnityEngine::HideFlags operator |(UnityEngine::HideFlags a, UnityEngine::HideFlags b) {
    return UnityEngine::HideFlags(a.value__ | b.value__);
}

namespace SongCore::API {
    namespace Capabilities {
        static UnorderedEventCallback<std::string_view, Capabilities::CapabilityEventKind> _capabilitiesUpdated;
        std::mutex _registeredCapabilitiesMutex;
        static std::vector<std::string> _registeredCapabilities;

        static std::string sanitize(std::string_view capability) {
            std::string sanitized;
            sanitized.reserve(capability.size());
            for (auto c : capability) {
                if (isspace(c)) continue;
                sanitized.push_back(tolower(c));
            }
            return sanitized;
        }

        void RegisterCapability(std::string_view capability) {
            std::lock_guard<std::mutex> lock(_registeredCapabilitiesMutex);

            auto sanitized = sanitize(capability);
            auto itr = std::find(
                _registeredCapabilities.begin(),
                _registeredCapabilities.end(),
                sanitized
            );

            if (itr == _registeredCapabilities.end()) {
                _registeredCapabilities.emplace_back(sanitized);
                _capabilitiesUpdated.invoke(capability, CapabilityEventKind::Registered);
            } else {
                WARNING("Capability '{}' was registered more than once! not registering again", capability);
            }
        }

        void UnregisterCapability(std::string_view capability) {
            std::lock_guard<std::mutex> lock(_registeredCapabilitiesMutex);

            auto sanitized = sanitize(capability);
            auto itr = std::find(
                _registeredCapabilities.begin(),
                _registeredCapabilities.end(),
                sanitized
            );

            if (itr != _registeredCapabilities.end()) {
                _registeredCapabilities.erase(itr);
                _capabilitiesUpdated.invoke(capability, CapabilityEventKind::Unregistered);
            } else {
                WARNING("Capability '{}' was unregistered more than once! not unregistering again", capability);
            }
        }

        bool IsCapabilityRegistered(std::string_view capability) {
            std::lock_guard<std::mutex> lock(_registeredCapabilitiesMutex);

            auto sanitized = sanitize(capability);
            auto itr = std::find(
                _registeredCapabilities.begin(),
                _registeredCapabilities.end(),
                sanitized
            );

            // if itr != end, that means it was found in the vector
            return itr != _registeredCapabilities.end();
        }

        std::span<const std::string> GetRegisteredCapabilities() {
            return _registeredCapabilities;
        }

        UnorderedEventCallback<std::string_view, Capabilities::CapabilityEventKind>& GetCapabilitiesUpdatedEvent() {
            return _capabilitiesUpdated;
        }
    }

    namespace PlayButton {
        static std::vector<PlayButtonDisablingModInfo> _disablingModInfos;
        static UnorderedEventCallback<std::span<PlayButtonDisablingModInfo const>> _playButtonDisablingModsChangedEvent;

        void DisablePlayButton(std::string modID, std::string reason) {
            auto itr = std::find_if(_disablingModInfos.begin(), _disablingModInfos.end(), [&modID](auto& x){ return x.modID == modID; });
            if (itr == _disablingModInfos.end()) {
                _disablingModInfos.emplace_back(modID, reason);
                _playButtonDisablingModsChangedEvent.invoke(_disablingModInfos);
            } else {
                WARNING("Mod {} tried disabling the play button twice, which is not supported! current reason: {}, new reason: {}", modID, itr->reason, reason);
            }
        }

        void EnablePlayButton(std::string modID) {
            auto itr = std::find_if(_disablingModInfos.begin(), _disablingModInfos.end(), [&modID](auto& x){ return x.modID == modID; });
            if (itr != _disablingModInfos.end()) {
                _disablingModInfos.erase(itr);
                _playButtonDisablingModsChangedEvent.invoke(_disablingModInfos);
            } else {
                WARNING("Mod {} tried enabling the play button twice, which is not supported!", modID);
            }
        }

        UnorderedEventCallback<std::span<PlayButtonDisablingModInfo const>>& GetPlayButtonDisablingModsChangedEvent() {
            return _playButtonDisablingModsChangedEvent;
        }

        std::span<PlayButtonDisablingModInfo const> GetPlayButtonDisablingModInfos() {
            return _disablingModInfos;
        }
    }

    namespace Characteristics {
        static std::mutex _registeredCharacteristicsMutex;
        static SafePtr<System::Collections::Generic::List_1<GlobalNamespace::BeatmapCharacteristicSO*>> _registeredCharacteristics;
        static UnorderedEventCallback<GlobalNamespace::BeatmapCharacteristicSO*, Characteristics::CharacteristicEventKind> _characteristicsUpdatedEvent;

        static ListW<GlobalNamespace::BeatmapCharacteristicSO*> get_registeredCharacteristicsUnlocked() {
            if (_registeredCharacteristics) return _registeredCharacteristics.ptr();
            _registeredCharacteristics = System::Collections::Generic::List_1<GlobalNamespace::BeatmapCharacteristicSO*>::New_ctor();
            return _registeredCharacteristics.ptr();
        }

        static GlobalNamespace::BeatmapCharacteristicSO* FindCharacteristicBySerializedNameUnlocked(std::string_view serializedName) {
            auto characteristics = get_registeredCharacteristicsUnlocked().ref_to();
            auto itr = std::find_if(characteristics.begin(), characteristics.end(), [&serializedName](auto x) {
                return x && x->serializedName == serializedName;
            });
            return (itr != characteristics.end()) ? *itr : nullptr;
        }

        ListW<GlobalNamespace::BeatmapCharacteristicSO*> get_registeredCharacteristics() {
            std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
            return get_registeredCharacteristicsUnlocked();
        }

        void RegisterCustomCharacteristic(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
            characteristic->hideFlags = characteristic->hideFlags | UnityEngine::HideFlags::DontUnloadUnusedAsset;
            auto serializedName = static_cast<std::string>(characteristic->serializedName);
            bool added = false;
            {
                std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
                if (!FindCharacteristicBySerializedNameUnlocked(serializedName)) {
                    INFO("Registering characteristic with serialized name {}", serializedName);
                    get_registeredCharacteristicsUnlocked()->Add(characteristic);
                    added = true;
                }
            }
            if (added) {
                _characteristicsUpdatedEvent.invoke(characteristic, CharacteristicEventKind::Registered);
                SongLoader::Internal::InvalidateCharacteristicCache();
            } else {
                WARNING("Characteristic '{}' was registered more than once! not registering again", serializedName);
            }
        }

        void UnregisterCustomCharacteristic(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
            bool removed = false;
            {
                std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
                auto list = get_registeredCharacteristicsUnlocked();
                auto idx = list->IndexOf(characteristic);
                if (idx >= 0) {
                    list->RemoveAt(idx);
                    removed = true;
                }
            }
            if (removed) {
                _characteristicsUpdatedEvent.invoke(characteristic, CharacteristicEventKind::Unregistered);
                SongLoader::Internal::InvalidateCharacteristicCache();
            } else {
                WARNING("Characteristic '{}' was unregistered more than once! not unregistering again", characteristic->serializedName);
            }
        }

        std::span<GlobalNamespace::BeatmapCharacteristicSO*> GetRegisteredCharacteristics() {
            return get_registeredCharacteristics().ref_to();
        }

        GlobalNamespace::BeatmapCharacteristicSO* GetCharacteristicBySerializedName(std::string_view serializedName) {
            std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
            auto* found = FindCharacteristicBySerializedNameUnlocked(serializedName);
            if (!found) {
                DEBUG("Failed to find characteristic with serializedName: {}", serializedName);
                return nullptr;
            }
            return found;
        }

        std::vector<GlobalNamespace::BeatmapCharacteristicSO*> SnapshotRegisteredCharacteristicsInternal() {
            std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
            auto span = get_registeredCharacteristicsUnlocked().ref_to();
            return std::vector<GlobalNamespace::BeatmapCharacteristicSO*>(span.begin(), span.end());
        }

        bool IsCharacteristicRegisteredInternal(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
            if (!characteristic) return false;
            std::lock_guard<std::mutex> lock(_registeredCharacteristicsMutex);
            return get_registeredCharacteristicsUnlocked()->IndexOf(characteristic) >= 0;
        }

        UnorderedEventCallback<GlobalNamespace::BeatmapCharacteristicSO*, Characteristics::CharacteristicEventKind>& GetCharacteristicsUpdatedEvent() {
            return _characteristicsUpdatedEvent;
        }

        GlobalNamespace::BeatmapCharacteristicSO* CreateCharacteristic(UnityEngine::Sprite* icon, StringW characteristicName, StringW hintText, StringW serializedName, StringW compoundIdPartName, bool requires360Movement, bool containsRotationEvents, int sortingOrder) {
            icon->texture->wrapMode = UnityEngine::TextureWrapMode::Clamp;

            auto characteristic = UnityEngine::ScriptableObject::CreateInstance<GlobalNamespace::BeatmapCharacteristicSO*>();
            characteristic->hideFlags = characteristic->hideFlags | UnityEngine::HideFlags::DontUnloadUnusedAsset;
            characteristic->_icon = icon;
            characteristic->_descriptionLocalizationKey = hintText;
            characteristic->_serializedName = serializedName;
            characteristic->_characteristicNameLocalizationKey = characteristicName;
            characteristic->_compoundIdPartName = compoundIdPartName;
            characteristic->_requires360Movement = requires360Movement;
            characteristic->_containsRotationEvents = containsRotationEvents;
            characteristic->_sortingOrder = sortingOrder;

            return characteristic;
        }
    }

    namespace Loading {
        static UnorderedEventCallback<std::span<SongCore::SongLoader::CustomBeatmapLevel* const>> _songsLoadedEvent;
        static UnorderedEventCallback<> _songsWillRefreshEvent;
        static UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevelsRepository*> _customLevelPacksWillRefreshEvent;
        static UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevelsRepository*> _customLevelPacksRefreshedEvent;
        static UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevel*> _songWillBeDeletedEvent;
        static UnorderedEventCallback<> _songDeletedEvent;

        std::shared_future<void> RefreshSongs(bool fullRefresh) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return std::future<void>();
            return loaderPin->ptr()->RefreshSongs(fullRefresh);
        }

        void RefreshLevelPacks() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return;
            return loaderPin->ptr()->RefreshLevelPacks();
        }

        std::future<void> DeleteSong(std::filesystem::path const& levelPath) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return std::future<void>();
            return loaderPin->ptr()->DeleteSong(levelPath);
        }

        std::future<void> DeleteSong(SongCore::SongLoader::CustomBeatmapLevel* beatmapLevel) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return std::future<void>();
            return loaderPin->ptr()->DeleteSong(beatmapLevel);
        }

        UnorderedEventCallback<std::span<SongCore::SongLoader::CustomBeatmapLevel* const>>& GetSongsLoadedEvent() {
            return _songsLoadedEvent;
        }

        UnorderedEventCallback<>& GetSongsWillRefreshEvent() {
            return _songsWillRefreshEvent;
        }

        UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevelsRepository*>& GetCustomLevelPacksWillRefreshEvent() {
            return _customLevelPacksWillRefreshEvent;
        }

        UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevelsRepository*>& GetCustomLevelPacksRefreshedEvent() {
            return _customLevelPacksRefreshedEvent;
        }

        UnorderedEventCallback<SongCore::SongLoader::CustomBeatmapLevel*>& GetSongWillBeDeletedEvent() {
            return _songWillBeDeletedEvent;
        }

        UnorderedEventCallback<>& GetSongDeletedEvent() {
            return _songDeletedEvent;
        }

        std::filesystem::path GetPreferredCustomLevelPath() {
            std::lock_guard<std::mutex> lock(GetConfigPathsMutex());
            if (config.RootCustomLevelPaths.empty()) return "/sdcard/ModData/com.beatgames.beatsaber/Mods/SongCore/CustomLevels";
            return config.RootCustomLevelPaths.front();
        }

        std::span<std::filesystem::path const> GetRootCustomLevelPaths() {
            return config.RootCustomLevelPaths;
        }

        std::filesystem::path GetPreferredCustomWIPLevelPath() {
            std::lock_guard<std::mutex> lock(GetConfigPathsMutex());
            if (config.RootCustomWIPLevelPaths.empty()) return "/sdcard/ModData/com.beatgames.beatsaber/Mods/SongCore/CustomWIPLevels";
            return config.RootCustomWIPLevelPaths.front();
        }

        std::span<std::filesystem::path const> GetRootCustomWIPLevelPaths() {
            return config.RootCustomWIPLevelPaths;
        }

        void AddLevelPath(std::filesystem::path const& path, bool wipPath) {
            bool modified = false;
            {
                std::lock_guard<std::mutex> lock(GetConfigPathsMutex());
                auto& targetPaths = wipPath ? config.RootCustomWIPLevelPaths : config.RootCustomLevelPaths;
                auto itr = std::find(targetPaths.begin(), targetPaths.end(), path);
                if (itr == targetPaths.end()) {
                    targetPaths.emplace_back(path);
                    modified = true;
                }
            }
            if (modified) {
                SaveConfig();
            } else {
                INFO("Path {} was already in the target collection, not adding again", path.string());
            }
        }

        void RemoveLevelPath(std::filesystem::path const& path, bool wipPath) {
            bool modified = false;
            {
                std::lock_guard<std::mutex> lock(GetConfigPathsMutex());
                auto& targetPaths = wipPath ? config.RootCustomWIPLevelPaths : config.RootCustomLevelPaths;
                auto itr = std::find(targetPaths.begin(), targetPaths.end(), path);
                if (itr != targetPaths.end()) {
                    targetPaths.erase(itr);
                    modified = true;
                }
            }
            if (modified) {
                SaveConfig();
            } else {
                INFO("Path {} wasn't in the target collection, nothing will happen", path.string());
            }
        }

        bool AreSongsRefreshing() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return false;
            return loaderPin->ptr()->AreSongsRefreshing;
        }

        bool AreSongsLoaded() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return false;
            return loaderPin->ptr()->AreSongsLoaded;
        }

        float LoadProgress() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return 0.0f;
            return loaderPin->ptr()->Progress;
        }

        std::span<SongCore::SongLoader::CustomBeatmapLevel* const> GetAllLevels() {
            static std::array<SongCore::SongLoader::CustomBeatmapLevel*, 0x0> emptyArray;
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return emptyArray;
            return loaderPin->ptr()->AllLevels;
        }

        SongLoader::CustomLevelPack* GetCustomLevelPack() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->CustomLevelPack;
        }

        SongLoader::CustomLevelPack* GetCustomWIPLevelPack() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->CustomWIPLevelPack;
        }

        SongLoader::CustomBeatmapLevelsRepository* GetCustomBeatmapLevelsRepository() {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->CustomBeatmapLevelsRepository;
        }

        SongCore::SongLoader::CustomBeatmapLevel* GetLevelByPath(std::filesystem::path const& levelPath) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->GetLevelByPath(levelPath);
        }

        SongCore::SongLoader::CustomBeatmapLevel* GetLevelByLevelID(std::string_view levelID) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->GetLevelByLevelID(levelID);
        }

        SongCore::SongLoader::CustomBeatmapLevel* GetLevelByHash(std::string_view hash) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->GetLevelByHash(hash);
        }

        SongCore::SongLoader::CustomBeatmapLevel* GetLevelByFunction(std::function<bool(SongCore::SongLoader::CustomBeatmapLevel*)> searchFunction) {
            auto loaderPin = SongLoader::Internal::GetActiveLoaderPinned();
            if (!loaderPin || !static_cast<bool>(*loaderPin)) return nullptr;
            return loaderPin->ptr()->GetLevelByFunction(searchFunction);
        }
    }

    namespace LevelSelect {
        UnorderedEventCallback<LevelWasSelectedEventArgs const&> _levelWasSelectedEvent;
        UnorderedEventCallback<LevelWasSelectedEventArgs const&>& GetLevelWasSelectedEvent() {
            return _levelWasSelectedEvent;
        }
    }
}

namespace SongCore::SongLoader::Internal {
    std::vector<GlobalNamespace::BeatmapCharacteristicSO*> SnapshotRegisteredCharacteristics() {
        return SongCore::API::Characteristics::SnapshotRegisteredCharacteristicsInternal();
    }

    bool IsCharacteristicRegistered(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
        return SongCore::API::Characteristics::IsCharacteristicRegisteredInternal(characteristic);
    }

    GlobalNamespace::BeatmapCharacteristicSO* GetRegisteredCharacteristicBySerializedName(std::string_view serializedName) {
        return SongCore::API::Characteristics::GetCharacteristicBySerializedName(serializedName);
    }
}
