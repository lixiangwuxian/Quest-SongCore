#include "Utils/WavRiff.hpp"
#include "logging.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <string_view>

namespace SongCore::Utils {
    namespace {
        inline uint16_t ReadU16LE(uint8_t const* p) noexcept {
            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
        }

        inline uint32_t ReadU32LE(uint8_t const* p) noexcept {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        }
    }

    float GetLengthFromWavRiff(std::filesystem::path const& path) {
        std::ifstream reader(path, std::ios::in | std::ios::binary);
        if (!reader.is_open()) {
            WARNING("Could not open wav file {}", path.string());
            return -1.0f;
        }

        reader.seekg(0, std::ios::end);
        std::streampos endPos = reader.tellg();
        if (!reader || endPos < 12) {
            WARNING("Could not determine wav file size for {}", path.string());
            return -1.0f;
        }
        uint64_t const fileSize = static_cast<uint64_t>(endPos);
        reader.seekg(0, std::ios::beg);
        if (!reader) return -1.0f;

        // Parse 12-byte RIFF/WAVE container header and bound traversal by RIFF declared size.
        uint8_t riffHdr[12]{};
        reader.read(reinterpret_cast<char*>(riffHdr), sizeof(riffHdr));
        if (!reader || reader.gcount() != 12 ||
            std::memcmp(riffHdr, "RIFF", 4) != 0 ||
            std::memcmp(riffHdr + 8, "WAVE", 4) != 0) {
            WARNING("Could not parse RIFF/WAVE header from {}", path.string());
            return -1.0f;
        }
        uint32_t const riffDeclaredSize = ReadU32LE(riffHdr + 4);
        uint64_t const riffEnd = std::min<uint64_t>(fileSize, 8ULL + static_cast<uint64_t>(riffDeclaredSize));
        if (riffEnd < 12) {
            WARNING("Invalid RIFF size in wav {}", path.string());
            return -1.0f;
        }

        bool foundFmt = false;
        bool foundData = false;
        uint16_t formatType = 0;
        uint16_t channelCount = 0;
        uint32_t sampleRate = 0;
        uint32_t byteRate = 0;
        uint16_t bitsPerSample = 0;
        uint32_t dataSize = 0;

        // Walk RIFF sub-chunks properly so LIST, JUNK, bext, or extended fmt chunks
        // never misalign data chunk detection, while validating data chunk is not truncated.
        constexpr int kMaxChunks = 1024;
        uint64_t pos = 12;
        for (int chunkIdx = 0; chunkIdx < kMaxChunks && pos + 8 <= riffEnd; ++chunkIdx) {
            uint8_t chunkHdr[8]{};
            reader.read(reinterpret_cast<char*>(chunkHdr), sizeof(chunkHdr));
            if (!reader || reader.gcount() != 8) break;
            pos += 8;

            uint32_t const chunkSize = ReadU32LE(chunkHdr + 4);
            uint64_t const remaining = riffEnd - pos;
            uint64_t const paddedSize = static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);

            if (std::memcmp(chunkHdr, "fmt ", 4) == 0 && !foundFmt) {
                if (chunkSize < 16 || static_cast<uint64_t>(chunkSize) > remaining) {
                    WARNING("Truncated fmt chunk in wav {} (declared={} > remaining={})", path.string(), chunkSize, remaining);
                    return -1.0f;
                }
                uint8_t fmtBuf[16]{};
                reader.read(reinterpret_cast<char*>(fmtBuf), sizeof(fmtBuf));
                if (!reader || reader.gcount() != 16) return -1.0f;
                pos += 16;

                formatType = ReadU16LE(fmtBuf + 0);
                channelCount = ReadU16LE(fmtBuf + 2);
                sampleRate = ReadU32LE(fmtBuf + 4);
                byteRate = ReadU32LE(fmtBuf + 8);
                bitsPerSample = ReadU16LE(fmtBuf + 14);
                foundFmt = true;

                uint64_t const extraSkip = paddedSize - 16;
                if (extraSkip > 0) {
                    if (extraSkip > riffEnd - pos) break;
                    reader.seekg(static_cast<std::streamoff>(extraSkip), std::ios::cur);
                    if (!reader) break;
                    pos += extraSkip;
                }
            } else if (std::memcmp(chunkHdr, "data", 4) == 0 && !foundData) {
                if (static_cast<uint64_t>(chunkSize) > remaining) {
                    WARNING("Truncated data chunk in wav {} (declared={} > remaining={})", path.string(), chunkSize, remaining);
                    return -1.0f;
                }
                dataSize = chunkSize;
                foundData = true;
                if (foundFmt) break;
                if (paddedSize > remaining) break;
                reader.seekg(static_cast<std::streamoff>(paddedSize), std::ios::cur);
                if (!reader) break;
                pos += paddedSize;
            } else {
                if (paddedSize > remaining) break;
                reader.seekg(static_cast<std::streamoff>(paddedSize), std::ios::cur);
                if (!reader) break;
                pos += paddedSize;
            }

            if (foundFmt && foundData) break;
        }

        if (!foundFmt || !foundData) {
            WARNING("WAV file {} missing fmt or data chunk (fmt={}, data={})", path.string(), foundFmt, foundData);
            return -1.0f;
        }

        // Compute bytes/second safely with explicit zero-divisor guards.
        double bytesPerSecond = 0.0;
        int64_t const bytesPerSample = static_cast<int64_t>(bitsPerSample) / 8;
        if ((formatType == 1u || formatType == 3u || formatType == 0xFFFEu) &&
            bytesPerSample > 0 && channelCount > 0 && sampleRate > 0) {
            bytesPerSecond = static_cast<double>(bytesPerSample) *
                             static_cast<double>(channelCount) *
                             static_cast<double>(sampleRate);
        } else if (byteRate > 0) {
            bytesPerSecond = static_cast<double>(byteRate);
        }

        if (!std::isfinite(bytesPerSecond) || bytesPerSecond <= 0.0) {
            WARNING("Invalid wav audio parameters in {} (fmt={}, bits={}, ch={}, rate={}, byteRate={})",
                    path.string(), formatType, bitsPerSample, channelCount, sampleRate, byteRate);
            return -1.0f;
        }

        double const duration = static_cast<double>(dataSize) / bytesPerSecond;
        if (!std::isfinite(duration) || duration < 0.0 ||
            duration > static_cast<double>(std::numeric_limits<float>::max())) {
            return -1.0f;
        }

        return static_cast<float>(duration);
    }
}
