#include "SongLoader/CustomBeatmapLevel.hpp"
#include "CustomJSONData.hpp"

DEFINE_TYPE(SongCore::SongLoader, CustomBeatmapLevel);

namespace SongCore::SongLoader {
    void CustomBeatmapLevel::ctor(

        bool hasPrecalculatedData,
        ::StringW levelID,
        ::StringW songName,
        ::StringW songSubName,
        ::StringW songAuthorName,
        ::ArrayW<::StringW> allMappers,
        ::ArrayW<::StringW> allLighters,
        float_t beatsPerMinute,
        float_t integratedLufs,
        float_t songTimeOffset,
        float_t previewStartTime,
        float_t previewDuration,
        float_t songDuration,
        ::GlobalNamespace::PlayerSensitivityFlag contentRating,
        ::GlobalNamespace::IPreviewMediaData* previewMediaData,
        ::System::Collections::Generic::Dictionary_2<::System::ValueTuple_2<::UnityW<::GlobalNamespace::BeatmapCharacteristicSO>, ::GlobalNamespace::BeatmapDifficulty>, ::GlobalNamespace::BeatmapBasicData*>* beatmapBasicData
    ) {
        INVOKE_CTOR();
        _ctor(
            -1,
            hasPrecalculatedData,
            levelID,
            songName,
            songSubName,
            songAuthorName,
            allMappers,
            allLighters,
            beatsPerMinute,
            integratedLufs,
            songTimeOffset,
            previewStartTime,
            previewDuration,
            songDuration,
            contentRating,
            previewMediaData,
            beatmapBasicData
        );
    }

    CustomBeatmapLevel* CustomBeatmapLevel::New(
        std::string_view customLevelPath,
        CustomJSONData::CustomLevelInfoSaveDataV2* saveDataV2,
        CustomJSONData::CustomBeatmapLevelSaveDataV4* saveDataV4,
        GlobalNamespace::IBeatmapLevelData* beatmapLevelData,
        bool hasPrecalculatedData,
        ::StringW levelID,
        ::StringW songName,
        ::StringW songSubName,
        ::StringW songAuthorName,
        ::ArrayW<::StringW> allMappers,
        ::ArrayW<::StringW> allLighters,
        float_t beatsPerMinute,
        float_t integratedLufs,
        float_t songTimeOffset,
        float_t previewStartTime,
        float_t previewDuration,
        float_t songDuration,
        ::GlobalNamespace::PlayerSensitivityFlag contentRating,
        ::GlobalNamespace::IPreviewMediaData* previewMediaData,
        ::System::Collections::Generic::Dictionary_2<::System::ValueTuple_2<::UnityW<::GlobalNamespace::BeatmapCharacteristicSO>, ::GlobalNamespace::BeatmapDifficulty>, ::GlobalNamespace::BeatmapBasicData*>* beatmapBasicData
    ) {
        auto level = CustomBeatmapLevel::New_ctor(
            hasPrecalculatedData,
            levelID,
            songName,
            songSubName,
            songAuthorName,
            allMappers,
            allLighters,
            beatsPerMinute,
            integratedLufs,
            songTimeOffset,
            previewStartTime,
            previewDuration,
            songDuration,
            contentRating,
            previewMediaData,
            beatmapBasicData
        );

        level->_customLevelPath = customLevelPath;
        // Apply GC write barriers on private managed-pointer fields so incremental Boehm GC
        // tracks these stores even though shared/CustomBeatmapLevel.hpp layout stays ABI-frozen.
        il2cpp_functions::gc_wbarrier_set_field(
            reinterpret_cast<Il2CppObject*>(level),
            reinterpret_cast<void**>(&level->_customLevelSaveDataV2),
            static_cast<void*>(saveDataV2));
        il2cpp_functions::gc_wbarrier_set_field(
            reinterpret_cast<Il2CppObject*>(level),
            reinterpret_cast<void**>(&level->_customBeatmapLevelSaveDataV4),
            static_cast<void*>(saveDataV4));
        il2cpp_functions::gc_wbarrier_set_field(
            reinterpret_cast<Il2CppObject*>(level),
            reinterpret_cast<void**>(&level->_beatmapLevelData),
            static_cast<void*>(beatmapLevelData));

        return level;
    }
}
