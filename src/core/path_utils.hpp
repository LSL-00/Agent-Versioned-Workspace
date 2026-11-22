#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace proj62::core {

inline constexpr std::size_t kMaxComponentLength = 255;
inline constexpr std::size_t kMaxRelativePathLength = 1023;

// Portable Windows file attribute constants (matching winnt.h values).
namespace attr {
inline constexpr std::uint32_t kReadOnly = 0x00000001u;
inline constexpr std::uint32_t kHidden = 0x00000002u;
inline constexpr std::uint32_t kSystem = 0x00000004u;
inline constexpr std::uint32_t kDirectory = 0x00000010u;
inline constexpr std::uint32_t kArchive = 0x00000020u;
inline constexpr std::uint32_t kNormal = 0x00000080u;
inline constexpr std::uint32_t kTemporary = 0x00000100u;
inline constexpr std::uint32_t kOffline = 0x00001000u;
inline constexpr std::uint32_t kNotContentIndexed = 0x00002000u;
inline constexpr std::uint32_t kInvalid = 0xFFFFFFFFu;
} // namespace attr

inline std::uint32_t normalize_attributes(std::uint32_t attributes, bool directory) {
    constexpr std::uint32_t supported = attr::kReadOnly | attr::kHidden | attr::kSystem |
                                        attr::kArchive | attr::kTemporary | attr::kOffline |
                                        attr::kNotContentIndexed;
    attributes &= supported;
    if (directory) attributes |= attr::kDirectory;
    return attributes ? attributes : attr::kNormal;
}

// Current UTC time in nanoseconds since Unix epoch.
inline std::int64_t current_utc_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Current UTC time in Windows FILETIME units (100-ns intervals since 1601-01-01).
inline std::uint64_t current_filetime() {
    constexpr std::uint64_t kEpochDiff100Ns = 116444736000000000ULL;
    const auto now_100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count() /
                           100;
    return kEpochDiff100Ns + static_cast<std::uint64_t>(now_100ns > 0 ? now_100ns : 0);
}

// Unicode simple uppercase mapping (ASCII + Latin-1 + Latin Extended-A + Greek + Cyrillic)
// matching Windows CompareStringOrdinal(..., TRUE) uppercase folding on BMP characters.
inline std::uint32_t fold_upper_codepoint(std::uint32_t cp) {
    if (cp >= 0x0061u && cp <= 0x007Au) return cp - 0x20u; // a-z -> A-Z
    if (cp >= 0x00E0u && cp <= 0x00FEu && cp != 0x00F7u) return cp - 0x20u; // à-þ -> À-Þ
    if (cp == 0x00FFu) return 0x0178u; // ÿ -> Ÿ
    if (cp >= 0x0101u && cp <= 0x012Fu && (cp & 1u) == 1u) return cp - 1u;
    if (cp >= 0x0133u && cp <= 0x0137u && (cp & 1u) == 1u) return cp - 1u;
    if (cp >= 0x013Au && cp <= 0x0148u && (cp & 1u) == 0u) return cp - 1u;
    if (cp >= 0x014Bu && cp <= 0x0177u && (cp & 1u) == 1u) return cp - 1u;
    if (cp >= 0x017Au && cp <= 0x017Eu && (cp & 1u) == 0u) return cp - 1u;
    if (cp >= 0x03B1u && cp <= 0x03CBu && cp != 0x03C2u) return cp - 0x20u; // Greek α-ϋ
    if (cp == 0x03C2u) return 0x03A3u; // final sigma ς -> Σ
    if (cp >= 0x0430u && cp <= 0x044Fu) return cp - 0x20u; // Cyrillic а-я -> А-Я
    if (cp >= 0x0450u && cp <= 0x045Fu) return cp - 0x50u; // Cyrillic ѐ-џ -> Ѐ-Џ
    return cp;
}

// Strict UTF-8 validation (rejects overlong encodings, surrogates, and > U+10FFFF).
inline bool is_valid_utf8(std::string_view input) {
    std::size_t i = 0;
    const std::size_t n = input.size();
    while (i < n) {
        const auto c = static_cast<std::uint8_t>(input[i]);
        std::uint32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80u) {
            ++i;
            continue;
        } else if ((c & 0xE0u) == 0xC0u) {
            cp = c & 0x1Fu;
            extra = 1;
        } else if ((c & 0xF0u) == 0xE0u) {
            cp = c & 0x0Fu;
            extra = 2;
        } else if ((c & 0xF8u) == 0xF0u) {
            cp = c & 0x07u;
            extra = 3;
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto cont = static_cast<std::uint8_t>(input[i + k]);
            if ((cont & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        i += 1 + extra;
        if ((extra == 1 && cp < 0x80u) || (extra == 2 && cp < 0x800u) ||
            (extra == 3 && cp < 0x10000u) || cp > 0x10FFFFu ||
            (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return false;
        }
    }
    return true;
}

// Convert UTF-8 string to std::wstring (UTF-16 on Windows, UTF-32 on POSIX).
inline std::optional<std::wstring> utf8_to_wide(std::string_view input) {
    std::wstring out;
    out.reserve(input.size());
    std::size_t i = 0;
    const std::size_t n = input.size();
    while (i < n) {
        const auto c = static_cast<std::uint8_t>(input[i]);
        std::uint32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80u) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0u) == 0xC0u) {
            cp = c & 0x1Fu;
            extra = 1;
        } else if ((c & 0xF0u) == 0xE0u) {
            cp = c & 0x0Fu;
            extra = 2;
        } else if ((c & 0xF8u) == 0xF0u) {
            cp = c & 0x07u;
            extra = 3;
        } else {
            return std::nullopt;
        }
        if (i + extra >= n) return std::nullopt;
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto cont = static_cast<std::uint8_t>(input[i + k]);
            if ((cont & 0xC0u) != 0x80u) return std::nullopt;
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        i += 1 + extra;
        if ((extra == 1 && cp < 0x80u) || (extra == 2 && cp < 0x800u) ||
            (extra == 3 && cp < 0x10000u) || cp > 0x10FFFFu ||
            (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return std::nullopt;
        }
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp <= 0xFFFFu) {
                out.push_back(static_cast<wchar_t>(cp));
            } else {
                cp -= 0x10000u;
                out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
            }
        } else {
            out.push_back(static_cast<wchar_t>(cp));
        }
    }
    return out;
}

// Strict conversion from std::wstring (UTF-16 on Windows, UTF-32 on POSIX) to UTF-8.
// Rejects unpaired UTF-16 surrogates and invalid scalar values.
inline std::optional<std::string> wide_to_utf8_checked(std::wstring_view input) {
    std::string out;
    out.reserve(input.size());
    std::size_t i = 0;
    const std::size_t n = input.size();
    while (i < n) {
        std::uint32_t cp = 0;
        if constexpr (sizeof(wchar_t) == 2) {
            const auto u1 = static_cast<std::uint16_t>(input[i++]);
            if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                if (i >= n) return std::nullopt;
                const auto u2 = static_cast<std::uint16_t>(input[i++]);
                if (u2 < 0xDC00u || u2 > 0xDFFFu) return std::nullopt;
                cp = 0x10000u + ((static_cast<std::uint32_t>(u1 - 0xD800u) << 10) |
                                 static_cast<std::uint32_t>(u2 - 0xDC00u));
            } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                return std::nullopt; // lone low surrogate
            } else {
                cp = u1;
            }
        } else {
            cp = static_cast<std::uint32_t>(input[i++]);
            if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                return std::nullopt;
            }
        }
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

inline std::string wide_to_utf8(std::wstring_view input) {
    auto checked = wide_to_utf8_checked(input);
    if (!checked) {
        throw std::runtime_error("invalid UTF-16/UTF-32 wide string (unpaired surrogate or invalid scalar)");
    }
    return std::move(*checked);
}

// Compute UTF-16 code-unit length of a wide string (matches Windows WinFsp buffer limits).
inline std::size_t utf16_code_units(std::wstring_view input) {
    if constexpr (sizeof(wchar_t) == 2) {
        return input.size();
    } else {
        std::size_t units = 0;
        for (wchar_t ch : input) {
            const auto cp = static_cast<std::uint32_t>(ch);
            units += (cp > 0xFFFFu) ? 2u : 1u;
        }
        return units;
    }
}

// Strict shared path validation matching WinFsp/mount.cpp constraints (fixes P0-2).
// Relative path has NO leading or trailing backslash; root is "" (allowed only if allow_empty).
inline bool validate_relative_wide_path(std::wstring_view path,
                                        bool allow_empty = false,
                                        std::size_t max_path_units = kMaxRelativePathLength) {
    if (path.empty()) return allow_empty;
    if (!wide_to_utf8_checked(path).has_value()) return false;
    if (utf16_code_units(path) > max_path_units) return false;
    if (path.front() == L'\\' || path.back() == L'\\') return false;

    std::wstring_view rem = path;
    while (!rem.empty()) {
        const auto sep = rem.find(L'\\');
        const auto part = rem.substr(0, sep);
        if (part.empty() || utf16_code_units(part) > kMaxComponentLength ||
            part == L"." || part == L".." ||
            part.find_first_of(L"/:*?\"<>|") != std::wstring_view::npos) {
            return false;
        }
        for (wchar_t c : part) {
            if (static_cast<std::uint32_t>(c) < 32u) return false;
        }
        if (sep == std::wstring_view::npos) return true;
        rem.remove_prefix(sep + 1);
        if (rem.empty()) return false;
    }
    return true;
}

// Ordinal case-insensitive comparison matching Windows CompareStringOrdinal(..., TRUE).
struct WidePathLess {
    using is_transparent = void;

    bool operator()(std::wstring_view left, std::wstring_view right) const {
        if (left.empty() || right.empty()) return left.empty() && !right.empty();
#ifdef _WIN32
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                    right.data(), static_cast<int>(right.size()),
                                    TRUE) == CSTR_LESS_THAN;
#else
        const std::size_t n = (std::min)(left.size(), right.size());
        for (std::size_t i = 0; i < n; ++i) {
            const auto a = fold_upper_codepoint(static_cast<std::uint32_t>(left[i]));
            const auto b = fold_upper_codepoint(static_cast<std::uint32_t>(right[i]));
            if (a != b) return a < b;
        }
        return left.size() < right.size();
#endif
    }
};

inline bool wide_has_prefix(std::wstring_view path, std::wstring_view prefix) {
    if (path.size() < prefix.size()) return false;
    const auto actual = path.substr(0, prefix.size());
    const WidePathLess less;
    return !less(prefix, actual) && !less(actual, prefix);
}

// Normalize UTF-8 relative path: convert '/' to '\', strip leading '\' and trailing '\'.
inline std::string normalize_utf8_relpath(std::string_view raw) {
    std::string out(raw);
    std::replace(out.begin(), out.end(), '/', '\\');
    while (!out.empty() && out.front() == '\\') out.erase(out.begin());
    while (!out.empty() && out.back() == '\\') out.pop_back();
    return out;
}

// Case-insensitive UTF-8 path key matching WidePathLess / Windows CompareStringOrdinal(..., TRUE).
inline std::string make_path_key_utf8(std::string_view utf8_path) {
    if (utf8_path.empty()) return {};
#ifdef _WIN32
    if (const auto wide = utf8_to_wide(utf8_path)) {
        const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                                         wide->data(), static_cast<int>(wide->size()),
                                         nullptr, 0, nullptr, nullptr, 0);
        if (needed > 0) {
            std::wstring upper(static_cast<std::size_t>(needed), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                              wide->data(), static_cast<int>(wide->size()),
                              upper.data(), needed, nullptr, nullptr, 0) > 0) {
                if (const auto u8 = wide_to_utf8_checked(upper)) return *u8;
            }
        }
    }
#endif
    const auto wide = utf8_to_wide(utf8_path);
    if (!wide) {
        std::string fallback(utf8_path);
        for (char& c : fallback) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        return fallback;
    }
    std::wstring upper;
    upper.reserve(wide->size());
    for (wchar_t ch : *wide) {
        if constexpr (sizeof(wchar_t) == 2) {
            const auto u = static_cast<std::uint16_t>(ch);
            if (u >= 0xD800u && u <= 0xDFFFu) {
                upper.push_back(ch);
            } else {
                upper.push_back(static_cast<wchar_t>(fold_upper_codepoint(u)));
            }
        } else {
            upper.push_back(static_cast<wchar_t>(fold_upper_codepoint(static_cast<std::uint32_t>(ch))));
        }
    }
    return wide_to_utf8(upper);
}

inline std::string parent_key_of(std::string_view path_key) {
    if (path_key.empty()) return std::string(1, '\0');
    const auto split = path_key.rfind('\\');
    if (split == std::string_view::npos) return "";
    return std::string(path_key.substr(0, split));
}

// Convert UTF-8 host path into native std::filesystem::path (UTF-16 on Windows, UTF-8 on POSIX).
inline std::filesystem::path host_fs_path(std::string_view utf8_host_path) {
#ifdef _WIN32
    const auto wide = utf8_to_wide(utf8_host_path);
    if (!wide) {
        throw std::runtime_error("invalid UTF-8 host filesystem path");
    }
    return std::filesystem::path(*wide);
#else
    return std::filesystem::path(std::string(utf8_host_path));
#endif
}

} // namespace proj62::core
