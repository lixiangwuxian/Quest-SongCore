#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include <string_view>
#include <filesystem>
#include <sys/stat.h>

namespace SongCore::Utils {
    // 8 MiB matches FastSongCache.bin kMaxRawInfoBytes for info.dat files;
    // 64 MiB covers large difficulty/lightshow/audioData beatmap JSON files.
    constexpr uint64_t kMaxInfoDatBytes = 8ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMaxBeatmapTextBytes = 64ULL * 1024ULL * 1024ULL;

    std::vector<std::string> GetFolders(std::string_view path);
    std::vector<std::filesystem::path> GetFolders(std::filesystem::path path);

    // Consistent song-file resolution: rejects empty filenames and embedded NUL bytes,
    // and resolves identically to (levelPath / fileName).
    // Note: preserves upstream Beat Saber/SongCore relative path compatibility semantics
    // rather than sandboxing subdirectories.
    bool ResolveSongFile(std::filesystem::path const& levelPath, std::string_view fileName, std::filesystem::path& outPath);

    // True only if path exists and is a regular file (never returns true for directories).
    bool IsRegularFile(std::filesystem::path const& path, struct stat* outSt = nullptr);

    // Reads a regular file into outBytes with pre/post fstat stability checks; returns false on open/stat/I/O error or size > maxBytes.
    // If outFileChangedOrMissing is non-null, sets it to true when failure is caused by confirmed
    // ENOENT/ENOTDIR, non-regular file type, or concurrent truncation/growth/mtime change during read
    // (leaving it false on transient I/O errors such as EIO/EACCES).
    bool ReadFileUtf8Checked(std::filesystem::path const& path, std::string& outBytes,
                             uint64_t maxBytes = kMaxBeatmapTextBytes,
                             bool* outFileChangedOrMissing = nullptr);
    std::string ReadFileUtf8(std::filesystem::path const& path, uint64_t maxBytes = kMaxBeatmapTextBytes);

    // Strict RFC 3629 UTF-8 -> UTF-16 conversion (strips UTF-8 BOM, rejects overlongs
    // and UTF-16 surrogates, replacing ill-formed sequences with U+FFFD).
    std::u16string Utf8ToUtf16(std::string_view utf8);

    std::u16string ReadText(std::string_view path);
    std::u16string ReadText(std::filesystem::path path);

    const char* ReadBytes(std::string_view path, size_t& size_out);
}
