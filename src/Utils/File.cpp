#include "Utils/File.hpp"
#include "logging.hpp"

#include "beatsaber-hook/shared/utils/il2cpp-utils.hpp"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>

namespace SongCore::Utils {
    namespace {
        struct ScopedDir {
            DIR* dir{nullptr};
            explicit ScopedDir(char const* path) noexcept : dir(::opendir(path)) {}
            ~ScopedDir() { if (dir) ::closedir(dir); }
            explicit operator bool() const noexcept { return dir != nullptr; }
            ScopedDir(ScopedDir const&) = delete;
            ScopedDir& operator=(ScopedDir const&) = delete;
        };

        struct ScopedFile {
            FILE* fp{nullptr};
            ScopedFile(char const* path, char const* mode) noexcept : fp(std::fopen(path, mode)) {}
            ~ScopedFile() { if (fp) std::fclose(fp); }
            explicit operator bool() const noexcept { return fp != nullptr; }
            ScopedFile(ScopedFile const&) = delete;
            ScopedFile& operator=(ScopedFile const&) = delete;
        };
    }

    bool ResolveSongFile(std::filesystem::path const& levelPath, std::string_view fileName, std::filesystem::path& outPath) {
        if (levelPath.empty() || fileName.empty()) return false;
        if (fileName.find('\0') != std::string_view::npos) return false;
        outPath = levelPath / std::filesystem::path(fileName);
        return true;
    }

    bool IsRegularFile(std::filesystem::path const& path, struct stat* outSt) {
        if (path.empty()) return false;
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0) return false;
        if (!S_ISREG(st.st_mode)) return false;
        if (outSt) *outSt = st;
        return true;
    }

    std::vector<std::filesystem::path> GetFolders(std::filesystem::path path) {
        std::vector<std::filesystem::path> dirs;
        ScopedDir d(path.c_str());
        if (!d) return dirs;

        struct dirent* ent;
        while ((ent = ::readdir(d.dir)) != nullptr) {
            char const* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
            if (ent->d_type == DT_DIR) {
                dirs.emplace_back(path / name);
            } else if (ent->d_type == DT_LNK || ent->d_type == DT_UNKNOWN) {
                auto full = path / name;
                struct stat st{};
                if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    dirs.emplace_back(std::move(full));
                }
            }
        }
        return dirs;
    }

    std::vector<std::string> GetFolders(std::string_view path) {
        std::vector<std::string> dirs;
        std::string root(path);
        ScopedDir d(root.c_str());
        if (!d) return dirs;
        if (!root.empty() && root.back() != '/') root.push_back('/');

        struct dirent* ent;
        while ((ent = ::readdir(d.dir)) != nullptr) {
            char const* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
            if (ent->d_type == DT_DIR) {
                dirs.emplace_back(root + name);
            } else if (ent->d_type == DT_LNK || ent->d_type == DT_UNKNOWN) {
                std::string full = root + name;
                struct stat st{};
                if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    dirs.emplace_back(std::move(full));
                }
            }
        }
        return dirs;
    }

    bool ReadFileUtf8Checked(std::filesystem::path const& path, std::string& outBytes,
                             uint64_t maxBytes, bool* outFileChangedOrMissing) {
        outBytes.clear();
        if (outFileChangedOrMissing) *outFileChangedOrMissing = false;
        errno = 0;
        ScopedFile f(path.c_str(), "rb");
        if (!f) {
            if (outFileChangedOrMissing && (errno == ENOENT || errno == ENOTDIR)) {
                *outFileChangedOrMissing = true;
            }
            return false;
        }

        struct stat stBefore{};
        if (::fstat(::fileno(f.fp), &stBefore) != 0) {
            return false;
        }
        if (!S_ISREG(stBefore.st_mode) || stBefore.st_size < 0) {
            if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
            return false;
        }

        if (static_cast<uint64_t>(stBefore.st_size) > maxBytes) {
            if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
            return false;
        }

        if (stBefore.st_size > 0) {
            size_t sz = static_cast<size_t>(stBefore.st_size);
            outBytes.resize(sz);
            size_t total = 0;
            while (total < sz) {
                size_t n = std::fread(outBytes.data() + total, 1, sz - total, f.fp);
                total += n;
                if (n == 0) break;
            }
            // Reject short reads, I/O errors, or trailing growth; check ferror() AFTER fgetc().
            if (std::ferror(f.fp) != 0) {
                outBytes.clear();
                return false;
            }
            if (total != sz) {
                if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
                outBytes.clear();
                return false;
            }
            int extra = std::fgetc(f.fp);
            if (std::ferror(f.fp) != 0) {
                outBytes.clear();
                return false;
            }
            if (extra != EOF) {
                if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
                outBytes.clear();
                return false;
            }
            struct stat stAfter{};
            if (::fstat(::fileno(f.fp), &stAfter) != 0) {
                outBytes.clear();
                return false;
            }
            if (stAfter.st_size != stBefore.st_size ||
                stAfter.st_mtim.tv_sec != stBefore.st_mtim.tv_sec ||
                stAfter.st_mtim.tv_nsec != stBefore.st_mtim.tv_nsec) {
                if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
                outBytes.clear();
                return false;
            }
        } else {
            char buf[8192];
            while (true) {
                size_t n = std::fread(buf, 1, sizeof(buf), f.fp);
                if (n > 0) {
                    if (outBytes.size() + n > maxBytes) {
                        if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
                        outBytes.clear();
                        return false;
                    }
                    outBytes.append(buf, n);
                }
                if (n < sizeof(buf)) {
                    if (std::ferror(f.fp) != 0) {
                        outBytes.clear();
                        return false;
                    }
                    break;
                }
            }
            struct stat stAfter{};
            if (::fstat(::fileno(f.fp), &stAfter) != 0) {
                outBytes.clear();
                return false;
            }
            if (stAfter.st_size < 0 ||
                static_cast<uint64_t>(stAfter.st_size) != static_cast<uint64_t>(outBytes.size()) ||
                stAfter.st_mtim.tv_sec != stBefore.st_mtim.tv_sec ||
                stAfter.st_mtim.tv_nsec != stBefore.st_mtim.tv_nsec) {
                if (outFileChangedOrMissing) *outFileChangedOrMissing = true;
                outBytes.clear();
                return false;
            }
        }
        return true;
    }

    std::string ReadFileUtf8(std::filesystem::path const& path, uint64_t maxBytes) {
        std::string out;
        if (!ReadFileUtf8Checked(path, out, maxBytes)) return {};
        return out;
    }

    std::u16string Utf8ToUtf16(std::string_view utf8) {
        // Strip UTF-8 BOM if present
        if (utf8.size() >= 3 &&
            static_cast<uint8_t>(utf8[0]) == 0xEF &&
            static_cast<uint8_t>(utf8[1]) == 0xBB &&
            static_cast<uint8_t>(utf8[2]) == 0xBF) {
            utf8.remove_prefix(3);
        }

        std::u16string out;
        out.resize(utf8.size());
        char16_t* dst = out.data();
        uint8_t const* src = reinterpret_cast<uint8_t const*>(utf8.data());
        size_t const len = utf8.size();

        // Fast path: scan ASCII prefix (most info.dat JSON is pure ASCII).
        size_t i = 0;
        while (i < len && src[i] < 0x80) {
            dst[i] = static_cast<char16_t>(src[i]);
            ++i;
        }
        if (i == len) return out;

        // Strict RFC 3629 UTF-8 decoder: rejects overlong encodings and UTF-16 surrogates,
        // replacing invalid sequences with U+FFFD (matching .NET Encoding.UTF8 behavior).
        size_t outPos = i;
        while (i < len) {
            uint8_t c = src[i];
            if (c < 0x80) {
                dst[outPos++] = static_cast<char16_t>(c);
                ++i;
                continue;
            }

            uint32_t cp = 0xFFFDu;
            if (c >= 0xC2u && c <= 0xDFu) {
                if (i + 1 < len && (src[i + 1] & 0xC0u) == 0x80u) {
                    cp = ((c & 0x1Fu) << 6) | (src[i + 1] & 0x3Fu);
                    i += 2;
                } else {
                    ++i;
                }
            } else if (c >= 0xE0u && c <= 0xEFu) {
                if (i + 2 < len &&
                    (src[i + 1] & 0xC0u) == 0x80u &&
                    (src[i + 2] & 0xC0u) == 0x80u &&
                    !(c == 0xE0u && src[i + 1] < 0xA0u) &&   // reject 3-byte overlong
                    !(c == 0xEDu && src[i + 1] >= 0xA0u)) {  // reject UTF-16 surrogates U+D800..U+DFFF
                    cp = ((c & 0x0Fu) << 12) |
                         ((src[i + 1] & 0x3Fu) << 6) |
                         (src[i + 2] & 0x3Fu);
                    i += 3;
                } else {
                    ++i;
                }
            } else if (c >= 0xF0u && c <= 0xF4u) {
                if (i + 3 < len &&
                    (src[i + 1] & 0xC0u) == 0x80u &&
                    (src[i + 2] & 0xC0u) == 0x80u &&
                    (src[i + 3] & 0xC0u) == 0x80u &&
                    !(c == 0xF0u && src[i + 1] < 0x90u) &&   // reject 4-byte overlong
                    !(c == 0xF4u && src[i + 1] > 0x8Fu)) {   // reject > U+10FFFF
                    cp = ((c & 0x07u) << 18) |
                         ((src[i + 1] & 0x3Fu) << 12) |
                         ((src[i + 2] & 0x3Fu) << 6) |
                         (src[i + 3] & 0x3Fu);
                    i += 4;
                } else {
                    ++i;
                }
            } else {
                ++i;
            }

            if (cp <= 0xFFFFu) {
                dst[outPos++] = static_cast<char16_t>(cp);
            } else if (cp <= 0x10FFFFu) {
                cp -= 0x10000u;
                dst[outPos++] = static_cast<char16_t>(0xD800u + (cp >> 10));
                dst[outPos++] = static_cast<char16_t>(0xDC00u + (cp & 0x3FFu));
            } else {
                dst[outPos++] = static_cast<char16_t>(0xFFFDu);
            }
        }
        out.resize(outPos);
        return out;
    }

    std::u16string ReadText(std::string_view path) {
        return Utf8ToUtf16(ReadFileUtf8(std::filesystem::path(path)));
    }

    std::u16string ReadText(std::filesystem::path path) {
        return Utf8ToUtf16(ReadFileUtf8(path));
    }

    const char* ReadBytes(std::string_view path, size_t& size_out) {
        size_out = 0;
        std::string tmpPath(path);
        ScopedFile f(tmpPath.c_str(), "rb");
        if (!f) return nullptr;

        struct stat st{};
        if (::fstat(::fileno(f.fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            return nullptr;
        }
        size_t expected = static_cast<size_t>(st.st_size);
        std::unique_ptr<char[]> data(new char[expected]);
        size_t got = std::fread(data.get(), 1, expected, f.fp);
        if (std::ferror(f.fp) != 0 || got != expected) {
            return nullptr;
        }
        size_out = got;
        return data.release();
    }
}
