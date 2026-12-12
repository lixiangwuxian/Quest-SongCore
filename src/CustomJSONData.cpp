#include "CustomJSONData.hpp"
#include "paper2_scotland2/shared/utfcpp/source/utf8.h"
#include "logging.hpp"
#include <cctype>
#include <cmath>
#include <limits>
#include <string>

using namespace GlobalNamespace;

//V2 | V3
DEFINE_TYPE(SongCore::CustomJSONData, CustomLevelInfoSaveDataV2);
DEFINE_TYPE(SongCore::CustomJSONData, CustomDifficultyBeatmapSet);
DEFINE_TYPE(SongCore::CustomJSONData, CustomDifficultyBeatmap);

//V4
DEFINE_TYPE(SongCore::CustomJSONData, CustomBeatmapLevelSaveDataV4);
DEFINE_TYPE(SongCore::CustomJSONData, CustomDifficultyBeatmapV4);

namespace SongCore::CustomJSONData {

	namespace {
		bool TryReadUtf8String(ValueUTF16 const& val, std::string& out) {
			if (!val.IsString()) return false;
			auto const* ptr = val.GetString();
			auto const len = val.GetStringLength();
			if (ptr == nullptr || len == 0) {
				out.clear();
				return true;
			}
			try {
				out = utf8::utf16to8(std::u16string_view(ptr, len));
				return true;
			} catch (...) {
				// Gracefully replace any lone surrogate instead of throwing on song selection.
				out.clear();
				out.reserve(len);
				for (rapidjson::SizeType i = 0; i < len; ++i) {
					char16_t ch = ptr[i];
					if (ch < 0x80) {
						out.push_back(static_cast<char>(ch));
					} else if (ch >= 0xD800 && ch <= 0xDFFF) {
						out.append("\xEF\xBF\xBD");
					} else {
						try {
							utf8::append(static_cast<uint32_t>(ch), std::back_inserter(out));
						} catch (...) {
							out.append("\xEF\xBF\xBD");
						}
					}
				}
				return true;
			}
		}

		float SafeReadColorChannel(ValueUTF16 const& obj, char16_t const* key, float fallback) {
			if (!obj.IsObject()) return fallback;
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
	}

	void CustomLevelInfoSaveDataV2::ctor(
		StringW songName,
		StringW songSubName,
		StringW songAuthorName,
		StringW levelAuthorName,
		float beatsPerMinute,
		float songTimeOffset,
		float shuffle,
		float shufflePeriod,
		float previewStartTime,
		float previewDuration,
		StringW songFilename,
		StringW coverImageFilename,
		StringW environmentName,
		StringW allDirectionsEnvironmentName,
		ArrayW<::StringW> environmentNames,
		ArrayW<GlobalNamespace::BeatmapLevelColorSchemeSaveData*> colorSchemes,
		ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmapSet*> difficultyBeatmapSets
	) {
		INVOKE_CTOR();

		_ctor(
			songName,
			songSubName,
			songAuthorName,
			levelAuthorName,
			beatsPerMinute,
			songTimeOffset,
			shuffle,
			shufflePeriod,
			previewStartTime,
			previewDuration,
			songFilename,
			coverImageFilename,
			environmentName,
			allDirectionsEnvironmentName,
			environmentNames,
			colorSchemes,
			difficultyBeatmapSets
		);
	}

	std::optional<std::reference_wrapper<const CustomSaveDataInfo::BasicCustomLevelDetails>> CustomSaveDataInfo::TryGetBasicLevelDetails() {
		ParseLevelDetails();
		return _cachedLevelDetails;
	}

	bool CustomSaveDataInfo::TryGetBasicLevelDetails(BasicCustomLevelDetails& outDetails) {
		if (ParseLevelDetails()) {
			outDetails = _cachedLevelDetails.value();
			return true;
		}
		return false;
	}

	std::optional<std::reference_wrapper<CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet const>> CustomSaveDataInfo::TryGetCharacteristic(std::string const& characteristic) {
		if (ParseLevelDetails()) {
			return _cachedLevelDetails->TryGetCharacteristic(characteristic);
		}
		return std::nullopt;
	}

	bool CustomSaveDataInfo::TryGetCharacteristic(std::string const& characteristic, CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet& outSet) {
		if (ParseLevelDetails()) {
			return _cachedLevelDetails->TryGetCharacteristic(characteristic, outSet);
		}
		return false;
	}

	std::optional<std::reference_wrapper<CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails const>> CustomSaveDataInfo::TryGetCharacteristicAndDifficulty(std::string const& characteristic, GlobalNamespace::BeatmapDifficulty difficulty) {
		if (ParseLevelDetails()) {
			return _cachedLevelDetails->TryGetCharacteristicAndDifficulty(characteristic, difficulty);
		}
		return std::nullopt;
	}

	bool CustomSaveDataInfo::TryGetCharacteristicAndDifficulty(std::string const& characteristic, GlobalNamespace::BeatmapDifficulty difficulty, CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails& outDetails) {
		if (ParseLevelDetails()) {
			return _cachedLevelDetails->TryGetCharacteristicAndDifficulty(characteristic, difficulty, outDetails);
		}
		return false;
	}

	bool CustomSaveDataInfo::ParseLevelDetails() {
		if (_cachedLevelDetails.has_value()) return true;
		if (!doc || !doc->IsObject()) {
			ERROR("CustomSaveDataInfo doc is null or not a JSON object!");
			return false;
		}
		BasicCustomLevelDetails levelDetails;

		switch(saveDataVersion) {
			case SaveDataVersion::Unknown: {
				ERROR("Save data version was never set, this is invalid behaviour! returning false for parsed level details!");
				return false;
			} break;
			case SaveDataVersion::V3: {
				if (!levelDetails.DeserializeV3(*doc)) {
					ERROR("Failed to parse save data as v3 savedata");
					return false;
				}
			} break;
			case SaveDataVersion::V4: {
				if (!levelDetails.DeserializeV4(*doc)) {
					ERROR("Failed to parse save data as v4 savedata");
					return false;
				}
			} break;
		};
		_cachedLevelDetails = std::move(levelDetails);
		return true;
	}

	std::optional<std::reference_wrapper<CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet const>> CustomSaveDataInfo::BasicCustomLevelDetails::TryGetCharacteristic(std::string const& characteristic) const {
		auto charItr = characteristicNameToBeatmapDetailsSet.find(characteristic);
		if (charItr != characteristicNameToBeatmapDetailsSet.end()) return charItr->second;
		return std::nullopt;
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::TryGetCharacteristic(std::string const& characteristic, CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet& outDetailsSet) const {
		auto charItr = characteristicNameToBeatmapDetailsSet.find(characteristic);
		if (charItr != characteristicNameToBeatmapDetailsSet.end()) {
			outDetailsSet = charItr->second;
			return true;
		}
		return false;
	}

	std::optional<std::reference_wrapper<CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails const>> CustomSaveDataInfo::BasicCustomLevelDetails::TryGetCharacteristicAndDifficulty(std::string const& characteristic, GlobalNamespace::BeatmapDifficulty difficulty) const {
		auto charItr = characteristicNameToBeatmapDetailsSet.find(characteristic);
		if (charItr != characteristicNameToBeatmapDetailsSet.end()) return charItr->second.TryGetDifficulty(difficulty);
		return std::nullopt;
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::TryGetCharacteristicAndDifficulty(std::string const& characteristic, GlobalNamespace::BeatmapDifficulty difficulty, BasicCustomDifficultyBeatmapDetails& outDetails) const {
		auto charItr = characteristicNameToBeatmapDetailsSet.find(characteristic);
		if (charItr != characteristicNameToBeatmapDetailsSet.end()) return charItr->second.TryGetDifficulty(difficulty, outDetails);
		return false;
	}

	static std::optional<GlobalNamespace::BeatmapDifficulty> ParseDiff(std::string_view diffName) {
		static std::pair<std::string_view, GlobalNamespace::BeatmapDifficulty> const diffNameToDiffMap[5] {
			{ "Easy", GlobalNamespace::BeatmapDifficulty::Easy },
			{ "Normal", GlobalNamespace::BeatmapDifficulty::Normal },
			{ "Hard", GlobalNamespace::BeatmapDifficulty::Hard },
			{ "Expert", GlobalNamespace::BeatmapDifficulty::Expert },
			{ "ExpertPlus", GlobalNamespace::BeatmapDifficulty::ExpertPlus },
		};

		for (auto const& [name, diff] : diffNameToDiffMap) {
			if (name == diffName) {
				return diff;
			}
		}

		return std::nullopt;
	}

	static void ParseContributorArrayInto(ValueUTF16 const& customData, CustomSaveDataInfo::SaveDataVersion version, std::vector<CustomSaveDataInfo::BasicCustomLevelDetails::Contributor>& out) {
		if (!customData.IsObject()) return;
		switch (version) {
			case CustomSaveDataInfo::SaveDataVersion::V3: {
				auto arrayItr = customData.FindMember(u"_contributors");
				if (arrayItr == customData.MemberEnd() || !arrayItr->value.IsArray()) return;
				for (auto const& value : arrayItr->value.GetArray()) {
					if (!value.IsObject()) continue;
					CustomSaveDataInfo::BasicCustomLevelDetails::Contributor c;
					if (c.DeserializeV3(value)) out.push_back(std::move(c));
				}
			} break;
			case CustomSaveDataInfo::SaveDataVersion::V4: {
				auto arrayItr = customData.FindMember(u"contributors");
				if (arrayItr == customData.MemberEnd() || !arrayItr->value.IsArray()) return;
				for (auto const& value : arrayItr->value.GetArray()) {
					if (!value.IsObject()) continue;
					CustomSaveDataInfo::BasicCustomLevelDetails::Contributor c;
					if (c.DeserializeV4(value)) out.push_back(std::move(c));
				}
			} break;
			case CustomSaveDataInfo::SaveDataVersion::Unknown: {} break;
		}
	}

	// this is all the characteristics -> diff sets
	bool CustomSaveDataInfo::BasicCustomLevelDetails::Deserialize(ValueUTF16 const& value) {
		return DeserializeV3(value);
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::DeserializeV3(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		bool foundEverything = true;
		auto difficultyBeatmapSetsItr = value.FindMember(u"_difficultyBeatmapSets");
		if (difficultyBeatmapSetsItr != memberEnd && difficultyBeatmapSetsItr->value.IsArray()) {
			for (auto const& set : difficultyBeatmapSetsItr->value.GetArray()) {
				if (!set.IsObject()) continue;
				auto charIt = set.FindMember(u"_beatmapCharacteristicName");
				std::string characteristicName;
				if (charIt == set.MemberEnd() || !TryReadUtf8String(charIt->value, characteristicName)) {
					continue;
				}
				auto& diffSet = characteristicNameToBeatmapDetailsSet[characteristicName];
				diffSet.characteristicName = characteristicName;
				diffSet.DeserializeV3(set);
			}
		} else {
			foundEverything = false;
		}

		auto customDataItr = value.FindMember(u"_customData");
		if (customDataItr != memberEnd && customDataItr->value.IsObject()) {
			ParseContributorArrayInto(customDataItr->value, CustomSaveDataInfo::SaveDataVersion::V3, contributors);
		}

		return foundEverything;
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::DeserializeV4(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		bool foundEverything = true;
		auto difficultyBeatmapsItr = value.FindMember(u"difficultyBeatmaps");
		if (difficultyBeatmapsItr != memberEnd && difficultyBeatmapsItr->value.IsArray()) {
			for (auto const& beatmap : difficultyBeatmapsItr->value.GetArray()) {
				if (!beatmap.IsObject()) continue;
				auto charIt = beatmap.FindMember(u"characteristic");
				auto diffIt = beatmap.FindMember(u"difficulty");
				std::string characteristicName;
				std::string difficultyName;
				if (charIt == beatmap.MemberEnd() || !TryReadUtf8String(charIt->value, characteristicName) ||
					diffIt == beatmap.MemberEnd() || !TryReadUtf8String(diffIt->value, difficultyName)) {
					continue;
				}
				auto difficultyOpt = ParseDiff(difficultyName);
				if (!difficultyOpt.has_value()) {
					continue;
				}
				auto difficulty = *difficultyOpt;

				auto& characteristic = characteristicNameToBeatmapDetailsSet[characteristicName];
				characteristic.characteristicName = characteristicName;
				auto [diffEntry, inserted] = characteristic.difficultyToDifficultyBeatmapDetails.try_emplace(difficulty);
				if (!inserted) {
					// First-wins matches LevelLoader duplicate-difficulty semantics.
					continue;
				}
				auto& diff = diffEntry->second;
				diff.characteristicName = characteristicName;
				diff.difficulty = difficulty;
				diff.DeserializeV4(beatmap);
			}
		} else {
			foundEverything = false;
		}

		auto customDataItr = value.FindMember(u"customData");
		if (customDataItr != memberEnd && customDataItr->value.IsObject()) {
			ParseContributorArrayInto(customDataItr->value, CustomSaveDataInfo::SaveDataVersion::V4, contributors);

			auto characteristicDataItr = customDataItr->value.FindMember(u"characteristicData");
			if (characteristicDataItr != customDataItr->value.MemberEnd() && characteristicDataItr->value.IsArray()) {
				for (auto const& data : characteristicDataItr->value.GetArray()) {
					if (!data.IsObject()) continue;
					auto charIt = data.FindMember(u"characteristic");
					std::string characteristicName;
					if (charIt == data.MemberEnd() || !TryReadUtf8String(charIt->value, characteristicName)) {
						continue;
					}
					auto& characteristic = characteristicNameToBeatmapDetailsSet[characteristicName];
					characteristic.characteristicName = characteristicName;
					characteristic.DeserializeV4(data);
				}
			}
		}

		return foundEverything;
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::Contributor::Deserialize(ValueUTF16 const& value) {
		return DeserializeV3(value);
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::Contributor::DeserializeV3(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		auto nameItr = value.FindMember(u"_name");
		if (nameItr != memberEnd) TryReadUtf8String(nameItr->value, name);
		auto roleItr = value.FindMember(u"_role");
		if (roleItr != memberEnd) TryReadUtf8String(roleItr->value, role);
		auto iconPathItr = value.FindMember(u"_iconPath");
		if (iconPathItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(iconPathItr->value, tmp)) iconPath = std::move(tmp);
		}

		return true;
	}

	bool CustomSaveDataInfo::BasicCustomLevelDetails::Contributor::DeserializeV4(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		auto nameItr = value.FindMember(u"name");
		if (nameItr != memberEnd) TryReadUtf8String(nameItr->value, name);
		auto roleItr = value.FindMember(u"role");
		if (roleItr != memberEnd) TryReadUtf8String(roleItr->value, role);
		auto iconPathItr = value.FindMember(u"iconPath");
		if (iconPathItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(iconPathItr->value, tmp)) iconPath = std::move(tmp);
		}

		return true;
	}

	std::optional<std::reference_wrapper<CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails const>> CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet::TryGetDifficulty(GlobalNamespace::BeatmapDifficulty difficulty) const {
		auto diffItr = difficultyToDifficultyBeatmapDetails.find(difficulty);
		if (diffItr != difficultyToDifficultyBeatmapDetails.end()) return diffItr->second;
		return std::nullopt;
	}

	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet::TryGetDifficulty(GlobalNamespace::BeatmapDifficulty difficulty, CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails& outDetails) const {
		auto diffItr = difficultyToDifficultyBeatmapDetails.find(difficulty);
		if (diffItr != difficultyToDifficultyBeatmapDetails.end()) {
			outDetails = diffItr->second;
			return true;
		}
		return false;
	}

	// this is the diff set -> difficulties
	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet::Deserialize(ValueUTF16 const& value) {
		return DeserializeV3(value);
	}

	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet::DeserializeV3(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		auto customDataItr = value.FindMember(u"_customData");
		if (customDataItr != memberEnd && customDataItr->value.IsObject()) {
			auto const& customData = customDataItr->value;
			auto cdEnd = customData.MemberEnd();

			auto characteristicLabelItr = customData.FindMember(u"_characteristicLabel");
			if (characteristicLabelItr != cdEnd) {
				std::string tmp;
				if (TryReadUtf8String(characteristicLabelItr->value, tmp)) characteristicLabel = std::move(tmp);
			}

			auto characteristicIconImageFileNameItr = customData.FindMember(u"_characteristicIconImageFilename");
			if (characteristicIconImageFileNameItr != cdEnd) {
				std::string tmp;
				if (TryReadUtf8String(characteristicIconImageFileNameItr->value, tmp)) characteristicIconImageFileName = std::move(tmp);
			}
		}

		auto difficultyBeatmapsItr = value.FindMember(u"_difficultyBeatmaps");
		if (difficultyBeatmapsItr == memberEnd || !difficultyBeatmapsItr->value.IsArray()) return false;

		for (auto const& beatmap : difficultyBeatmapsItr->value.GetArray()) {
			if (!beatmap.IsObject()) continue;
			auto diffIt = beatmap.FindMember(u"_difficulty");
			std::string diffName;
			if (diffIt == beatmap.MemberEnd() || !TryReadUtf8String(diffIt->value, diffName)) continue;
			auto diffOpt = ParseDiff(diffName);
			if (!diffOpt.has_value()) continue;
			GlobalNamespace::BeatmapDifficulty diff = *diffOpt;

			auto [diffEntry, inserted] = difficultyToDifficultyBeatmapDetails.try_emplace(diff);
			if (!inserted) {
				// First-wins matches LevelLoader duplicate-difficulty semantics.
				continue;
			}
			auto& diffData = diffEntry->second;
			diffData.characteristicName = characteristicName;
			diffData.difficulty = diff;
			diffData.DeserializeV3(beatmap);
		}

		return true;
	}

	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetailsSet::DeserializeV4(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();

		auto characteristicLabelItr = value.FindMember(u"label");
		if (characteristicLabelItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(characteristicLabelItr->value, tmp)) characteristicLabel = std::move(tmp);
		}

		auto iconPathItr = value.FindMember(u"iconPath");
		if (iconPathItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(iconPathItr->value, tmp)) characteristicIconImageFileName = std::move(tmp);
		}

		return true;
	}

	static void ParseSimpleStringArrayInto(ValueUTF16 const& customData, std::u16string_view valueName, std::vector<std::string>& out) {
		if (!customData.IsObject()) return;
		auto arrayItr = customData.FindMember(valueName.data());
		if (arrayItr == customData.MemberEnd() || !arrayItr->value.IsArray()) return;
		for (auto const& value : arrayItr->value.GetArray()) {
			std::string s;
			if (TryReadUtf8String(value, s)) {
				out.emplace_back(std::move(s));
			}
		}
	}

	// this is each difficulty individually
	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::Deserialize(ValueUTF16 const& value) {
		return DeserializeV3(value);
	}

	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::DeserializeV3(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto customDataItr = value.FindMember(u"_customData");
		if (customDataItr == value.MemberEnd() || !customDataItr->value.IsObject()) return false;
		auto const& customData = customDataItr->value;
		auto memberEnd = customData.MemberEnd();

		auto difficultyLabelItr = customData.FindMember(u"_difficultyLabel");
		if (difficultyLabelItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(difficultyLabelItr->value, tmp)) customDiffLabel = std::move(tmp);
		}

		auto environmentTypeItr = customData.FindMember(u"_environmentType");
		if (environmentTypeItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(environmentTypeItr->value, tmp)) environmentType = std::move(tmp);
		}

		auto showRotationNoteSpawnLinesItr = customData.FindMember(u"_showRotationNoteSpawnLines");
		if (showRotationNoteSpawnLinesItr != memberEnd && showRotationNoteSpawnLinesItr->value.IsBool()) {
			showRotationNoteSpawnLines = showRotationNoteSpawnLinesItr->value.GetBool();
		}

		auto oneSaberItr = customData.FindMember(u"_oneSaber");
		if (oneSaberItr != memberEnd && oneSaberItr->value.IsBool()) {
			oneSaber = oneSaberItr->value.GetBool();
		}

		ParseSimpleStringArrayInto(customData, u"_requirements", requirements);
		ParseSimpleStringArrayInto(customData, u"_suggestions", suggestions);
		ParseSimpleStringArrayInto(customData, u"_warnings", warnings);
		ParseSimpleStringArrayInto(customData, u"_information", information);

		CustomColors customColors;
		if (customColors.DeserializeV3(customData)) this->customColors = std::move(customColors);

		return true;
	}

	bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::DeserializeV4(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto customDataItr = value.FindMember(u"customData");
		if (customDataItr == value.MemberEnd() || !customDataItr->value.IsObject()) return false;
		auto const& customData = customDataItr->value;
		auto memberEnd = customData.MemberEnd();

		auto difficultyLabelItr = customData.FindMember(u"difficultyLabel");
		if (difficultyLabelItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(difficultyLabelItr->value, tmp)) customDiffLabel = std::move(tmp);
		}

		auto environmentTypeItr = customData.FindMember(u"environmentType");
		if (environmentTypeItr != memberEnd) {
			std::string tmp;
			if (TryReadUtf8String(environmentTypeItr->value, tmp)) environmentType = std::move(tmp);
		}

		auto showRotationNoteSpawnLinesItr = customData.FindMember(u"showRotationNoteSpawnLines");
		if (showRotationNoteSpawnLinesItr != memberEnd && showRotationNoteSpawnLinesItr->value.IsBool()) {
			showRotationNoteSpawnLines = showRotationNoteSpawnLinesItr->value.GetBool();
		}

		auto oneSaberItr = customData.FindMember(u"oneSaber");
		if (oneSaberItr != memberEnd && oneSaberItr->value.IsBool()) {
			oneSaber = oneSaberItr->value.GetBool();
		}

		ParseSimpleStringArrayInto(customData, u"requirements", requirements);
		ParseSimpleStringArrayInto(customData, u"suggestions", suggestions);
		ParseSimpleStringArrayInto(customData, u"warnings", warnings);
		ParseSimpleStringArrayInto(customData, u"information", information);

		CustomColors customColors;
		if (customColors.DeserializeV4(customData)) this->customColors = std::move(customColors);

		return true;
	}

	static UnityEngine::Color DeserializeColor(ValueUTF16 const& value) {
		return {
			SafeReadColorChannel(value, u"r", 1.0f),
			SafeReadColorChannel(value, u"g", 1.0f),
			SafeReadColorChannel(value, u"b", 1.0f),
			SafeReadColorChannel(value, u"a", 1.0f)
		};
	}

	#define DESERIALIZE_OPT_COLOR(prefix, color_) do {					\
		auto itr = value.FindMember(prefix u## #color_);				\
		if (itr != memberEnd && itr->value.IsObject()) {                \
			color_ = DeserializeColor(itr->value);                      \
			foundAnything = true;                                       \
		}                                                               \
	} while (0)

    bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::CustomColors::Deserialize(ValueUTF16 const& value) {
		return DeserializeV3(value);
	}

    bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::CustomColors::DeserializeV3(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		bool foundAnything = false;
		DESERIALIZE_OPT_COLOR(u"_", colorLeft);
		DESERIALIZE_OPT_COLOR(u"_", colorRight);
		DESERIALIZE_OPT_COLOR(u"_", envColorRight);
		DESERIALIZE_OPT_COLOR(u"_", envColorLeft);
		DESERIALIZE_OPT_COLOR(u"_", envColorWhite);
		DESERIALIZE_OPT_COLOR(u"_", envColorLeftBoost);
		DESERIALIZE_OPT_COLOR(u"_", envColorRightBoost);
		DESERIALIZE_OPT_COLOR(u"_", envColorWhiteBoost);
		DESERIALIZE_OPT_COLOR(u"_", obstacleColor);

		return foundAnything;
	}

    bool CustomSaveDataInfo::BasicCustomDifficultyBeatmapDetails::CustomColors::DeserializeV4(ValueUTF16 const& value) {
		if (!value.IsObject()) return false;
		auto memberEnd = value.MemberEnd();
		bool foundAnything = false;
		DESERIALIZE_OPT_COLOR(u"", colorLeft);
		DESERIALIZE_OPT_COLOR(u"", colorRight);
		DESERIALIZE_OPT_COLOR(u"", envColorRight);
		DESERIALIZE_OPT_COLOR(u"", envColorLeft);
		DESERIALIZE_OPT_COLOR(u"", envColorWhite);
		DESERIALIZE_OPT_COLOR(u"", envColorLeftBoost);
		DESERIALIZE_OPT_COLOR(u"", envColorRightBoost);
		DESERIALIZE_OPT_COLOR(u"", envColorWhiteBoost);
		DESERIALIZE_OPT_COLOR(u"", obstacleColor);

		return foundAnything;
	}

void CustomDifficultyBeatmapSet::ctor(
	StringW beatmapCharacteristicName,
	ArrayW<GlobalNamespace::StandardLevelInfoSaveData::DifficultyBeatmap*> difficultyBeatmaps
) {
	INVOKE_CTOR();

	_ctor(
		beatmapCharacteristicName,
		difficultyBeatmaps
	);
}


void CustomDifficultyBeatmap::ctor(
	StringW difficultyName,
	int difficultyRank,
	StringW beatmapFilename,
	float noteJumpMovementSpeed,
	float noteJumpStartBeatOffset,
	int beatmapColorSchemeIdx,
	int environmentNameIdx
) {
	INVOKE_CTOR();

	_ctor(
		difficultyName,
		difficultyRank,
		beatmapFilename,
		noteJumpMovementSpeed,
		noteJumpStartBeatOffset,
		beatmapColorSchemeIdx,
		environmentNameIdx
	);
}

void CustomBeatmapLevelSaveDataV4::ctor() {
	INVOKE_CTOR();

	_ctor();
}

void CustomDifficultyBeatmapV4::ctor(
	BeatmapLevelSaveDataVersion4::BeatmapLevelSaveData::BeatmapAuthors beatmapAuthors,
	int beatmapColorSchemeIdx,
	StringW beatmapDataFilename,
	StringW characteristic,
	StringW difficulty,
	int environmentNameIdx,
	StringW lightshowDataFilename,
	float noteJumpMovementSpeed,
	float noteJumpStartBeatOffset
) {
	INVOKE_CTOR();

	_ctor();

	this->beatmapAuthors = beatmapAuthors;
	this->beatmapColorSchemeIdx = beatmapColorSchemeIdx;
	this->beatmapDataFilename = beatmapDataFilename;
	this->characteristic = characteristic;
	this->difficulty = difficulty;
	this->environmentNameIdx = environmentNameIdx;
	this->lightshowDataFilename = lightshowDataFilename;
	this->noteJumpMovementSpeed = noteJumpMovementSpeed;
	this->noteJumpStartBeatOffset = noteJumpStartBeatOffset;
}
}
