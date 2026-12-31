#include "I18n.h"
#include "Utils.h"
#include "Constants.h"
#include "Cp932Table.h"
#include "Fat12Engine.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Raw2DDManager {

std::filesystem::path u8Path(const std::string& utf8_str) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8_str.data()), utf8_str.size()));
}

std::string pathToUtf8(const std::filesystem::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

namespace {

bool isReservedDosDeviceCodepoints(const uint32_t* cps, size_t len) noexcept {
    if (!cps || len < 3 || len > 7) {
        return false;
    }
    char up[7] = {};
    for (size_t i = 0; i < 3; ++i) {
        uint32_t c = cps[i];
        if (c >= 'a' && c <= 'z') {
            c -= ('a' - 'A');
        }
        if (c > 0x7Fu) {
            return false;
        }
        up[i] = static_cast<char>(c);
    }
    if (len == 4 &&
        ((up[0] == 'C' && up[1] == 'O' && up[2] == 'M') ||
         (up[0] == 'L' && up[1] == 'P' && up[2] == 'T'))) {
        const uint32_t d = cps[3];
        return (d >= '0' && d <= '9') || d == 0x00B9u || d == 0x00B2u || d == 0x00B3u;
    }
    for (size_t i = 3; i < len; ++i) {
        uint32_t c = cps[i];
        if (c >= 'a' && c <= 'z') {
            c -= ('a' - 'A');
        }
        if (c > 0x7Fu) {
            return false;
        }
        up[i] = static_cast<char>(c);
    }
    const std::string_view sv(up, len);
    return sv == "CON" || sv == "PRN" || sv == "AUX" || sv == "NUL" ||
           sv == "CONIN$" || sv == "CONOUT$" || sv == "CLOCK$";
}

} // namespace

#ifdef _WIN32
namespace {

constexpr size_t kWinLongPathThreshold = 248; // MAX_PATH(260) - 12 (CreateDirectoryW 8.3 予約枠を含む閾値)

bool isAsciiAlphaWide(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

wchar_t toUpperAsciiWide(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - (L'a' - L'A')) : ch;
}

bool startsWithWideCaseInsensitive(const std::wstring& s, const wchar_t* prefix) noexcept {
    if (!prefix) return false;
    size_t i = 0;
    while (prefix[i] != L'\0') {
        if (i >= s.size() || toUpperAsciiWide(s[i]) != toUpperAsciiWide(prefix[i])) {
            return false;
        }
        ++i;
    }
    return true;
}

std::wstring queryWinCurrentDirectoryDynamic() {
    const DWORD need = ::GetCurrentDirectoryW(0, nullptr);
    if (need == 0 || need > 65536U) {
        return {};
    }
    std::wstring buf(static_cast<size_t>(need) + 2, L'\0');
    const DWORD got = ::GetCurrentDirectoryW(static_cast<DWORD>(buf.size()), buf.data());
    if (got == 0 || got >= buf.size()) {
        return {};
    }
    buf.resize(got);
    for (wchar_t& ch : buf) {
        if (ch == L'/') ch = L'\\';
    }
    if (startsWithWideCaseInsensitive(buf, L"\\\\?\\UNC\\")) {
        buf = L"\\\\" + buf.substr(8);
    } else if (buf.size() >= 6 && startsWithWideCaseInsensitive(buf, L"\\\\?\\") &&
               isAsciiAlphaWide(buf[4]) && buf[5] == L':') {
        buf = buf.substr(4);
        if (buf.size() == 2) {
            buf.push_back(L'\\');
        }
    }
    return buf;
}

} // namespace

#ifndef FILE_ATTRIBUTE_SPARSE_FILE
#define FILE_ATTRIBUTE_SPARSE_FILE 0x00000200UL
#endif
#ifndef FILE_ATTRIBUTE_REPARSE_POINT
#define FILE_ATTRIBUTE_REPARSE_POINT 0x00000400UL
#endif
#ifndef FILE_ATTRIBUTE_OFFLINE
#define FILE_ATTRIBUTE_OFFLINE 0x00001000UL
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000UL
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000UL
#endif
#ifndef FILE_READ_ATTRIBUTES
#define FILE_READ_ATTRIBUTES 0x0080UL
#endif

namespace {

constexpr uint32_t kWinReparseNameSurrogateBit = 0x20000000UL;
constexpr uint32_t kWinReparseTagCloudBase     = 0x9000001AUL;
constexpr uint32_t kWinReparseTagCloudMask     = 0x0000F000UL;
constexpr uint32_t kWinReparseTagWof           = 0x80000017UL;
constexpr uint32_t kWinReparseTagDedup         = 0x80000013UL;

struct WinTopDownParsedPath {
    bool is_unc = false;
    bool is_vol_guid = false;
    bool already_extended = false;
    std::wstring root_no_slash; // e.g. "C:", "\\server\share", "\\?\Volume{...}"
    std::vector<std::wstring> raw_tokens; // "." removed, ".." preserved in order
};

enum class WinTopDownParseStatus {
    Empty,
    Ok,
    BlockedNonFsDevice,
    InvalidOrIoError
};

bool isWinReservedDosDeviceStemWide(const std::wstring& stem) noexcept {
    size_t a = 0;
    size_t b = stem.size();
    while (a < b && (stem[a] == L' ' || stem[a] == L'\t' || stem[a] == L'\r' || stem[a] == L'\n')) {
        ++a;
    }
    while (b > a && (stem[b - 1] == L' ' || stem[b - 1] == L'.' ||
                     stem[b - 1] == L'\t' || stem[b - 1] == L'\r' || stem[b - 1] == L'\n')) {
        --b;
    }
    const size_t len = b - a;
    if (len < 3 || len > 7) {
        return false;
    }
    uint32_t cps[7] = {};
    for (size_t i = 0; i < len; ++i) {
        cps[i] = static_cast<uint16_t>(stem[a + i]);
    }
    return isReservedDosDeviceCodepoints(cps, len);
}

bool isWinReservedDosDeviceSegmentWide(const std::wstring& seg) noexcept {
    if (seg.empty() || seg == L"." || seg == L"..") {
        return false;
    }
    const size_t first_dot = seg.find(L'.');
    const std::wstring first_stem = (first_dot == std::wstring::npos) ? seg : seg.substr(0, first_dot);
    if (isWinReservedDosDeviceStemWide(first_stem)) {
        return true;
    }
    const size_t last_dot = seg.rfind(L'.');
    if (last_dot != std::wstring::npos && last_dot != first_dot) {
        if (isWinReservedDosDeviceStemWide(seg.substr(0, last_dot))) {
            return true;
        }
    }
    return false;
}

WinTopDownParseStatus parseWinTopDownPathUncollapsed(
    const std::filesystem::path& p,
    WinTopDownParsedPath& out
) {
    out = WinTopDownParsedPath{};
    const std::wstring& native_str = p.native();
    if (native_str.empty()) {
        return WinTopDownParseStatus::Empty;
    }
    if (native_str.find(L'\0') != std::wstring::npos) {
        return WinTopDownParseStatus::InvalidOrIoError;
    }

    std::wstring work = native_str;
    for (wchar_t& ch : work) {
        if (ch == L'/') ch = L'\\';
    }

    if (work.size() >= 4 && work[0] == L'\\' && work[1] == L'\\' && work[2] == L'.' && work[3] == L'\\') {
        return WinTopDownParseStatus::BlockedNonFsDevice;
    }

    std::wstring rem;
    if (startsWithWideCaseInsensitive(work, L"\\\\?\\UNC\\")) {
        out.already_extended = true;
        work = L"\\\\" + work.substr(8);
    } else if (startsWithWideCaseInsensitive(work, L"\\\\?\\Volume{")) {
        const size_t close_brace = work.find(L'}', 11);
        if (close_brace == std::wstring::npos) {
            return WinTopDownParseStatus::InvalidOrIoError;
        }
        out.is_vol_guid = true;
        out.already_extended = true;
        out.root_no_slash = work.substr(0, close_brace + 1);
        rem = (close_brace + 1 < work.size()) ? work.substr(close_brace + 1) : std::wstring();
    } else if (work.size() >= 6 && startsWithWideCaseInsensitive(work, L"\\\\?\\") &&
               isAsciiAlphaWide(work[4]) && work[5] == L':') {
        out.already_extended = true;
        work = work.substr(4);
        if (work.size() == 2) {
            work.push_back(L'\\');
        }
    } else if (startsWithWideCaseInsensitive(work, L"\\\\?\\")) {
        return WinTopDownParseStatus::BlockedNonFsDevice;
    }

    if (!out.is_vol_guid) {
        const bool is_unc = (work.size() >= 2 && work[0] == L'\\' && work[1] == L'\\');
        const bool is_drive_abs = (work.size() >= 3 && isAsciiAlphaWide(work[0]) && work[1] == L':' && work[2] == L'\\');
        if (!is_unc && !is_drive_abs) {
            const std::wstring cwd = queryWinCurrentDirectoryDynamic();
            if (cwd.empty()) {
                return WinTopDownParseStatus::InvalidOrIoError;
            }
            if (work.size() >= 2 && isAsciiAlphaWide(work[0]) && work[1] == L':') {
                const wchar_t dl = toUpperAsciiWide(work[0]);
                const std::wstring rel_tail = work.substr(2);
                if (cwd.size() >= 2 && isAsciiAlphaWide(cwd[0]) && cwd[1] == L':' && toUpperAsciiWide(cwd[0]) == dl) {
                    work = rel_tail.empty() ? cwd : ((cwd.back() == L'\\') ? (cwd + rel_tail) : (cwd + L"\\" + rel_tail));
                } else {
                    const wchar_t probe[4] = {dl, L':', L'.', L'\0'};
                    const DWORD dneed = ::GetFullPathNameW(probe, 0, nullptr, nullptr);
                    std::wstring dcwd;
                    if (dneed > 0 && dneed <= 32768U) {
                        std::wstring dbuf(static_cast<size_t>(dneed) + 2, L'\0');
                        const DWORD dgot = ::GetFullPathNameW(probe, static_cast<DWORD>(dbuf.size()), dbuf.data(), nullptr);
                        if (dgot > 0 && dgot < dbuf.size()) {
                            dbuf.resize(dgot);
                            dcwd = std::move(dbuf);
                        }
                    }
                    if (dcwd.empty()) {
                        dcwd = std::wstring(1, dl) + L":\\";
                    }
                    work = rel_tail.empty()
                        ? dcwd
                        : ((dcwd.back() == L'\\') ? (dcwd + rel_tail) : (dcwd + L"\\" + rel_tail));
                }
            } else if (!work.empty() && work[0] == L'\\') {
                if (cwd.size() >= 2 && cwd[0] == L'\\' && cwd[1] == L'\\') {
                    size_t p1 = cwd.find(L'\\', 2);
                    size_t p2 = (p1 == std::wstring::npos) ? std::wstring::npos : cwd.find(L'\\', p1 + 1);
                    if (p1 == std::wstring::npos || p1 == 2) {
                        return WinTopDownParseStatus::InvalidOrIoError;
                    }
                    const std::wstring unc_base = (p2 == std::wstring::npos) ? cwd : cwd.substr(0, p2);
                    work = unc_base + work;
                } else if (cwd.size() >= 2 && isAsciiAlphaWide(cwd[0]) && cwd[1] == L':') {
                    work = cwd.substr(0, 2) + work;
                } else {
                    return WinTopDownParseStatus::InvalidOrIoError;
                }
            } else {
                work = (cwd.back() == L'\\') ? (cwd + work) : (cwd + L"\\" + work);
            }
        }

        if (work.size() >= 2 && work[0] == L'\\' && work[1] == L'\\') {
            size_t pos = 2;
            while (pos < work.size() && work[pos] == L'\\') ++pos;
            const size_t s1_end = work.find(L'\\', pos);
            if (s1_end == std::wstring::npos || s1_end == pos) {
                return WinTopDownParseStatus::InvalidOrIoError;
            }
            const std::wstring server = work.substr(pos, s1_end - pos);
            pos = s1_end + 1;
            while (pos < work.size() && work[pos] == L'\\') ++pos;
            if (pos >= work.size()) {
                return WinTopDownParseStatus::InvalidOrIoError;
            }
            const size_t s2_end = work.find(L'\\', pos);
            const std::wstring share = (s2_end == std::wstring::npos)
                ? work.substr(pos)
                : work.substr(pos, s2_end - pos);
            if (share.empty()) {
                return WinTopDownParseStatus::InvalidOrIoError;
            }
            out.is_unc = true;
            out.root_no_slash = L"\\\\" + server + L"\\" + share;
            rem = (s2_end == std::wstring::npos) ? std::wstring() : work.substr(s2_end + 1);
        } else if (work.size() >= 2 && isAsciiAlphaWide(work[0]) && work[1] == L':') {
            out.root_no_slash.push_back(toUpperAsciiWide(work[0]));
            out.root_no_slash.push_back(L':');
            rem = (work.size() > 2) ? work.substr(2) : std::wstring();
        } else {
            return WinTopDownParseStatus::InvalidOrIoError;
        }
    }

    size_t pos = 0;
    while (pos < rem.size()) {
        while (pos < rem.size() && rem[pos] == L'\\') {
            ++pos;
        }
        if (pos >= rem.size()) break;
        const size_t next_sep = rem.find(L'\\', pos);
        const std::wstring seg = (next_sep == std::wstring::npos)
            ? rem.substr(pos)
            : rem.substr(pos, next_sep - pos);
        if (seg.find(L':') != std::wstring::npos || isWinReservedDosDeviceSegmentWide(seg)) {
            return WinTopDownParseStatus::BlockedNonFsDevice;
        }
        if (!seg.empty() && seg != L".") {
            out.raw_tokens.push_back(seg);
            if (out.raw_tokens.size() > 1024) {
                return WinTopDownParseStatus::InvalidOrIoError;
            }
        }
        if (next_sep == std::wstring::npos) break;
        pos = next_sep + 1;
    }

    return WinTopDownParseStatus::Ok;
}

std::wstring buildWinTopDownProbePath(
    const WinTopDownParsedPath& parsed,
    const std::vector<std::wstring>& verified_stack
) {
    std::wstring norm = parsed.root_no_slash;
    if (verified_stack.empty()) {
        norm.push_back(L'\\');
    } else {
        for (const auto& seg : verified_stack) {
            norm.push_back(L'\\');
            norm += seg;
        }
    }
    if (parsed.is_vol_guid) {
        return norm;
    }
    if (parsed.already_extended || norm.size() >= kWinLongPathThreshold) {
        if (parsed.is_unc) {
            return L"\\\\?\\UNC\\" + norm.substr(2);
        }
        return L"\\\\?\\" + norm;
    }
    return norm;
}

bool queryWinPathReparseTag(const std::wstring& wpath, uint32_t& out_tag) noexcept {
    out_tag = 0;
    if (wpath.empty()) return false;
    HANDLE h = ::CreateFileW(
        wpath.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (h != INVALID_HANDLE_VALUE) {
        const bool ok = queryWinHandleReparseTag(h, out_tag);
        ::CloseHandle(h);
        if (ok) {
            return true;
        }
    }
    if (wpath.back() != L'\\') {
        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = ::FindFirstFileW(wpath.c_str(), &ffd);
        if (hFind != INVALID_HANDLE_VALUE) {
            ::FindClose(hFind);
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && ffd.dwReserved0 != 0) {
                out_tag = static_cast<uint32_t>(ffd.dwReserved0);
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::wstring pathToWinLongWString(const std::filesystem::path& p) {
    WinTopDownParsedPath parsed;
    if (parseWinTopDownPathUncollapsed(p, parsed) != WinTopDownParseStatus::Ok) {
        return {};
    }
    std::vector<std::wstring> collapsed_stack;
    collapsed_stack.reserve(parsed.raw_tokens.size());
    for (const auto& tok : parsed.raw_tokens) {
        if (tok == L"..") {
            if (!collapsed_stack.empty()) {
                collapsed_stack.pop_back();
            }
        } else if (!tok.empty() && tok != L".") {
            collapsed_stack.push_back(tok);
        }
    }
    return buildWinTopDownProbePath(parsed, collapsed_stack);
}

std::wstring pathToWinLongWString(const std::string& utf8_path) {
    if (utf8_path.empty()) return {};
    return pathToWinLongWString(u8Path(utf8_path));
}

bool isWinCloudReparseTag(uint32_t tag) noexcept {
    return ((tag & kWinReparseNameSurrogateBit) == 0) &&
           ((tag & ~kWinReparseTagCloudMask) == kWinReparseTagCloudBase);
}

bool isAllowedWinTransparentReparseTag(uint32_t tag) noexcept {
    if (tag == 0 || (tag & kWinReparseNameSurrogateBit) != 0) {
        return false;
    }
    return isWinCloudReparseTag(tag) ||
           tag == kWinReparseTagWof ||
           tag == kWinReparseTagDedup;
}

bool hasWinUnhydratedOrRecallAttributes(uint32_t attrs, uint32_t reparse_tag_if_known) noexcept {
    constexpr uint32_t kRecallMask =
        FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_RECALL_ON_OPEN |
        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    if ((attrs & kRecallMask) != 0) {
        return true;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        isWinCloudReparseTag(reparse_tag_if_known) &&
        (attrs & FILE_ATTRIBUTE_SPARSE_FILE) != 0) {
        return true;
    }
    return false;
}

bool queryWinHandleReparseTag(void* hRawHandle, uint32_t& out_tag) noexcept {
    out_tag = 0;
    HANDLE h = static_cast<HANDLE>(hRawHandle);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag_info, sizeof(tag_info))) {
        return false;
    }
    if ((tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        out_tag = 0;
        return true;
    }
    out_tag = static_cast<uint32_t>(tag_info.ReparseTag);
    return out_tag != 0;
}

bool isAllowedWinOpenHandleZeroTrace(
    void* hRawHandle,
    uint32_t forbidden_attr_mask,
    bool require_directory
) noexcept {
    HANDLE h = static_cast<HANDLE>(hRawHandle);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (!require_directory && ::GetFileType(h) != FILE_TYPE_DISK) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!::GetFileInformationByHandle(h, &bhfi)) {
        return false;
    }
    const uint32_t attrs = static_cast<uint32_t>(bhfi.dwFileAttributes);
    if (require_directory) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
    } else {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    }
    if ((attrs & forbidden_attr_mask) != 0) {
        return false;
    }
    uint32_t tag = 0;
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (!queryWinHandleReparseTag(h, tag) || !isAllowedWinTransparentReparseTag(tag)) {
            return false;
        }
    }
    if (hasWinUnhydratedOrRecallAttributes(attrs, tag)) {
        return false;
    }
    return true;
}

#endif

std::filesystem::path toHostStreamOpenPath(const std::filesystem::path& p) {
#ifdef _WIN32
    return std::filesystem::path(pathToWinLongWString(p));
#else
    return p;
#endif
}

std::filesystem::path toHostStreamOpenPath(const std::string& utf8_path) {
#ifdef _WIN32
    return std::filesystem::path(pathToWinLongWString(utf8_path));
#else
    return u8Path(utf8_path);
#endif
}

std::string stripHostExtendedPathPrefix(const std::string& utf8_path) {
#ifdef _WIN32
    if (utf8_path.size() >= 8 &&
        (utf8_path[0] == '\\' || utf8_path[0] == '/') &&
        (utf8_path[1] == '\\' || utf8_path[1] == '/') &&
        utf8_path[2] == '?' &&
        (utf8_path[3] == '\\' || utf8_path[3] == '/') &&
        (utf8_path[4] == 'U' || utf8_path[4] == 'u') &&
        (utf8_path[5] == 'N' || utf8_path[5] == 'n') &&
        (utf8_path[6] == 'C' || utf8_path[6] == 'c') &&
        (utf8_path[7] == '\\' || utf8_path[7] == '/')) {
        return "\\\\" + utf8_path.substr(8);
    }
    if (utf8_path.size() >= 6 &&
        (utf8_path[0] == '\\' || utf8_path[0] == '/') &&
        (utf8_path[1] == '\\' || utf8_path[1] == '/') &&
        utf8_path[2] == '?' &&
        (utf8_path[3] == '\\' || utf8_path[3] == '/') &&
        std::isalpha(static_cast<unsigned char>(utf8_path[4])) &&
        utf8_path[5] == ':') {
        std::string stripped = utf8_path.substr(4);
        if (stripped.size() == 2) {
            stripped.push_back('\\');
        }
        return stripped;
    }
    return utf8_path;
#else
    return utf8_path;
#endif
}

std::string stripTrailingSlashesKeepRoot(std::string s) {
#ifdef _WIN32
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
        if (s.size() == 3 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
            break;
        }
        s.pop_back();
    }
#else
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
#endif
    return s;
}

bool isBlockedHostLinkOrReparse(const std::filesystem::path& p, bool* io_error_out) noexcept {
    if (io_error_out) *io_error_out = false;
    if (p.empty()) return false;
#ifdef _WIN32
    try {
        WinTopDownParsedPath parsed;
        const WinTopDownParseStatus pst = parseWinTopDownPathUncollapsed(p, parsed);
        if (pst == WinTopDownParseStatus::Empty) {
            return false;
        }
        if (pst == WinTopDownParseStatus::BlockedNonFsDevice) {
            return true;
        }
        if (pst != WinTopDownParseStatus::Ok) {
            if (io_error_out) *io_error_out = true;
            return true;
        }

        auto isBlockedExistingProbe = [](const std::wstring& probe_path, const WIN32_FILE_ATTRIBUTE_DATA& fad) noexcept -> bool {
            const uint32_t attrs = static_cast<uint32_t>(fad.dwFileAttributes);
            if (hasWinUnhydratedOrRecallAttributes(attrs, 0)) {
                return true;
            }
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                uint32_t tag = 0;
                if (!queryWinPathReparseTag(probe_path, tag) || !isAllowedWinTransparentReparseTag(tag)) {
                    return true;
                }
                if (hasWinUnhydratedOrRecallAttributes(attrs, tag)) {
                    return true;
                }
            }
            return false;
        };

        // ルートから下方向 (top-down) に 1 セグメントずつ検査することで、途中のジャンクション／シンボリックリンクが
        // オフライン NAS (SMB 共有) 等を指している場合でもリンク先へのネットワーク解決を誘発せず即座に遮断する
        std::vector<std::wstring> verified_stack;
        const std::wstring root_probe = buildWinTopDownProbePath(parsed, verified_stack);
        WIN32_FILE_ATTRIBUTE_DATA root_fad{};
        if (!::GetFileAttributesExW(root_probe.c_str(), GetFileExInfoStandard, &root_fad)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                for (const auto& tok : parsed.raw_tokens) {
                    if (tok == L"..") return true;
                }
                return false;
            }
            if (parsed.raw_tokens.empty() || err != ERROR_ACCESS_DENIED) {
                if (io_error_out) *io_error_out = true;
                return true;
            }
        } else if (isBlockedExistingProbe(root_probe, root_fad)) {
            return true;
        }

        for (size_t i = 0; i < parsed.raw_tokens.size(); ++i) {
            const std::wstring& tok = parsed.raw_tokens[i];
            if (tok == L"..") {
                if (!verified_stack.empty()) {
                    verified_stack.pop_back();
                }
                continue;
            }

            verified_stack.push_back(tok);
            const std::wstring cur_probe = buildWinTopDownProbePath(parsed, verified_stack);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!::GetFileAttributesExW(cur_probe.c_str(), GetFileExInfoStandard, &fad)) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                    for (size_t j = i + 1; j < parsed.raw_tokens.size(); ++j) {
                        if (parsed.raw_tokens[j] == L"..") {
                            return true;
                        }
                    }
                    return false;
                }
                if (io_error_out) *io_error_out = true;
                return true;
            }

            if (isBlockedExistingProbe(cur_probe, fad)) {
                return true;
            }

            if (i + 1 < parsed.raw_tokens.size() &&
                (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                for (size_t j = i + 1; j < parsed.raw_tokens.size(); ++j) {
                    if (parsed.raw_tokens[j] == L"..") {
                        return true;
                    }
                }
                return false;
            }
        }
        return false;
    } catch (...) {
        if (io_error_out) *io_error_out = true;
        return true;
    }
#else
    auto isAllowedPosixRootLayoutSymlinkName = [](const std::string& name) noexcept -> bool {
        return name == "tmp" ||
               name == "var" ||
               name == "home" ||
               name == "media" ||
               name == "mnt" ||
               name == "opt" ||
               name == "srv" ||
               name == "run";
    };

    const std::string raw = pathToUtf8(p);
    if (raw.empty()) return false;
    if (raw.find('\0') != std::string::npos) {
        if (io_error_out) *io_error_out = true;
        return true;
    }

    std::string abs_path;
    if (raw[0] == '/') {
        abs_path = raw;
    } else {
        std::error_code cwd_ec;
        const auto cwd = std::filesystem::current_path(cwd_ec);
        if (cwd_ec || cwd.empty()) {
            if (io_error_out) *io_error_out = true;
            return true;
        }
        const std::string cwd_u8 = pathToUtf8(cwd);
        if (cwd_u8.empty() || cwd_u8[0] != '/') {
            if (io_error_out) *io_error_out = true;
            return true;
        }
        abs_path = (cwd_u8.back() == '/') ? (cwd_u8 + raw) : (cwd_u8 + "/" + raw);
    }

    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos < abs_path.size()) {
        while (pos < abs_path.size() && abs_path[pos] == '/') {
            ++pos;
        }
        if (pos >= abs_path.size()) break;
        const size_t next_slash = abs_path.find('/', pos);
        const std::string seg = (next_slash == std::string::npos)
            ? abs_path.substr(pos)
            : abs_path.substr(pos, next_slash - pos);
        if (!seg.empty() && seg != ".") {
            segs.push_back(seg);
            if (segs.size() > 1024) {
                if (io_error_out) *io_error_out = true;
                return true;
            }
        }
        if (next_slash == std::string::npos) break;
        pos = next_slash + 1;
    }

#ifdef __APPLE__
    for (const auto& seg : segs) {
        if (seg.size() > 8 && seg[0] == '.') {
            const std::string low_seg = toLowerAscii(seg);
            if (low_seg.compare(low_seg.size() - 7, 7, ".icloud") == 0) {
                return true;
            }
        }
    }
#endif

    struct stat root_st{};
    if (::lstat("/", &root_st) != 0) {
        if (io_error_out) *io_error_out = true;
        return true;
    }
    if (S_ISLNK(root_st.st_mode) || !S_ISDIR(root_st.st_mode)) {
        return true;
    }
#ifdef __APPLE__
    if (isMacDatalessStatFlags(static_cast<uint32_t>(root_st.st_flags))) {
        return true;
    }
#endif
    if (segs.empty()) {
        return false;
    }

    auto buildPosixProbePath = [](const std::vector<std::string>& stk) -> std::string {
        if (stk.empty()) return "/";
        std::string out;
        for (const auto& s : stk) {
            out.push_back('/');
            out += s;
        }
        return out;
    };

    // Windows 版と対称なスタック式トップダウン走査により、シンボリックリンク・特殊ファイル (FIFO/デバイス/ソケット)・
    // 未実体クラウド項目および非ディレクトリやルートシンボリックリンクを跨ぐ ".." を入口で遮断する
    std::vector<std::string> verified_stack;
    verified_stack.reserve(segs.size());
    bool stack0_is_root_symlink = false;

    for (size_t i = 0; i < segs.size(); ++i) {
        const std::string& tok = segs[i];
        if (tok == "..") {
            if (!verified_stack.empty()) {
                if (verified_stack.size() == 1 && stack0_is_root_symlink) {
                    return true;
                }
                verified_stack.pop_back();
            }
            continue;
        }

        verified_stack.push_back(tok);
        const std::string cur = buildPosixProbePath(verified_stack);

        struct stat st{};
        if (::lstat(cur.c_str(), &st) != 0) {
            const int err = errno;
            if (err == ENOENT || err == ENOTDIR) {
                for (size_t j = i + 1; j < segs.size(); ++j) {
                    if (segs[j] == "..") {
                        return true;
                    }
                }
                return false;
            }
            if (io_error_out) *io_error_out = true;
            return true;
        }

        if (S_ISLNK(st.st_mode)) {
            // OS標準のルート直下レイアウトエイリアス (/tmp -> private/tmp, /var -> private/var, /home -> var/home 等) は
            // 深さ0かつ root 所有ディレクトリへのリンクである場合のみ許可し、配下のリンクは遮断する
            if (verified_stack.size() == 1 && st.st_uid == 0 && isAllowedPosixRootLayoutSymlinkName(verified_stack[0])) {
                struct stat target_st{};
                if (::stat(cur.c_str(), &target_st) == 0 &&
                    S_ISDIR(target_st.st_mode) &&
                    target_st.st_uid == 0) {
#ifdef __APPLE__
                    if (isMacDatalessStatFlags(static_cast<uint32_t>(target_st.st_flags))) {
                        return true;
                    }
#endif
                    stack0_is_root_symlink = true;
                    continue;
                }
            }
            return true;
        }

#ifdef __APPLE__
        if (isMacDatalessStatFlags(static_cast<uint32_t>(st.st_flags))) {
            return true;
        }
#endif
        if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
            return true;
        }
        if (i + 1 < segs.size() && !S_ISDIR(st.st_mode)) {
            for (size_t j = i + 1; j < segs.size(); ++j) {
                if (segs[j] == "..") {
                    return true;
                }
            }
            return false;
        }
    }
    return false;
#endif
}

bool isBlockedHostLinkOrReparse(const std::string& utf8_path, bool* io_error_out) noexcept {
    if (io_error_out) *io_error_out = false;
    if (utf8_path.empty()) return false;
    return isBlockedHostLinkOrReparse(u8Path(utf8_path), io_error_out);
}

#ifdef __APPLE__
#ifndef SF_DATALESS
#define SF_DATALESS 0x40000000U
#endif

bool isMacDatalessStatFlags(uint32_t st_flags_val) noexcept {
    return (st_flags_val & static_cast<uint32_t>(SF_DATALESS)) != 0U;
}
#endif

void chownPathToSudoUser(const std::string& path_utf8) {
#ifndef _WIN32
    if (path_utf8.empty() || !isRoot()) return;
    if (isBlockedHostLinkOrReparse(path_utf8)) return;
    struct stat leaf_lst{};
    if (::lstat(path_utf8.c_str(), &leaf_lst) != 0 || S_ISLNK(leaf_lst.st_mode)) {
        return;
    }

    auto parseStrictUnsignedId = [](const char* raw, unsigned long long max_val, unsigned long long& out_val) noexcept -> bool {
        if (!raw || raw[0] < '0' || raw[0] > '9') return false;
        errno = 0;
        char* end_p = nullptr;
        const unsigned long long v = std::strtoull(raw, &end_p, 10);
        if (errno != 0 || !end_p || *end_p != '\0' || v > max_val) {
            return false;
        }
        out_val = v;
        return true;
    };

    uid_t uid = 0;
    gid_t gid = 0;
    bool have_ids = false;
    const char* sudo_uid = std::getenv("SUDO_UID");
    const char* sudo_gid = std::getenv("SUDO_GID");
    unsigned long long parsed_u = 0;
    unsigned long long parsed_g = 0;
    if (parseStrictUnsignedId(sudo_uid, static_cast<unsigned long long>(std::numeric_limits<uid_t>::max()), parsed_u) &&
        parseStrictUnsignedId(sudo_gid, static_cast<unsigned long long>(std::numeric_limits<gid_t>::max()), parsed_g)) {
        uid = static_cast<uid_t>(parsed_u);
        gid = static_cast<gid_t>(parsed_g);
        have_ids = true;
    }
    if (!have_ids) {
        const char* sudo_user = std::getenv("SUDO_USER");
        if (sudo_user && sudo_user[0] != '\0') {
            if (struct passwd* pw = ::getpwnam(sudo_user)) {
                uid = pw->pw_uid;
                gid = pw->pw_gid;
                have_ids = true;
            }
        }
    }
    if (have_ids) {
        (void)::lchown(path_utf8.c_str(), uid, gid);
    }
#else
    (void)path_utf8;
#endif
}

bool isRoot() {
#ifdef _WIN32
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(TOKEN_ELEVATION);
    BOOL ok = GetTokenInformation(hToken, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(hToken);
    return ok && (elevation.TokenIsElevated != 0);
#else
    return geteuid() == 0;
#endif
}

uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void writeLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void writeLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

// ロケール非依存の純 ASCII 大小変換・空白除去（UTF-8 マルチバイト領域 >= 0x80 を一切変更しない）
std::string toLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& ch : out) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') {
            ch = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return out;
}

std::string toUpperAscii(const std::string& s) {
    std::string out = s;
    for (char& ch : out) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'a' && c <= 'z') {
            ch = static_cast<char>(c - ('a' - 'A'));
        }
    }
    return out;
}

static inline bool isAsciiSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string trimAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && isAsciiSpace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && isAsciiSpace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}


// ============================================================================
// CP932 (Shift_JIS 全角・半角カナ) <-> UTF-8 / Raw83Name 双方向変換エンジン
// ============================================================================
bool isCp932LeadByte(uint8_t b) {
    return (b >= 0x81u && b <= 0x9Fu) || (b >= 0xE0u && b <= 0xFCu);
}

bool isCp932TrailByte(uint8_t b) {
    return (b >= 0x40u && b <= 0x7Eu) || (b >= 0x80u && b <= 0xFCu);
}

namespace {

uint16_t lookupCp932DoubleByte(uint8_t lead, uint8_t trail) {
    if (!isCp932TrailByte(trail)) return 0;
    const size_t t_idx = (trail <= 0x7Eu)
        ? static_cast<size_t>(trail - 0x40u)
        : static_cast<size_t>(trail - 0x80u + 63u);
    if (lead >= 0x81u && lead <= 0x9Fu) {
        return DetailCp932::kCp932ToUcs2[lead - 0x81u][t_idx];
    }
    if (lead >= 0xE0u && lead <= 0xEFu) {
        return DetailCp932::kCp932ToUcs2[31u + (lead - 0xE0u)][t_idx];
    }
    if (lead >= 0xF0u && lead <= 0xF9u) {
        return static_cast<uint16_t>(0xE000u + static_cast<uint16_t>(lead - 0xF0u) * 188u + static_cast<uint16_t>(t_idx));
    }
    if (lead >= 0xFAu && lead <= 0xFCu) {
        return DetailCp932::kCp932ToUcs2[47u + (lead - 0xFAu)][t_idx];
    }
    return 0;
}

uint16_t lookupUcs2ToCp932(uint16_t ucs) {
    if (ucs >= 0xE000u && ucs <= 0xE757u) {
        const uint16_t idx = static_cast<uint16_t>(ucs - 0xE000u);
        const uint8_t lead = static_cast<uint8_t>(0xF0u + idx / 188u);
        const uint16_t t_idx = static_cast<uint16_t>(idx % 188u);
        const uint8_t trail = static_cast<uint8_t>((t_idx < 63u) ? (0x40u + t_idx) : (0x80u + t_idx - 63u));
        return static_cast<uint16_t>((static_cast<uint16_t>(lead) << 8) | trail);
    }
    const uint8_t pg = DetailCp932::kUcs2ToCp932PageIndex[static_cast<size_t>((ucs >> 8) & 0xFFu)];
    if (pg == 0xFFu) {
        return 0;
    }
    return DetailCp932::kUcs2ToCp932Pages[pg][static_cast<size_t>(ucs & 0xFFu)];
}

void appendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

uint32_t decodeNextUtf8Codepoint(const std::string& s, size_t& pos) {
    const uint8_t b0 = static_cast<uint8_t>(s[pos]);
    if (b0 < 0x80u) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp >= 0x80u) {
                pos += 2;
                return cp;
            }
        }
    } else if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                          (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                          (b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                pos += 3;
                return cp;
            }
        }
    } else if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        const uint8_t b3 = static_cast<uint8_t>(s[pos + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                          (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                          (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                          (b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                pos += 4;
                return cp;
            }
        }
    }
    ++pos;
    return 0xFFFDu;
}

uint32_t tryComposeCp932CanonicalPair(uint32_t base, uint32_t comb) noexcept {
    // 結合用濁点 (U+3099)
    if (comb == 0x3099u) {
        // ひらがな: か..ち (奇数+1), つ..と (偶数+1), は..ほ (3刻み+1), ゝ -> ゞ
        if (base >= 0x304Bu && base <= 0x3062u && (base & 1u) == 1u) return base + 1u;
        if (base >= 0x3064u && base <= 0x3068u && (base & 1u) == 0u) return base + 1u;
        if (base >= 0x306Fu && base <= 0x307Bu && ((base - 0x306Fu) % 3u) == 0u) return base + 1u;
        if (base == 0x309Du) return 0x309Eu;
        // カタカナ: カ..チ (奇数+1), ツ..ト (偶数+1), ハ..ホ (3刻み+1), ウ -> ヴ, ヽ -> ヾ
        if (base >= 0x30ABu && base <= 0x30C2u && (base & 1u) == 1u) return base + 1u;
        if (base >= 0x30C4u && base <= 0x30C8u && (base & 1u) == 0u) return base + 1u;
        if (base >= 0x30CFu && base <= 0x30DBu && ((base - 0x30CFu) % 3u) == 0u) return base + 1u;
        if (base == 0x30A6u) return 0x30F4u;
        if (base == 0x30FDu) return 0x30FEu;
        return 0;
    }
    // 結合用半濁点 (U+309A)
    if (comb == 0x309Au) {
        // ひらがな: は..ほ (3刻み+2) / カタカナ: ハ..ホ (3刻み+2)
        if (base >= 0x306Fu && base <= 0x307Bu && ((base - 0x306Fu) % 3u) == 0u) return base + 2u;
        if (base >= 0x30CFu && base <= 0x30DBu && ((base - 0x30CFu) % 3u) == 0u) return base + 2u;
        return 0;
    }
    // その他 CP932 収録文字の正準分解ペア (キリル文字 Ё/Й/ё/й、オングストローム Å、ノットイコール ≠)
    if (comb == 0x0308u) {
        if (base == 0x0415u) return 0x0401u;
        if (base == 0x0435u) return 0x0451u;
    } else if (comb == 0x0306u) {
        if (base == 0x0418u) return 0x0419u;
        if (base == 0x0438u) return 0x0439u;
    } else if (comb == 0x030Au && base == 0x0041u) {
        return 0x212Bu;
    } else if (comb == 0x0338u && base == 0x003Du) {
        return 0x2260u;
    }
    return 0;
}

// macOS (APFS / HFS+ / Finder) の NFD 分解形ファイル名を、IBM拡張漢字 (U+F900..U+FAFF) や
// PUA (U+E000..U+E757, U+F700..U+F7FF)・半角カナ (U+FF61..U+FF9F) を一切変質させずに合成する
std::string composeUtf8NfdForCp932(const std::string& utf8_in) {
    // ASCII のみの高速パス
    bool has_non_ascii = false;
    for (unsigned char c : utf8_in) {
        if (c >= 0x80u) {
            has_non_ascii = true;
            break;
        }
    }
    if (!has_non_ascii) {
        return utf8_in;
    }

    std::vector<uint32_t> cps;
    cps.reserve(utf8_in.size());
    size_t pos = 0;
    while (pos < utf8_in.size()) {
        const uint32_t cp = decodeNextUtf8Codepoint(utf8_in, pos);
        if (!cps.empty()) {
            const uint32_t composed = tryComposeCp932CanonicalPair(cps.back(), cp);
            if (composed != 0) {
                cps.back() = composed;
                continue;
            }
        }
        cps.push_back(cp);
    }

    std::string out;
    out.reserve(utf8_in.size());
    for (uint32_t cp : cps) {
        appendUtf8Codepoint(out, cp);
    }
    return out;
}

bool isValidDos83AsciiByte(uint8_t ch) {
    if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return true;
    switch (ch) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '(': case ')': case '-': case '@': case '^': case '_':
        case '`': case '{': case '}': case '~':
            return true;
        default:
            return false;
    }
}

std::vector<uint8_t> sanitizeUtf8ToCp932Dos83Part(const std::string& utf8_part, size_t max_bytes) {
    const std::string composed = composeUtf8NfdForCp932(utf8_part);
    std::vector<uint8_t> out;
    out.reserve(max_bytes);
    size_t pos = 0;
    while (pos < composed.size() && out.size() < max_bytes) {
        const uint32_t cp = decodeNextUtf8Codepoint(composed, pos);
        if (cp >= 0xF700u && cp <= 0xF7FFu) {
            uint8_t b = static_cast<uint8_t>(cp - 0xF700u);
            if (b >= 'a' && b <= 'z') b = static_cast<uint8_t>(b - ('a' - 'A'));
            if (isValidDos83AsciiByte(b) || (b >= 0xA1u && b <= 0xDFu)) {
                out.push_back(b);
            }
        } else if (cp <= 0x7Fu) {
            uint8_t ch = static_cast<uint8_t>(cp);
            if (ch >= 'a' && ch <= 'z') ch = static_cast<uint8_t>(ch - ('a' - 'A'));
            if (isValidDos83AsciiByte(ch)) {
                out.push_back(ch);
            }
        } else if (cp >= 0xFF61u && cp <= 0xFF9Fu) {
            out.push_back(static_cast<uint8_t>(0xA1u + (cp - 0xFF61u)));
        } else if (cp <= 0xFFFFu && cp != 0x3000u) {
            const uint16_t sjis = lookupUcs2ToCp932(static_cast<uint16_t>(cp));
            if (sjis != 0) {
                if (out.size() + 2 > max_bytes) break;
                out.push_back(static_cast<uint8_t>((sjis >> 8) & 0xFFu));
                out.push_back(static_cast<uint8_t>(sjis & 0xFFu));
            }
        }
    }
    return out;
}

bool isBlankOvertrackPadding(const uint8_t* ptr, size_t len) {
    if (len == 0) return true;
    const uint8_t first = ptr[0];
    if (first == 0x00u || first == 0xE5u || first == 0xF6u || first == 0xFFu) {
        bool all_same = true;
        for (size_t i = 1; i < len; ++i) {
            if (ptr[i] != first) {
                all_same = false;
                break;
            }
        }
        if (all_same) return true;
    }
    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = ptr[i];
        if (b != 0x00u && b != 0xE5u && b != 0xF6u) {
            return false;
        }
    }
    return true;
}

} // namespace

namespace {

std::tm currentLocalTm() noexcept {
    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    return tm_now;
}

} // namespace

std::pair<uint16_t, uint16_t> encodeCurrentDosDateTime() {
    const std::tm tm_now = currentLocalTm();
    const int year = std::max(1980, std::min(2107, tm_now.tm_year + 1900));
    const uint16_t dos_date = static_cast<uint16_t>(((year - 1980) << 9) | ((tm_now.tm_mon + 1) << 5) | tm_now.tm_mday);
    const uint16_t dos_time = static_cast<uint16_t>((tm_now.tm_hour << 11) | (tm_now.tm_min << 5) | (tm_now.tm_sec / 2));
    return {dos_time, dos_date};
}

std::string cp932ComponentToUtf8(const uint8_t* bytes, size_t len) {
    std::string out;
    out.reserve(len * 3);
    size_t i = 0;
    bool leading_spaces = true;
    while (i < len) {
        const uint8_t b = bytes[i];
        if (b == 0x20u && leading_spaces) {
            appendUtf8Codepoint(out, 0xF700u + b);
            ++i;
            continue;
        }
        leading_spaces = false;

        if (isCp932LeadByte(b) && (i + 1 < len) && isCp932TrailByte(bytes[i + 1])) {
            const uint16_t ucs = lookupCp932DoubleByte(b, bytes[i + 1]);
            if (ucs != 0) {
                appendUtf8Codepoint(out, ucs);
                i += 2;
                continue;
            }
        }
        if (b >= 0xA1u && b <= 0xDFu) {
            appendUtf8Codepoint(out, 0xFF61u + (b - 0xA1u));
            ++i;
            continue;
        }
        bool is_trailing_space = false;
        if (b == 0x20u) {
            is_trailing_space = true;
            for (size_t k = i + 1; k < len; ++k) {
                if (bytes[k] != 0x20u) {
                    is_trailing_space = false;
                    break;
                }
            }
        }
        if (b >= 0x20u && b <= 0x7Eu && b != '.' && b != '/' && b != '\\' && !is_trailing_space) {
            out.push_back(static_cast<char>(b));
            ++i;
            continue;
        }
        appendUtf8Codepoint(out, 0xF700u + b);
        ++i;
    }
    return out;
}

std::vector<uint8_t> utf8ComponentToCp932(const std::string& utf8_str) {
    const std::string composed = composeUtf8NfdForCp932(utf8_str);
    std::vector<uint8_t> out;
    out.reserve(composed.size());
    size_t pos = 0;
    while (pos < composed.size()) {
        const uint32_t cp = decodeNextUtf8Codepoint(composed, pos);
        if (cp >= 0xF700u && cp <= 0xF7FFu) {
            out.push_back(static_cast<uint8_t>(cp - 0xF700u));
        } else if (cp <= 0x7Fu) {
            uint8_t ch = static_cast<uint8_t>(cp);
            if (ch >= 'a' && ch <= 'z') {
                ch = static_cast<uint8_t>(ch - ('a' - 'A'));
            }
            out.push_back(ch);
        } else if (cp >= 0xFF61u && cp <= 0xFF9Fu) {
            out.push_back(static_cast<uint8_t>(0xA1u + (cp - 0xFF61u)));
        } else if (cp <= 0xFFFFu) {
            const uint16_t sjis = lookupUcs2ToCp932(static_cast<uint16_t>(cp));
            if (sjis != 0) {
                out.push_back(static_cast<uint8_t>((sjis >> 8) & 0xFFu));
                out.push_back(static_cast<uint8_t>(sjis & 0xFFu));
            } else {
                out.push_back(static_cast<uint8_t>('?'));
            }
        } else {
            out.push_back(static_cast<uint8_t>('?'));
        }
    }
    return out;
}

std::vector<uint8_t> truncateCp932Bytes(const std::vector<uint8_t>& src, size_t max_bytes) {
    size_t i = 0;
    while (i < src.size() && i < max_bytes) {
        if (isCp932LeadByte(src[i]) && (i + 1 < src.size()) && isCp932TrailByte(src[i + 1])) {
            if (i + 2 > max_bytes) break;
            i += 2;
        } else {
            i += 1;
        }
    }
    return std::vector<uint8_t>(src.begin(), src.begin() + static_cast<std::ptrdiff_t>(i));
}

Raw83Name normalizeRaw83ForCompare(const Raw83Name& raw11) {
    Raw83Name out = raw11;
    if (out[0] == 0x05u) {
        out[0] = 0xE5u;
    }
    auto normSpan = [&](size_t begin, size_t end) {
        size_t i = begin;
        while (i < end) {
            if (isCp932LeadByte(out[i]) && (i + 1 < end) && isCp932TrailByte(out[i + 1])) {
                i += 2;
            } else {
                if (out[i] >= 'a' && out[i] <= 'z') {
                    out[i] = static_cast<uint8_t>(out[i] - ('a' - 'A'));
                }
                i += 1;
            }
        }
    };
    normSpan(0, 8);
    normSpan(8, 11);
    return out;
}

Raw83Name makeRaw83FromHostName(const std::string& host_name, bool is_dir) {
    std::string trimmed = trimAscii(host_name);
    while (!trimmed.empty() && trimmed.front() == '.') {
        trimmed.erase(0, 1);
    }
    while (!trimmed.empty() && (trimmed.back() == '.' || trimmed.back() == ' ')) {
        trimmed.pop_back();
    }

    Raw83Name arr{};
    arr.fill(static_cast<uint8_t>(' '));

    std::string base_part = trimmed;
    std::string ext_part;
    if (!is_dir) {
        const size_t dot = trimmed.rfind('.');
        if (dot != std::string::npos) {
            base_part = trimmed.substr(0, dot);
            ext_part = trimmed.substr(dot + 1);
        }
    } else {
        const size_t dot = trimmed.rfind('.');
        if (dot != std::string::npos && dot > 0) {
            base_part = trimmed.substr(0, dot);
            ext_part = trimmed.substr(dot + 1);
        }
    }

    auto b_cp = sanitizeUtf8ToCp932Dos83Part(base_part, 8);
    auto e_cp = sanitizeUtf8ToCp932Dos83Part(ext_part, 3);
    if (b_cp.empty()) {
        const char* fb = is_dir ? "DIR" : "FILE";
        for (const char* p = fb; *p != '\0'; ++p) {
            b_cp.push_back(static_cast<uint8_t>(*p));
        }
    }
    for (size_t i = 0; i < 8 && i < b_cp.size(); ++i) arr[i] = b_cp[i];
    for (size_t i = 0; i < 3 && i < e_cp.size(); ++i) arr[8 + i] = e_cp[i];
    if (arr[0] == 0xE5u) {
        arr[0] = 0x05u;
    }
    return arr;
}

std::string unescapePuaForDisplay(const std::string& utf8_str) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(utf8_str.size());
    size_t pos = 0;
    while (pos < utf8_str.size()) {
        const uint32_t cp = decodeNextUtf8Codepoint(utf8_str, pos);
        if (cp >= 0xF700u && cp <= 0xF7FFu) {
            const uint8_t b = static_cast<uint8_t>(cp - 0xF700u);
            if (b >= 0x20u && b <= 0x7Eu) {
                out.push_back(static_cast<char>(b));
            } else if (b >= 0xA1u && b <= 0xDFu) {
                appendUtf8Codepoint(out, 0xFF61u + (b - 0xA1u));
            } else {
                out.push_back('\\');
                out.push_back('x');
                out.push_back(kHex[(b >> 4) & 0x0Fu]);
                out.push_back(kHex[b & 0x0Fu]);
            }
        } else {
            appendUtf8Codepoint(out, cp);
        }
    }
    return out;
}

std::pair<std::string, std::string> raw83ToDisplayStemExt(const Raw83Name& raw11) {
    uint8_t raw[11];
    std::memcpy(raw, raw11.data(), 11);
    if (raw[0] == 0x05u) {
        raw[0] = 0xE5u;
    }
    size_t base_len = 8;
    while (base_len > 0 && raw[base_len - 1] == 0x20u) {
        --base_len;
    }
    size_t ext_len = 3;
    while (ext_len > 0 && raw[8 + ext_len - 1] == 0x20u) {
        --ext_len;
    }
    if (base_len == 1 && raw[0] == '.' && ext_len == 0) return {".", ""};
    if (base_len == 2 && raw[0] == '.' && raw[1] == '.' && ext_len == 0) return {"..", ""};
    if (base_len == 0 && ext_len == 0) return {"", ""};

    std::string base = unescapePuaForDisplay(cp932ComponentToUtf8(raw, base_len));
    std::string ext = unescapePuaForDisplay(cp932ComponentToUtf8(raw + 8, ext_len));
    return {std::move(base), std::move(ext)};
}

std::string raw83ToDisplayUtf8(const Raw83Name& raw11) {
    auto [base, ext] = raw83ToDisplayStemExt(raw11);
    if (base.empty() && ext.empty()) return {};
    return ext.empty() ? base : (base + "." + ext);
}

Raw83Name generateUniqueRaw83Name(
    const Raw83Name& desired_raw,
    bool is_dir,
    const std::set<Raw83Name>& existing_norm_raws
) {
    (void)is_dir;
    std::set<Raw83Name> norm_set;
    for (const auto& r : existing_norm_raws) {
        norm_set.insert(normalizeRaw83ForCompare(r));
    }

    const Raw83Name desired_norm = normalizeRaw83ForCompare(desired_raw);
    if (norm_set.find(desired_norm) == norm_set.end()) {
        Raw83Name out = desired_raw;
        if (out[0] == 0xE5u) out[0] = 0x05u;
        return out;
    }

    uint8_t raw_work[11];
    std::memcpy(raw_work, desired_raw.data(), 11);
    if (raw_work[0] == 0x05u) {
        raw_work[0] = 0xE5u;
    }

    size_t base_len = 8;
    while (base_len > 0 && raw_work[base_len - 1] == 0x20u) {
        --base_len;
    }
    std::vector<uint8_t> base_bytes(raw_work, raw_work + base_len);

    for (int num = 1; num < 10000; ++num) {
        std::string suffix = "_" + std::to_string(num);
        if (suffix.size() >= 8) break;
        const size_t max_prefix = 8 - suffix.size();
        auto prefix = truncateCp932Bytes(base_bytes, max_prefix);
        if (prefix.empty()) {
            prefix.push_back(static_cast<uint8_t>('F'));
        }
        Raw83Name cand{};
        cand.fill(static_cast<uint8_t>(' '));
        size_t pos = 0;
        for (uint8_t b : prefix) {
            if (pos < 8) cand[pos++] = b;
        }
        for (char ch : suffix) {
            if (pos < 8) cand[pos++] = static_cast<uint8_t>(ch);
        }
        cand[8] = raw_work[8];
        cand[9] = raw_work[9];
        cand[10] = raw_work[10];

        if (norm_set.find(normalizeRaw83ForCompare(cand)) == norm_set.end()) {
            if (cand[0] == 0xE5u) {
                cand[0] = 0x05u;
            }
            return cand;
        }
    }

    throw std::runtime_error(
        Raw2DDManager::I18n::tr("重複回避用の8.3ファイル名を生成できませんでした: ") + raw83ToDisplayUtf8(desired_raw)
    );
}

bool checkDosPathLimitRawChain(const std::vector<Raw83Name>& raw_chain) {
    if (raw_chain.empty()) {
        return true;
    }
    size_t dos_bytes = 3; // "A:\"
    for (size_t idx = 0; idx < raw_chain.size(); ++idx) {
        if (idx > 0) {
            dos_bytes += 1; // '\'
        }
        const auto& seg = raw_chain[idx];
        size_t base_len = 8;
        while (base_len > 0 && seg[base_len - 1] == 0x20u) {
            --base_len;
        }
        size_t ext_len = 3;
        while (ext_len > 0 && seg[8 + ext_len - 1] == 0x20u) {
            --ext_len;
        }
        dos_bytes += base_len;
        if (ext_len > 0) {
            dos_bytes += 1 + ext_len;
        }
    }
    return dos_bytes <= MAX_DOS_PATH_LEN;
}

bool checkDosPathLimitRawChain(const std::vector<Raw83Name>& parent_chain, const Raw83Name& leaf_raw) {
    std::vector<Raw83Name> full = parent_chain;
    full.push_back(leaf_raw);
    return checkDosPathLimitRawChain(full);
}

bool isWindowsReservedDeviceStem(const std::string& stem) {
    size_t a = 0;
    size_t b = stem.size();
    while (a < b && (stem[a] == ' ' || stem[a] == '\t' || stem[a] == '\r' || stem[a] == '\n')) {
        ++a;
    }
    while (b > a && (stem[b - 1] == ' ' || stem[b - 1] == '.' ||
                     stem[b - 1] == '\t' || stem[b - 1] == '\r' || stem[b - 1] == '\n')) {
        --b;
    }
    const size_t byte_len = b - a;
    if (byte_len < 3 || byte_len > 8) {
        return false;
    }
    uint32_t cps[7] = {};
    size_t cp_cnt = 0;
    size_t idx = a;
    while (idx < b) {
        if (cp_cnt >= 7) {
            return false;
        }
        const uint8_t b0 = static_cast<uint8_t>(stem[idx]);
        if (b0 < 0x80u) {
            cps[cp_cnt++] = b0;
            ++idx;
        } else if (b0 == 0xC2u && idx + 1 < b) {
            // Windows 予約デバイス名の上付き数字表記 (COM¹ / COM² / COM³ / LPT¹ / LPT² / LPT³)
            const uint8_t b1 = static_cast<uint8_t>(stem[idx + 1]);
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            cps[cp_cnt++] = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
            idx += 2;
        } else {
            return false;
        }
    }
    return isReservedDosDeviceCodepoints(cps, cp_cnt);
}

std::string sanitizeHostExtractName(const std::string& utf8_name) {
    auto isForbiddenHostChar = [](uint32_t c) -> bool {
        if (c < 0x20u || c == 0x7Fu || c == 0xFFFDu || c == '/') {
            return true;
        }
#if defined(_WIN32)
        return c == '\\' || c == ':' || c == '*' || c == '?' ||
               c == '"' || c == '<' || c == '>' || c == '|';
#elif defined(__APPLE__)
        return c == ':';
#else
        return false;
#endif
    };

    std::string out;
    out.reserve(utf8_name.size() + 2);
    size_t pos = 0;
    while (pos < utf8_name.size()) {
        uint32_t cp = decodeNextUtf8Codepoint(utf8_name, pos);
        if (cp >= 0xF700u && cp <= 0xF7FFu) {
            const uint8_t b = static_cast<uint8_t>(cp - 0xF700u);
            if (b >= 0xA1u && b <= 0xDFu) {
                cp = 0xFF61u + (b - 0xA1u);
            } else if (b >= 0x20u && b <= 0x7Eu) {
                cp = b;
            } else {
                out.push_back('_');
                continue;
            }
        }
        if (isForbiddenHostChar(cp)) {
            out.push_back('_');
        } else {
            appendUtf8Codepoint(out, cp);
        }
    }

#if defined(_WIN32)
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
#endif
    if (out.empty() || out == "." || out == "..") {
        return "EXTRACTED";
    }

#if defined(_WIN32)
    const size_t first_dot = out.find('.');
    const std::string first_stem = (first_dot == std::string::npos) ? out : out.substr(0, first_dot);
    const size_t last_dot = out.rfind('.');
    const std::string last_stem = (last_dot == std::string::npos) ? out : out.substr(0, last_dot);
    if (isWindowsReservedDeviceStem(first_stem) || isWindowsReservedDeviceStem(last_stem)) {
        out.insert(out.begin(), '_');
    }
#endif
    return out;
}

bool hasExtension(const std::string& path, const std::vector<std::string>& exts) {
    std::string lower = toLowerAscii(path);
    for (const auto& ext : exts) {
        std::string lext = toLowerAscii(ext);
        if (lower.size() >= lext.size() &&
            lower.compare(lower.size() - lext.size(), lext.size(), lext) == 0) {
            return true;
        }
    }
    return false;
}

namespace {

std::string extractSaveFilenameLeaf(const std::string& path) {
#if defined(_WIN32)
    const size_t sep = path.find_last_of("/\\");
    std::string sub = (sep == std::string::npos) ? path : path.substr(sep + 1);
    const bool is_ext_prefix_drive =
        (sep == 3) &&
        (path.rfind("\\\\?\\", 0) == 0 || path.rfind("\\\\.\\", 0) == 0 ||
         path.rfind("//?/", 0) == 0 || path.rfind("//./", 0) == 0);
    if ((sep == std::string::npos || is_ext_prefix_drive) &&
        sub.size() >= 2 &&
        std::isalpha(static_cast<unsigned char>(sub[0])) &&
        sub[1] == ':') {
        return sub.substr(2);
    }
    return sub;
#else
    const size_t sep = path.rfind('/');
    return (sep == std::string::npos) ? path : path.substr(sep + 1);
#endif
}

bool containsForbiddenSaveFilenameChar(const std::string& leaf) {
    for (unsigned char uc : leaf) {
        if (uc < 0x20u || uc == 0x7Fu || uc == '/') {
            return true;
        }
#if defined(_WIN32)
        if (uc == ':' || uc == '*' || uc == '?' || uc == '"' ||
            uc == '<' || uc == '>' || uc == '|' || uc == '\\') {
            return true;
        }
#elif defined(__APPLE__)
        if (uc == ':') {
            return true;
        }
#endif
    }
    return false;
}

const char* invalidSaveFilenameErrorMessage() {
#if defined(_WIN32)
    return Raw2DDManager::I18n::tr("保存ファイル名が不正です（空のファイル名、または使用できない文字 : * ? \" < > | が含まれています）: ");
#elif defined(__APPLE__)
    return Raw2DDManager::I18n::tr("保存ファイル名が不正です（空のファイル名、または使用できない文字 / : が含まれています）: ");
#else
    return Raw2DDManager::I18n::tr("保存ファイル名が不正です（空のファイル名、または制御文字が含まれています）: ");
#endif
}

} // namespace

std::string getLowerFileExtension(const std::string& path) {
    const std::string fname = extractSaveFilenameLeaf(path);
    size_t dot = fname.rfind('.');
    if (dot == std::string::npos) return "";
    return toLowerAscii(fname.substr(dot));
}

bool isRejectedArchiveExtension(const std::string& path) {
    return hasExtension(path, rejectedArchiveExts());
}

bool isAbeExtension(const std::string& path) {
    return hasExtension(path, abeExts());
}

bool isUnsupported2hdAbaExtension(const std::string& path) {
    return hasExtension(path, unsupported2hdAbaExts());
}

std::string normalizeAndValidateSavePath(const std::string& path, const std::string& required_ext) {
    std::string trimmed = trimAscii(path);
    if (trimmed.empty()) return "";

    for (unsigned char uc : trimmed) {
        if (uc < 0x20u || uc == 0x7Fu) {
            throw std::runtime_error(std::string(invalidSaveFilenameErrorMessage()) + trimmed);
        }
    }

    const std::string raw_leaf = extractSaveFilenameLeaf(trimmed);
    if (raw_leaf.empty() || raw_leaf == "." || raw_leaf == ".." ||
        containsForbiddenSaveFilenameChar(raw_leaf)) {
        throw std::runtime_error(
            std::string(invalidSaveFilenameErrorMessage()) + (raw_leaf.empty() ? trimmed : raw_leaf)
        );
    }

    if (isRejectedArchiveExtension(trimmed)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("保存先に汎用圧縮アーカイブ拡張子（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は指定できません。\n専用拡張子 ") +
            required_ext + Raw2DDManager::I18n::tr(" を指定してください。")
        );
    }
    if (isUnsupported2hdAbaExtension(trimmed)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("保存先に 2HD 用の全ブロックアーカイブ拡張子（.aba）は指定できません。\n専用拡張子 ") +
            required_ext + Raw2DDManager::I18n::tr(" を指定してください。")
        );
    }
    std::string req_low = toLowerAscii(required_ext);
    std::string cur_ext = getLowerFileExtension(trimmed);
    std::string final_path = trimmed;
    if (cur_ext.empty()) {
        final_path = trimmed + required_ext;
    } else if (cur_ext != req_low) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("保存ファイルの拡張子が不正です。この操作で保存可能な形式は ") +
            required_ext + Raw2DDManager::I18n::tr(" のみです: ") + cur_ext
        );
    }

    const std::string final_fname = extractSaveFilenameLeaf(final_path);
    const size_t last_dot = final_fname.rfind('.');
    const std::string last_stem = (last_dot == std::string::npos) ? final_fname : final_fname.substr(0, last_dot);

    std::string stem_check = trimAscii(last_stem);
#if defined(_WIN32)
    while (!stem_check.empty() && (stem_check.back() == '.' || stem_check.back() == ' ')) {
        stem_check.pop_back();
    }
#endif
    if (final_fname.empty() || final_fname == "." || final_fname == ".." ||
        stem_check.empty() || containsForbiddenSaveFilenameChar(final_fname)) {
        throw std::runtime_error(
            std::string(invalidSaveFilenameErrorMessage()) + (final_fname.empty() ? final_path : final_fname)
        );
    }

#if defined(_WIN32)
    const size_t first_dot = final_fname.find('.');
    const std::string first_stem = (first_dot == std::string::npos) ? final_fname : final_fname.substr(0, first_dot);
    if (isWindowsReservedDeviceStem(first_stem) || isWindowsReservedDeviceStem(last_stem)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("保存ファイル名にOS予約デバイス名（CON / PRN / AUX / NUL / COM1〜9 / LPT1〜9 等）は指定できません: ") +
            final_fname
        );
    }
#endif
    return final_path;
}

int estimateWriteSeconds(int affected_blocks, bool is_accurate_two_pass) {
    if (affected_blocks <= 0) {
        return 3;
    }
    int effective_blocks = is_accurate_two_pass ? (affected_blocks * 2) : affected_blocks;
    double raw_sec = (static_cast<double>(effective_blocks) * 1.0) / 10.0;
    return static_cast<int>(std::ceil(raw_sec * 1.15)) + 2;
}

std::string formatDurationText(int seconds) {
    if (seconds < 60) {
        return Raw2DDManager::I18n::tr("約 ") + std::to_string(seconds) + Raw2DDManager::I18n::tr(" 秒");
    }
    int mins = seconds / 60;
    int secs = seconds % 60;
    if (secs == 0) {
        return Raw2DDManager::I18n::tr("約 ") + std::to_string(mins) + Raw2DDManager::I18n::tr(" 分");
    }
    return Raw2DDManager::I18n::tr("約 ") + std::to_string(mins) + Raw2DDManager::I18n::tr(" 分 ") + std::to_string(secs) + Raw2DDManager::I18n::tr(" 秒");
}

static bool hasBootJumpInstruction(const uint8_t* bs, size_t len) {
    if (len < 3) return false;
    if (bs[0] == 0xEBu || bs[0] == 0xE9u) return true;
    if (bs[0] == 0x90u && bs[1] == 0xEBu) return true;
    return false;
}

static bool isNonBootHangJumpStub(const uint8_t* bs, size_t len) {
    if (len < 3) return false;
    if (bs[0] == 0xEBu && bs[1] == 0xFEu) return true;
    if (bs[0] == 0x90u && bs[1] == 0xEBu && (bs[2] == 0xFEu || bs[2] == 0xFDu)) return true;
    if (bs[0] == 0xE9u && static_cast<int16_t>(readLe16(&bs[1])) == -3) return true;
    return false;
}

static size_t computeBootJumpHeaderEnd(const uint8_t* bs, size_t len) {
    if (len < 3 || isNonBootHangJumpStub(bs, len)) return 0;
    if (bs[0] == 0xEBu) {
        const int8_t disp = static_cast<int8_t>(bs[1]);
        if (disp >= 0 && static_cast<size_t>(2 + disp) <= len) {
            return static_cast<size_t>(2 + disp);
        }
    } else if (bs[0] == 0x90u && bs[1] == 0xEBu) {
        const int8_t disp = static_cast<int8_t>(bs[2]);
        if (disp >= 0 && static_cast<size_t>(3 + disp) <= len) {
            return static_cast<size_t>(3 + disp);
        }
    } else if (bs[0] == 0xE9u) {
        const int16_t disp16 = static_cast<int16_t>(readLe16(&bs[1]));
        const int32_t target = 3 + static_cast<int32_t>(disp16);
        if (target >= 3 && static_cast<size_t>(target) <= len) {
            return static_cast<size_t>(target);
        }
    }
    return 0;
}

bool hasExtendedBpb29(const std::vector<uint8_t>& data) {
    if (data.size() < 62) return false;
    if (data[38] != 0x29u) return false;
    const size_t hdr_end = computeBootJumpHeaderEnd(data.data(), std::min<size_t>(data.size(), 512));
    if (hdr_end < 62) {
        if (hdr_end == 0 && !hasBootJumpInstruction(data.data(), data.size()) &&
            std::memcmp(&data[54], "FAT", 3) == 0) {
            return true;
        }
        return false;
    }
    if (std::memcmp(&data[54], "FAT", 3) == 0) return true;
    const uint8_t drv = data[36];
    const bool valid_drv = (drv <= 0x03u) ||
                           (drv >= 0x70u && drv <= 0x73u) ||
                           (drv >= 0x80u && drv <= 0x83u) ||
                           (drv >= 0x90u && drv <= 0x93u);
    return valid_drv && (data[37] <= 0x03u);
}

bool isGenericFat12Block(const std::vector<uint8_t>& data) {
    if (data.size() < 512) {
        return false;
    }
    uint16_t bps = readLe16(&data[11]);
    uint8_t spc = data[13];
    uint16_t res_sec = readLe16(&data[14]);
    uint8_t num_fats = data[16];
    uint16_t root_entries = readLe16(&data[17]);
    uint16_t tot_sec16 = readLe16(&data[19]);
    uint32_t tot_sec32 = hasExtendedBpb29(data) ? readLe32(&data[32]) : 0u;
    uint32_t tot_sec = (tot_sec16 != 0) ? tot_sec16 : tot_sec32;
    uint8_t media = data[21];
    uint16_t fat_sec = readLe16(&data[22]);

    if (bps != 256 && bps != 512 && bps != 1024) return false;
    if (spc != 1 && spc != 2 && spc != 4 && spc != 8) return false;
    if (res_sec < 1 || res_sec > 32) return false;
    if (num_fats != 1 && num_fats != 2) return false;
    if (root_entries == 0 || root_entries > 512) return false;
    if (fat_sec < 1 || fat_sec > 32) return false;
    if (tot_sec < 320 || tot_sec > 5760) return false;
    if (media < 0xF0) return false;

    const uint64_t root_sec64 = (static_cast<uint64_t>(root_entries) * 32ULL + bps - 1ULL) / bps;
    const uint64_t data_start_sec64 = static_cast<uint64_t>(res_sec) +
                                      static_cast<uint64_t>(num_fats) * static_cast<uint64_t>(fat_sec) +
                                      root_sec64;
    if (static_cast<uint64_t>(tot_sec) <= data_start_sec64) return false;
    const uint64_t total_clusters64 = (static_cast<uint64_t>(tot_sec) - data_start_sec64) / spc;
    if (total_clusters64 == 0 || total_clusters64 > 4084ULL) return false;
    const uint64_t fat_bytes64 = static_cast<uint64_t>(fat_sec) * static_cast<uint64_t>(bps);
    const uint64_t required_fat_bytes64 = ((total_clusters64 + 2ULL) * 3ULL + 1ULL) / 2ULL;
    if (fat_bytes64 < required_fat_bytes64) return false;

    size_t fat1_off = static_cast<size_t>(res_sec) * bps;
    if (data.size() >= fat1_off + 3) {
        if (data[fat1_off] == media && data[fat1_off + 1] == 0xFF && data[fat1_off + 2] == 0xFF) {
            return true;
        }
    }

    if ((data[510] == 0x55 && data[511] == 0xAA) || hasBootJumpInstruction(data.data(), data.size())) {
        return true;
    }
    return false;
}

std::string detectBlockMode(const std::vector<uint8_t>& data) {
    if (data.size() < 36 || !isGenericFat12Block(data)) {
        return "UNKNOWN_IPL";
    }
    uint16_t bps = readLe16(&data[11]);
    if (bps != 512 && bps != 1024) {
        return "UNKNOWN_IPL";
    }
    uint16_t tot_sec16 = readLe16(&data[19]);
    uint32_t tot_sec32 = hasExtendedBpb29(data) ? readLe32(&data[32]) : 0u;
    uint32_t tot_sec = (tot_sec16 != 0) ? tot_sec16 : tot_sec32;
    uint16_t spt = readLe16(&data[24]);
    uint8_t media = data[21];

    if (bps == 1024 && (tot_sec == 1232 || (tot_sec >= 1200 && tot_sec <= 1280 && spt == 8 && media == 0xFE))) {
        return "PC98_2HD";
    }
    if (bps == 512 && (tot_sec == 2880 || (tot_sec > 2880 && tot_sec <= 2952 && spt == 18 && media == 0xF0))) {
        return "WIN_2HD";
    }
    if (bps == 512 && (tot_sec == 1280 || (tot_sec >= 1264 && tot_sec <= 1312 && spt == 8 && (media == 0xFE || media == 0xFB)))) {
        return "PC98_2DD";
    }
    if (bps == 512 && (tot_sec == 1440 || (tot_sec >= 1422 && tot_sec <= 1476 && spt == 9 && (media == 0xF9 || media == 0xF0)))) {
        return "WIN_2DD";
    }
    return "UNKNOWN_IPL";
}

std::string formatModeToDisplay(const std::string& mode) {
    if (mode == "WIN_2HD")     return "Win/DOS 2HD (1.44M)";
    if (mode == "WIN_2DD")     return "Win/DOS 2DD (720K)";
    if (mode == "PC98_2HD")    return "PC98 2HD (1.25M)";
    if (mode == "PC98_2DD")    return "PC98 2DD (640K)";
    if (mode == "UNKNOWN_IPL") return Raw2DDManager::I18n::tr("非標準/IPL");
    return "Win/DOS 2DD (720K)";
}

bool is2hdBlockMode(const std::string& mode) {
    return mode == "WIN_2HD" || mode == "PC98_2HD";
}

std::vector<uint8_t> validateAndNormalize2ddSlotBytes(const std::vector<uint8_t>& raw_bytes) {
    if (raw_bytes.empty()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("空のイメージファイルです。"));
    }
    if (raw_bytes.size() < 512) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("イメージファイルが最小セクタサイズ (512 Bytes) 未満のため破損しています。")
        );
    }

    const std::string mode = detectBlockMode(raw_bytes);
    if (is2hdBlockMode(mode)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("2HD規格 (") + formatModeToDisplay(mode) +
            Raw2DDManager::I18n::trS(") のディスクイメージは 2DD モードでは使用できません。")
        );
    }
    if (isGenericFat12Block(raw_bytes)) {
        const uint16_t bps = readLe16(&raw_bytes[11]);
        const uint16_t tot_sec16 = readLe16(&raw_bytes[19]);
        const uint32_t tot_sec32 = hasExtendedBpb29(raw_bytes) ? readLe32(&raw_bytes[32]) : 0u;
        const uint32_t tot_sec = (tot_sec16 != 0) ? tot_sec16 : tot_sec32;
        const uint64_t bpb_bytes64 = static_cast<uint64_t>(tot_sec) * static_cast<uint64_t>(bps);
        if (bpb_bytes64 == 0 || bpb_bytes64 > SLOT_DATA_MAX_SIZE) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("BPBの論理ボリュームサイズがスロットバッファ上限を超えています（規格不一致または破損イメージ）。")
            );
        }
        const size_t bpb_bytes = static_cast<size_t>(bpb_bytes64);
        if (raw_bytes.size() < bpb_bytes) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("イメージファイルがBPB論理サイズより小さく途中で切れている（破損イメージ）ため読み込めません (ファイル: ") +
                std::to_string(raw_bytes.size()) + " Bytes / " +
                Raw2DDManager::I18n::trS("BPB規定: ") + std::to_string(bpb_bytes) + Raw2DDManager::I18n::trS(" Bytes)。")
            );
        }
        if (raw_bytes.size() > bpb_bytes) {
            if (isBlankOvertrackPadding(raw_bytes.data() + bpb_bytes, raw_bytes.size() - bpb_bytes)) {
                std::vector<uint8_t> out(raw_bytes.begin(), raw_bytes.begin() + static_cast<std::ptrdiff_t>(bpb_bytes));
                out.resize(SLOT_DATA_MAX_SIZE, 0x00);
                return out;
            }
            if (raw_bytes.size() > SLOT_DATA_MAX_SIZE) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("イメージサイズがスロット上限 (") + std::to_string(SLOT_DATA_MAX_SIZE) +
                    Raw2DDManager::I18n::trS(" Bytes) を超えています: ") + std::to_string(raw_bytes.size()) + " Bytes"
                );
            }
        }
    }
    if (raw_bytes.size() > SLOT_DATA_MAX_SIZE) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("イメージサイズがスロット上限 (") + std::to_string(SLOT_DATA_MAX_SIZE) +
            Raw2DDManager::I18n::trS(" Bytes) を超えています: ") + std::to_string(raw_bytes.size()) + " Bytes"
        );
    }
    std::vector<uint8_t> out = raw_bytes;
    out.resize(SLOT_DATA_MAX_SIZE, 0x00);
    return out;
}

std::string decodeCp932VolumeLabelField(const uint8_t* ptr, size_t len) {
    uint8_t raw[11] = {};
    const size_t n = std::min<size_t>(len, 11);
    std::memcpy(raw, ptr, n);
    if (n > 0 && raw[0] == 0x05u) {
        raw[0] = 0xE5u;
    }
    size_t end = n;
    while (end > 0 && raw[end - 1] == 0x20u) {
        --end;
    }
    if (end == 0) {
        return {};
    }
    return unescapePuaForDisplay(cp932ComponentToUtf8(raw, end));
}

static std::string sanitizeVolumeLabel(const std::string& input) {
    std::string up = toUpperAscii(input);
    std::string filtered;
    for (unsigned char c : up) {
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == ' ' || c == '-') {
            filtered.push_back(static_cast<char>(c));
        }
    }
    if (filtered.size() > 11) {
        filtered.resize(11);
    }
    return trimAscii(filtered);
}

namespace {

struct SourceVolumeLabelEntry {
    Raw83Name raw_name{};
    uint16_t wrt_time = 0;
    uint16_t wrt_date = 0;
};

std::optional<SourceVolumeLabelEntry> extractSourceVolumeLabelEntry(const std::vector<uint8_t>& raw_bytes) {
    if (raw_bytes.size() < 54) return std::nullopt;
    uint16_t bps = readLe16(&raw_bytes[11]);
    if (bps != 512 && bps != 1024) return std::nullopt;
    uint16_t res_sec = readLe16(&raw_bytes[14]);
    uint8_t num_fats = raw_bytes[16];
    uint16_t fat_sec = readLe16(&raw_bytes[22]);
    uint16_t max_entries = readLe16(&raw_bytes[17]);
    if (res_sec == 0 || num_fats == 0 || fat_sec == 0 || max_entries == 0) return std::nullopt;

    size_t root_offset = static_cast<size_t>(res_sec + static_cast<size_t>(num_fats) * fat_sec) * bps;
    for (uint16_t i = 0; i < max_entries; ++i) {
        size_t off = root_offset + static_cast<size_t>(i) * 32;
        if (off + 32 > raw_bytes.size()) break;
        uint8_t b0 = raw_bytes[off];
        if (b0 == 0x00) break;
        if (b0 == 0xE5) continue;
        if (isFatVolumeLabelAttr(raw_bytes[off + 11])) {
            SourceVolumeLabelEntry ent{};
            std::memcpy(ent.raw_name.data(), &raw_bytes[off], 11);
            ent.wrt_time = readLe16(&raw_bytes[off + 22]);
            ent.wrt_date = readLe16(&raw_bytes[off + 24]);
            return ent;
        }
    }
    return std::nullopt;
}

bool isBootSystemRootFile(const DirEntry& ent) {
    if (ent.is_dir) return false;
    if ((ent.attr & 0x06u) != 0) return true;
    const std::string up = toUpperAscii(raw83ToDisplayUtf8(ent.raw_name));
    if (up == "IO.SYS" || up == "MSDOS.SYS" || up == "IBMBIO.COM" || up == "IBMDOS.COM" ||
        up == "KERNEL.SYS" || up == "COMMAND.COM" || up == "FDCONFIG.SYS" ||
        up == "CONFIG.SYS" || up == "AUTOEXEC.BAT") {
        return true;
    }
    if (up.size() > 4 && up.compare(up.size() - 4, 4, ".SYS") == 0) {
        return true;
    }
    return false;
}

} // namespace

std::vector<uint8_t> convertOrNormalizeImageTo2ddSlotBytes(
    const std::vector<uint8_t>& raw_bytes,
    bool* converted_out,
    std::string* target_mode_out
) {
    if (converted_out) *converted_out = false;
    if (target_mode_out) target_mode_out->clear();

    if (raw_bytes.empty()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("空のイメージファイルです。"));
    }
    if (raw_bytes.size() < 512) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("イメージファイルが最小セクタサイズ (512 Bytes) 未満のため破損しています。")
        );
    }

    const std::string initial_mode = detectBlockMode(raw_bytes);
    if (initial_mode == "WIN_2DD" || initial_mode == "PC98_2DD") {
        if (target_mode_out) *target_mode_out = initial_mode;
        return validateAndNormalize2ddSlotBytes(raw_bytes);
    }

    if (initial_mode == "UNKNOWN_IPL") {
        if (isGenericFat12Block(raw_bytes)) {
            const uint16_t bps = readLe16(&raw_bytes[11]);
            const uint16_t tot16 = readLe16(&raw_bytes[19]);
            const uint32_t tot32 = hasExtendedBpb29(raw_bytes) ? readLe32(&raw_bytes[32]) : 0u;
            const uint32_t tot_sec = (tot16 != 0) ? tot16 : tot32;
            const uint64_t bpb_bytes64 = static_cast<uint64_t>(tot_sec) * static_cast<uint64_t>(bps);
            if (bpb_bytes64 == 0 || bpb_bytes64 > SLOT_DATA_MAX_SIZE) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("未対応のFAT12フォーマット規格（BPB論理サイズ: ") +
                    std::to_string(bpb_bytes64) +
                    Raw2DDManager::I18n::trS(" Bytes）のため、2DD モードでは取り込めません（自動変換対象は 1.44MB / 1.25MB 標準2HDのみです）。")
                );
            }
            auto out = validateAndNormalize2ddSlotBytes(raw_bytes);
            if (target_mode_out) *target_mode_out = detectBlockMode(out);
            return out;
        }
        if (raw_bytes.size() <= SLOT_DATA_MAX_SIZE) {
            if (target_mode_out) *target_mode_out = "UNKNOWN_IPL";
            std::vector<uint8_t> out = raw_bytes;
            out.resize(SLOT_DATA_MAX_SIZE, 0x00);
            return out;
        }
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("非標準/独自IPLイメージのサイズが 2DD 上限 (720KB) を超えているため取り込めません。")
        );
    }

    const std::vector<uint8_t>* work_ptr = &raw_bytes;
    std::vector<uint8_t> trimmed_2hd;
    {
        const uint16_t bps = readLe16(&raw_bytes[11]);
        const uint16_t tot16 = readLe16(&raw_bytes[19]);
        const uint32_t tot32 = hasExtendedBpb29(raw_bytes) ? readLe32(&raw_bytes[32]) : 0u;
        const uint32_t tot_sec = (tot16 != 0) ? tot16 : tot32;
        const uint64_t bpb_bytes64 = static_cast<uint64_t>(tot_sec) * static_cast<uint64_t>(bps);
        if (bpb_bytes64 < 512 || bpb_bytes64 > MAX_CONVERTIBLE_2HD_IMAGE_BYTES) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("2HD変換対象イメージのサイズが上限 (") + std::to_string(MAX_CONVERTIBLE_2HD_IMAGE_BYTES) +
                Raw2DDManager::I18n::trS(" Bytes) を超えています: ") + std::to_string(bpb_bytes64) + " Bytes"
            );
        }
        const size_t bpb_bytes = static_cast<size_t>(bpb_bytes64);
        if (raw_bytes.size() < bpb_bytes) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("イメージファイルがBPB論理サイズより小さく途中で切れている（破損イメージ）ため読み込めません (ファイル: ") +
                std::to_string(raw_bytes.size()) + " Bytes / " +
                Raw2DDManager::I18n::trS("BPB規定: ") + std::to_string(bpb_bytes) + Raw2DDManager::I18n::trS(" Bytes)。")
            );
        }
        if (raw_bytes.size() > bpb_bytes) {
            if (isBlankOvertrackPadding(raw_bytes.data() + bpb_bytes, raw_bytes.size() - bpb_bytes)) {
                trimmed_2hd.assign(raw_bytes.begin(), raw_bytes.begin() + static_cast<std::ptrdiff_t>(bpb_bytes));
                work_ptr = &trimmed_2hd;
            } else {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("2HDイメージのBPB論理サイズ以降のオーバートラック領域に非空データが存在するため、2DDへは変換できません (ファイル: ") +
                    std::to_string(raw_bytes.size()) + " Bytes / " +
                    Raw2DDManager::I18n::trS("BPB規定: ") + std::to_string(bpb_bytes) + Raw2DDManager::I18n::trS(" Bytes)。")
                );
            }
        }
    }

    const std::vector<uint8_t>& work_bytes = *work_ptr;
    const std::string src_mode = detectBlockMode(work_bytes);

    auto src_fat = PureFat12Image::fromBytes(work_bytes, MAX_CONVERTIBLE_2HD_IMAGE_BYTES);
    const uint16_t src_bps = readLe16(&work_bytes[11]);

    if (hasBootJumpInstruction(work_bytes.data(), 512) && !isNonBootHangJumpStub(work_bytes.data(), 512)) {
        const size_t jmp_target = computeBootJumpHeaderEnd(work_bytes.data(), 512);
        if (jmp_target < 28) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("2HDブートセクタのBPB領域内に特殊IPL機械語が存在するため、2DDへは変換できません。")
            );
        }
    }

    if (src_mode == "PC98_2HD" || src_bps == 1024) {
        if (work_bytes.size() < 1024) {
            throw std::runtime_error(Raw2DDManager::I18n::trS("FAT12 イメージサイズが不正です。"));
        }
        auto isUniformByte = [&](uint8_t fill) -> bool {
            for (size_t i = 512; i <= 1021; ++i) {
                if (work_bytes[i] != fill) return false;
            }
            return true;
        };
        if (!isUniformByte(0x00u) && !isUniformByte(0xE5u) && !isUniformByte(0xF6u) && !isUniformByte(0xFFu)) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("PC-98 2HD ブートセクタ後半 (512〜1023 バイト領域) に機械語または固有データが存在するため、512B/セクタの 2DD へは変換できません。")
            );
        }
    }

    const bool to_pc98_2dd = (src_mode == "PC98_2HD");
    const std::string dst_mode = to_pc98_2dd ? "PC98_2DD" : "WIN_2DD";
    const uint16_t dst_bps = 512;
    const uint8_t  dst_spc = 2;
    const uint16_t dst_res_sec = 1;
    const uint8_t  dst_num_fats = 2;
    const uint16_t dst_root_entries = 112;
    const uint16_t dst_tot_sec = to_pc98_2dd ? 1280 : 1440;
    const uint8_t  dst_media = to_pc98_2dd ? 0xFEu : 0xF9u;
    const uint16_t dst_fat_sec = to_pc98_2dd ? 2 : 3;
    const uint16_t dst_spt = to_pc98_2dd ? 8 : 9;
    const uint16_t dst_heads = 2;
    const size_t   max_dst_clusters = to_pc98_2dd ? 634 : 713;
    const size_t   src_2dd_region_bytes = to_pc98_2dd ? FORMAT_PC98_2DD_SIZE : FORMAT_WIN_2DD_SIZE;
    const size_t   src_cluster_bytes = src_fat->clusterSize();

    const auto src_vol_label = extractSourceVolumeLabelEntry(work_bytes);
    const bool has_vol_label = src_vol_label.has_value();

    const auto root_entries = src_fat->listDirEntries(0);
    const size_t required_root_slots = root_entries.size() + (has_vol_label ? 1u : 0u);
    if (required_root_slots >= dst_root_entries) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("ルートディレクトリのアイテム数が 2DD 安全上限 (112件未満) を超えているため変換できません。")
        );
    }

    for (uint16_t c = 2; c <= src_fat->maxCluster(); ++c) {
        const size_t c_end = src_fat->clusterToOffset(c) + src_cluster_bytes;
        if (c_end > src_2dd_region_bytes && src_fat->getFatEntry(c) != 0x000u) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("2HDイメージ内の使用セクタ位置が 2DD 領域境界 (720KB / 640KB 未満) を超えているため変換できません。")
            );
        }
    }

    size_t total_needed_clusters = 0;
    std::set<uint16_t> visited_dirs;
    std::function<void(uint16_t, const std::string&, const std::vector<Raw83Name>&, int)> scanTree =
        [&](uint16_t dir_cluster, const std::string& base_path, const std::vector<Raw83Name>& parent_chain, int depth) {
            if (depth > MAX_FAT_DIR_DEPTH) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。")
                );
            }
            if (dir_cluster != 0) {
                const auto dir_chain = src_fat->getClusterChain(dir_cluster);
                if (dir_chain.empty()) {
                    throw std::runtime_error(Raw2DDManager::I18n::trS("サブディレクトリのクラスタチェーンが不正です。"));
                }
                for (uint16_t c : dir_chain) {
                    if (src_fat->clusterToOffset(c) + src_cluster_bytes > src_2dd_region_bytes) {
                        throw std::runtime_error(
                            Raw2DDManager::I18n::trS("2HDイメージ内の使用セクタ位置が 2DD 領域境界 (720KB / 640KB 未満) を超えているため変換できません。")
                        );
                    }
                }
            }

            const auto entries = (dir_cluster == 0) ? root_entries : src_fat->listDirEntries(dir_cluster);
            if (dir_cluster != 0) {
                const size_t sub_bytes = (entries.size() + 2u) * 32u;
                const size_t dir_clusters = std::max<size_t>(1u, (sub_bytes + 1023u) / 1024u);
                total_needed_clusters += dir_clusters;
            }
            for (const auto& ent : entries) {
                const std::string disp_name = raw83ToDisplayUtf8(ent.raw_name);
                const std::string full_disp = (base_path == "/") ? ("/" + disp_name) : (base_path + "/" + disp_name);
                if (!checkDosPathLimitRawChain(parent_chain, ent.raw_name)) {
                    throw std::runtime_error(
                        Raw2DDManager::I18n::trS("MS-DOSパス最大長(") + std::to_string(MAX_DOS_PATH_LEN) +
                        Raw2DDManager::I18n::trS("文字)を超過します: ") + full_disp
                    );
                }
                if (ent.is_dir) {
                    if (ent.start_cluster < 2 || ent.start_cluster > src_fat->maxCluster() ||
                        visited_dirs.count(ent.start_cluster) > 0) {
                        throw std::runtime_error(Raw2DDManager::I18n::trS("サブディレクトリのクラスタチェーンが不正です。"));
                    }
                    visited_dirs.insert(ent.start_cluster);
                    std::vector<Raw83Name> next_chain = parent_chain;
                    next_chain.push_back(ent.raw_name);
                    scanTree(ent.start_cluster, full_disp, next_chain, depth + 1);
                } else {
                    if (ent.size > 0) {
                        if (ent.start_cluster < 2 || ent.start_cluster > src_fat->maxCluster()) {
                            throw std::runtime_error(Raw2DDManager::I18n::trS("不正なFAT12クラスタ番号が参照されました。"));
                        }
                        const auto f_chain = src_fat->getClusterChain(ent.start_cluster);
                        if (f_chain.size() * src_cluster_bytes < static_cast<size_t>(ent.size)) {
                            throw std::runtime_error(Raw2DDManager::I18n::trS("FAT12 クラスタ数が有効範囲外です。"));
                        }
                        for (uint16_t c : f_chain) {
                            if (src_fat->clusterToOffset(c) + src_cluster_bytes > src_2dd_region_bytes) {
                                throw std::runtime_error(
                                    Raw2DDManager::I18n::trS("2HDイメージ内の使用セクタ位置が 2DD 領域境界 (720KB / 640KB 未満) を超えているため変換できません。")
                                );
                            }
                        }
                    }
                    const size_t file_clusters = (ent.size == 0) ? 0u : ((static_cast<size_t>(ent.size) + 1023u) / 1024u);
                    total_needed_clusters += file_clusters;
                }
            }
        };
    scanTree(0, "/", {}, 0);

    if (total_needed_clusters >= max_dst_clusters) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("2HDイメージ内のデータ使用量が 2DD 安全容量上限（2DD容量未満）を超えているため変換できません (必要: ") +
            std::to_string(total_needed_clusters) + "KB / " +
            Raw2DDManager::I18n::trS("上限: ") + std::to_string(max_dst_clusters - 1) + Raw2DDManager::I18n::trS("KB)。")
        );
    }

    std::vector<uint8_t> bs(work_bytes.begin(), work_bytes.begin() + 512);
    const bool src_has_ext29 = hasExtendedBpb29(work_bytes);

    writeLe16(&bs[11], dst_bps);
    bs[13] = dst_spc;
    writeLe16(&bs[14], dst_res_sec);
    bs[16] = dst_num_fats;
    writeLe16(&bs[17], dst_root_entries);
    writeLe16(&bs[19], dst_tot_sec);
    bs[21] = dst_media;
    writeLe16(&bs[22], dst_fat_sec);
    writeLe16(&bs[24], dst_spt);
    writeLe16(&bs[26], dst_heads);

    if (src_has_ext29) {
        writeLe32(&bs[28], 0);
        writeLe32(&bs[32], 0);
        bs[36] = 0x00;
        if (has_vol_label) {
            uint8_t bpb_lbl[11];
            std::memcpy(bpb_lbl, src_vol_label->raw_name.data(), 11);
            if (bpb_lbl[0] == 0x05u) bpb_lbl[0] = 0xE5u;
            std::memcpy(&bs[43], bpb_lbl, 11);
        } else {
            std::memcpy(&bs[43], "NO NAME    ", 11);
        }
        std::memcpy(&bs[54], "FAT12   ", 8);
    } else {
        const size_t hdr_end = computeBootJumpHeaderEnd(bs.data(), bs.size());
        if (hdr_end == 0 || hdr_end >= 30) {
            writeLe16(&bs[28], 0);
        }
    }

    const bool had_55aa_510 = (work_bytes[510] == 0x55u && work_bytes[511] == 0xAAu);
    const bool had_55aa_1022 = (work_bytes.size() >= 1024 && work_bytes[1022] == 0x55u && work_bytes[1023] == 0xAAu);
    if (!to_pc98_2dd) {
        if (hasBootJumpInstruction(bs.data(), bs.size()) || had_55aa_510 || had_55aa_1022) {
            bs[510] = 0x55u;
            bs[511] = 0xAAu;
        }
    } else {
        if (had_55aa_510 || (had_55aa_1022 && bs[510] == 0x00u && bs[511] == 0x00u)) {
            bs[510] = 0x55u;
            bs[511] = 0xAAu;
        }
    }

    std::vector<uint8_t> dst_buf(SLOT_DATA_MAX_SIZE, 0x00);
    std::copy(bs.begin(), bs.end(), dst_buf.begin());

    const size_t fat1_off = static_cast<size_t>(dst_res_sec) * dst_bps;
    const size_t fat2_off = static_cast<size_t>(dst_res_sec + dst_fat_sec) * dst_bps;
    dst_buf[fat1_off] = dst_media; dst_buf[fat1_off + 1] = 0xFFu; dst_buf[fat1_off + 2] = 0xFFu;
    dst_buf[fat2_off] = dst_media; dst_buf[fat2_off + 1] = 0xFFu; dst_buf[fat2_off + 2] = 0xFFu;

    auto dst_fat = PureFat12Image::fromBytes(dst_buf, SLOT_DATA_MAX_SIZE);

    std::vector<DirEntry> sys_root_files;
    std::vector<DirEntry> normal_root_entries;
    for (const auto& ent : root_entries) {
        if (isBootSystemRootFile(ent)) {
            sys_root_files.push_back(ent);
        } else {
            normal_root_entries.push_back(ent);
        }
    }

    for (const auto& ent : sys_root_files) {
        const auto fdata = src_fat->readFileFromEntry(ent);
        dst_fat->writeFileInCluster(0, ent.name, fdata, ent.attr, std::make_pair(ent.wrt_time, ent.wrt_date), ent.raw_name);
    }

    if (has_vol_label) {
        auto& db = dst_fat->buffer();
        const size_t dst_root_off = static_cast<size_t>(dst_res_sec + static_cast<size_t>(dst_num_fats) * dst_fat_sec) * dst_bps;
        uint16_t lbl_time = src_vol_label->wrt_time;
        uint16_t lbl_date = src_vol_label->wrt_date;
        if (lbl_time == 0 && lbl_date == 0) {
            std::tie(lbl_time, lbl_date) = encodeCurrentDosDateTime();
        }
        for (uint16_t i = 0; i < dst_root_entries; ++i) {
            const size_t off = dst_root_off + static_cast<size_t>(i) * 32;
            if (off + 32 <= db.size() && (db[off] == 0x00u || db[off] == 0xE5u)) {
                std::fill(db.begin() + static_cast<std::ptrdiff_t>(off),
                          db.begin() + static_cast<std::ptrdiff_t>(off + 32), 0x00u);
                std::memcpy(&db[off], src_vol_label->raw_name.data(), 11);
                if (db[off] == 0xE5u) db[off] = 0x05u;
                db[off + 11] = 0x08u;
                writeLe16(&db[off + 22], lbl_time);
                writeLe16(&db[off + 24], lbl_date);
                writeLe16(&db[off + 26], 0);
                writeLe32(&db[off + 28], 0);
                break;
            }
        }
    }

    std::function<void(const DirEntry&, uint16_t)> copyEntryRecursive =
        [&](const DirEntry& ent, uint16_t dst_parent_cluster) {
            const auto dt = std::make_pair(ent.wrt_time, ent.wrt_date);
            if (ent.is_dir) {
                const uint16_t new_sub_cluster = dst_fat->makeDirInCluster(
                    dst_parent_cluster, ent.name, ent.attr, dt, ent.raw_name
                );
                for (const auto& child : src_fat->listDirEntries(ent.start_cluster)) {
                    copyEntryRecursive(child, new_sub_cluster);
                }
            } else {
                const auto fdata = src_fat->readFileFromEntry(ent);
                dst_fat->writeFileInCluster(dst_parent_cluster, ent.name, fdata, ent.attr, dt, ent.raw_name);
            }
        };

    for (const auto& ent : normal_root_entries) {
        copyEntryRecursive(ent, 0);
    }

    if (converted_out) *converted_out = true;
    if (target_mode_out) *target_mode_out = dst_mode;
    return dst_fat->buffer();
}

size_t computeEffective2ddSourceDisplayKb(const std::vector<uint8_t>& src_bytes) {
    size_t eff_bytes = std::min(src_bytes.size(), SLOT_DATA_MAX_SIZE);
    if (src_bytes.size() >= 512 && isGenericFat12Block(src_bytes)) {
        const uint16_t bps = readLe16(&src_bytes[11]);
        const uint16_t tot16 = readLe16(&src_bytes[19]);
        const uint32_t tot32 = hasExtendedBpb29(src_bytes) ? readLe32(&src_bytes[32]) : 0u;
        const uint32_t tot_sec = (tot16 != 0) ? tot16 : tot32;
        const uint64_t bpb_bytes64 = static_cast<uint64_t>(tot_sec) * static_cast<uint64_t>(bps);
        if (bpb_bytes64 >= 512 && bpb_bytes64 <= SLOT_DATA_MAX_SIZE &&
            src_bytes.size() > bpb_bytes64 &&
            isBlankOvertrackPadding(src_bytes.data() + static_cast<size_t>(bpb_bytes64),
                                    src_bytes.size() - static_cast<size_t>(bpb_bytes64))) {
            eff_bytes = static_cast<size_t>(bpb_bytes64);
        }
    }
    return eff_bytes / 1024;
}

bool isNonemptySlotProbe(const std::vector<uint8_t>& probe) {
    if (isGenericFat12Block(probe)) {
        return true;
    }
    if (probe.size() >= 512) {
        for (size_t i = 0; i < 512; ++i) {
            if (probe[i] != 0) {
                return true;
            }
        }
    }
    return false;
}

std::vector<uint8_t> applySlotPlacementRules(const std::vector<uint8_t>& block_bytes, int dest_slot_idx) {
    (void)dest_slot_idx;
    std::vector<uint8_t> buf = block_bytes;
    if (buf.size() < SLOT_DATA_MAX_SIZE) {
        buf.resize(SLOT_DATA_MAX_SIZE, 0x00);
    } else if (buf.size() > SLOT_DATA_MAX_SIZE) {
        buf.resize(SLOT_DATA_MAX_SIZE);
    }
    return buf;
}

namespace {

bool resolveFat12RootDirRegion(const std::vector<uint8_t>& data, size_t& out_root_offset, uint16_t& out_max_entries) {
    if (detectBlockMode(data) == "UNKNOWN_IPL" || data.size() < 54) {
        return false;
    }
    uint16_t bps = readLe16(&data[11]);
    if (bps == 0) bps = 512;
    uint16_t res_sec = readLe16(&data[14]);
    if (res_sec == 0) res_sec = 1;
    uint8_t num_fats = data[16];
    if (num_fats == 0) num_fats = 2;
    uint16_t fat_sec = readLe16(&data[22]);
    if (fat_sec == 0) fat_sec = 3;
    out_root_offset = static_cast<size_t>(res_sec + static_cast<size_t>(num_fats) * fat_sec) * bps;
    uint16_t max_entries = readLe16(&data[17]);
    if (max_entries == 0) max_entries = 112;
    out_max_entries = max_entries;
    return true;
}

} // namespace

bool hasVolumeLabelEntryInBytes(const std::vector<uint8_t>& data) {
    try {
        size_t root_offset = 0;
        uint16_t max_entries = 0;
        if (!resolveFat12RootDirRegion(data, root_offset, max_entries)) {
            return false;
        }
        for (uint16_t i = 0; i < max_entries; ++i) {
            size_t off = root_offset + static_cast<size_t>(i) * 32;
            if (off + 32 > data.size()) break;
            uint8_t b0 = data[off];
            if (b0 == 0x00) break;
            if (b0 != 0xE5 && isFatVolumeLabelAttr(data[off + 11])) {
                return true;
            }
        }
        return false;
    } catch (...) {
        return false;
    }
}

std::string decodeRootVolumeLabelInBytes(const std::vector<uint8_t>& data) {
    try {
        size_t root_offset = 0;
        uint16_t max_entries = 0;
        if (!resolveFat12RootDirRegion(data, root_offset, max_entries)) {
            return {};
        }
        for (uint16_t i = 0; i < max_entries; ++i) {
            size_t off = root_offset + static_cast<size_t>(i) * 32;
            if (off + 32 > data.size()) break;
            uint8_t b0 = data[off];
            if (b0 == 0x00) break;
            if (b0 != 0xE5 && isFatVolumeLabelAttr(data[off + 11])) {
                return decodeCp932VolumeLabelField(&data[off], 11);
            }
        }
        return {};
    } catch (...) {
        return {};
    }
}

std::string getVolumeLabelFromBytes(const std::vector<uint8_t>& data) {
    try {
        if (detectBlockMode(data) == "UNKNOWN_IPL") {
            return Raw2DDManager::I18n::tr("(非標準/IPL)");
        }
        if (!hasVolumeLabelEntryInBytes(data)) {
            return Raw2DDManager::I18n::tr("(ラベルなし)");
        }
        std::string lbl = decodeRootVolumeLabelInBytes(data);
        return lbl.empty() ? Raw2DDManager::I18n::tr("(ラベルなし)") : lbl;
    } catch (...) {
        return "ERROR";
    }
}

void validateAsciiVolumeLabelInput(const std::string& label_str) {
    if (label_str.empty()) return;
    if (label_str.size() > 11) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("ボリュームラベルには半角英数字・スペース・ハイフン・アンダースコア（最大11文字）のみ指定できます（削除する場合は空欄にしてください）。")
        );
    }
    for (unsigned char c : label_str) {
        const bool ok_ch = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ' ';
        if (!ok_ch) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ボリュームラベルには半角英数字・スペース・ハイフン・アンダースコア（最大11文字）のみ指定できます（削除する場合は空欄にしてください）。")
            );
        }
    }
}

void setVolumeLabelInBytes(std::vector<uint8_t>& data, const std::string& new_label_str) {
    if (detectBlockMode(data) == "UNKNOWN_IPL") {
        throw std::runtime_error(Raw2DDManager::I18n::tr("非標準/IPLディスクはブート構造保護のためラベル変更できません。"));
    }
    validateAsciiVolumeLabelInput(new_label_str);
    std::string safe_label = sanitizeVolumeLabel(new_label_str);
    bool has_label = !safe_label.empty();

    uint8_t label_bytes[11];
    std::fill(std::begin(label_bytes), std::end(label_bytes), static_cast<uint8_t>(' '));
    if (has_label) {
        for (size_t i = 0; i < safe_label.size() && i < 11; ++i) {
            label_bytes[i] = static_cast<uint8_t>(safe_label[i]);
        }
    }

    size_t root_offset = 0;
    uint16_t max_entries = 0;
    if (!resolveFat12RootDirRegion(data, root_offset, max_entries)) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("非標準/IPLディスクはブート構造保護のためラベル変更できません。"));
    }

    const auto [dos_time, dos_date] = encodeCurrentDosDateTime();

    bool updated_primary = false;
    int first_free = -1;
    for (uint16_t i = 0; i < max_entries; ++i) {
        size_t off = root_offset + static_cast<size_t>(i) * 32;
        if (off + 32 > data.size()) break;
        uint8_t b0 = data[off];
        if (b0 == 0x00) {
            if (first_free == -1) first_free = static_cast<int>(i);
            break;
        }
        if (b0 == 0xE5) {
            if (first_free == -1) first_free = static_cast<int>(i);
            continue;
        }
        if (isFatVolumeLabelAttr(data[off + 11])) {
            if (has_label && !updated_primary) {
                std::copy(std::begin(label_bytes), std::end(label_bytes), data.begin() + static_cast<std::ptrdiff_t>(off));
                data[off + 11] = 0x08;
                writeLe16(&data[off + 22], dos_time);
                writeLe16(&data[off + 24], dos_date);
                writeLe16(&data[off + 26], 0);
                writeLe32(&data[off + 28], 0);
                updated_primary = true;
            } else {
                data[off] = 0xE5;
            }
        }
    }

    if (has_label && !updated_primary) {
        if (first_free == -1) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ルートディレクトリのエントリ上限 (") +
                std::to_string(max_entries) +
                Raw2DDManager::I18n::tr("件) に達しました。")
            );
        }
        size_t off = root_offset + static_cast<size_t>(first_free) * 32;
        if (off + 32 <= data.size()) {
            std::fill(data.begin() + static_cast<std::ptrdiff_t>(off),
                      data.begin() + static_cast<std::ptrdiff_t>(off + 32), 0x00);
            std::copy(std::begin(label_bytes), std::end(label_bytes), data.begin() + static_cast<std::ptrdiff_t>(off));
            data[off + 11] = 0x08;
            writeLe16(&data[off + 22], dos_time);
            writeLe16(&data[off + 24], dos_date);
            writeLe16(&data[off + 26], 0);
            writeLe32(&data[off + 28], 0);
        }
    }

    if (hasExtendedBpb29(data)) {
        if (has_label) {
            std::memcpy(&data[43], label_bytes, 11);
        } else {
            std::memcpy(&data[43], "NO NAME    ", 11);
        }
    }
}

std::string formatSizeDisplay(uint64_t size_bytes) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1);
    if (size_bytes >= 1073741824ULL) {
        oss << (static_cast<double>(size_bytes) / 1073741824.0) << "GB";
        return oss.str();
    }
    if (size_bytes >= 1048576ULL) {
        oss << (static_cast<double>(size_bytes) / 1048576.0) << "MB";
        return oss.str();
    }
    return std::to_string(size_bytes) + "B";
}

std::string sanitizeDriveModelAscii(const std::string& raw) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    bool prev_space = true;
    for (unsigned char uc : raw) {
        if (uc == '\0') break;
        if (uc >= 0x21u && uc <= 0x7Eu) {
            cleaned.push_back(static_cast<char>(uc));
            prev_space = false;
        } else if (!prev_space) {
            cleaned.push_back(' ');
            prev_space = true;
        }
    }
    if (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    return cleaned;
}

std::string combineVendorAndModelAscii(const std::string& raw_vendor, const std::string& raw_model) {
    const std::string vendor = sanitizeDriveModelAscii(raw_vendor);
    const std::string prod = sanitizeDriveModelAscii(raw_model);
    if (vendor.empty()) return prod;
    if (prod.empty()) return vendor;
    const std::string v_low = toLowerAscii(vendor);
    const std::string p_low = toLowerAscii(prod);
    if (p_low == v_low ||
        (p_low.size() > v_low.size() &&
         p_low.compare(0, v_low.size(), v_low) == 0 &&
         (prod[v_low.size()] == ' ' || prod[v_low.size()] == '-' || prod[v_low.size()] == '_'))) {
        return prod;
    }
    return vendor + " " + prod;
}

bool isLikelyFloppyModel(const std::string& model) {
    const std::string low = toLowerAscii(model);
    static const char* const kKeywords[] = {
        "floppy", "fdd", "fd-05", "uf000", "usb-fdu", "usb fdc",
        "fdu-", "teac fd", "ye-data", "y-e data", "smartdisk",
        "sfd-", "mpf82", "ju-25"
    };
    for (const char* kw : kKeywords) {
        if (low.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 3 OS 共通の SD / MMC / マルチカードリーダー判定（UASP/TRIM 対応 USB カードリーダーの誤除外防止用。PCIe/NVMe 系の CFexpress / XQD は含めない）
bool isLikelySdOrMultiCardReaderModel(const std::string& model) {
    const std::string low = toLowerAscii(model);
    static const char* const kKeywords[] = {
        "card reader", "cardreader", "multi-card", "multicard",
        "sd/mmc", "mmc/sd", "sd reader", "sd card", "microsd", "sdhc", "sdxc",
        "compactflash", "compact flash", "cf/md", "cf reader", "cf card",
        "memory stick", "memorystick", "ms/ms-pro", "ms pro",
        "smartmedia", "smart media", "sm/xd", "xd-picture",
        "usb2.0-crw", "usb3.0-crw"
    };
    for (const char* kw : kKeywords) {
        if (low.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// 3 OS 共通のカードリーダー除外キーワード（実機 USB-FDD 列挙での小容量カード / 空 LUN 誤認防止用）
bool isLikelyCardReaderModel(const std::string& model) {
    if (isLikelySdOrMultiCardReaderModel(model)) {
        return true;
    }
    const std::string low = toLowerAscii(model);
    return (low.find("cfexpress") != std::string::npos) ||
           (low.find("xqd") != std::string::npos);
}

// 3 OS 共通の USB 外付け HDD / SSD / NVMe・SATA 変換ブリッジ除外判定（カードリーダー名による打ち消しを行わず常に除外を優先）
bool isLikelyUsbHddOrSsdModel(const std::string& model) {
    if (model.empty()) {
        return false;
    }
    const std::string low = toLowerAscii(model);

    auto hasStandaloneToken = [&](const char* tok) -> bool {
        const size_t tlen = std::strlen(tok);
        if (tlen == 0 || low.size() < tlen) return false;
        size_t pos = 0;
        while ((pos = low.find(tok, pos)) != std::string::npos) {
            const bool left_ok = (pos == 0) ||
                !std::isalnum(static_cast<unsigned char>(low[pos - 1]));
            const size_t end = pos + tlen;
            const bool right_ok = (end >= low.size()) ||
                !std::isalnum(static_cast<unsigned char>(low[end]));
            if (left_ok && right_ok) {
                return true;
            }
            pos += 1;
        }
        return false;
    };

    for (const char* tok : {"ssd", "pssd", "hdd", "nvme", "sata", "cfexpress", "xqd"}) {
        if (hasStandaloneToken(tok)) {
            return true;
        }
    }

    static const char* const kSubstrings[] = {
        "portable ssd", "external ssd", "external hdd",
        "sata bridge", "nvme bridge", "usb-sata", "usb2sata", "usb3sata",
        "cfexpress",
        "rtl9210", "rtl9201", "rtl9220",
        "jms56", "jms57", "jms58", "jmicron",
        "asm105", "asm115", "asm235", "asm236", "asm246",
        "vl711", "vl715", "vl716",
        "my passport", "wd elements", "canvio", "backup plus"
    };
    for (const char* kw : kSubstrings) {
        if (low.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string formatSlotIndex(int idx) {
    std::ostringstream oss;
    oss << std::setw(3) << std::setfill('0') << idx;
    return oss.str();
}

std::string currentIsoTimestamp() {
    const std::tm tm_now = currentLocalTm();
    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y-%m-%dT%H:%M:%S");
    return oss.str();
}

std::string currentFileTimestamp() {
    const std::tm tm_now = currentLocalTm();
    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%Y%m%d_%H%M%S");
    return oss.str();
}

} // namespace Raw2DDManager
