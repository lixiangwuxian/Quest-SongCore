#include "Characteristics.hpp"
#include "SongCore.hpp"
#include "SongLoader/RuntimeSongLoaderInternal.hpp"

#include "System/Collections/Generic/Dictionary_2.hpp"
#include <mutex>
#include <string>
#include <unordered_map>

DEFINE_TYPE(SongCore, Characteristics);

static ListW<UnityW<GlobalNamespace::BeatmapCharacteristicSO>> ToList(System::Collections::Generic::Dictionary_2<StringW, UnityW<GlobalNamespace::BeatmapCharacteristicSO>>::ValueCollection* col) {
    return {};
}

namespace {
    // Per-instance snapshot of vanilla Beat Saber characteristics present in
    // _beatmapCharacteristicsBySerializedName at ctor time (kept outside shared/Characteristics.hpp
    // so frozen ABI layout is unchanged). Leaf lock: never acquire _collectionMutex or
    // GetCharacteristicsSyncMutex while holding s_vanillaMapMutex.
    using VanillaCharacteristicMap = std::unordered_map<std::string, SafePtrUnity<GlobalNamespace::BeatmapCharacteristicSO>>;
    std::mutex s_vanillaMapMutex;
    std::unordered_map<SongCore::Characteristics const*, VanillaCharacteristicMap> s_vanillaByInstance;

    GlobalNamespace::BeatmapCharacteristicSO* FindLiveVanillaCharacteristic(
        SongCore::Characteristics const* self, std::string const& serializedName) {
        if (serializedName.empty()) return nullptr;
        std::lock_guard<std::mutex> lk(s_vanillaMapMutex);
        auto instIt = s_vanillaByInstance.find(self);
        if (instIt == s_vanillaByInstance.end()) return nullptr;
        auto it = instIt->second.find(serializedName);
        if (it == instIt->second.end() || !it->second.isAlive()) return nullptr;
        return it->second.ptr();
    }
}  // namespace

namespace SongCore {
    void Characteristics::ctor(GlobalNamespace::BeatmapCharacteristicCollection* beatmapCharacteristicCollection, GlobalNamespace::AppStaticSettingsSO* appStaticSettings) {
        _beatmapCharacteristicCollection = beatmapCharacteristicCollection;
        _appStaticSettings = appStaticSettings;

        auto characteristics = il2cpp_utils::cast<System::Collections::Generic::List_1<UnityW<GlobalNamespace::BeatmapCharacteristicSO>>>(_beatmapCharacteristicCollection->beatmapCharacteristics);
        _beatmapCharacteristics = ListW<UnityW<GlobalNamespace::BeatmapCharacteristicSO>>(characteristics);

        auto disabledCharacteristics = il2cpp_utils::cast<System::Collections::Generic::List_1<UnityW<GlobalNamespace::BeatmapCharacteristicSO>>>(_beatmapCharacteristicCollection->disabledBeatmapCharacteristics);
        _disabledBeatmapCharacteristics = ListW<UnityW<GlobalNamespace::BeatmapCharacteristicSO>>(disabledCharacteristics);

        VanillaCharacteristicMap vanillaMap;
        if (_beatmapCharacteristicCollection && _beatmapCharacteristicCollection->_beatmapCharacteristicsBySerializedName) {
            auto* byName = _beatmapCharacteristicCollection->_beatmapCharacteristicsBySerializedName;
            auto enumerator = byName->GetEnumerator();
            while (enumerator.MoveNext()) {
                auto kv = enumerator.get_Current();
                if (kv.Key && kv.Value) {
                    vanillaMap.emplace(
                        static_cast<std::string>(kv.Key),
                        SafePtrUnity<GlobalNamespace::BeatmapCharacteristicSO>(kv.Value.ptr()));
                }
            }
            enumerator.Dispose();
        }
        {
            std::lock_guard<std::mutex> lk(s_vanillaMapMutex);
            s_vanillaByInstance[this] = std::move(vanillaMap);
        }
    }

    void Characteristics::Initialize() {
        SongCore::API::Characteristics::GetCharacteristicsUpdatedEvent() += {&Characteristics::CharacteristicsUpdated, this};
        // Iterate an owned snapshot AND re-verify authoritative registry state under lock for
        // each entry so an item unregistered between snapshot and lock is never re-added.
        auto registeredSnapshot = SongLoader::Internal::SnapshotRegisteredCharacteristics();
        for (auto characteristic : registeredSnapshot) {
            if (characteristic) {
                AddCharacteristicToCollection(characteristic);
            }
        }
    }

    void Characteristics::Dispose() {
        SongCore::API::Characteristics::GetCharacteristicsUpdatedEvent() -= {&Characteristics::CharacteristicsUpdated, this};
        std::lock_guard<std::mutex> lk(s_vanillaMapMutex);
        s_vanillaByInstance.erase(this);
    }

    void Characteristics::RegisterCustomCharacteristic(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
        return SongCore::API::Characteristics::RegisterCustomCharacteristic(characteristic);
    }

    void Characteristics::UnregisterCustomCharacteristic(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
        return SongCore::API::Characteristics::UnregisterCustomCharacteristic(characteristic);
    }

    std::span<GlobalNamespace::BeatmapCharacteristicSO*> Characteristics::GetRegisteredCharacteristics() {
        return SongCore::API::Characteristics::GetRegisteredCharacteristics();
    }

    std::span<UnityW<GlobalNamespace::BeatmapCharacteristicSO>> Characteristics::GetEnabledCharacteristics() {
        return _beatmapCharacteristics.ref_to();
    }

    std::span<UnityW<GlobalNamespace::BeatmapCharacteristicSO>> Characteristics::GetDisabledCharacteristics() {
        return _disabledBeatmapCharacteristics.ref_to();
    }

    UnorderedEventCallback<GlobalNamespace::BeatmapCharacteristicSO*, SongCore::API::Characteristics::CharacteristicEventKind>& Characteristics::GetCharacteristicsUpdatedEvent() {
        return _characteristicsUpdated;
    }

    void Characteristics::CharacteristicsUpdated(GlobalNamespace::BeatmapCharacteristicSO* characteristic, SongCore::API::Characteristics::CharacteristicEventKind eventKind) {
        if (characteristic) {
            // Both Register and Unregister converge through authoritative reconciliation under
            // the unified lock (handling both out-of-order events for the same object AND
            // out-of-order unregister/register of two distinct objects sharing serializedName).
            AddCharacteristicToCollection(characteristic);
        }

        _characteristicsUpdated.invoke(characteristic, eventKind);
    }

    void Characteristics::AddCharacteristicToCollection(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
        if (!characteristic) return;
        std::scoped_lock lock(_collectionMutex, SongLoader::Internal::GetCharacteristicsSyncMutex());

        bool const objRegistered = SongLoader::Internal::IsCharacteristicRegistered(characteristic);
        auto serializedName = characteristic->serializedName;
        std::string nameStr = serializedName ? static_cast<std::string>(serializedName) : std::string();
        auto* authoritativeForName = !nameStr.empty()
            ? SongLoader::Internal::GetRegisteredCharacteristicBySerializedName(nameStr)
            : nullptr;

        if (objRegistered) {
            if (characteristic->requires360Movement && !_appStaticSettings->enable360DegreeLevels) {
                auto regIdx = _beatmapCharacteristics->IndexOf(characteristic);
                if (regIdx >= 0) _beatmapCharacteristics->RemoveAt(regIdx);
                if (_disabledBeatmapCharacteristics->IndexOf(characteristic) < 0) {
                    _disabledBeatmapCharacteristics->Add(characteristic);
                }
            } else {
                auto disIdx = _disabledBeatmapCharacteristics->IndexOf(characteristic);
                if (disIdx >= 0) _disabledBeatmapCharacteristics->RemoveAt(disIdx);
                if (_beatmapCharacteristics->IndexOf(characteristic) < 0) {
                    _beatmapCharacteristics->Add(characteristic);
                }
            }
        } else {
            auto disIdx = _disabledBeatmapCharacteristics->IndexOf(characteristic);
            if (disIdx >= 0) _disabledBeatmapCharacteristics->RemoveAt(disIdx);
            auto regIdx = _beatmapCharacteristics->IndexOf(characteristic);
            if (regIdx >= 0) _beatmapCharacteristics->RemoveAt(regIdx);
        }

        // Reconcile serializedName -> BeatmapCharacteristicSO* dictionary entry to the current
        // authoritative registered object for this name (or restore the original vanilla game
        // characteristic if a custom object had collided with a vanilla serializedName).
        auto* byName = _beatmapCharacteristicCollection->_beatmapCharacteristicsBySerializedName;
        if (authoritativeForName && !(authoritativeForName->requires360Movement && !_appStaticSettings->enable360DegreeLevels)) {
            byName->set_Item(authoritativeForName->serializedName, authoritativeForName);
        } else if (auto* vanilla = FindLiveVanillaCharacteristic(this, nameStr)) {
            byName->set_Item(vanilla->serializedName ? vanilla->serializedName : serializedName, vanilla);
        } else if (serializedName) {
            byName->Remove(serializedName);
        }

        SongLoader::Internal::InvalidateCharacteristicCache();
    }

    void Characteristics::RemoveCharacteristicFromCollection(GlobalNamespace::BeatmapCharacteristicSO* characteristic) {
        if (!characteristic) return;
        std::scoped_lock lock(_collectionMutex, SongLoader::Internal::GetCharacteristicsSyncMutex());

        auto disabledCharacteristicsIdx = _disabledBeatmapCharacteristics->IndexOf(characteristic);
        if (disabledCharacteristicsIdx >= 0) {
            _disabledBeatmapCharacteristics->RemoveAt(disabledCharacteristicsIdx);
        }

        auto characteristicsIdx = _beatmapCharacteristics->IndexOf(characteristic);
        if (characteristicsIdx >= 0) {
            _beatmapCharacteristics->RemoveAt(characteristicsIdx);
        }

        auto serializedName = characteristic->serializedName;
        std::string nameStr = serializedName ? static_cast<std::string>(serializedName) : std::string();
        auto* authoritativeForName = !nameStr.empty()
            ? SongLoader::Internal::GetRegisteredCharacteristicBySerializedName(nameStr)
            : nullptr;
        auto* byName = _beatmapCharacteristicCollection->_beatmapCharacteristicsBySerializedName;
        if (authoritativeForName && authoritativeForName != characteristic &&
            !(authoritativeForName->requires360Movement && !_appStaticSettings->enable360DegreeLevels)) {
            byName->set_Item(authoritativeForName->serializedName, authoritativeForName);
        } else if (auto* vanilla = FindLiveVanillaCharacteristic(this, nameStr)) {
            byName->set_Item(vanilla->serializedName ? vanilla->serializedName : serializedName, vanilla);
        } else if (serializedName) {
            byName->Remove(serializedName);
        }

        SongLoader::Internal::InvalidateCharacteristicCache();
    }
}
