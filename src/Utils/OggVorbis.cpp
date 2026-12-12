#include "Utils/OggVorbis.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <vector>

#include "logging.hpp"
#include "Utils/File.hpp"

#define OFFSET (8 + 2 + 4)

const uint8_t VORBIS[] = { 0x76, 0x6F, 0x72, 0x62, 0x69, 0x73 };
const uint8_t OGG[] = { 0x4F, 0x67, 0x67, 0x53, 0x00, 0x04 };

namespace SongCore::Utils {
    int IndexOf(std::span<const uint8_t> bytes, uint8_t search) {
        auto itr = std::find(bytes.begin(), bytes.end(), search);
        if (itr == bytes.end()) return -1;
        return static_cast<int>(std::distance(bytes.begin(), itr));
    }

    bool FindBytes(std::ifstream& reader, std::span<const uint8_t> searchBytes, int searchLength) {
        if (searchBytes.size() < 6) throw std::runtime_error("the bytes to search for need to have at least a length of 6!");
        if (searchLength <= 0 || !reader.good()) return false;

        std::vector<uint8_t> by(searchBytes.size() - 1);

        for (int i = 0; i < searchLength; i++) {
            uint8_t b = 0;
            reader.read(reinterpret_cast<char*>(&b), sizeof(uint8_t));
            if (!reader || reader.gcount() != 1) return false;

            if (b != searchBytes[0]) continue;

            reader.read(reinterpret_cast<char*>(by.data()), static_cast<std::streamsize>(by.size()));
            if (!reader || reader.gcount() != static_cast<std::streamsize>(by.size())) return false;

            if (by[0] == searchBytes[1]
                && by[1] == searchBytes[2]
                && by[2] == searchBytes[3]
                && by[3] == searchBytes[4]
                && (by[4] & searchBytes[5]) == searchBytes[5]) {
                return true;
            }

            int idx = IndexOf(by, searchBytes[0]);

            if (idx != -1) {
                auto pos = reader.tellg();
                if (pos == std::streampos(-1)) return false;
                std::streamoff target = static_cast<std::streamoff>(pos) + (idx - static_cast<std::streamoff>(by.size()));
                if (target < 0) return false;
                reader.seekg(target, std::ios::beg);
                if (!reader) return false;
                i += idx;
            } else {
                i += static_cast<int>(by.size());
            }
        }

        return false;
    }

    float GetLengthFromOggVorbis(std::filesystem::path path) {
        std::ifstream reader(path, std::ios::in | std::ios::binary | std::ios::ate);
        if (!reader.is_open()) {
            WARNING("Could not open ogg file {}", path.string());
            return -1.0f;
        }

        auto endPos = reader.tellg();
        if (endPos <= std::streampos(24)) {
            WARNING("Ogg file too small: {}", path.string());
            return -1.0f;
        }
        int64_t fileLen = static_cast<int64_t>(endPos);

        int32_t rate = -1;
        int64_t lastSample = -1;

        reader.seekg(24, std::ios::beg);
        if (!reader) return -1.0f;

        auto foundVorbis = FindBytes(reader, VORBIS, 256);
        if (foundVorbis) {
            auto curPos = reader.tellg();
            if (curPos == std::streampos(-1)) return -1.0f;
            reader.seekg(static_cast<std::streamoff>(curPos) + 5, std::ios::beg);
            reader.read(reinterpret_cast<char*>(&rate), sizeof(int32_t));
            if (!reader || reader.gcount() != static_cast<std::streamsize>(sizeof(int32_t)) || rate <= 0) {
                WARNING("Invalid vorbis sample rate for {}", path.string());
                return -1.0f;
            }
        } else {
            WARNING("Could not find rate for {}", path.string());
            return -1.0f;
        }

        static constexpr int SEEK_BLOCK_SIZE = 6144;
        static constexpr int SEEK_TRIES = 10;

        for (int i = 0; i < SEEK_TRIES; i++) {
            int64_t seekPos = static_cast<int64_t>(i + 1) * SEEK_BLOCK_SIZE;
            int64_t overshoot = std::max<int64_t>(seekPos - fileLen, 0);
            if (overshoot >= SEEK_BLOCK_SIZE) break;

            reader.clear();
            reader.seekg(static_cast<std::streamoff>(overshoot - seekPos), std::ios::seekdir::end);
            if (!reader) break;

            auto foundOggS = FindBytes(reader, OGG, static_cast<int>(SEEK_BLOCK_SIZE - overshoot));
            if (foundOggS) {
                int64_t candidateSample = -1;
                reader.read(reinterpret_cast<char*>(&candidateSample), sizeof(int64_t));
                if (reader && reader.gcount() == static_cast<std::streamsize>(sizeof(int64_t)) && candidateSample >= 0) {
                    lastSample = candidateSample;
                    break;
                }
            }
        }

        if (lastSample < 0 || rate <= 0) {
            WARNING("Could not find last sample for {}", path.string());
            return -1.0f;
        }

        double dur = static_cast<double>(lastSample) / static_cast<double>(rate);
        if (!std::isfinite(dur) || dur < 0.0 || dur > static_cast<double>(std::numeric_limits<float>::max())) {
            return -1.0f;
        }
        return static_cast<float>(dur);
    }
}
