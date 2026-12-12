#include "SongLoader/CustomLevelPack.hpp"

#include <algorithm>
#include <compare>
#include <string_view>
#include <vector>

DEFINE_TYPE(SongCore::SongLoader, CustomLevelPack);

namespace SongCore::SongLoader {
    namespace {
        inline void SetManagedArrayElement(ArrayW<GlobalNamespace::BeatmapLevel*>& arr, size_t idx, GlobalNamespace::BeatmapLevel* val) {
            il2cpp_functions::gc_wbarrier_set_field(
                reinterpret_cast<Il2CppObject*>(arr.convert()),
                reinterpret_cast<void**>(&arr[idx]),
                static_cast<void*>(val));
        }
    }

    void CustomLevelPack::ctor(StringW packId, StringW packName, UnityEngine::Sprite* coverImage) {
        _ctor(packId, packName, packName, coverImage, coverImage, GlobalNamespace::PackBuyOption::DisableBuyOption, ArrayW<GlobalNamespace::BeatmapLevel*>::Empty(), GlobalNamespace::PlayerSensitivityFlag::Unknown);
    }

    CustomLevelPack* CustomLevelPack::New(std::string_view packId, std::string_view packName, UnityEngine::Sprite* coverImage) {
        return CustomLevelPack::New_ctor(packId, packName, coverImage);
    }

    void CustomLevelPack::SortLevels() {
        SortLevels([](auto a, auto b) -> bool { return static_cast<std::u16string_view>(a->songName) < static_cast<std::u16string_view>(b->songName); });
    }

    void CustomLevelPack::SortLevels(WeakSortingFunc sortingFunc) {
        if (!_beatmapLevels || _beatmapLevels.size() <= 1) return;
        // Sort in a native buffer and write back through GC write barriers so incremental Boehm GC
        // never observes untracked pointer stores into the managed reference array.
        std::vector<GlobalNamespace::BeatmapLevel*> sorted(_beatmapLevels.begin(), _beatmapLevels.end());
        std::stable_sort(sorted.begin(), sorted.end(), sortingFunc);
        for (size_t i = 0; i < sorted.size(); ++i) {
            SetManagedArrayElement(_beatmapLevels, i, sorted[i]);
        }
        // Keep _allBeatmapLevels synchronized with the sorted _beatmapLevels order.
        _allBeatmapLevels = ListW<GlobalNamespace::BeatmapLevel*>::New();
        _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(_beatmapLevels.convert()));
        if (_additionalBeatmapLevels) {
            _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(static_cast<void*>(_additionalBeatmapLevels)));
        }
    }

    void CustomLevelPack::SetLevels(std::span<CustomBeatmapLevel* const> levels) {
        auto arr = ArrayW<GlobalNamespace::BeatmapLevel*>(il2cpp_array_size_t(levels.size()));
        for (size_t i = 0; i < levels.size(); ++i) {
            SetManagedArrayElement(arr, i, levels[i]);
        }
        _beatmapLevels = arr;
        _allBeatmapLevels = ListW<GlobalNamespace::BeatmapLevel*>::New();
        _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(_beatmapLevels.convert()));
        if (_additionalBeatmapLevels) {
            _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(static_cast<void*>(_additionalBeatmapLevels)));
        }
    }

    void CustomLevelPack::SetLevels(std::span<GlobalNamespace::BeatmapLevel* const> levels) {
        auto arr = ArrayW<GlobalNamespace::BeatmapLevel*>(il2cpp_array_size_t(levels.size()));
        for (size_t i = 0; i < levels.size(); ++i) {
            SetManagedArrayElement(arr, i, levels[i]);
        }
        _beatmapLevels = arr;
        _allBeatmapLevels = ListW<GlobalNamespace::BeatmapLevel*>::New();
        _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(_beatmapLevels.convert()));
        if (_additionalBeatmapLevels) {
            _allBeatmapLevels->AddRange(static_cast<::System::Collections::Generic::IEnumerable_1<GlobalNamespace::BeatmapLevel*>*>(static_cast<void*>(_additionalBeatmapLevels)));
        }
    }
}
