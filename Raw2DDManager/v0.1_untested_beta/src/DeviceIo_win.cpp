#include "DeviceIo.h"
#include "Constants.h"
#include "I18n.h"
#include "Utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <sddl.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#ifndef CM_DEVCAP_REMOVABLE
#define CM_DEVCAP_REMOVABLE 0x00000004
#endif
#ifndef CM_DRP_HARDWAREID
#define CM_DRP_HARDWAREID 0x00000002
#endif
#ifndef CM_DRP_COMPATIBLEIDS
#define CM_DRP_COMPATIBLEIDS 0x00000003
#endif
#ifndef CM_DRP_SERVICE
#define CM_DRP_SERVICE 0x00000005
#endif
#ifndef CM_DRP_CAPABILITIES
#define CM_DRP_CAPABILITIES 0x00000010
#endif
#ifndef CM_DRP_ENUMERATOR_NAME
#define CM_DRP_ENUMERATOR_NAME 0x00000017
#endif
#ifndef CR_BUFFER_SMALL
#define CR_BUFFER_SMALL 0x0000001A
#endif
#ifndef ERROR_WRITE_PROTECT
#define ERROR_WRITE_PROTECT 19L
#endif
#ifndef ERROR_NOT_SUPPORTED
#define ERROR_NOT_SUPPORTED 50L
#endif
#ifndef ERROR_UNRECOGNIZED_VOLUME
#define ERROR_UNRECOGNIZED_VOLUME 1005L
#endif
#ifndef ERROR_NO_SUCH_DEVICE
#define ERROR_NO_SUCH_DEVICE 433L
#endif
#ifndef ERROR_MEDIA_CHANGED
#define ERROR_MEDIA_CHANGED 1110L
#endif
#ifndef IOCTL_STORAGE_CHECK_VERIFY2
#define IOCTL_STORAGE_CHECK_VERIFY2 0x002D0800
#endif
#ifndef IOCTL_DISK_UPDATE_PROPERTIES
#define IOCTL_DISK_UPDATE_PROPERTIES 0x00070140
#endif
#ifndef FSCTL_ALLOW_EXTENDED_DASD_IO
#define FSCTL_ALLOW_EXTENDED_DASD_IO 0x00090083
#endif

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif

#ifndef VOLUME_NAME_DOS
#define VOLUME_NAME_DOS 0x0
#endif
#ifndef VOLUME_NAME_GUID
#define VOLUME_NAME_GUID 0x1
#endif
#ifndef VOLUME_NAME_NT
#define VOLUME_NAME_NT 0x2
#endif

namespace Raw2DDManager {

namespace {

std::string g_lastCommittedDrive;

struct LockedWinVolume {
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::wstring volume_path;
};

struct WinAutoMountGuardEntry {
    HANDLE direct_handle = INVALID_HANDLE_VALUE;
    uint32_t sector_size = 512;
    int disk_number = -1;
    bool borrowed_by_ro_fd = false;
    std::vector<LockedWinVolume> locked_volumes;
};

struct WinOpenDevice {
    HANDLE handle = INVALID_HANDLE_VALUE;
    uint32_t sector_size = 512;
    int disk_number = -1;
    std::string device_path;
    bool borrowed_from_automount_guard = false;
    std::string automount_guard_key;
    std::vector<LockedWinVolume> locked_volumes;
};

uint32_t queryWinHandleSectorSize(HANDLE hDev) {
    DISK_GEOMETRY geo{};
    DWORD bytes_ret = 0;
    if (hDev != INVALID_HANDLE_VALUE &&
        DeviceIoControl(hDev, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0, &geo, sizeof(geo), &bytes_ret, nullptr)) {
        if (geo.BytesPerSector >= 512 && geo.BytesPerSector <= 4096 &&
            (geo.BytesPerSector & (geo.BytesPerSector - 1)) == 0) {
            return static_cast<uint32_t>(geo.BytesPerSector);
        }
    }
    return 512;
}

// ミューテックス取得順序は全経路で g_winIoMutex -> g_winDevMutex の単一順序に統一する
std::mutex g_winIoMutex;
std::mutex g_winDevMutex;
std::map<int, WinOpenDevice> g_winOpenDevices;
std::map<std::string, WinAutoMountGuardEntry> g_winAutoMountGuards;
int g_nextWinFd = 1000;

int allocateNextWinFdLocked() {
    constexpr int kMinWinFd = 1000;
    constexpr int kMaxWinFd = std::numeric_limits<int>::max() - 1;
    const size_t max_probes = g_winOpenDevices.size() + 16;
    for (size_t i = 0; i < max_probes; ++i) {
        if (g_nextWinFd < kMinWinFd || g_nextWinFd >= kMaxWinFd) {
            g_nextWinFd = kMinWinFd;
        }
        const int cand = g_nextWinFd++;
        if (g_winOpenDevices.find(cand) == g_winOpenDevices.end()) {
            return cand;
        }
    }
    throw std::runtime_error(Raw2DDManager::I18n::tr("無効なデバイスハンドルです。"));
}

constexpr uint32_t kMaxIpcFramePayloadBytes = 64U * 1024U * 1024U; // 64 MiB
constexpr uint32_t kMaxIpcRwChunkBytes      = 16U * 1024U * 1024U; // 16 MiB
constexpr uint32_t kMaxDriveReserveCount    = 4096U;
constexpr DWORD    kExitRpcTimeoutMs        = 2000U;               // 2 seconds
constexpr DWORD    kWorkerFailsafeExitMs    = 8000U;               // 8 seconds
constexpr size_t   kRawIoParentCheckBytes   = 3ULL * 1024ULL * 1024ULL; // 3 MiB boundary
constexpr uint64_t kMaxWin64FileOffset      = static_cast<uint64_t>(std::numeric_limits<LONGLONG>::max());
constexpr DWORD    kMaxSetupDiDetailBytes   = 65536U;
constexpr const char* kWorkerPipePrefix     = "\\\\.\\pipe\\Raw2DDManager_IO_";

std::timed_mutex g_workerPipeMutex;
std::mutex g_cancelEventMutex;
HANDLE g_workerPipe = INVALID_HANDLE_VALUE;
HANDLE g_clientCancelEvent = nullptr;
std::atomic<bool> g_deferClosePipeOnBusyExit{false};
std::atomic<bool> g_isWorkerProcess{false};
std::atomic<bool> g_workerParentExited{false};
thread_local bool t_inWorkerRpc = false;

bool shouldAbortWorkerDeviceIoWin() noexcept {
    return g_isWorkerProcess.load() && g_workerParentExited.load();
}

using SteadyClock = std::chrono::steady_clock;
using DeadlineOpt = std::optional<SteadyClock::time_point>;

void signalClientCancelEventSafe() {
    std::lock_guard<std::mutex> clk(g_cancelEventMutex);
    if (g_clientCancelEvent != nullptr) {
        (void)::SetEvent(g_clientCancelEvent);
    }
}

HANDLE getClientCancelEventSafe() {
    std::lock_guard<std::mutex> clk(g_cancelEventMutex);
    return g_clientCancelEvent;
}

enum WorkerOp : uint32_t {
    OP_PING = 1,
    OP_SHUTDOWN = 2,
    OP_GET_SYSTEM_ROOT_DISKS = 3,
    OP_LIST_USB_DRIVES = 4,
    OP_LIST_REAL_FDD_DRIVES = 5,
    OP_GET_DEVICE_SIZE = 6,
    OP_UNMOUNT_ONLY = 7,
    OP_WIPE_DEDICATED = 10,
    OP_OPEN_RO = 11,
    OP_OPEN_RW = 12,
    OP_CLOSE = 13,
    OP_READ_AT = 14,
    OP_WRITE_ALL_AT = 15,
    OP_FSYNC = 16,
    OP_SET_LANGUAGE = 17,
    OP_EJECT_DRIVE = 18,
    OP_RELEASE_AUTOMOUNT_GUARD = 20
};

enum WorkerRespStatus : uint32_t {
    RESP_OK = 0,
    RESP_ERR = 1,
    RESP_PROGRESS = 2
};

class ByteWriter {
public:
    void writeU8(uint8_t v) { buf_.push_back(v); }
    void writeU32(uint32_t v) {
        for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    }
    void writeI32(int32_t v) { writeU32(static_cast<uint32_t>(v)); }
    void writeU64(uint64_t v) {
        for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    }
    void writeString(const std::string& s) {
        writeU32(static_cast<uint32_t>(s.size()));
        buf_.insert(buf_.end(), s.begin(), s.end());
    }
    void writeBytes(const uint8_t* data, size_t len) {
        writeU32(static_cast<uint32_t>(len));
        if (len > 0 && data) {
            buf_.insert(buf_.end(), data, data + len);
        }
    }
    const std::vector<uint8_t>& data() const { return buf_; }
private:
    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    explicit ByteReader(const std::vector<uint8_t>& buf) : buf_(buf), pos_(0) {}
    uint8_t readU8() {
        ensure(1);
        return buf_[pos_++];
    }
    uint32_t readU32() {
        ensure(4);
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= (static_cast<uint32_t>(buf_[pos_++]) << (i * 8));
        return v;
    }
    int32_t readI32() { return static_cast<int32_t>(readU32()); }
    uint64_t readU64() {
        ensure(8);
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= (static_cast<uint64_t>(buf_[pos_++]) << (i * 8));
        return v;
    }
    std::string readString() {
        const uint32_t len = readU32();
        ensure(len);
        std::string s(reinterpret_cast<const char*>(buf_.data() + pos_), len);
        pos_ += len;
        return s;
    }
    std::vector<uint8_t> readBytes(size_t max_allowed = kMaxIpcFramePayloadBytes) {
        const uint32_t len = readU32();
        if (static_cast<size_t>(len) > max_allowed) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        ensure(len);
        std::vector<uint8_t> out(
            buf_.begin() + static_cast<std::ptrdiff_t>(pos_),
            buf_.begin() + static_cast<std::ptrdiff_t>(pos_ + len)
        );
        pos_ += len;
        return out;
    }
private:
    void ensure(size_t n) {
        if (n > buf_.size() - pos_) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
    }
    const std::vector<uint8_t>& buf_;
    size_t pos_;
};

bool computeRemainingWaitMs(const DeadlineOpt& deadline, DWORD& out_ms) {
    if (!deadline.has_value()) {
        out_ms = INFINITE;
        return true;
    }
    const auto now = SteadyClock::now();
    if (now >= *deadline) {
        out_ms = 0;
        return false;
    }
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
    out_ms = (rem_ms <= 0) ? 1U : static_cast<DWORD>(std::min<long long>(rem_ms, 0x7FFFFFFFLL));
    return true;
}

bool pipeWriteExact(
    HANDLE hPipe,
    const uint8_t* data,
    size_t len,
    HANDLE hCancelEvent = nullptr,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (len == 0) return true;
    if (hPipe == INVALID_HANDLE_VALUE || hPipe == nullptr) return false;

    HANDLE hEv = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hEv == nullptr) {
        const DWORD ev_err = ::GetLastError();
        (void)ev_err;
        return false;
    }

    size_t sent = 0;
    while (sent < len) {
        if (hCancelEvent != nullptr && ::WaitForSingleObject(hCancelEvent, 0) == WAIT_OBJECT_0) {
            ::CloseHandle(hEv);
            return false;
        }
        DWORD wait_ms = INFINITE;
        if (!computeRemainingWaitMs(deadline, wait_ms)) {
            if (out_timed_out) *out_timed_out = true;
            ::CloseHandle(hEv);
            return false;
        }

        (void)::ResetEvent(hEv);
        OVERLAPPED ov{};
        ov.hEvent = hEv;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - sent, 1024ULL * 1024ULL));
        DWORD written = 0;
        const BOOL ok = ::WriteFile(hPipe, data + sent, chunk, nullptr, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(hEv);
                return false;
            }
            HANDLE waits[2] = {hEv, hCancelEvent};
            const DWORD wait_count = (hCancelEvent != nullptr) ? 2U : 1U;
            const DWORD wres = ::WaitForMultipleObjects(wait_count, waits, FALSE, wait_ms);
            if (wres == WAIT_OBJECT_0) {
                if (!::GetOverlappedResult(hPipe, &ov, &written, TRUE)) {
                    const DWORD ov_err = ::GetLastError();
                    (void)ov_err;
                    ::CloseHandle(hEv);
                    return false;
                }
                if (written == 0) {
                    ::CloseHandle(hEv);
                    return false;
                }
            } else {
                if (wres == WAIT_TIMEOUT && out_timed_out) {
                    *out_timed_out = true;
                }
                (void)::CancelIoEx(hPipe, &ov);
                DWORD canceled_bytes = 0;
                (void)::GetOverlappedResult(hPipe, &ov, &canceled_bytes, TRUE);
                ::CloseHandle(hEv);
                return false;
            }
        } else {
            if (!::GetOverlappedResult(hPipe, &ov, &written, TRUE)) {
                const DWORD ov_err = ::GetLastError();
                (void)ov_err;
                ::CloseHandle(hEv);
                return false;
            }
            if (written == 0) {
                ::CloseHandle(hEv);
                return false;
            }
        }
        sent += static_cast<size_t>(written);
    }

    ::CloseHandle(hEv);
    return true;
}

bool pipeReadExact(
    HANDLE hPipe,
    uint8_t* dst,
    size_t len,
    HANDLE hCancelEvent = nullptr,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (len == 0) return true;
    if (hPipe == INVALID_HANDLE_VALUE || hPipe == nullptr) return false;

    HANDLE hEv = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hEv == nullptr) {
        const DWORD ev_err = ::GetLastError();
        (void)ev_err;
        return false;
    }

    size_t recvd = 0;
    while (recvd < len) {
        if (hCancelEvent != nullptr && ::WaitForSingleObject(hCancelEvent, 0) == WAIT_OBJECT_0) {
            ::CloseHandle(hEv);
            return false;
        }
        DWORD wait_ms = INFINITE;
        if (!computeRemainingWaitMs(deadline, wait_ms)) {
            if (out_timed_out) *out_timed_out = true;
            ::CloseHandle(hEv);
            return false;
        }

        (void)::ResetEvent(hEv);
        OVERLAPPED ov{};
        ov.hEvent = hEv;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - recvd, 1024ULL * 1024ULL));
        DWORD got = 0;
        const BOOL ok = ::ReadFile(hPipe, dst + recvd, chunk, nullptr, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(hEv);
                return false;
            }
            HANDLE waits[2] = {hEv, hCancelEvent};
            const DWORD wait_count = (hCancelEvent != nullptr) ? 2U : 1U;
            const DWORD wres = ::WaitForMultipleObjects(wait_count, waits, FALSE, wait_ms);
            if (wres == WAIT_OBJECT_0) {
                if (!::GetOverlappedResult(hPipe, &ov, &got, TRUE)) {
                    const DWORD ov_err = ::GetLastError();
                    (void)ov_err;
                    ::CloseHandle(hEv);
                    return false;
                }
                if (got == 0) {
                    ::CloseHandle(hEv);
                    return false;
                }
            } else {
                if (wres == WAIT_TIMEOUT && out_timed_out) {
                    *out_timed_out = true;
                }
                (void)::CancelIoEx(hPipe, &ov);
                DWORD canceled_bytes = 0;
                (void)::GetOverlappedResult(hPipe, &ov, &canceled_bytes, TRUE);
                ::CloseHandle(hEv);
                return false;
            }
        } else {
            if (!::GetOverlappedResult(hPipe, &ov, &got, TRUE)) {
                const DWORD ov_err = ::GetLastError();
                (void)ov_err;
                ::CloseHandle(hEv);
                return false;
            }
            if (got == 0) {
                ::CloseHandle(hEv);
                return false;
            }
        }
        recvd += static_cast<size_t>(got);
    }

    ::CloseHandle(hEv);
    return true;
}

bool pipeSendFrame(
    HANDLE hPipe,
    uint32_t header_code,
    const std::vector<uint8_t>& payload,
    HANDLE hCancelEvent = nullptr,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (payload.size() > kMaxIpcFramePayloadBytes) {
        return false;
    }
    uint32_t hdr[2] = {header_code, static_cast<uint32_t>(payload.size())};
    if (!pipeWriteExact(hPipe, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr), hCancelEvent, deadline, out_timed_out)) {
        return false;
    }
    if (!payload.empty()) {
        if (!pipeWriteExact(hPipe, payload.data(), payload.size(), hCancelEvent, deadline, out_timed_out)) {
            return false;
        }
    }
    return true;
}

bool pipeRecvFrame(
    HANDLE hPipe,
    uint32_t& header_code,
    std::vector<uint8_t>& payload,
    HANDLE hCancelEvent = nullptr,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    uint32_t hdr[2] = {0, 0};
    if (!pipeReadExact(hPipe, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr), hCancelEvent, deadline, out_timed_out)) {
        return false;
    }
    header_code = hdr[0];
    const uint32_t len = hdr[1];
    if (len > kMaxIpcFramePayloadBytes) {
        return false;
    }
    payload.resize(len);
    if (len > 0) {
        if (!pipeReadExact(hPipe, payload.data(), len, hCancelEvent, deadline, out_timed_out)) {
            return false;
        }
    }
    return true;
}

void closeClientPipeUnlocked() {
    if (g_workerPipe != INVALID_HANDLE_VALUE && g_workerPipe != nullptr) {
        ::CloseHandle(g_workerPipe);
        g_workerPipe = INVALID_HANDLE_VALUE;
    }
    {
        std::lock_guard<std::mutex> clk(g_cancelEventMutex);
        if (g_clientCancelEvent != nullptr) {
            ::CloseHandle(g_clientCancelEvent);
            g_clientCancelEvent = nullptr;
        }
    }
    g_deferClosePipeOnBusyExit.store(false);
}

bool shouldUseWorkerProxy() {
    if (g_isWorkerProcess.load() || isRoot()) return false;
    if (t_inWorkerRpc) return true;
    if (g_deferClosePipeOnBusyExit.load()) return false;
    std::lock_guard<std::timed_mutex> lk(g_workerPipeMutex);
    return g_workerPipe != INVALID_HANDLE_VALUE && !g_deferClosePipeOnBusyExit.load();
}

std::vector<uint8_t> callWorkerRpc(WorkerOp op, const std::vector<uint8_t>& req_payload, ProgressCallback progress_cb = nullptr) {
    // QApplication::processEvents() 等からの同一スレッド再入を即座に拒否し、自己デッドロックとフレーム混線を防止
    if (t_inWorkerRpc) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。"));
    }

    std::lock_guard<std::timed_mutex> lk(g_workerPipeMutex);
    if (g_workerPipe == INVALID_HANDLE_VALUE || g_deferClosePipeOnBusyExit.load()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }

    struct ScopedRpcReentrancyGuard {
        ScopedRpcReentrancyGuard() { t_inWorkerRpc = true; }
        ~ScopedRpcReentrancyGuard() {
            t_inWorkerRpc = false;
            if (g_deferClosePipeOnBusyExit.load()) {
                closeClientPipeUnlocked();
            }
        }
    } reentrancy_guard;

    const HANDLE hCancel = getClientCancelEventSafe();
    if (!pipeSendFrame(g_workerPipe, static_cast<uint32_t>(op), req_payload, hCancel)) {
        closeClientPipeUnlocked();
        throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーへのコマンド送信に失敗しました（接続切断）。"));
    }
    while (true) {
        uint32_t status = 0;
        std::vector<uint8_t> resp;
        if (!pipeRecvFrame(g_workerPipe, status, resp, hCancel)) {
            closeClientPipeUnlocked();
            throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。"));
        }
        if (status == RESP_PROGRESS) {
            if (progress_cb) {
                ByteReader br(resp);
                int cur = br.readI32();
                int tot = br.readI32();
                std::string msg = br.readString();
                progress_cb(cur, tot, msg);
            }
            if (g_deferClosePipeOnBusyExit.load()) {
                closeClientPipeUnlocked();
                throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。"));
            }
            continue;
        }
        if (status == RESP_OK) {
            return resp;
        }
        std::string err_msg = Raw2DDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        if (!resp.empty()) {
            try {
                ByteReader br(resp);
                err_msg = br.readString();
            } catch (...) {
            }
        }
        throw std::runtime_error(err_msg);
    }
}

std::wstring toWideUtf8(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::string fromWideUtf8(const wchar_t* ws) {
    if (!ws || ws[0] == L'\0') return {};
    std::wstring w(ws);
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::string formatWinError(DWORD err) {
    LPWSTR msg_buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD size = FormatMessageW(flags, nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    std::string out = "Win32 Error " + std::to_string(err);
    if (size > 0 && msg_buf) {
        std::wstring wmsg(msg_buf, size);
        LocalFree(msg_buf);
        out += ": " + trimAscii(fromWideUtf8(wmsg.c_str()));
    }
    return out;
}

int parsePhysicalDriveNumber(const std::string& device_path) {
    std::string up = toUpperAscii(trimAscii(device_path));
    while (!up.empty() && (up.back() == '\\' || up.back() == '/')) {
        up.pop_back();
    }
    static const char* const kPrefixes[] = {
        "\\\\.\\PHYSICALDRIVE",
        "\\\\?\\PHYSICALDRIVE",
        "\\??\\PHYSICALDRIVE",
        "PHYSICALDRIVE"
    };
    for (const char* pfx : kPrefixes) {
        const size_t plen = std::strlen(pfx);
        if (up.rfind(pfx, 0) == 0) {
            const std::string num_str = up.substr(plen);
            if (num_str.empty() || num_str.size() > 6) {
                return -1;
            }
            for (char ch : num_str) {
                if (ch < '0' || ch > '9') return -1;
            }
            try {
                return std::stoi(num_str);
            } catch (...) {
                return -1;
            }
        }
    }
    return -1;
}

bool queryStorageProperty(HANDLE hDev, STORAGE_BUS_TYPE& out_bus, bool& out_removable, std::string& out_model) {
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;

    std::vector<uint8_t> buf(4096, 0);
    DWORD bytes_returned = 0;
    if (!DeviceIoControl(hDev, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                         buf.data(), static_cast<DWORD>(buf.size()), &bytes_returned, nullptr)) {
        return false;
    }
    if (bytes_returned < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        return false;
    }
    auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
    out_bus = desc->BusType;
    out_removable = (desc->RemovableMedia != 0);

    const DWORD valid_bytes = std::min<DWORD>(bytes_returned, static_cast<DWORD>(buf.size()));
    auto readBoundedRaw = [&](DWORD offset) -> std::string {
        if (offset == 0 || offset >= valid_bytes) return "";
        const char* p = reinterpret_cast<const char*>(buf.data() + offset);
        const size_t max_len = static_cast<size_t>(valid_bytes - offset);
        size_t len = 0;
        while (len < max_len && p[len] != '\0') {
            ++len;
        }
        return std::string(p, len);
    };

    out_model = combineVendorAndModelAscii(
        readBoundedRaw(desc->VendorIdOffset),
        readBoundedRaw(desc->ProductIdOffset)
    );
    return true;
}

bool queryWinHandleTrimEnabled(HANDLE hDev) {
    if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr) return false;
    struct LocalWinTrimDescriptor {
        DWORD Version;
        DWORD Size;
        BOOLEAN TrimEnabled;
    };
    constexpr DWORD kMinTrimDescBytes =
        static_cast<DWORD>(offsetof(LocalWinTrimDescriptor, TrimEnabled) + sizeof(BOOLEAN));

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = static_cast<STORAGE_PROPERTY_ID>(8); // StorageDeviceTrimProperty
    query.QueryType = PropertyStandardQuery;

    uint8_t buf[64] = {};
    DWORD bytes_returned = 0;
    if (!::DeviceIoControl(hDev, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                           buf, static_cast<DWORD>(sizeof(buf)), &bytes_returned, nullptr)) {
        return false;
    }
    if (bytes_returned < kMinTrimDescBytes) {
        return false;
    }
    const auto* desc = reinterpret_cast<const LocalWinTrimDescriptor*>(buf);
    if (desc->Size < kMinTrimDescBytes) {
        return false;
    }
    return desc->TrimEnabled != 0;
}

uint64_t queryHandleSizeBytesWithStatusWin(HANDLE hDev, bool* out_no_media = nullptr) {
    if (out_no_media) *out_no_media = false;
    if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr) {
        return 0;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        bool saw_media_changed = false;
        bool saw_no_media = false;
        DWORD bytes_ret = 0;

        GET_LENGTH_INFORMATION len_info{};
        if (::DeviceIoControl(hDev, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                              &len_info, sizeof(len_info), &bytes_ret, nullptr)) {
            if (len_info.Length.QuadPart > 0) {
                if (out_no_media) *out_no_media = false;
                return static_cast<uint64_t>(len_info.Length.QuadPart);
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == static_cast<DWORD>(ERROR_MEDIA_CHANGED)) saw_media_changed = true;
            else if (err == ERROR_NOT_READY || err == ERROR_NO_MEDIA_IN_DRIVE) saw_no_media = true;
        }

        DISK_GEOMETRY_EX geo_ex{};
        bytes_ret = 0;
        if (::DeviceIoControl(hDev, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                              &geo_ex, sizeof(geo_ex), &bytes_ret, nullptr)) {
            if (geo_ex.DiskSize.QuadPart > 0) {
                if (out_no_media) *out_no_media = false;
                return static_cast<uint64_t>(geo_ex.DiskSize.QuadPart);
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == static_cast<DWORD>(ERROR_MEDIA_CHANGED)) saw_media_changed = true;
            else if (err == ERROR_NOT_READY || err == ERROR_NO_MEDIA_IN_DRIVE) saw_no_media = true;
        }

        DISK_GEOMETRY geo{};
        bytes_ret = 0;
        if (::DeviceIoControl(hDev, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                              &geo, sizeof(geo), &bytes_ret, nullptr)) {
            if (geo.Cylinders.QuadPart > 0 && geo.TracksPerCylinder > 0 &&
                geo.SectorsPerTrack > 0 && geo.BytesPerSector > 0) {
                if (out_no_media) *out_no_media = false;
                return static_cast<uint64_t>(geo.Cylinders.QuadPart) *
                       static_cast<uint64_t>(geo.TracksPerCylinder) *
                       static_cast<uint64_t>(geo.SectorsPerTrack) *
                       static_cast<uint64_t>(geo.BytesPerSector);
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == static_cast<DWORD>(ERROR_MEDIA_CHANGED)) saw_media_changed = true;
            else if (err == ERROR_NOT_READY || err == ERROR_NO_MEDIA_IN_DRIVE) saw_no_media = true;
        }

        if (saw_media_changed && attempt < 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            continue;
        }

        if (!saw_no_media && out_no_media) {
            bytes_ret = 0;
            if (!::DeviceIoControl(hDev, IOCTL_STORAGE_CHECK_VERIFY2, nullptr, 0, nullptr, 0, &bytes_ret, nullptr)) {
                const DWORD cv_err = ::GetLastError();
                if (cv_err == static_cast<DWORD>(ERROR_MEDIA_CHANGED) && attempt < 2) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                    continue;
                }
                if (cv_err == ERROR_NOT_READY || cv_err == ERROR_NO_MEDIA_IN_DRIVE) {
                    saw_no_media = true;
                }
            }
        }

        if (out_no_media) {
            *out_no_media = saw_no_media;
        }
        break;
    }
    return 0;
}

uint64_t queryHandleSizeBytes(HANDLE hDev) {
    return queryHandleSizeBytesWithStatusWin(hDev, nullptr);
}

constexpr DWORD kMaxValidWinDeviceNumber = 65535U;

bool queryStorageDeviceNumberWin(HANDLE hDev, STORAGE_DEVICE_NUMBER& out_sdn) {
    if (hDev == INVALID_HANDLE_VALUE || hDev == nullptr) {
        return false;
    }
    DWORD bytes_ret = 0;
    const BOOL ok = ::DeviceIoControl(
        hDev,
        IOCTL_STORAGE_GET_DEVICE_NUMBER,
        nullptr,
        0,
        &out_sdn,
        sizeof(out_sdn),
        &bytes_ret,
        nullptr
    );
    return (ok != 0) && (bytes_ret >= sizeof(STORAGE_DEVICE_NUMBER));
}

bool hasStrictWinDeviceInterfaceGuidSuffix(const std::string& device_path, const char* lower_guid_with_hash) {
    std::string s = trimAscii(device_path);
    if (s.size() < 44) return false;
    for (char& ch : s) {
        if (unsigned char uc = static_cast<unsigned char>(ch); uc < 0x20u || uc == 0x7Fu) {
            return false;
        }
        if (ch == '/') ch = '\\';
    }
    while (s.size() > 4 && s.back() == '\\') {
        s.pop_back();
    }
    if (s.find("..") != std::string::npos) return false;
    if (s.rfind("\\\\?\\", 0) != 0 && s.rfind("\\\\.\\", 0) != 0) {
        return false;
    }
    // 通常のドライブレターパス (\\?\D:\...)・UNC・名前付きパイプ等の偽装パスを確実に除外
    if (s.size() >= 6 && std::isalpha(static_cast<unsigned char>(s[4])) && s[5] == ':') {
        return false;
    }
    if (s.find('\\', 4) != std::string::npos) {
        return false;
    }
    const std::string low = toLowerAscii(s);
    const size_t sfx_len = std::strlen(lower_guid_with_hash);
    if (low.size() <= 4 + sfx_len) {
        return false;
    }
    return low.compare(low.size() - sfx_len, sfx_len, lower_guid_with_hash) == 0;
}

// GUID_DEVINTERFACE_DISK ({53f56307-b6bf-11d0-94f2-00a0c91efb8b}) インターフェースパス判定
// ※ドライブレター (\\.\A: 等) や GUID_DEVINTERFACE_FLOPPY ({53f56311-...}) は含めない
bool isDiskDeviceInterfacePathWin(const std::string& device_path) {
    return hasStrictWinDeviceInterfaceGuidSuffix(device_path, "#{53f56307-b6bf-11d0-94f2-00a0c91efb8b}");
}

bool isFloppyDeviceInterfacePathWin(const std::string& device_path) {
    return hasStrictWinDeviceInterfaceGuidSuffix(device_path, "#{53f56311-b6bf-11d0-94f2-00a0c91efb8b}");
}

// Linux (/dev/...) および macOS (/dev/[r]diskN...) と対称な生デバイスパス形式ホワイトリスト検証
// 通常ファイルパス・リモートUNC・名前付きパイプ・COM/LPT等の非ディスクデバイス指定を入口で遮断する
bool isValidWinRawDevicePath(const std::string& device_path) {
    std::string s = trimAscii(device_path);
    if (s.size() < 6) return false;
    for (unsigned char uc : s) {
        if (uc < 0x20u || uc == 0x7Fu) return false;
    }
    if (s.find("..") != std::string::npos) return false;

    std::string norm = s;
    for (char& ch : norm) {
        if (ch == '/') ch = '\\';
    }
    if (norm.rfind("\\\\.\\", 0) != 0 && norm.rfind("\\\\?\\", 0) != 0) {
        return false;
    }

    // 1. 論理ボリュームデバイス (\\.\A: 〜 \\.\Z: / 末尾バックスラッシュ付きのルートディレクトリ指定は不可)
    if (norm.size() == 6 &&
        std::isalpha(static_cast<unsigned char>(norm[4])) &&
        norm[5] == ':') {
        return true;
    }

    while (norm.size() > 4 && norm.back() == '\\') {
        norm.pop_back();
    }
    if (norm.find('\\', 4) != std::string::npos) {
        return false;
    }

    // 2. 物理ディスクデバイス (\\.\PhysicalDrive0 〜 65535)
    const int pd_num = parsePhysicalDriveNumber(norm);
    if (pd_num >= 0 && static_cast<DWORD>(pd_num) <= kMaxValidWinDeviceNumber) {
        return true;
    }

    // 3. PnP ディスク / フロッピーインターフェースパス
    return isDiskDeviceInterfacePathWin(norm) || isFloppyDeviceInterfacePathWin(norm);
}

// 書き込み・消去操作専用ホワイトリスト：実機FDD読み取り専用保証をワーカー境界でも強制するため、
// 論理ボリューム (\\.\A: 〜 \\.\Z:) および GUID_DEVINTERFACE_FLOPPY を除外し、物理ディスク全体パスのみ許可する
bool isValidWinRawWriteDiskPath(const std::string& device_path) {
    if (!isValidWinRawDevicePath(device_path)) return false;
    std::string norm = trimAscii(device_path);
    for (char& ch : norm) {
        if (ch == '/') ch = '\\';
    }
    if (norm.size() == 6 &&
        std::isalpha(static_cast<unsigned char>(norm[4])) &&
        norm[5] == ':') {
        return false;
    }
    while (norm.size() > 4 && norm.back() == '\\') {
        norm.pop_back();
    }
    const int pd_num = parsePhysicalDriveNumber(norm);
    if (pd_num >= 0 && static_cast<DWORD>(pd_num) <= kMaxValidWinDeviceNumber) {
        return true;
    }
    return isDiskDeviceInterfacePathWin(norm);
}

HANDLE openWinDeviceWithSharingRetry(
    const std::wstring& wpath,
    DWORD desired_access,
    DWORD flags_and_attrs,
    DWORD& out_last_err,
    int max_attempts = 8,
    int retry_sleep_ms = 50
) {
    out_last_err = ERROR_SUCCESS;
    const int attempts = std::max(1, max_attempts);
    for (int retry = 0; retry < attempts; ++retry) {
        HANDLE h = ::CreateFileW(
            wpath.c_str(),
            desired_access,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            flags_and_attrs,
            nullptr
        );
        if (h != INVALID_HANDLE_VALUE) {
            out_last_err = ERROR_SUCCESS;
            return h;
        }
        out_last_err = ::GetLastError();
        if (out_last_err == ERROR_INVALID_PARAMETER) {
            h = ::CreateFileW(
                wpath.c_str(),
                desired_access,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                flags_and_attrs,
                nullptr
            );
            if (h != INVALID_HANDLE_VALUE) {
                out_last_err = ERROR_SUCCESS;
                return h;
            }
            out_last_err = ::GetLastError();
        }
        if (out_last_err != ERROR_SHARING_VIOLATION && out_last_err != ERROR_LOCK_VIOLATION) {
            break;
        }
        if (retry + 1 < attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(retry_sleep_ms));
        }
    }
    return INVALID_HANDLE_VALUE;
}

// \\.\PhysicalDriveN に加え、フォールバック採用された GUID_DEVINTERFACE_DISK パスからも物理ディスク番号を解決する
// （sfloppy.sys 等の Floppy0 == 0 と PhysicalDrive0 を混同しないよう GUID_DEVINTERFACE_DISK パスのみを対象とする）
int resolvePhysicalDiskNumberWin(const std::string& device_path) {
    const int direct = parsePhysicalDriveNumber(device_path);
    if (direct >= 0) {
        return direct;
    }
    if (!isDiskDeviceInterfacePathWin(device_path)) {
        return -1;
    }
    std::string trimmed = trimAscii(device_path);
    while (trimmed.size() > 4 && (trimmed.back() == '\\' || trimmed.back() == '/')) {
        trimmed.pop_back();
    }
    DWORD err = ERROR_SUCCESS;
    HANDLE hProbe = openWinDeviceWithSharingRetry(toWideUtf8(trimmed), 0, 0, err, 4, 25);
    if (hProbe == INVALID_HANDLE_VALUE) {
        (void)err;
        return -1;
    }
    STORAGE_DEVICE_NUMBER sdn{};
    const bool ok = queryStorageDeviceNumberWin(hProbe, sdn);
    ::CloseHandle(hProbe);
    if (ok && sdn.DeviceType == FILE_DEVICE_DISK &&
        sdn.DeviceNumber <= kMaxValidWinDeviceNumber &&
        (sdn.PartitionNumber == 0U || sdn.PartitionNumber == 0xFFFFFFFFU)) {
        return static_cast<int>(sdn.DeviceNumber);
    }
    return -1;
}

// IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS のみで背後 PhysicalDriveN を解決し、
// sfloppy.sys 等の STORAGE_DEVICE_NUMBER (Floppy0 == 0) と PhysicalDrive0 を絶対に混同しない
std::vector<int> getVolumeDiskNumbers(HANDLE hVol) {
    std::vector<int> nums;
    if (hVol == INVALID_HANDLE_VALUE || hVol == nullptr) {
        return nums;
    }

    std::vector<uint8_t> buf(sizeof(VOLUME_DISK_EXTENTS) + 32 * sizeof(DISK_EXTENT), 0);
    DWORD bytes_ret = 0;
    BOOL ok = ::DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                buf.data(), static_cast<DWORD>(buf.size()), &bytes_ret, nullptr);
    if (!ok) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_MORE_DATA && bytes_ret >= sizeof(VOLUME_DISK_EXTENTS)) {
            const DWORD needed_cnt = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buf.data())->NumberOfDiskExtents;
            if (needed_cnt > 0 && needed_cnt <= 1024U) {
                buf.assign(sizeof(VOLUME_DISK_EXTENTS) + static_cast<size_t>(needed_cnt) * sizeof(DISK_EXTENT), 0);
                bytes_ret = 0;
                ok = ::DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                       buf.data(), static_cast<DWORD>(buf.size()), &bytes_ret, nullptr);
            }
        }
    }
    if (ok && bytes_ret >= sizeof(VOLUME_DISK_EXTENTS)) {
        const size_t valid_bytes = std::min<size_t>(buf.size(), static_cast<size_t>(bytes_ret));
        const size_t extents_off = offsetof(VOLUME_DISK_EXTENTS, Extents);
        if (valid_bytes >= extents_off + sizeof(DISK_EXTENT)) {
            const size_t max_extents_in_buf = (valid_bytes - extents_off) / sizeof(DISK_EXTENT);
            const auto* ext = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buf.data());
            const size_t count = std::min<size_t>(static_cast<size_t>(ext->NumberOfDiskExtents), max_extents_in_buf);
            for (size_t i = 0; i < count; ++i) {
                if (ext->Extents[i].DiskNumber <= kMaxValidWinDeviceNumber) {
                    const int dn = static_cast<int>(ext->Extents[i].DiskNumber);
                    if (std::find(nums.begin(), nums.end(), dn) == nums.end()) {
                        nums.push_back(dn);
                    }
                }
            }
        }
    }
    return nums;
}

std::wstring toLowerWideAscii(const std::wstring& ws) {
    std::wstring out = ws;
    for (wchar_t& wc : out) {
        if (wc >= L'A' && wc <= L'Z') {
            wc = static_cast<wchar_t>(wc - L'A' + L'a');
        }
    }
    return out;
}

std::string normalizeWinAutoMountGuardKey(const std::string& device_path) {
    std::string s = trimAscii(device_path);
    for (char& ch : s) {
        if (ch == '/') ch = '\\';
    }
    while (s.size() > 4 && s.back() == '\\') {
        s.pop_back();
    }
    return toUpperAscii(s);
}

bool isVanishedVolumeWinError(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_BAD_UNIT:
        case ERROR_NOT_READY:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_INVALID_NAME:
        case ERROR_NO_MEDIA_IN_DRIVE:
        case ERROR_DEVICE_NOT_CONNECTED:
        case static_cast<DWORD>(ERROR_NO_SUCH_DEVICE):
            return true;
        default:
            return false;
    }
}

bool isUnmountedRawVolumeLockErrorWin(DWORD err) noexcept {
    return err == ERROR_INVALID_FUNCTION ||
           err == static_cast<DWORD>(ERROR_NOT_SUPPORTED) ||
           err == ERROR_INVALID_PARAMETER ||
           err == static_cast<DWORD>(ERROR_UNRECOGNIZED_VOLUME);
}

bool isVolumeStillAliveOnDiskWin(const std::wstring& vpath, int disk_number) {
    if (vpath.empty() || disk_number < 0) return false;
    DWORD err = ERROR_SUCCESS;
    HANDLE hCheck = openWinDeviceWithSharingRetry(vpath, 0, 0, err, 4, 25);
    if (hCheck == INVALID_HANDLE_VALUE) {
        (void)err;
        return false;
    }
    const auto nums = getVolumeDiskNumbers(hCheck);
    ::CloseHandle(hCheck);
    return std::find(nums.begin(), nums.end(), disk_number) != nums.end();
}

// クローズ時は旧FSキャッシュによる生書き込み領域の上書きを防ぐため FlushFileBuffers(hVol) を呼ばず、
// 即座に FSCTL_DISMOUNT_VOLUME -> FSCTL_UNLOCK_VOLUME -> CloseHandle の順で無効化・解放する
void releaseLockedVolumes(std::vector<LockedWinVolume>& handles) {
    for (auto& entry : handles) {
        HANDLE h = entry.handle;
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            DWORD bytes_ret = 0;
            (void)::DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
            bytes_ret = 0;
            (void)::DeviceIoControl(h, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
            ::CloseHandle(h);
            entry.handle = INVALID_HANDLE_VALUE;
        }
    }
    handles.clear();
}

void unlockAndCloseVolumesWithoutDismount(std::vector<LockedWinVolume>& handles) {
    for (auto& entry : handles) {
        HANDLE h = entry.handle;
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            DWORD bytes_ret = 0;
            (void)::DeviceIoControl(h, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
            ::CloseHandle(h);
            entry.handle = INVALID_HANDLE_VALUE;
        }
    }
    handles.clear();
}

void dismountUnlockAndCloseGuardedHandleWin(HANDLE& h) noexcept {
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        DWORD bytes_ret = 0;
        (void)::DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
        bytes_ret = 0;
        (void)::DeviceIoControl(h, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
        ::CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
}

void releaseWinAutoMountGuardEntryHandles(WinAutoMountGuardEntry& entry) {
    // 既に GENERIC_READ で FSCTL_LOCK_VOLUME 取得済みのガードハンドルを解放する際は、
    // 書き込みや FlushFileBuffers を一切伴わずに FSCTL_DISMOUNT_VOLUME で旧 VPB を破棄し、
    // 保存ダイアログ中の別容量FDへの差し替え時も旧容量キャッシュが残らないようにする
    dismountUnlockAndCloseGuardedHandleWin(entry.direct_handle);
    releaseLockedVolumes(entry.locked_volumes);
}

void localReleaseTemporaryAutoMountGuard(const std::string& device_path) {
    const std::string key = normalizeWinAutoMountGuardKey(device_path);
    if (key.empty()) return;

    bool need_disk_num_lookup = false;
    {
        std::lock_guard<std::mutex> io_lk(g_winIoMutex);
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        if (g_winAutoMountGuards.empty()) {
            return;
        }
        for (const auto& kv : g_winAutoMountGuards) {
            if (kv.first != key && kv.second.disk_number >= 0) {
                need_disk_num_lookup = true;
                break;
            }
        }
    }
    const int target_disk_num = need_disk_num_lookup ? resolvePhysicalDiskNumberWin(device_path) : -1;

    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    std::vector<WinAutoMountGuardEntry> to_close;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        for (auto it = g_winAutoMountGuards.begin(); it != g_winAutoMountGuards.end(); ) {
            const bool match = (it->first == key) ||
                               (target_disk_num >= 0 && it->second.disk_number == target_disk_num);
            if (!match) {
                ++it;
                continue;
            }
            if (it->second.borrowed_by_ro_fd) {
                const std::string matched_key = it->first;
                for (auto& kv : g_winOpenDevices) {
                    if (kv.second.borrowed_from_automount_guard &&
                        kv.second.automount_guard_key == matched_key) {
                        kv.second.borrowed_from_automount_guard = false;
                        kv.second.automount_guard_key.clear();
                    }
                }
            }
            to_close.push_back(std::move(it->second));
            it = g_winAutoMountGuards.erase(it);
        }
    }
    for (auto& g : to_close) {
        releaseWinAutoMountGuardEntryHandles(g);
    }
}

// 対象判定はまずアクセス権 0 でエクステントのみ照合し、対象ボリュームのみ指定権限で開いて
// FSCTL_LOCK_VOLUME を取得後、ディスマウントせずハンドルを保持する。
// パーティション削除直後の再検証も含め、消滅ボリュームとロック競合を厳密に区別する。
bool lockVolumesForDiskWin(
    int disk_number,
    const std::string& device_path,
    std::vector<LockedWinVolume>& locked,
    bool strict_on_contention,
    bool read_only_lock = false,
    bool flush_before_lock_hold = true,
    DWORD* out_contention_err = nullptr
) {
    if (out_contention_err) *out_contention_err = ERROR_SUCCESS;
    if (disk_number < 0) return true;

    bool all_live_volumes_locked = true;
    std::set<std::wstring> already_locked;
    for (const auto& item : locked) {
        if (item.handle != INVALID_HANDLE_VALUE && item.handle != nullptr && !item.volume_path.empty()) {
            already_locked.insert(toLowerWideAscii(item.volume_path));
        }
    }

    wchar_t vol_name[MAX_PATH] = {};
    HANDLE hFind = ::FindFirstVolumeW(vol_name, MAX_PATH);
    if (hFind == INVALID_HANDLE_VALUE) {
        const DWORD find_err = ::GetLastError();
        (void)find_err;
        return true;
    }

    struct ScopedVolumeFindGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~ScopedVolumeFindGuard() {
            if (h != INVALID_HANDLE_VALUE && h != nullptr) {
                ::FindVolumeClose(h);
            }
        }
    } find_guard{hFind};

    do {
        std::wstring vpath(vol_name);
        while (!vpath.empty() && vpath.back() == L'\\') {
            vpath.pop_back();
        }
        if (vpath.empty()) {
            continue;
        }
        const std::wstring vpath_key = toLowerWideAscii(vpath);
        if (already_locked.count(vpath_key) > 0) {
            continue;
        }

        // 先にアクセス権 0 でエクステントのみ照合し、対象外ドライブへ GENERIC_WRITE を発行しない
        DWORD probe_err = ERROR_SUCCESS;
        HANDLE hProbe = openWinDeviceWithSharingRetry(vpath, 0, 0, probe_err, 4, 25);
        if (hProbe == INVALID_HANDLE_VALUE) {
            (void)probe_err;
            continue;
        }
        const auto disk_nums = getVolumeDiskNumbers(hProbe);
        ::CloseHandle(hProbe);

        if (std::find(disk_nums.begin(), disk_nums.end(), disk_number) == disk_nums.end()) {
            continue;
        }

        // Windows Defender / Indexer / Explorer 等の一時的な共有競合に備えて FILE_SHARE_DELETE 付きで再試行する
        DWORD open_err = ERROR_SUCCESS;
        bool opened_writable = !read_only_lock;
        const DWORD desired_vol_access = read_only_lock ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
        HANDLE hVol = openWinDeviceWithSharingRetry(vpath, desired_vol_access, 0, open_err, 12, 75);
        if (hVol == INVALID_HANDLE_VALUE && !read_only_lock && !strict_on_contention &&
            (open_err == static_cast<DWORD>(ERROR_WRITE_PROTECT) || open_err == ERROR_ACCESS_DENIED)) {
            // イジェクト時はライトプロテクトメディア向けに GENERIC_READ でロック・ディスマウントを試行
            opened_writable = false;
            hVol = openWinDeviceWithSharingRetry(vpath, GENERIC_READ, 0, open_err, 4);
        }
        if (hVol == INVALID_HANDLE_VALUE) {
            if (isVanishedVolumeWinError(open_err) ||
                (read_only_lock && open_err == static_cast<DWORD>(ERROR_UNRECOGNIZED_VOLUME)) ||
                !isVolumeStillAliveOnDiskWin(vpath, disk_number)) {
                // 消滅ボリュームまたはOS未認識フォーマットの生ボリュームはロック競合と区別してスキップ
                continue;
            }
            if (out_contention_err && *out_contention_err == ERROR_SUCCESS) {
                *out_contention_err = (open_err != ERROR_SUCCESS) ? open_err : ERROR_ACCESS_DENIED;
            }
            all_live_volumes_locked = false;
            if (!strict_on_contention) {
                continue;
            }
            unlockAndCloseVolumesWithoutDismount(locked);
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ドライブを書き込みモードで開けません (") + device_path + "): " + formatWinError(open_err)
            );
        }

        const auto verify_nums = getVolumeDiskNumbers(hVol);
        if (std::find(verify_nums.begin(), verify_nums.end(), disk_number) == verify_nums.end()) {
            ::CloseHandle(hVol);
            continue;
        }

        DWORD bytes_ret = 0;
        BOOL lock_ok = FALSE;
        DWORD last_lock_err = ERROR_SUCCESS;
        for (int retry = 0; retry < 12; ++retry) {
            if (::DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr)) {
                lock_ok = TRUE;
                break;
            }
            last_lock_err = ::GetLastError();
            if (isVanishedVolumeWinError(last_lock_err) || isUnmountedRawVolumeLockErrorWin(last_lock_err)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(75));
        }

        if (!lock_ok) {
            ::CloseHandle(hVol);
            if (isVanishedVolumeWinError(last_lock_err) || !isVolumeStillAliveOnDiskWin(vpath, disk_number)) {
                // 消滅ボリューム（パーティション削除直後の非同期解体中など）はロック競合と区別してスキップ
                continue;
            }
            if (read_only_lock && isUnmountedRawVolumeLockErrorWin(last_lock_err)) {
                // ファイルシステム未マウントまたは独自フォーマットの生ボリュームPDOはロック競合ではないためスキップ
                continue;
            }
            if (out_contention_err && *out_contention_err == ERROR_SUCCESS) {
                *out_contention_err = (last_lock_err != ERROR_SUCCESS) ? last_lock_err : ERROR_ACCESS_DENIED;
            }
            all_live_volumes_locked = false;
            if (!strict_on_contention) {
                continue;
            }
            unlockAndCloseVolumesWithoutDismount(locked);
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ドライブを書き込みモードで開けません (") + device_path + "): " + formatWinError(last_lock_err)
            );
        }

        if (opened_writable && flush_before_lock_hold) {
            (void)::FlushFileBuffers(hVol);
        }

        // ディスマウントせず FSCTL_LOCK_VOLUME を保持したまま登録（解放はクローズ時の releaseLockedVolumes 等で行う）
        already_locked.insert(vpath_key);
        LockedWinVolume entry;
        entry.handle = hVol;
        entry.volume_path = std::move(vpath);
        locked.push_back(std::move(entry));
    } while (::FindNextVolumeW(hFind, vol_name, MAX_PATH));

    return all_live_volumes_locked;
}

void closeAllWinOpenDevices() {
    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    std::map<int, WinOpenDevice> copy;
    std::map<std::string, WinAutoMountGuardEntry> guards_copy;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        copy.swap(g_winOpenDevices);
        guards_copy.swap(g_winAutoMountGuards);
    }
    for (auto& kv : copy) {
        if (kv.second.handle != INVALID_HANDLE_VALUE && kv.second.handle != nullptr) {
            if (kv.second.borrowed_from_automount_guard) {
                dismountUnlockAndCloseGuardedHandleWin(kv.second.handle);
            } else {
                ::CloseHandle(kv.second.handle);
            }
        }
        releaseLockedVolumes(kv.second.locked_volumes);
    }
    for (auto& gkv : guards_copy) {
        releaseWinAutoMountGuardEntryHandles(gkv.second);
    }
}

void tryCloseAllWinOpenDevicesFailsafe() {
    std::unique_lock<std::mutex> io_lk(g_winIoMutex, std::try_to_lock);
    if (!io_lk.owns_lock()) {
        return;
    }
    std::map<int, WinOpenDevice> copy;
    std::map<std::string, WinAutoMountGuardEntry> guards_copy;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        copy.swap(g_winOpenDevices);
        guards_copy.swap(g_winAutoMountGuards);
    }
    for (auto& kv : copy) {
        if (kv.second.handle != INVALID_HANDLE_VALUE && kv.second.handle != nullptr) {
            if (kv.second.borrowed_from_automount_guard) {
                dismountUnlockAndCloseGuardedHandleWin(kv.second.handle);
            } else {
                ::CloseHandle(kv.second.handle);
            }
        }
        releaseLockedVolumes(kv.second.locked_volumes);
    }
    for (auto& gkv : guards_copy) {
        releaseWinAutoMountGuardEntryHandles(gkv.second);
    }
}

std::wstring getCurrentModulePathDynamic() {
    std::wstring buf(1024, L'\0');
    while (buf.size() <= 32768) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            const DWORD err = ::GetLastError();
            (void)err;
            return {};
        }
        if (len < buf.size()) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            break;
        }
        buf.resize(std::min<size_t>(buf.size() * 2, 32768), L'\0');
    }
    return {};
}

std::wstring getSystemDirectoryDynamic() {
    std::wstring buf(MAX_PATH, L'\0');
    UINT len = ::GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (len >= buf.size()) {
        buf.assign(static_cast<size_t>(len) + 2, L'\0');
        len = ::GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    }
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return buf;
}

std::wstring getWindowsDirectoryDynamic() {
    std::wstring buf(MAX_PATH, L'\0');
    UINT len = ::GetWindowsDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (len >= buf.size()) {
        buf.assign(static_cast<size_t>(len) + 2, L'\0');
        len = ::GetWindowsDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    }
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return buf;
}

std::wstring getTempPathDynamic() {
    std::wstring buf(MAX_PATH + 2, L'\0');
    DWORD len = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
    if (len >= buf.size()) {
        buf.assign(static_cast<size_t>(len) + 2, L'\0');
        len = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
    }
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return buf;
}

std::wstring trimWideWhitespaceAndQuotes(const std::wstring& ws) {
    size_t a = 0;
    size_t b = ws.size();
    while (a < b && (ws[a] == L' ' || ws[a] == L'\t' || ws[a] == L'\r' || ws[a] == L'\n' || ws[a] == L'"')) {
        ++a;
    }
    while (b > a && (ws[b - 1] == L' ' || ws[b - 1] == L'\t' || ws[b - 1] == L'\r' || ws[b - 1] == L'\n' || ws[b - 1] == L'"')) {
        --b;
    }
    return ws.substr(a, b - a);
}

std::wstring expandEnvVarsWideDynamic(const std::wstring& ws) {
    if (ws.find(L'%') == std::wstring::npos) {
        return ws;
    }
    const DWORD needed = ::ExpandEnvironmentStringsW(ws.c_str(), nullptr, 0);
    if (needed == 0 || needed > 32768U) {
        return ws;
    }
    std::wstring out(static_cast<size_t>(needed) + 2, L'\0');
    const DWORD got = ::ExpandEnvironmentStringsW(ws.c_str(), out.data(), static_cast<DWORD>(out.size()));
    if (got == 0 || got > out.size()) {
        return ws;
    }
    while (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

bool isRemoteUncWidePath(const std::wstring& ws) {
    const std::wstring low = toLowerWideAscii(ws);
    if (low.rfind(L"\\\\?\\unc\\", 0) == 0 || low.rfind(L"\\??\\unc\\", 0) == 0) {
        return true;
    }
    if (low.rfind(L"\\\\", 0) == 0) {
        if (low.rfind(L"\\\\?\\", 0) == 0 || low.rfind(L"\\\\.\\", 0) == 0) {
            return false;
        }
        return true;
    }
    return false;
}

bool isNetworkRedirectorNtDevice(const std::wstring& nt_dev_low) {
    return nt_dev_low.rfind(L"\\device\\lanmanredirector", 0) == 0 ||
           nt_dev_low.rfind(L"\\device\\mup", 0) == 0 ||
           nt_dev_low.rfind(L"\\device\\webdavredirector", 0) == 0 ||
           nt_dev_low.rfind(L"\\device\\rdpdr", 0) == 0;
}

void addProtectedDiskNumberWin(std::set<std::string>& sys_disks, int disk_num) {
    if (disk_num < 0) return;
    const std::string num = std::to_string(disk_num);
    sys_disks.insert("\\\\.\\PHYSICALDRIVE" + num);
    sys_disks.insert("PHYSICALDRIVE" + num);
    sys_disks.insert("PhysicalDrive" + num);
}

void protectVolumeDeviceHandlePathWin(std::set<std::string>& sys_disks, const std::wstring& raw_dev_path) {
    std::wstring dev_path = raw_dev_path;
    for (wchar_t& wc : dev_path) {
        if (wc == L'/') wc = L'\\';
    }
    while (dev_path.size() > 4 && dev_path.back() == L'\\') {
        dev_path.pop_back();
    }
    if (dev_path.empty() || isRemoteUncWidePath(dev_path)) {
        return;
    }

    const int direct_pd = parsePhysicalDriveNumber(fromWideUtf8(dev_path.c_str()));
    if (direct_pd >= 0) {
        addProtectedDiskNumberWin(sys_disks, direct_pd);
    }

    DWORD dev_open_err = ERROR_SUCCESS;
    HANDLE hDev = openWinDeviceWithSharingRetry(dev_path, 0, 0, dev_open_err, 4, 25);
    if (hDev != INVALID_HANDLE_VALUE) {
        for (int dn : getVolumeDiskNumbers(hDev)) {
            addProtectedDiskNumberWin(sys_disks, dn);
        }
        ::CloseHandle(hDev);
    }
}

void extractAndProtectVolumeGuidInPathWin(std::set<std::string>& sys_disks, const std::wstring& wpath) {
    const std::wstring low = toLowerWideAscii(wpath);
    size_t search_from = 0;
    while (search_from < low.size()) {
        const size_t vpos = low.find(L"volume{", search_from);
        if (vpos == std::wstring::npos) break;
        const size_t brace_open = vpos + 6;
        const size_t brace_close = low.find(L'}', brace_open + 1);
        if (brace_close != std::wstring::npos && brace_close - (brace_open + 1) == 36) {
            const std::wstring guid_with_braces = wpath.substr(brace_open, 38);
            const std::wstring vol_dev = L"\\\\?\\Volume" + guid_with_braces;
            sys_disks.insert(toUpperAscii(fromWideUtf8(vol_dev.c_str())));
            protectVolumeDeviceHandlePathWin(sys_disks, vol_dev);
        }
        search_from = vpos + 7;
    }
}

void extractAndProtectGlobalRootDeviceWin(std::set<std::string>& sys_disks, const std::wstring& wpath) {
    std::wstring norm = wpath;
    for (wchar_t& wc : norm) {
        if (wc == L'/') wc = L'\\';
    }
    const std::wstring low = toLowerWideAscii(norm);
    size_t dev_rel_pos = std::wstring::npos;
    if (low.rfind(L"\\\\?\\globalroot\\", 0) == 0 || low.rfind(L"\\\\.\\globalroot\\", 0) == 0) {
        dev_rel_pos = 15;
    } else if (low.rfind(L"\\device\\", 0) == 0) {
        dev_rel_pos = 1;
    }
    if (dev_rel_pos == std::wstring::npos) {
        return;
    }
    while (dev_rel_pos < norm.size() && norm[dev_rel_pos] == L'\\') {
        ++dev_rel_pos;
    }
    const std::wstring rem = norm.substr(dev_rel_pos);
    std::vector<std::wstring> parts;
    size_t p = 0;
    while (p < rem.size() && parts.size() < 5) {
        const size_t nxt = rem.find(L'\\', p);
        const std::wstring seg = (nxt == std::wstring::npos) ? rem.substr(p) : rem.substr(p, nxt - p);
        if (!seg.empty()) {
            parts.push_back(seg);
        }
        if (nxt == std::wstring::npos) break;
        p = nxt + 1;
    }
    if (parts.size() < 2 || toLowerWideAscii(parts[0]) != L"device") {
        return;
    }
    const std::wstring nt_check = L"\\device\\" + toLowerWideAscii(parts[1]);
    if (isNetworkRedirectorNtDevice(nt_check)) {
        return;
    }

    const std::wstring cand1 = L"\\\\?\\GLOBALROOT\\Device\\" + parts[1];
    protectVolumeDeviceHandlePathWin(sys_disks, cand1);

    if (parts.size() >= 3) {
        const std::wstring cand2 = cand1 + L"\\" + parts[2];
        protectVolumeDeviceHandlePathWin(sys_disks, cand2);

        const std::wstring p1_low = toLowerWideAscii(parts[1]);
        const std::wstring p2_low = toLowerWideAscii(parts[2]);
        if (p1_low.rfind(L"harddisk", 0) == 0 && p1_low.size() > 8) {
            const std::wstring digits = p1_low.substr(8);
            const bool all_digits = std::all_of(digits.begin(), digits.end(), [](wchar_t c) {
                return c >= L'0' && c <= L'9';
            });
            if (all_digits && (p2_low.rfind(L"partition", 0) == 0 || p2_low.rfind(L"dr", 0) == 0)) {
                protectVolumeDeviceHandlePathWin(sys_disks, cand1 + L"\\Partition0");
                try {
                    addProtectedDiskNumberWin(sys_disks, std::stoi(fromWideUtf8(digits.c_str())));
                } catch (...) {
                }
            }
        }
    }
}

std::wstring normalizeNtAndExtendedPathWin(const std::wstring& raw_in) {
    std::wstring s = expandEnvVarsWideDynamic(trimWideWhitespaceAndQuotes(raw_in));
    for (wchar_t& wc : s) {
        if (wc == L'/') wc = L'\\';
    }
    const std::wstring low = toLowerWideAscii(s);
    if (low.rfind(L"\\??\\", 0) == 0) {
        const std::wstring rest = s.substr(4);
        const std::wstring rest_low = low.substr(4);
        if (rest_low.rfind(L"unc\\", 0) == 0) {
            return L"\\\\" + rest.substr(4);
        }
        if (rest.size() >= 2 && rest[1] == L':' &&
            ((rest[0] >= L'A' && rest[0] <= L'Z') || (rest[0] >= L'a' && rest[0] <= L'z'))) {
            return rest;
        }
        if (rest_low.rfind(L"volume{", 0) == 0 || rest_low.rfind(L"globalroot\\", 0) == 0) {
            return L"\\\\?\\" + rest;
        }
        if (rest_low.rfind(L"physicaldrive", 0) == 0) {
            return L"\\\\.\\" + rest;
        }
        if (rest_low.rfind(L"harddiskvolume", 0) == 0 || rest_low.rfind(L"harddisk", 0) == 0) {
            return L"\\\\?\\GLOBALROOT\\Device\\" + rest;
        }
        return L"\\\\?\\" + rest;
    }
    if (low.rfind(L"\\device\\", 0) == 0) {
        return L"\\\\?\\GLOBALROOT" + s;
    }
    return s;
}

bool extractDriveLetterFromWidePath(const std::wstring& ws, wchar_t& out_upper_letter, size_t& out_after_colon_idx) {
    if (ws.size() >= 2 && ws[1] == L':') {
        const wchar_t c = ws[0];
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) {
            out_upper_letter = (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c;
            out_after_colon_idx = 2;
            return true;
        }
    }
    if (ws.size() >= 6 &&
        (ws.rfind(L"\\\\?\\", 0) == 0 || ws.rfind(L"\\\\.\\", 0) == 0) &&
        ws[5] == L':') {
        const wchar_t c = ws[4];
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) {
            out_upper_letter = (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c;
            out_after_colon_idx = 6;
            return true;
        }
    }
    return false;
}

void protectSingleDriveLetterWin(std::set<std::string>& sys_disks, wchar_t upper_letter) {
    if (upper_letter < L'A' || upper_letter > L'Z') return;
    const std::wstring vol_dev = std::wstring(L"\\\\.\\") + upper_letter + L":";
    sys_disks.insert(std::string("\\\\.\\") + static_cast<char>(upper_letter) + ":");
    protectVolumeDeviceHandlePathWin(sys_disks, vol_dev);
}

std::vector<std::wstring> queryDosDeviceTargetsDynamic(const wchar_t* dos_dev_name) {
    std::vector<std::wstring> targets;
    if (!dos_dev_name || dos_dev_name[0] == L'\0') return targets;
    std::wstring buf(1024, L'\0');
    while (buf.size() <= 32768) {
        const DWORD n = ::QueryDosDeviceW(dos_dev_name, buf.data(), static_cast<DWORD>(buf.size()));
        if (n > 0) {
            size_t idx = 0;
            while (idx < n && buf[idx] != L'\0') {
                std::wstring item(buf.data() + idx);
                idx += item.size() + 1;
                if (!item.empty()) {
                    targets.push_back(std::move(item));
                }
            }
            return targets;
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER || buf.size() >= 32768) {
            break;
        }
        buf.resize(std::min<size_t>(buf.size() * 2, 32768), L'\0');
    }
    return targets;
}

bool parseFloppyNtTargetNumberWin(const std::wstring& raw_target, int& out_floppy_num, std::wstring* out_norm_low = nullptr) {
    out_floppy_num = -1;
    std::wstring low = toLowerWideAscii(raw_target);
    while (!low.empty() && low.back() == L'\\') {
        low.pop_back();
    }
    auto parseOptionalLeadingDigits = [](const std::wstring& s) -> int {
        size_t len = 0;
        while (len < s.size() && s[len] >= L'0' && s[len] <= L'9') {
            ++len;
        }
        if (len == 0 || len > 6) return -1;
        try {
            return std::stoi(fromWideUtf8(s.substr(0, len).c_str()));
        } catch (...) {
            return -1;
        }
    };

    if (low.rfind(L"\\device\\floppypdo", 0) == 0) {
        out_floppy_num = parseOptionalLeadingDigits(low.substr(17));
        if (out_norm_low) *out_norm_low = std::move(low);
        return true;
    }
    if (low.rfind(L"\\device\\floppy", 0) == 0) {
        const std::wstring suffix = low.substr(14);
        if (suffix.empty()) {
            if (out_norm_low) *out_norm_low = std::move(low);
            return true;
        }
        if (suffix[0] >= L'0' && suffix[0] <= L'9') {
            const bool all_digits = std::all_of(suffix.begin(), suffix.end(), [](wchar_t c) {
                return c >= L'0' && c <= L'9';
            });
            if (all_digits) {
                out_floppy_num = parseOptionalLeadingDigits(suffix);
                if (out_norm_low) *out_norm_low = std::move(low);
                return true;
            }
        }
    }
    return false;
}

// QueryDosDeviceW によるカーネルフロッピー名前空間 (\Device\FloppyN および \Device\FloppyPDO...) 判定
bool queryFloppyDosDeviceNumberWin(
    char upper_letter,
    int& out_floppy_num,
    std::wstring* out_matched_nt_target_low = nullptr
) {
    out_floppy_num = -1;
    if (out_matched_nt_target_low) out_matched_nt_target_low->clear();
    const unsigned char uc = static_cast<unsigned char>(upper_letter);
    if (!std::isalpha(uc)) {
        return false;
    }
    const wchar_t up_w = static_cast<wchar_t>(std::toupper(uc));
    const wchar_t dos_name[3] = {up_w, L':', L'\0'};
    const auto targets = queryDosDeviceTargetsDynamic(dos_name);

    for (const auto& tgt : targets) {
        if (parseFloppyNtTargetNumberWin(tgt, out_floppy_num, out_matched_nt_target_low)) {
            return true;
        }
    }
    return false;
}

std::wstring resolveSubstAndProtectDriveLettersWin(std::set<std::string>& sys_disks, const std::wstring& start_path) {
    std::wstring cur = start_path;
    for (int hop = 0; hop < 8; ++hop) {
        wchar_t letter = L'\0';
        size_t after_colon = 0;
        if (!extractDriveLetterFromWidePath(cur, letter, after_colon)) {
            break;
        }
        protectSingleDriveLetterWin(sys_disks, letter);

        const wchar_t dos_name[3] = {letter, L':', L'\0'};
        const auto targets = queryDosDeviceTargetsDynamic(dos_name);
        std::wstring subst_next;
        for (const auto& tgt : targets) {
            const std::wstring tgt_low = toLowerWideAscii(tgt);
            if (isNetworkRedirectorNtDevice(tgt_low)) {
                return {};
            }
            if (tgt_low.rfind(L"\\device\\", 0) == 0) {
                extractAndProtectGlobalRootDeviceWin(sys_disks, tgt);
            } else if (tgt_low.rfind(L"\\??\\", 0) == 0 && subst_next.empty()) {
                std::wstring mapped_base = normalizeNtAndExtendedPathWin(tgt);
                while (mapped_base.size() > 3 && mapped_base.back() == L'\\') {
                    mapped_base.pop_back();
                }
                std::wstring suffix = cur.substr(after_colon);
                if (!suffix.empty() && suffix[0] != L'\\') {
                    suffix = L"\\" + suffix;
                }
                subst_next = mapped_base + suffix;
            }
        }
        if (subst_next.empty() || subst_next == cur) {
            break;
        }
        cur = std::move(subst_next);
        extractAndProtectVolumeGuidInPathWin(sys_disks, cur);
        if (isRemoteUncWidePath(cur)) {
            return {};
        }
    }
    return cur;
}

void protectMountPointChainForPathWin(std::set<std::string>& sys_disks, const std::wstring& wpath) {
    if (wpath.empty() || isRemoteUncWidePath(wpath)) return;
    const size_t cap = std::max<size_t>(wpath.size() + 64, 1024);
    std::wstring probe = wpath;
    std::set<std::wstring> seen_mps;

    // 多段フォルダマウントポイント (例: C:\MountA\MountB\...) でも中間マウントボリュームを飛ばさずルートまで遡及保護する
    for (int hop = 0; hop < 8 && !probe.empty(); ++hop) {
        std::wstring mp_buf(cap, L'\0');
        if (!::GetVolumePathNameW(probe.c_str(), mp_buf.data(), static_cast<DWORD>(mp_buf.size()))) {
            break;
        }
        std::wstring mp(mp_buf.c_str());
        if (mp.empty() || isRemoteUncWidePath(mp)) {
            break;
        }

        wchar_t host_letter = L'\0';
        size_t after_colon = 0;
        if (extractDriveLetterFromWidePath(mp, host_letter, after_colon)) {
            protectSingleDriveLetterWin(sys_disks, host_letter);
        }

        if (mp.back() != L'\\') {
            mp.push_back(L'\\');
        }
        if (!seen_mps.insert(toLowerWideAscii(mp)).second) {
            break;
        }

        wchar_t vol_guid_buf[128] = {};
        if (::GetVolumeNameForVolumeMountPointW(mp.c_str(), vol_guid_buf, 128)) {
            std::wstring vguid(vol_guid_buf);
            extractAndProtectVolumeGuidInPathWin(sys_disks, vguid);
            while (!vguid.empty() && vguid.back() == L'\\') {
                vguid.pop_back();
            }
            if (!vguid.empty()) {
                sys_disks.insert(toUpperAscii(fromWideUtf8(vguid.c_str())));
                protectVolumeDeviceHandlePathWin(sys_disks, vguid);
            }
        }

        std::wstring trimmed_mp = mp;
        while (trimmed_mp.size() > 3 && trimmed_mp.back() == L'\\') {
            trimmed_mp.pop_back();
        }
        const size_t parent_sep = trimmed_mp.find_last_of(L'\\');
        if (parent_sep == std::wstring::npos || (after_colon > 0 && parent_sep < after_colon)) {
            break;
        }
        std::wstring next_probe = (after_colon > 0 && parent_sep == after_colon)
            ? (trimmed_mp.substr(0, after_colon) + L"\\")
            : trimmed_mp.substr(0, parent_sep);
        if (next_probe == probe) {
            break;
        }
        probe = std::move(next_probe);
    }
}

std::wstring queryFinalPathByHandleDynamic(HANDLE hFile, DWORD flags) {
    std::wstring buf(1024, L'\0');
    DWORD ret = ::GetFinalPathNameByHandleW(hFile, buf.data(), static_cast<DWORD>(buf.size()), flags);
    if (ret >= buf.size() && ret <= 32768U) {
        buf.assign(static_cast<size_t>(ret) + 2, L'\0');
        ret = ::GetFinalPathNameByHandleW(hFile, buf.data(), static_cast<DWORD>(buf.size()), flags);
    }
    if (ret == 0 || ret >= buf.size()) {
        return {};
    }
    buf.resize(ret);
    return buf;
}

bool stepParentDirectoryForProbeWin(std::wstring& cur) {
    while (cur.size() > 3 && cur.back() == L'\\') {
        if (cur.size() == 7 && (cur.rfind(L"\\\\?\\", 0) == 0 || cur.rfind(L"\\\\.\\", 0) == 0) && cur[5] == L':') {
            return false;
        }
        const std::wstring low = toLowerWideAscii(cur);
        if (low.rfind(L"\\\\?\\volume{", 0) == 0 && cur.size() <= 50) {
            return false;
        }
        cur.pop_back();
    }
    if (cur.size() <= 3 && cur.size() >= 2 && cur[1] == L':') {
        return false;
    }
    const size_t sep = cur.find_last_of(L'\\');
    if (sep == std::wstring::npos) {
        return false;
    }
    if (sep == 2 && cur[1] == L':') {
        const std::wstring root = cur.substr(0, 3);
        if (root == cur) return false;
        cur = root;
        return true;
    }
    if (sep == 6 && (cur.rfind(L"\\\\?\\", 0) == 0 || cur.rfind(L"\\\\.\\", 0) == 0) && cur[5] == L':') {
        const std::wstring root = cur.substr(0, 7);
        if (root == cur) return false;
        cur = root;
        return true;
    }
    const std::wstring low_prefix = toLowerWideAscii(cur.substr(0, sep));
    if (low_prefix == L"\\\\?" || low_prefix == L"\\\\." ||
        low_prefix == L"\\\\?\\globalroot" || low_prefix == L"\\\\?\\globalroot\\device") {
        return false;
    }
    if (low_prefix.rfind(L"\\\\?\\volume{", 0) == 0 && sep <= 49) {
        const std::wstring vroot = cur.substr(0, sep + 1);
        if (vroot == cur) return false;
        cur = vroot;
        return true;
    }
    cur.resize(sep);
    return !cur.empty();
}

void trimNonRootTrailingSlashesWin(std::wstring& p) {
    while (p.size() > 3 && p.back() == L'\\') {
        if (p.size() == 7 && (p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\\\.\\", 0) == 0) && p[5] == L':') {
            break;
        }
        const std::wstring low = toLowerWideAscii(p);
        if (low.rfind(L"\\\\?\\volume{", 0) == 0 && p.size() <= 50) {
            break;
        }
        p.pop_back();
    }
}

void protectReparseResolvedTargetWin(std::set<std::string>& sys_disks, const std::wstring& wpath) {
    if (wpath.empty() || isRemoteUncWidePath(wpath)) return;

    std::wstring probe = wpath;
    trimNonRootTrailingSlashesWin(probe);
    HANDLE hTarget = INVALID_HANDLE_VALUE;
    for (int depth = 0; depth < 32; ++depth) {
        DWORD target_open_err = ERROR_SUCCESS;
        hTarget = openWinDeviceWithSharingRetry(probe, 0, FILE_FLAG_BACKUP_SEMANTICS, target_open_err, 2, 15);
        if (hTarget != INVALID_HANDLE_VALUE) {
            break;
        }
        if (!stepParentDirectoryForProbeWin(probe)) {
            break;
        }
    }
    if (hTarget == INVALID_HANDLE_VALUE) {
        return;
    }

    const std::wstring final_guid = queryFinalPathByHandleDynamic(hTarget, VOLUME_NAME_GUID);
    if (!final_guid.empty()) {
        extractAndProtectVolumeGuidInPathWin(sys_disks, final_guid);
    }

    const std::wstring final_dos = queryFinalPathByHandleDynamic(hTarget, VOLUME_NAME_DOS);
    if (!final_dos.empty() && !isRemoteUncWidePath(final_dos)) {
        wchar_t dos_letter = L'\0';
        size_t after_colon = 0;
        if (extractDriveLetterFromWidePath(final_dos, dos_letter, after_colon)) {
            protectSingleDriveLetterWin(sys_disks, dos_letter);
        }
        protectMountPointChainForPathWin(sys_disks, final_dos);
    }

    const std::wstring final_nt = queryFinalPathByHandleDynamic(hTarget, VOLUME_NAME_NT);
    if (!final_nt.empty()) {
        extractAndProtectGlobalRootDeviceWin(sys_disks, final_nt);
    }

    ::CloseHandle(hTarget);
}

void protectPathAndBackingDisksWin(std::set<std::string>& sys_disks, const std::wstring& raw_candidate) {
    const std::wstring norm = normalizeNtAndExtendedPathWin(raw_candidate);
    if (norm.empty() || isRemoteUncWidePath(norm)) {
        return;
    }

    const int direct_pd = parsePhysicalDriveNumber(fromWideUtf8(norm.c_str()));
    if (direct_pd >= 0) {
        addProtectedDiskNumberWin(sys_disks, direct_pd);
        return;
    }

    extractAndProtectVolumeGuidInPathWin(sys_disks, norm);
    extractAndProtectGlobalRootDeviceWin(sys_disks, norm);

    const std::wstring subst_resolved = resolveSubstAndProtectDriveLettersWin(sys_disks, norm);
    if (subst_resolved.empty()) {
        return;
    }

    extractAndProtectVolumeGuidInPathWin(sys_disks, subst_resolved);
    extractAndProtectGlobalRootDeviceWin(sys_disks, subst_resolved);
    protectMountPointChainForPathWin(sys_disks, subst_resolved);
    protectReparseResolvedTargetWin(sys_disks, subst_resolved);
}

void queryRegistryStringsReadOnlyWin(
    HKEY root_key,
    const wchar_t* subkey_path,
    const wchar_t* value_name,
    std::vector<std::wstring>& out_values
) {
    HKEY hKey = nullptr;
    if (::RegOpenKeyExW(root_key, subkey_path, 0, KEY_READ, &hKey) != ERROR_SUCCESS || hKey == nullptr) {
        return;
    }

    DWORD reg_type = 0;
    DWORD data_bytes = 0;
    LONG qres = ::RegQueryValueExW(hKey, value_name, nullptr, &reg_type, nullptr, &data_bytes);
    if (qres == ERROR_SUCCESS && data_bytes > 0 && data_bytes <= 4U * 1024U * 1024U &&
        (reg_type == REG_MULTI_SZ || reg_type == REG_SZ || reg_type == REG_EXPAND_SZ)) {
        const size_t aligned_cap = ((static_cast<size_t>(data_bytes) + sizeof(wchar_t) - 1) / sizeof(wchar_t)) * sizeof(wchar_t);
        std::vector<uint8_t> raw_buf(aligned_cap + sizeof(wchar_t) * 2, 0);
        DWORD got_bytes = data_bytes;
        qres = ::RegQueryValueExW(hKey, value_name, nullptr, &reg_type, raw_buf.data(), &got_bytes);
        if (qres == ERROR_SUCCESS && got_bytes > 0 && got_bytes <= data_bytes) {
            const size_t max_wchars = static_cast<size_t>(got_bytes) / sizeof(wchar_t);
            std::fill(raw_buf.begin() + static_cast<std::ptrdiff_t>(max_wchars * sizeof(wchar_t)), raw_buf.end(), uint8_t{0});
            const auto* wptr = reinterpret_cast<const wchar_t*>(raw_buf.data());
            if (reg_type == REG_MULTI_SZ) {
                size_t idx = 0;
                while (idx < max_wchars && wptr[idx] != L'\0') {
                    std::wstring entry(wptr + idx);
                    idx += entry.size() + 1;
                    if (!entry.empty()) {
                        out_values.push_back(std::move(entry));
                    }
                }
            } else {
                std::wstring entry(wptr);
                if (!entry.empty()) {
                    out_values.push_back(std::move(entry));
                }
            }
        }
    }

    ::RegCloseKey(hKey);
}

bool hasAnyProtectedPhysicalDiskNumberWin(const std::set<std::string>& sys_disks) {
    for (const auto& entry : sys_disks) {
        if (parsePhysicalDriveNumber(entry) >= 0) {
            return true;
        }
    }
    return false;
}

std::set<std::string> localGetSystemRootDisks(bool apply_disk0_fallback_if_empty = true) {
    std::set<std::string> sys_disks;

    // 1. Windows / System フォルダ、Temp 実体パス、起動元 EXE 実体パス（マウントポイント・NTFSジャンクション・SUBST 解決込み）
    protectPathAndBackingDisksWin(sys_disks, getSystemDirectoryDynamic());
    protectPathAndBackingDisksWin(sys_disks, getWindowsDirectoryDynamic());
    protectPathAndBackingDisksWin(sys_disks, getTempPathDynamic());
    protectPathAndBackingDisksWin(sys_disks, getCurrentModulePathDynamic());

    // 2. レジストリ（KEY_READ 読み取り専用・無痕跡）から稼働中ブート区画／ページファイル／スワップファイル／クラッシュダンプ先を保護
    std::vector<std::wstring> reg_paths;
    static constexpr const wchar_t* kSetupKey =
        L"SYSTEM\\Setup";
    static constexpr const wchar_t* kMemMgmtKey =
        L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management";
    static constexpr const wchar_t* kCrashCtrlKey =
        L"SYSTEM\\CurrentControlSet\\Control\\CrashControl";

    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kSetupKey, L"SystemPartition", reg_paths);
    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kMemMgmtKey, L"ExistingPageFiles", reg_paths);
    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kMemMgmtKey, L"ExistingSwapFiles", reg_paths);
    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kMemMgmtKey, L"DedicatedDumpFile", reg_paths);
    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kCrashCtrlKey, L"DumpFile", reg_paths);
    queryRegistryStringsReadOnlyWin(HKEY_LOCAL_MACHINE, kCrashCtrlKey, L"DedicatedDumpFile", reg_paths);

    for (const auto& rp : reg_paths) {
        protectPathAndBackingDisksWin(sys_disks, rp);
    }

    if (apply_disk0_fallback_if_empty && !hasAnyProtectedPhysicalDiskNumberWin(sys_disks)) {
        addProtectedDiskNumberWin(sys_disks, 0);
    }
    return sys_disks;
}

bool containsProtectedKeyUpperWin(const std::set<std::string>& sys_disks, const std::string& candidate_key) {
    const std::string target_up = toUpperAscii(trimAscii(candidate_key));
    if (target_up.empty()) return false;
    if (sys_disks.count(target_up) > 0 || sys_disks.count(candidate_key) > 0) {
        return true;
    }
    for (const auto& entry : sys_disks) {
        if (toUpperAscii(trimAscii(entry)) == target_up) {
            return true;
        }
    }
    return false;
}

bool isDiskNumberProtectedWin(const std::set<std::string>& sys_disks, int disk_num) {
    if (disk_num < 0) return false;
    const std::string num = std::to_string(disk_num);
    return containsProtectedKeyUpperWin(sys_disks, "\\\\.\\PHYSICALDRIVE" + num) ||
           containsProtectedKeyUpperWin(sys_disks, "PHYSICALDRIVE" + num);
}

bool isDeviceInSystemDiskSetWin(const std::string& device_path, const std::set<std::string>& sys_disks) {
    std::string trimmed = trimAscii(device_path);
    while (trimmed.size() > 4 && (trimmed.back() == '\\' || trimmed.back() == '/')) {
        trimmed.pop_back();
    }
    if (trimmed.empty()) {
        return false;
    }
    if (containsProtectedKeyUpperWin(sys_disks, trimmed)) {
        return true;
    }

    const int disk_num = resolvePhysicalDiskNumberWin(trimmed);
    if (disk_num >= 0) {
        return isDiskNumberProtectedWin(sys_disks, disk_num);
    }

    const std::wstring wdev = normalizeNtAndExtendedPathWin(toWideUtf8(trimmed));
    wchar_t letter = L'\0';
    size_t after_colon = 0;
    if (extractDriveLetterFromWidePath(wdev, letter, after_colon)) {
        const std::string drv_key = std::string("\\\\.\\") + static_cast<char>(letter) + ":";
        if (containsProtectedKeyUpperWin(sys_disks, drv_key)) {
            return true;
        }
        int dummy_floppy_num = -1;
        if (after_colon == wdev.size() &&
            queryFloppyDosDeviceNumberWin(static_cast<char>(letter), dummy_floppy_num)) {
            return false;
        }
    }

    const std::wstring low = toLowerWideAscii(wdev);
    const size_t vpos = low.find(L"volume{");
    if (vpos != std::wstring::npos) {
        const size_t bclose = low.find(L'}', vpos + 7);
        if (bclose != std::wstring::npos && bclose - (vpos + 7) == 36) {
            const std::string vkey = "\\\\?\\VOLUME" + toUpperAscii(fromWideUtf8(wdev.substr(vpos + 6, 38).c_str()));
            if (containsProtectedKeyUpperWin(sys_disks, vkey)) {
                return true;
            }
        }
    }

    if (!isRemoteUncWidePath(wdev)) {
        std::wstring open_target = wdev;
        if (letter != L'\0' && after_colon == open_target.size()) {
            open_target = std::wstring(L"\\\\.\\") + letter + L":";
        }
        DWORD probe_open_err = ERROR_SUCCESS;
        HANDLE hProbe = openWinDeviceWithSharingRetry(open_target, 0, 0, probe_open_err, 4, 25);
        if (hProbe != INVALID_HANDLE_VALUE) {
            const auto nums = getVolumeDiskNumbers(hProbe);
            ::CloseHandle(hProbe);
            for (int dn : nums) {
                if (isDiskNumberProtectedWin(sys_disks, dn)) {
                    return true;
                }
            }
        }
    }
    return false;
}

void ensureNotSystemDiskWin(const std::string& device_path, bool require_whole_disk_for_write = false) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidWinRawWriteDiskPath(trimmed)
        : isValidWinRawDevicePath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    if (isDeviceInSystemDiskSetWin(trimmed, localGetSystemRootDisks())) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? Raw2DDManager::I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : Raw2DDManager::I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
}

bool querySetupDiInterfaceDetailPathWin(
    HDEVINFO hDevInfo,
    SP_DEVICE_INTERFACE_DATA& if_data,
    std::wstring& out_device_path,
    SP_DEVINFO_DATA* out_dev_info = nullptr
) {
    out_device_path.clear();
    DWORD req_size = 0;
    (void)::SetupDiGetDeviceInterfaceDetailW(hDevInfo, &if_data, nullptr, 0, &req_size, nullptr);
    const size_t path_off = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath);
    if (req_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) ||
        req_size > kMaxSetupDiDetailBytes ||
        static_cast<size_t>(req_size) <= path_off) {
        return false;
    }

    const size_t aligned_cap =
        ((static_cast<size_t>(req_size) + sizeof(wchar_t) - 1) / sizeof(wchar_t)) * sizeof(wchar_t);
    std::vector<uint8_t> detail_buf(aligned_cap + sizeof(wchar_t) * 2, 0);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!::SetupDiGetDeviceInterfaceDetailW(hDevInfo, &if_data, detail, req_size, nullptr, out_dev_info)) {
        return false;
    }

    const size_t max_path_wchars = (static_cast<size_t>(req_size) - path_off) / sizeof(wchar_t);
    if (max_path_wchars == 0) {
        return false;
    }
    std::fill(
        detail_buf.begin() + static_cast<std::ptrdiff_t>(path_off + max_path_wchars * sizeof(wchar_t)),
        detail_buf.end(),
        uint8_t{0}
    );
    if (detail->DevicePath[0] == L'\0') {
        return false;
    }
    out_device_path.assign(detail->DevicePath);
    return !out_device_path.empty();
}

struct CandidateWinPhysicalDisk {
    int disk_number = -1; // -1 の場合は番号未解決の GUID_DEVINTERFACE_DISK パス
    DEVINST dev_inst = 0;
    std::string canonical_id;
    std::wstring fallback_interface_path;
};

// PhysicalDrive 0..63 走査と GUID_DEVINTERFACE_DISK 列挙を併用して候補物理ディスクを収集する
std::vector<CandidateWinPhysicalDisk> collectCandidatePhysicalDisksWin() {
    std::set<int> disk_nums;
    for (int idx = 0; idx < 64; ++idx) {
        disk_nums.insert(idx);
    }

    std::map<int, std::pair<std::wstring, DEVINST>> interface_info_by_num;
    std::vector<std::pair<std::wstring, DEVINST>> unnumbered_interface_infos;
    std::set<std::wstring> seen_unnumbered_low;

    static const GUID kGuidDevInterfaceDisk = {
        0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}
    };
    HDEVINFO hDevInfo = ::SetupDiGetClassDevsW(
        &kGuidDevInterfaceDisk, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );
    if (hDevInfo != INVALID_HANDLE_VALUE) {
        SP_DEVICE_INTERFACE_DATA if_data{};
        if_data.cbSize = sizeof(if_data);
        for (DWORD idx = 0; ::SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &kGuidDevInterfaceDisk, idx, &if_data); ++idx) {
            SP_DEVINFO_DATA dev_info{};
            dev_info.cbSize = sizeof(dev_info);
            std::wstring dev_wpath;
            if (!querySetupDiInterfaceDetailPathWin(hDevInfo, if_data, dev_wpath, &dev_info)) {
                continue;
            }

            DWORD probe_open_err = ERROR_SUCCESS;
            HANDLE hProbe = openWinDeviceWithSharingRetry(dev_wpath, 0, 0, probe_open_err, 2, 15);
            if (hProbe == INVALID_HANDLE_VALUE) {
                continue;
            }
            STORAGE_DEVICE_NUMBER sdn{};
            const bool has_sdn = queryStorageDeviceNumberWin(hProbe, sdn);
            ::CloseHandle(hProbe);

            if (has_sdn && sdn.DeviceType == FILE_DEVICE_DISK &&
                sdn.DeviceNumber <= kMaxValidWinDeviceNumber &&
                (sdn.PartitionNumber == 0U || sdn.PartitionNumber == 0xFFFFFFFFU)) {
                const int dn = static_cast<int>(sdn.DeviceNumber);
                disk_nums.insert(dn);
                if (interface_info_by_num.find(dn) == interface_info_by_num.end()) {
                    interface_info_by_num.emplace(dn, std::make_pair(std::move(dev_wpath), dev_info.DevInst));
                }
                continue;
            }

            const std::wstring key_low = toLowerWideAscii(dev_wpath);
            if (seen_unnumbered_low.insert(key_low).second) {
                unnumbered_interface_infos.emplace_back(std::move(dev_wpath), dev_info.DevInst);
            }
        }
        ::SetupDiDestroyDeviceInfoList(hDevInfo);
    }

    std::vector<CandidateWinPhysicalDisk> out;
    out.reserve(disk_nums.size() + unnumbered_interface_infos.size());
    for (int dn : disk_nums) {
        CandidateWinPhysicalDisk item;
        item.disk_number = dn;
        item.canonical_id = "\\\\.\\PhysicalDrive" + std::to_string(dn);
        auto it = interface_info_by_num.find(dn);
        if (it != interface_info_by_num.end()) {
            item.fallback_interface_path = it->second.first;
            item.dev_inst = it->second.second;
        }
        out.push_back(std::move(item));
    }
    for (auto& uinfo : unnumbered_interface_infos) {
        CandidateWinPhysicalDisk item;
        item.disk_number = -1;
        item.dev_inst = uinfo.second;
        item.canonical_id = fromWideUtf8(uinfo.first.c_str());
        item.fallback_interface_path = std::move(uinfo.first);
        if (!item.canonical_id.empty()) {
            out.push_back(std::move(item));
        }
    }
    return out;
}

uint64_t queryDevicePathSizeWithReadFallbackWin(const std::wstring& wpath, HANDLE hOpenZeroAccess, bool& out_no_media) {
    out_no_media = false;
    uint64_t sz = queryHandleSizeBytesWithStatusWin(hOpenZeroAccess, &out_no_media);
    if (sz > 0 || out_no_media || wpath.empty()) {
        return sz;
    }
    // アクセス権 0 では IOCTL_DISK_GET_LENGTH_INFO (FILE_READ_ACCESS) が拒否される構成への読み取り専用フォールバック
    DWORD read_open_err = ERROR_SUCCESS;
    HANDLE hRead = openWinDeviceWithSharingRetry(wpath, GENERIC_READ, 0, read_open_err, 4, 25);
    if (hRead != INVALID_HANDLE_VALUE) {
        bool read_no_media = false;
        sz = queryHandleSizeBytesWithStatusWin(hRead, &read_no_media);
        if (read_no_media) {
            out_no_media = true;
        }
        ::CloseHandle(hRead);
    }
    return sz;
}

bool inspectBackingPhysicalDiskWin(
    int disk_num,
    uint64_t& out_phys_size,
    bool& out_no_media,
    bool& out_got_prop,
    STORAGE_BUS_TYPE& out_bus,
    std::string& out_model
) {
    out_phys_size = 0;
    out_no_media = false;
    out_got_prop = false;
    out_bus = BusTypeUnknown;
    out_model.clear();
    if (disk_num < 0) return false;

    const std::wstring pd_wpath = L"\\\\.\\PhysicalDrive" + std::to_wstring(disk_num);
    DWORD disk_open_err = ERROR_SUCCESS;
    HANDLE hDisk = openWinDeviceWithSharingRetry(pd_wpath, 0, 0, disk_open_err, 4, 25);
    if (hDisk == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool is_rm = false;
    out_got_prop = queryStorageProperty(hDisk, out_bus, is_rm, out_model);
    out_phys_size = queryDevicePathSizeWithReadFallbackWin(pd_wpath, hDisk, out_no_media);
    ::CloseHandle(hDisk);
    return true;
}

DEVINST findDiskDevInstByNumber(int disk_number, const std::string& fallback_device_path = std::string());
bool isUsbBackedDevInstWin(DEVINST inst);
bool isUsbUfiFloppyDevInstWin(DEVINST disk_inst);
bool isWinPhysicalDiskUsbUfiFloppy(int disk_number, const std::string& fallback_device_path = std::string());
bool isExcludedWinUsbStorageTarget(
    int disk_number,
    const std::string& device_path,
    DEVINST known_disk_inst,
    bool is_removable,
    bool trim_enabled,
    const std::string& model
);

std::vector<UsbDriveInfo> localListUsbDrives() {
    std::vector<UsbDriveInfo> result;
    const auto sys_disks = localGetSystemRootDisks();
    const auto candidates = collectCandidatePhysicalDisksWin();
    std::set<int> seen_disk_nums;
    std::set<std::string> seen_ids_upper;

    for (const auto& cand : candidates) {
        if (cand.disk_number >= 0) {
            if (seen_disk_nums.count(cand.disk_number) > 0) continue;
            if (isDiskNumberProtectedWin(sys_disks, cand.disk_number)) continue;
        } else if (isDeviceInSystemDiskSetWin(cand.canonical_id, sys_disks)) {
            continue;
        }

        std::string active_id = cand.canonical_id;
        std::wstring open_wpath = toWideUtf8(active_id);
        DWORD dev_open_err = ERROR_SUCCESS;
        HANDLE hDev = openWinDeviceWithSharingRetry(open_wpath, 0, 0, dev_open_err, 4, 25);
        if (hDev == INVALID_HANDLE_VALUE && !cand.fallback_interface_path.empty()) {
            const std::string fb_id = fromWideUtf8(cand.fallback_interface_path.c_str());
            if (!fb_id.empty() && !isDeviceInSystemDiskSetWin(fb_id, sys_disks)) {
                hDev = openWinDeviceWithSharingRetry(cand.fallback_interface_path, 0, 0, dev_open_err, 4, 25);
                if (hDev != INVALID_HANDLE_VALUE) {
                    active_id = fb_id;
                    open_wpath = cand.fallback_interface_path;
                }
            }
        }
        if (hDev == INVALID_HANDLE_VALUE) {
            continue;
        }

        const std::string up_active_id = toUpperAscii(active_id);
        if (seen_ids_upper.count(up_active_id) > 0) {
            ::CloseHandle(hDev);
            continue;
        }

        STORAGE_BUS_TYPE bus_type = BusTypeUnknown;
        bool is_removable = false;
        std::string model;
        const bool got_prop = queryStorageProperty(hDev, bus_type, is_removable, model);
        const bool trim_enabled = (got_prop && bus_type == BusTypeUsb) ? queryWinHandleTrimEnabled(hDev) : false;
        bool no_media = false;
        const uint64_t size_bytes = queryDevicePathSizeWithReadFallbackWin(open_wpath, hDev, no_media);
        ::CloseHandle(hDev);

        if (!got_prop) continue;
        const int bus_val = static_cast<int>(bus_type);
        const bool is_usb_bus = (bus_type == BusTypeUsb);
        // BusTypeSd(12) または リムーバブル属性の BusTypeMmc(13) のみSDとして許可（基板実装の固定eMMCは除外）
        const bool is_sd_bus = (bus_val == 12 /*BusTypeSd*/) || (bus_val == 13 /*BusTypeMmc*/ && is_removable);
        if (!is_usb_bus && !is_sd_bus) continue;

        if (size_bytes <= MIN_USB_STORAGE_BYTES) continue;
        if (isLikelyFloppyModel(model)) continue;
        if (is_usb_bus &&
            isExcludedWinUsbStorageTarget(cand.disk_number, active_id, cand.dev_inst, is_removable, trim_enabled, model)) {
            continue;
        }

        if (cand.disk_number >= 0) {
            seen_disk_nums.insert(cand.disk_number);
        }
        seen_ids_upper.insert(up_active_id);

        const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, size_bytes / STRIDE_2DD_SIZE));
        const std::string size_display = formatSizeDisplay(size_bytes);
        const std::string model_disp = model.empty() ? (is_sd_bus ? "SD Storage" : "USB Storage") : model;
        const std::string display_name =
            "[ " + size_display + Raw2DDManager::I18n::tr(" / 最大") + std::to_string(max_slots) + Raw2DDManager::I18n::tr("枚 ] ") +
            active_id + " (" + model_disp + ")";

        UsbDriveInfo info;
        info.device_id = active_id;
        info.display_name = display_name;
        info.size_bytes = size_bytes;
        result.push_back(std::move(info));
    }
    return result;
}

std::vector<UsbDriveInfo> localListRealFddDrives() {
    std::vector<UsbDriveInfo> result;
    const auto sys_disks = localGetSystemRootDisks();
    // フロッピー番号名前空間 (\Device\FloppyN) と PhysicalDriveN 番号名前空間を厳密に分離する
    std::set<int> seen_floppy_numbers;
    std::set<int> seen_disk_numbers;
    std::set<int> skipped_empty_generic_disks;
    std::set<DEVINST> seen_devinsts;
    std::set<std::string> seen_ids_upper;
    auto makeFddSizeText = [](uint64_t size_bytes) -> std::string {
        if (size_bytes == 0) return Raw2DDManager::I18n::tr("メディア未挿入 / 待機中");
        if (size_bytes % 1024 == 0) return std::to_string(size_bytes / 1024) + "KB";
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << (static_cast<double>(size_bytes) / 1024.0) << "KB";
        return oss.str();
    };

    // 事前走査: GUID_DEVINTERFACE_FLOPPY の PnP ノードと NT カーネルデバイス名 (\Device\Floppy...) を収集し、
    // 番号未解決個体を含めて内蔵レガシーFDC / VM仮想FDD (ACPI\PNP0700 / FDC\...) の混入と段階間二重登録を1対1で防止する
    struct FloppyInterfacePreInfo {
        std::string dev_path;
        std::wstring dev_wpath;
        DEVINST dev_inst = 0;
        int floppy_num = -1;
        bool is_usb = false;
        bool openable = false;
        uint64_t size_bytes = 0;
        std::string model;
        std::set<std::wstring> nt_targets_low;
    };
    std::vector<FloppyInterfacePreInfo> floppy_if_list;
    std::map<int, bool> floppy_num_usb_map;

    static const GUID kGuidDevInterfaceFloppy = {
        0x53f56311, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}
    };
    HDEVINFO hFloppyInfo = ::SetupDiGetClassDevsW(
        &kGuidDevInterfaceFloppy, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );
    if (hFloppyInfo != INVALID_HANDLE_VALUE) {
        SP_DEVICE_INTERFACE_DATA if_data{};
        if_data.cbSize = sizeof(if_data);
        for (DWORD idx = 0; ::SetupDiEnumDeviceInterfaces(hFloppyInfo, nullptr, &kGuidDevInterfaceFloppy, idx, &if_data); ++idx) {
            SP_DEVINFO_DATA dev_info{};
            dev_info.cbSize = sizeof(dev_info);
            std::wstring dev_wpath;
            if (!querySetupDiInterfaceDetailPathWin(hFloppyInfo, if_data, dev_wpath, &dev_info)) {
                continue;
            }
            const std::string dev_path = fromWideUtf8(dev_wpath.c_str());
            if (dev_path.empty() || isDeviceInSystemDiskSetWin(dev_path, sys_disks)) {
                continue;
            }
            const bool pnp_is_usb = isUsbBackedDevInstWin(dev_info.DevInst);

            std::set<std::wstring> nt_targets_low;
            int nt_parsed_flop_num = -1;
            if (dev_wpath.size() > 4 &&
                (dev_wpath.rfind(L"\\\\?\\", 0) == 0 || dev_wpath.rfind(L"\\\\.\\", 0) == 0)) {
                std::wstring sym_link = dev_wpath.substr(4);
                while (!sym_link.empty() && sym_link.back() == L'\\') {
                    sym_link.pop_back();
                }
                for (const auto& raw_tgt : queryDosDeviceTargetsDynamic(sym_link.c_str())) {
                    std::wstring norm_low = toLowerWideAscii(raw_tgt);
                    while (!norm_low.empty() && norm_low.back() == L'\\') {
                        norm_low.pop_back();
                    }
                    if (!norm_low.empty()) {
                        nt_targets_low.insert(norm_low);
                    }
                    int cand_num = -1;
                    if (nt_parsed_flop_num < 0 && parseFloppyNtTargetNumberWin(raw_tgt, cand_num) && cand_num >= 0) {
                        nt_parsed_flop_num = cand_num;
                    }
                }
            }

            DWORD dev_open_err = ERROR_SUCCESS;
            HANDLE hDev = openWinDeviceWithSharingRetry(dev_wpath, 0, 0, dev_open_err, 4, 25);
            bool openable = false;
            bool is_usb = pnp_is_usb;
            int flop_num = nt_parsed_flop_num;
            uint64_t size_bytes = 0;
            std::string model;
            if (hDev != INVALID_HANDLE_VALUE) {
                openable = true;
                STORAGE_DEVICE_NUMBER sdn{};
                const bool has_sdn = queryStorageDeviceNumberWin(hDev, sdn);
                STORAGE_BUS_TYPE bus_type = BusTypeUnknown;
                bool is_rm = false;
                const bool got_prop = queryStorageProperty(hDev, bus_type, is_rm, model);
                bool no_media = false;
                size_bytes = queryDevicePathSizeWithReadFallbackWin(dev_wpath, hDev, no_media);
                ::CloseHandle(hDev);

                is_usb = pnp_is_usb || (got_prop && bus_type == BusTypeUsb);
                if (has_sdn && sdn.DeviceNumber <= kMaxValidWinDeviceNumber) {
                    flop_num = static_cast<int>(sdn.DeviceNumber);
                }
            }
            if (flop_num >= 0) {
                floppy_num_usb_map[flop_num] = is_usb;
            }

            FloppyInterfacePreInfo item;
            item.dev_path = dev_path;
            item.dev_wpath = std::move(dev_wpath);
            item.dev_inst = dev_info.DevInst;
            item.floppy_num = flop_num;
            item.is_usb = is_usb;
            item.openable = openable;
            item.size_bytes = size_bytes;
            item.model = std::move(model);
            item.nt_targets_low = std::move(nt_targets_low);
            floppy_if_list.push_back(std::move(item));
        }
        ::SetupDiDestroyDeviceInfoList(hFloppyInfo);
    }

    // 第1段階: 論理ドライブレター列挙 (QueryDosDeviceW フロッピー名前空間判定 + 背後 PhysicalDriveN 容量照会)
    std::wstring drive_buf(1024, L'\0');
    DWORD len = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const DWORD cap = static_cast<DWORD>(drive_buf.size() - 1);
        len = ::GetLogicalDriveStringsW(cap, drive_buf.data());
        if (len == 0) {
            break;
        }
        if (len < cap) {
            drive_buf[static_cast<size_t>(len)] = L'\0';
            drive_buf.back() = L'\0';
            break;
        }
        if (len > 32768U || attempt == 3) {
            len = 0;
            break;
        }
        drive_buf.assign(static_cast<size_t>(len) + 8, L'\0');
    }
    for (const wchar_t* p = drive_buf.c_str();
         len > 0 && p < drive_buf.c_str() + len && *p != L'\0';
         p += std::wcslen(p) + 1) {
        const unsigned char raw_ch = static_cast<unsigned char>(p[0]);
        if (!std::isalpha(raw_ch)) continue;
        const char letter = static_cast<char>(std::toupper(raw_ch));

        int floppy_num = -1;
        std::wstring floppy_nt_target_low;
        const bool is_floppy_ns = queryFloppyDosDeviceNumberWin(letter, floppy_num, &floppy_nt_target_low);
        if (!is_floppy_ns && ::GetDriveTypeW(p) != DRIVE_REMOVABLE) {
            continue;
        }

        const std::string device_id = std::string("\\\\.\\") + letter + ":";
        if (isDeviceInSystemDiskSetWin(device_id, sys_disks)) {
            continue;
        }

        const bool is_ab = (letter == 'A' || letter == 'B');
        const std::wstring wdev = toWideUtf8(device_id);
        DWORD dev_open_err = ERROR_SUCCESS;
        HANDLE hDev = openWinDeviceWithSharingRetry(wdev, 0, 0, dev_open_err, 4, 25);

        uint64_t size_bytes = 0;
        bool no_media = false;
        std::string model;
        STORAGE_BUS_TYPE bus_type = BusTypeUnknown;
        bool is_rm = false;
        bool got_prop = false;
        std::vector<int> backing_disk_nums;

        if (hDev != INVALID_HANDLE_VALUE) {
            got_prop = queryStorageProperty(hDev, bus_type, is_rm, model);
            size_bytes = queryDevicePathSizeWithReadFallbackWin(wdev, hDev, no_media);

            if (is_floppy_ns) {
                if (floppy_num < 0) {
                    STORAGE_DEVICE_NUMBER sdn{};
                    if (queryStorageDeviceNumberWin(hDev, sdn) &&
                        sdn.DeviceNumber <= kMaxValidWinDeviceNumber) {
                        floppy_num = static_cast<int>(sdn.DeviceNumber);
                    }
                }
            } else {
                backing_disk_nums = getVolumeDiskNumbers(hDev);
                if (backing_disk_nums.empty()) {
                    STORAGE_DEVICE_NUMBER sdn{};
                    if (queryStorageDeviceNumberWin(hDev, sdn) &&
                        sdn.DeviceType == FILE_DEVICE_DISK &&
                        sdn.DeviceNumber <= kMaxValidWinDeviceNumber) {
                        backing_disk_nums.push_back(static_cast<int>(sdn.DeviceNumber));
                    }
                }
            }
            ::CloseHandle(hDev);
        }

        if (is_floppy_ns) {
            // 非USBバスと判明している内蔵レガシーFDC / VM仮想FDD、およびUSB接続が1対1で確認できない個体を除外
            if (got_prop && bus_type != BusTypeUnknown && bus_type != BusTypeUsb) {
                continue;
            }
            const FloppyInterfacePreInfo* matched_fif = nullptr;
            if (!floppy_nt_target_low.empty()) {
                for (const auto& fif : floppy_if_list) {
                    if (fif.nt_targets_low.count(floppy_nt_target_low) > 0) {
                        matched_fif = &fif;
                        break;
                    }
                }
            }
            if (!matched_fif && floppy_num >= 0) {
                for (const auto& fif : floppy_if_list) {
                    if (fif.floppy_num == floppy_num) {
                        matched_fif = &fif;
                        break;
                    }
                }
            }

            if (matched_fif) {
                if (!matched_fif->is_usb) {
                    continue;
                }
                if (floppy_num < 0 && matched_fif->floppy_num >= 0) {
                    floppy_num = matched_fif->floppy_num;
                }
            } else {
                if (floppy_num >= 0) {
                    auto usb_it = floppy_num_usb_map.find(floppy_num);
                    if (usb_it != floppy_num_usb_map.end()) {
                        if (!usb_it->second) continue;
                    } else if (!got_prop || bus_type != BusTypeUsb) {
                        continue;
                    }
                } else if (hDev == INVALID_HANDLE_VALUE || !got_prop || bus_type != BusTypeUsb) {
                    continue;
                }
            }

            if (size_bytes > MIN_USB_STORAGE_BYTES) {
                continue;
            }
            if (matched_fif && matched_fif->dev_inst != 0 && seen_devinsts.count(matched_fif->dev_inst) > 0) {
                continue;
            }
            if (floppy_num >= 0) {
                if (seen_floppy_numbers.count(floppy_num) > 0) {
                    continue;
                }
                seen_floppy_numbers.insert(floppy_num);
                for (const auto& fif : floppy_if_list) {
                    if (fif.floppy_num == floppy_num) {
                        if (fif.dev_inst != 0) seen_devinsts.insert(fif.dev_inst);
                        seen_ids_upper.insert(toUpperAscii(fif.dev_path));
                        if (model.empty() && !fif.model.empty()) model = fif.model;
                    }
                }
            }
            if (matched_fif) {
                if (matched_fif->dev_inst != 0) {
                    seen_devinsts.insert(matched_fif->dev_inst);
                }
                seen_ids_upper.insert(toUpperAscii(matched_fif->dev_path));
                if (model.empty() && !matched_fif->model.empty()) {
                    model = matched_fif->model;
                }
            }

            const std::string model_disp = model.empty() ? "USB-FDD" : model;
            const std::string display_name =
                "[ " + makeFddSizeText(size_bytes) + " ] " + std::string(1, letter) + ": (" + model_disp + ")";

            seen_ids_upper.insert(toUpperAscii(device_id));
            UsbDriveInfo info;
            info.device_id = device_id;
            info.display_name = display_name;
            info.size_bytes = size_bytes;
            result.push_back(std::move(info));
            continue;
        }

        // 非フロッピー名前空間: 背後物理ディスク全件の保護状態・USBバス・物理総容量が確認できない論理ドライブは
        // GOTEK用大容量USBの先頭スロット(Superfloppy 1.44MBマウント)や小容量EFI区画の誤認を防ぐため確実に除外する
        if (hDev == INVALID_HANDLE_VALUE || backing_disk_nums.empty()) {
            continue;
        }
        if (got_prop && bus_type != BusTypeUsb) {
            continue;
        }

        bool backing_protected = false;
        bool backing_non_usb = false;
        bool backing_exceeds_fdd_cap = false;
        bool backing_inspected_all = true;
        bool backing_unknown_cap = false;
        for (int dn : backing_disk_nums) {
            if (dn < 0) {
                backing_inspected_all = false;
                break;
            }
            if (isDiskNumberProtectedWin(sys_disks, dn)) {
                backing_protected = true;
                break;
            }
            uint64_t phys_total = 0;
            bool disk_no_media = false;
            bool got_disk_prop = false;
            STORAGE_BUS_TYPE disk_bus = BusTypeUnknown;
            std::string disk_model;
            if (!inspectBackingPhysicalDiskWin(dn, phys_total, disk_no_media, got_disk_prop, disk_bus, disk_model)) {
                backing_inspected_all = false;
                break;
            }
            if ((!got_prop && !got_disk_prop) || (got_disk_prop && disk_bus != BusTypeUsb)) {
                backing_non_usb = true;
                break;
            }
            if (model.empty() && !disk_model.empty()) {
                model = disk_model;
            }
            // 大容量USB/SD上の3MB以下の小容量パーティションやGOTEK用USB先頭スロットをFDD誤認から除外
            if (phys_total > MIN_USB_STORAGE_BYTES) {
                backing_exceeds_fdd_cap = true;
            } else if (phys_total == 0 && (size_bytes > 0 || !disk_no_media)) {
                backing_unknown_cap = true;
            }
        }
        if (!backing_inspected_all || backing_protected || backing_non_usb || backing_exceeds_fdd_cap) {
            continue;
        }

        bool backing_is_ufi = false;
        for (int dn : backing_disk_nums) {
            if (dn >= 0 && isWinPhysicalDiskUsbUfiFloppy(dn)) {
                backing_is_ufi = true;
                break;
            }
        }
        if (backing_unknown_cap && (size_bytes > 0 || !backing_is_ufi)) {
            continue;
        }
        const bool is_card_reader = !backing_is_ufi && isLikelyCardReaderModel(model);
        const bool is_fdd_name = !is_card_reader && (isLikelyFloppyModel(model) || backing_is_ufi);

        if (!is_ab && !is_fdd_name && no_media && size_bytes == 0) {
            // A/B以外かつUFIサブクラスでもない汎用名またはカードリーダー名でメディア未挿入 (no_media確定) の空LUNのみ記録し第3段階での二重オープンを抑止
            for (int dn : backing_disk_nums) {
                if (dn >= 0) skipped_empty_generic_disks.insert(dn);
            }
            continue;
        }

        if (is_card_reader || size_bytes > MIN_USB_STORAGE_BYTES) {
            continue;
        }

        const bool is_small_media = (size_bytes > 0 && size_bytes <= MIN_USB_STORAGE_BYTES && !backing_exceeds_fdd_cap);
        if (!is_ab && !is_fdd_name && !is_small_media) {
            continue;
        }

        if (!backing_disk_nums.empty()) {
            bool all_seen = true;
            for (int dn : backing_disk_nums) {
                if (seen_disk_numbers.count(dn) == 0) {
                    all_seen = false;
                    break;
                }
            }
            if (all_seen) {
                continue;
            }
            for (int dn : backing_disk_nums) {
                seen_disk_numbers.insert(dn);
            }
        }

        const std::string model_disp = model.empty() ? "USB-FDD" : model;
        const std::string display_name =
            "[ " + makeFddSizeText(size_bytes) + " ] " + std::string(1, letter) + ": (" + model_disp + ")";

        seen_ids_upper.insert(toUpperAscii(device_id));
        UsbDriveInfo info;
        info.device_id = device_id;
        info.display_name = display_name;
        info.size_bytes = size_bytes;
        result.push_back(std::move(info));
    }

    // 第2段階: 事前走査済み GUID_DEVINTERFACE_FLOPPY からドライブレター未割当・USB接続確定の個体を補完
    for (const auto& fif : floppy_if_list) {
        if (!fif.openable || !fif.is_usb) continue;
        if (fif.size_bytes > MIN_USB_STORAGE_BYTES) continue;
        if (seen_ids_upper.count(toUpperAscii(fif.dev_path)) > 0) continue;
        if (fif.dev_inst != 0 && seen_devinsts.count(fif.dev_inst) > 0) continue;
        if (fif.floppy_num >= 0 && seen_floppy_numbers.count(fif.floppy_num) > 0) {
            continue;
        }

        if (fif.floppy_num >= 0) {
            seen_floppy_numbers.insert(fif.floppy_num);
        }
        if (fif.dev_inst != 0) {
            seen_devinsts.insert(fif.dev_inst);
        }
        const std::string model_disp = fif.model.empty() ? "USB-FDD" : fif.model;
        const std::string display_name = "[ " + makeFddSizeText(fif.size_bytes) + " ] USB-FDD (" + model_disp + ")";

        seen_ids_upper.insert(toUpperAscii(fif.dev_path));
        UsbDriveInfo info;
        info.device_id = fif.dev_path;
        info.display_name = display_name;
        info.size_bytes = fif.size_bytes;
        result.push_back(std::move(info));
    }

    // 第3段階: ドライブレター未割当の USBマスストレージ/UFI モード FDD 走査 (PhysicalDrive 0..63 + GUID_DEVINTERFACE_DISK)
    const auto disk_candidates = collectCandidatePhysicalDisksWin();
    for (const auto& cand : disk_candidates) {
        if (cand.disk_number >= 0) {
            if (seen_disk_numbers.count(cand.disk_number) > 0) continue;
            if (skipped_empty_generic_disks.count(cand.disk_number) > 0) continue;
            if (isDiskNumberProtectedWin(sys_disks, cand.disk_number)) continue;
        } else if (isDeviceInSystemDiskSetWin(cand.canonical_id, sys_disks)) {
            continue;
        }

        std::string active_id = cand.canonical_id;
        std::wstring open_wpath = toWideUtf8(active_id);
        DWORD dev_open_err = ERROR_SUCCESS;
        HANDLE hDev = openWinDeviceWithSharingRetry(open_wpath, 0, 0, dev_open_err, 4, 25);
        if (hDev == INVALID_HANDLE_VALUE && !cand.fallback_interface_path.empty()) {
            const std::string fb_id = fromWideUtf8(cand.fallback_interface_path.c_str());
            if (!fb_id.empty() && !isDeviceInSystemDiskSetWin(fb_id, sys_disks)) {
                hDev = openWinDeviceWithSharingRetry(cand.fallback_interface_path, 0, 0, dev_open_err, 4, 25);
                if (hDev != INVALID_HANDLE_VALUE) {
                    active_id = fb_id;
                    open_wpath = cand.fallback_interface_path;
                }
            }
        }
        if (hDev == INVALID_HANDLE_VALUE) continue;

        const std::string up_active_id = toUpperAscii(active_id);
        if (seen_ids_upper.count(up_active_id) > 0) {
            ::CloseHandle(hDev);
            continue;
        }

        STORAGE_BUS_TYPE bus_type = BusTypeUnknown;
        bool is_rm = false;
        std::string model;
        const bool got_prop = queryStorageProperty(hDev, bus_type, is_rm, model);
        bool no_media = false;
        const uint64_t size_bytes = queryDevicePathSizeWithReadFallbackWin(open_wpath, hDev, no_media);
        ::CloseHandle(hDev);

        if (!got_prop || bus_type != BusTypeUsb) continue;
        if (size_bytes > MIN_USB_STORAGE_BYTES) continue;

        const DEVINST disk_inst = (cand.dev_inst != 0)
            ? cand.dev_inst
            : findDiskDevInstByNumber(cand.disk_number, active_id);
        if (disk_inst != 0 && seen_devinsts.count(disk_inst) > 0) continue;

        const bool is_ufi_floppy = isUsbUfiFloppyDevInstWin(disk_inst);
        if (!is_ufi_floppy && isLikelyCardReaderModel(model)) continue;

        const bool is_fdd_name = isLikelyFloppyModel(model);
        const bool is_small_media = (size_bytes > 0 && size_bytes <= MIN_USB_STORAGE_BYTES);
        if (!is_fdd_name && !is_ufi_floppy && !is_small_media) continue;

        if (cand.disk_number >= 0) {
            seen_disk_numbers.insert(cand.disk_number);
        }
        if (disk_inst != 0) {
            seen_devinsts.insert(disk_inst);
        }
        seen_ids_upper.insert(up_active_id);

        const std::string model_disp = model.empty() ? "USB-FDD" : model;
        const std::string display_name =
            "[ " + makeFddSizeText(size_bytes) + " ] " + active_id + " (" + model_disp + ")";

        UsbDriveInfo info;
        info.device_id = active_id;
        info.display_name = display_name;
        info.size_bytes = size_bytes;
        result.push_back(std::move(info));
    }
    return result;
}

uint64_t localGetDeviceSize(const std::string& device_path) {
    if (!isValidWinRawDevicePath(device_path)) return 0;
    const std::string guard_key = normalizeWinAutoMountGuardKey(device_path);
    if (!guard_key.empty()) {
        std::lock_guard<std::mutex> io_lk(g_winIoMutex);
        HANDLE hGuarded = INVALID_HANDLE_VALUE;
        {
            std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
            auto git = g_winAutoMountGuards.find(guard_key);
            if (git != g_winAutoMountGuards.end() &&
                git->second.direct_handle != INVALID_HANDLE_VALUE &&
                git->second.direct_handle != nullptr) {
                hGuarded = git->second.direct_handle;
            } else {
                for (const auto& kv : g_winOpenDevices) {
                    if (kv.second.borrowed_from_automount_guard &&
                        kv.second.automount_guard_key == guard_key &&
                        kv.second.handle != INVALID_HANDLE_VALUE) {
                        hGuarded = kv.second.handle;
                        break;
                    }
                }
            }
        }
        if (hGuarded != INVALID_HANDLE_VALUE) {
            bool no_media = false;
            return queryHandleSizeBytesWithStatusWin(hGuarded, &no_media);
        }
    }

    const std::wstring wpath = toWideUtf8(trimAscii(device_path));
    if (wpath.empty()) return 0;

    DWORD open_err = ERROR_SUCCESS;
    HANDLE hDev = openWinDeviceWithSharingRetry(wpath, GENERIC_READ, 0, open_err, 8);
    if (hDev != INVALID_HANDLE_VALUE) {
        bool no_media = false;
        const uint64_t sz = queryHandleSizeBytesWithStatusWin(hDev, &no_media);
        ::CloseHandle(hDev);
        return sz;
    }

    hDev = openWinDeviceWithSharingRetry(wpath, 0, 0, open_err, 4);
    if (hDev == INVALID_HANDLE_VALUE) {
        return 0;
    }
    bool no_media = false;
    const uint64_t sz = queryDevicePathSizeWithReadFallbackWin(wpath, hDev, no_media);
    ::CloseHandle(hDev);
    return sz;
}

bool tryLockLogicalVolumeHandleWin(
    HANDLE hVol,
    int max_attempts = 6,
    int sleep_ms = 50,
    DWORD* out_last_err = nullptr
) {
    if (out_last_err) *out_last_err = ERROR_INVALID_HANDLE;
    if (hVol == INVALID_HANDLE_VALUE || hVol == nullptr) return false;
    const int attempts = std::max(1, max_attempts);
    for (int retry = 0; retry < attempts; ++retry) {
        DWORD bytes_ret = 0;
        if (::DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr)) {
            if (out_last_err) *out_last_err = ERROR_SUCCESS;
            return true;
        }
        const DWORD err = ::GetLastError();
        if (out_last_err) *out_last_err = err;
        if (isVanishedVolumeWinError(err) || isUnmountedRawVolumeLockErrorWin(err)) {
            break;
        }
        if (retry + 1 < attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    }
    return false;
}

void localUnmountDeviceOnly(const std::string& device_path) {
    ensureNotSystemDiskWin(device_path);
    const std::string trimmed = trimAscii(device_path);
    const std::string guard_key = normalizeWinAutoMountGuardKey(trimmed);
    // 再呼び出し時（保存先ダイアログ後のFD差し替え検知等）は既存ガードを一度解放（旧VPB破棄）してから最新メディアで再ロックする
    localReleaseTemporaryAutoMountGuard(trimmed);

    const int disk_num = resolvePhysicalDiskNumberWin(trimmed);
    if (disk_num >= 0) {
        std::vector<LockedWinVolume> locked;
        DWORD contention_err = ERROR_SUCCESS;
        // 実機FDD吸い出し等のアンマウント専用操作では GENERIC_READ のみでロックし、キャッシュ書き戻し (FlushFileBuffers) を一切発行しない。
        // 他プロセス使用中によるロック失敗時は強制ディスマウントせず即座に中断する。
        const bool all_locked = lockVolumesForDiskWin(disk_num, trimmed, locked, false, true, false, &contention_err);
        if (!all_locked) {
            unlockAndCloseVolumesWithoutDismount(locked);
            const DWORD report_err = (contention_err != ERROR_SUCCESS) ? contention_err : ERROR_ACCESS_DENIED;
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ドライブを開けません (") + device_path + "): " + formatWinError(report_err)
            );
        }
        if (!locked.empty() && !guard_key.empty()) {
            std::lock_guard<std::mutex> io_lk(g_winIoMutex);
            std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
            auto old_it = g_winAutoMountGuards.find(guard_key);
            if (old_it != g_winAutoMountGuards.end()) {
                releaseWinAutoMountGuardEntryHandles(old_it->second);
                g_winAutoMountGuards.erase(old_it);
            }
            WinAutoMountGuardEntry gentry;
            gentry.disk_number = disk_num;
            gentry.locked_volumes = std::move(locked);
            g_winAutoMountGuards.emplace(guard_key, std::move(gentry));
        }
    } else if (!isDiskDeviceInterfacePathWin(trimmed)) {
        const std::wstring wdev = toWideUtf8(trimmed);
        DWORD open_err = ERROR_SUCCESS;
        HANDLE hVol = openWinDeviceWithSharingRetry(wdev, GENERIC_READ, 0, open_err, 12, 75);
        if (hVol != INVALID_HANDLE_VALUE) {
            if (::GetFileType(hVol) != FILE_TYPE_DISK) {
                ::CloseHandle(hVol);
                throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
            }
            // 他プロセスが使用中でロック未取得のボリュームに対して強制 FSCTL_DISMOUNT_VOLUME を発行せず即座に中断する。
            // ロック成功時は FSCTL_LOCK_VOLUME ハンドルを保持し続け、保存ダイアログ中や直後の容量照会・読み取り時の自動再マウントを抑止する。
            DWORD lock_err = ERROR_SUCCESS;
            if (!guard_key.empty() && tryLockLogicalVolumeHandleWin(hVol, 12, 75, &lock_err)) {
                DWORD dasd_ret = 0;
                (void)::DeviceIoControl(hVol, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &dasd_ret, nullptr);
                const uint32_t sec_sz = queryWinHandleSectorSize(hVol);
                std::lock_guard<std::mutex> io_lk(g_winIoMutex);
                std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
                auto old_it = g_winAutoMountGuards.find(guard_key);
                if (old_it != g_winAutoMountGuards.end()) {
                    releaseWinAutoMountGuardEntryHandles(old_it->second);
                    g_winAutoMountGuards.erase(old_it);
                }
                WinAutoMountGuardEntry gentry;
                gentry.direct_handle = hVol;
                gentry.sector_size = sec_sz;
                g_winAutoMountGuards.emplace(guard_key, std::move(gentry));
            } else {
                ::CloseHandle(hVol);
                if (!isVanishedVolumeWinError(lock_err) && !isUnmountedRawVolumeLockErrorWin(lock_err)) {
                    const DWORD report_err = (lock_err != ERROR_SUCCESS) ? lock_err : ERROR_ACCESS_DENIED;
                    throw std::runtime_error(
                        Raw2DDManager::I18n::tr("ドライブを開けません (") + device_path + "): " + formatWinError(report_err)
                    );
                }
            }
        } else if (!isVanishedVolumeWinError(open_err) &&
                   open_err != static_cast<DWORD>(ERROR_UNRECOGNIZED_VOLUME)) {
            const DWORD report_err = (open_err != ERROR_SUCCESS) ? open_err : ERROR_ACCESS_DENIED;
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ドライブを開けません (") + device_path + "): " + formatWinError(report_err)
            );
        }
    }
}

DEVINST findDiskDevInstByNumber(int disk_number, const std::string& fallback_device_path) {
    const bool allow_path_match = isDiskDeviceInterfacePathWin(fallback_device_path);
    if (disk_number < 0 && !allow_path_match) return 0;

    std::wstring target_if_low;
    if (allow_path_match) {
        target_if_low = toLowerWideAscii(toWideUtf8(trimAscii(fallback_device_path)));
        while (target_if_low.size() > 4 && (target_if_low.back() == L'\\' || target_if_low.back() == L'/')) {
            target_if_low.pop_back();
        }
    }

    static const GUID kGuidDevInterfaceDisk = {
        0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}
    };
    HDEVINFO hDevInfo = ::SetupDiGetClassDevsW(
        &kGuidDevInterfaceDisk, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return 0;
    }

    DEVINST found = 0;
    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);

    for (DWORD idx = 0; ::SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &kGuidDevInterfaceDisk, idx, &if_data); ++idx) {
        SP_DEVINFO_DATA dev_info{};
        dev_info.cbSize = sizeof(dev_info);
        std::wstring dev_wpath;
        if (!querySetupDiInterfaceDetailPathWin(hDevInfo, if_data, dev_wpath, &dev_info)) {
            continue;
        }

        if (!target_if_low.empty()) {
            std::wstring cur_if_low = toLowerWideAscii(dev_wpath);
            while (cur_if_low.size() > 4 && (cur_if_low.back() == L'\\' || cur_if_low.back() == L'/')) {
                cur_if_low.pop_back();
            }
            if (cur_if_low == target_if_low) {
                found = dev_info.DevInst;
                break;
            }
        }

        if (disk_number >= 0) {
            DWORD disk_open_err = ERROR_SUCCESS;
            HANDLE hDisk = openWinDeviceWithSharingRetry(dev_wpath, 0, 0, disk_open_err, 4, 25);
            if (hDisk == INVALID_HANDLE_VALUE) continue;

            STORAGE_DEVICE_NUMBER sdn{};
            const bool ok = queryStorageDeviceNumberWin(hDisk, sdn);
            ::CloseHandle(hDisk);

            if (ok && sdn.DeviceType == FILE_DEVICE_DISK &&
                sdn.DeviceNumber <= kMaxValidWinDeviceNumber &&
                (sdn.PartitionNumber == 0U || sdn.PartitionNumber == 0xFFFFFFFFU) &&
                static_cast<int>(sdn.DeviceNumber) == disk_number) {
                found = dev_info.DevInst;
                break;
            }
        }
    }

    ::SetupDiDestroyDeviceInfoList(hDevInfo);
    return found;
}

bool isDevInstRemovable(DEVINST inst) {
    if (inst == 0) return false;
    ULONG reg_type = 0;
    DWORD caps = 0;
    ULONG len = sizeof(caps);
    if (::CM_Get_DevNode_Registry_PropertyW(inst, CM_DRP_CAPABILITIES, &reg_type, &caps, &len, 0) == CR_SUCCESS) {
        return (caps & CM_DEVCAP_REMOVABLE) != 0;
    }
    return false;
}

std::wstring getDevInstDeviceIdWin(DEVINST inst) {
    if (inst == 0) return {};
    ULONG char_len = 0;
    if (::CM_Get_Device_ID_Size(&char_len, inst, 0) != CR_SUCCESS || char_len == 0 || char_len > 32768U) {
        char_len = 1024U;
    }
    std::wstring buf(static_cast<size_t>(char_len) + 2, L'\0');
    if (::CM_Get_Device_IDW(inst, buf.data(), static_cast<ULONG>(buf.size() - 1), 0) != CR_SUCCESS) {
        return {};
    }
    buf.back() = L'\0';
    return std::wstring(buf.c_str());
}

std::vector<std::wstring> getDevInstStringListPropertyWin(DEVINST inst, ULONG prop) {
    std::vector<std::wstring> out;
    if (inst == 0) return out;
    ULONG reg_type = 0;
    ULONG byte_len = 0;
    CONFIGRET cr = ::CM_Get_DevNode_Registry_PropertyW(inst, prop, &reg_type, nullptr, &byte_len, 0);
    if ((cr != CR_BUFFER_SMALL && cr != CR_SUCCESS) || byte_len == 0 || byte_len > 262144U) {
        return out;
    }
    size_t aligned_cap = ((static_cast<size_t>(byte_len) + sizeof(wchar_t) - 1) / sizeof(wchar_t)) * sizeof(wchar_t);
    std::vector<uint8_t> raw(aligned_cap + sizeof(wchar_t) * 2, 0);
    ULONG got_len = byte_len;
    cr = ::CM_Get_DevNode_Registry_PropertyW(inst, prop, &reg_type, raw.data(), &got_len, 0);
    if (cr == CR_BUFFER_SMALL && got_len > byte_len && got_len <= 262144U) {
        byte_len = got_len;
        aligned_cap = ((static_cast<size_t>(byte_len) + sizeof(wchar_t) - 1) / sizeof(wchar_t)) * sizeof(wchar_t);
        raw.assign(aligned_cap + sizeof(wchar_t) * 2, 0);
        cr = ::CM_Get_DevNode_Registry_PropertyW(inst, prop, &reg_type, raw.data(), &got_len, 0);
    }
    if (cr != CR_SUCCESS || got_len == 0 || got_len > byte_len) {
        return out;
    }
    const size_t max_wchars = static_cast<size_t>(got_len) / sizeof(wchar_t);
    if (max_wchars == 0) {
        return out;
    }
    std::fill(raw.begin() + static_cast<std::ptrdiff_t>(max_wchars * sizeof(wchar_t)), raw.end(), uint8_t{0});
    const auto* wptr = reinterpret_cast<const wchar_t*>(raw.data());
    if (reg_type == REG_MULTI_SZ) {
        size_t idx = 0;
        while (idx < max_wchars && wptr[idx] != L'\0') {
            std::wstring s(wptr + idx);
            idx += s.size() + 1;
            if (!s.empty()) {
                out.push_back(std::move(s));
            }
        }
    } else if (reg_type == REG_SZ || reg_type == REG_EXPAND_SZ) {
        std::wstring s(wptr);
        if (!s.empty()) {
            out.push_back(std::move(s));
        }
    }
    return out;
}

std::string getDevInstSingleStringPropertyWin(DEVINST inst, ULONG prop) {
    const auto list = getDevInstStringListPropertyWin(inst, prop);
    if (list.empty()) return {};
    return trimAscii(fromWideUtf8(list.front().c_str()));
}

bool isUsbBackedDevInstWin(DEVINST inst) {
    if (inst == 0) return false;
    DEVINST cur = inst;
    for (int depth = 0; depth < 8 && cur != 0; ++depth) {
        const std::string enum_up = toUpperAscii(getDevInstSingleStringPropertyWin(cur, CM_DRP_ENUMERATOR_NAME));
        if (enum_up == "USB" || enum_up == "USBSTOR" || enum_up == "USB4") {
            return true;
        }
        const std::wstring dev_id_low = toLowerWideAscii(getDevInstDeviceIdWin(cur));
        if (dev_id_low.rfind(L"usb\\", 0) == 0 ||
            dev_id_low.rfind(L"usbstor\\", 0) == 0 ||
            dev_id_low.rfind(L"usb4\\", 0) == 0) {
            return true;
        }
        if (enum_up == "FDC" || enum_up == "ACPI" || enum_up == "ACPI_HAL" ||
            enum_up == "PCI" || enum_up == "IDE" || enum_up == "PCIIDE" ||
            enum_up == "ROOT" || enum_up == "HTREE" || enum_up == "VMBUS") {
            return false;
        }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS || parent == 0 || parent == cur) {
            break;
        }
        cur = parent;
    }
    return false;
}

struct WinUsbDevInstTraits {
    bool is_uasp_or_bridge = false;
    bool is_ufi_floppy = false;
};

// 1回の親 DEVINST 遡及で UASP/NVMe/SATA ブリッジ判定と UFI フロッピー判定を同時に確定する
WinUsbDevInstTraits inspectUsbDiskDevInstTraitsWin(DEVINST disk_inst) {
    WinUsbDevInstTraits traits;
    if (disk_inst == 0) return traits;
    DEVINST cur = disk_inst;
    for (int depth = 0; depth < 8 && cur != 0; ++depth) {
        const std::string svc_low = toLowerAscii(getDevInstSingleStringPropertyWin(cur, CM_DRP_SERVICE));
        if (svc_low == "uaspstor" || svc_low == "stornvme" || svc_low == "secnvme" ||
            svc_low == "storahci" || svc_low == "iaahcic" || svc_low == "amd_sata") {
            traits.is_uasp_or_bridge = true;
        }
        bool saw_usb_mass_storage_class = false;
        bool saw_ufi_subclass = false;
        bool saw_uasp_protocol = false;
        for (ULONG prop : {static_cast<ULONG>(CM_DRP_HARDWAREID), static_cast<ULONG>(CM_DRP_COMPATIBLEIDS)}) {
            for (const auto& raw_id : getDevInstStringListPropertyWin(cur, prop)) {
                const std::wstring low = toLowerWideAscii(raw_id);
                if (low.find(L"usb\\class_08") != std::wstring::npos) {
                    saw_usb_mass_storage_class = true;
                    if (low.find(L"usb\\class_08&subclass_04") != std::wstring::npos) {
                        saw_ufi_subclass = true;
                    }
                    if (low.find(L"prot_62") != std::wstring::npos) {
                        saw_uasp_protocol = true;
                    }
                }
            }
        }
        if (saw_usb_mass_storage_class) {
            // 直属の USB マスストレージインターフェース記述子で判定を確定し、複合 USB 親ノードや兄弟インターフェースへ越境しない
            if (saw_ufi_subclass) {
                traits.is_ufi_floppy = true;
            }
            if (saw_uasp_protocol) {
                traits.is_uasp_or_bridge = true;
            }
            return traits;
        }
        const std::wstring dev_id_low = toLowerWideAscii(getDevInstDeviceIdWin(cur));
        if (dev_id_low.rfind(L"usb\\", 0) == 0 &&
            (dev_id_low.find(L"&mi_") != std::wstring::npos ||
             dev_id_low.find(L"root_hub") != std::wstring::npos)) {
            return traits;
        }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS || parent == 0 || parent == cur) {
            break;
        }
        cur = parent;
    }
    return traits;
}

bool isUsbUfiFloppyDevInstWin(DEVINST disk_inst) {
    return inspectUsbDiskDevInstTraitsWin(disk_inst).is_ufi_floppy;
}

bool isWinPhysicalDiskUsbUfiFloppy(int disk_number, const std::string& fallback_device_path) {
    const DEVINST inst = findDiskDevInstByNumber(disk_number, fallback_device_path);
    return isUsbUfiFloppyDevInstWin(inst);
}

bool isExcludedWinUsbStorageTarget(
    int disk_number,
    const std::string& device_path,
    DEVINST known_disk_inst,
    bool is_removable,
    bool trim_enabled,
    const std::string& model
) {
    if (!is_removable) {
        return true;
    }
    // 明示的な HDD/SSD/NVMe/SATA/変換ブリッジ型番はカードリーダーキーワードで打ち消さず常に除外する
    if (isLikelyUsbHddOrSsdModel(model)) {
        return true;
    }
    const bool is_sd_reader = isLikelySdOrMultiCardReaderModel(model);
    if (!is_sd_reader && trim_enabled) {
        return true;
    }
    const DEVINST disk_inst = (known_disk_inst != 0)
        ? known_disk_inst
        : findDiskDevInstByNumber(disk_number, device_path);
    const WinUsbDevInstTraits traits = inspectUsbDiskDevInstTraitsWin(disk_inst);
    if (traits.is_ufi_floppy || (!is_sd_reader && traits.is_uasp_or_bridge)) {
        return true;
    }
    return false;
}

void verifyAllowedWinWriteTargetHandleOrThrow(
    HANDLE hDev,
    const std::wstring& open_wpath,
    int disk_num,
    const std::string& device_path,
    bool handle_has_read_access
) {
    STORAGE_BUS_TYPE bus_type = BusTypeUnknown;
    bool is_removable = false;
    std::string model;
    const bool got_prop = queryStorageProperty(hDev, bus_type, is_removable, model);
    const int bus_val = static_cast<int>(bus_type);
    const bool is_usb_bus = got_prop && (bus_type == BusTypeUsb);
    const bool is_sd_bus = got_prop && ((bus_val == 12 /*BusTypeSd*/) || (bus_val == 13 /*BusTypeMmc*/ && is_removable));
    const bool trim_enabled = is_usb_bus ? queryWinHandleTrimEnabled(hDev) : false;
    bool no_media = false;
    const uint64_t size_bytes = handle_has_read_access
        ? queryHandleSizeBytesWithStatusWin(hDev, &no_media)
        : queryDevicePathSizeWithReadFallbackWin(open_wpath, hDev, no_media);

    const bool disallowed =
        !got_prop ||
        (!is_usb_bus && !is_sd_bus) ||
        (size_bytes <= MIN_USB_STORAGE_BYTES) ||
        isLikelyFloppyModel(model) ||
        (is_usb_bus &&
         isExcludedWinUsbStorageTarget(disk_num, device_path, 0, is_removable, trim_enabled, model));

    if (disallowed) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("対象ドライブはリムーバブルUSBフラッシュメモリまたはSDカードではないため（外付けHDD/SSD・固定ディスク・実機FDD等）、書き込み・消去操作は安全ガードにより拒否されました: ") +
            device_path
        );
    }
}

// 外付けUSBハブ配下の他機器やホストコントローラを巻き添え切断しないための祖先探索絶対停止判定
bool isControllerOrRootDevInst(DEVINST inst) {
    if (inst == 0) return true;

    const std::string dev_id_up = toUpperAscii(trimAscii(fromWideUtf8(getDevInstDeviceIdWin(inst).c_str())));
    if (!dev_id_up.empty()) {
        static const char* const kStopIdPrefixes[] = {
            "HTREE\\",
            "ROOT\\",
            "ACPI\\",
            "ACPI_HAL\\",
            "PCI\\",
            "PCIIDE\\",
            "IDE\\",
            "NVME\\",
            "UMB\\",
            "VMBUS\\",
            "STORAGE\\VOLUME"
        };
        for (const char* pfx : kStopIdPrefixes) {
            if (dev_id_up.rfind(pfx, 0) == 0) {
                return true;
            }
        }
        if (dev_id_up.find("ROOT_HUB") != std::string::npos) {
            return true;
        }
    }

    const std::string enum_up = toUpperAscii(getDevInstSingleStringPropertyWin(inst, CM_DRP_ENUMERATOR_NAME));
    if (enum_up == "HTREE" || enum_up == "ROOT" || enum_up == "ACPI" || enum_up == "ACPI_HAL" ||
        enum_up == "PCI" || enum_up == "PCIIDE" || enum_up == "IDE" || enum_up == "NVME" ||
        enum_up == "UMB" || enum_up == "VMBUS") {
        return true;
    }

    const std::string svc_low = toLowerAscii(getDevInstSingleStringPropertyWin(inst, CM_DRP_SERVICE));
    if (!svc_low.empty()) {
        // USB ハブおよびホストコントローラ・システムバスドライバサービス
        static const char* const kHubAndHostServices[] = {
            "usbhub", "usbhub3", "iusb3hub", "nusb3hub", "asmthub3",
            "etronhub3", "viahub3", "amdhub30", "amdhub31", "usb4hub",
            "usbxhci", "usbehci", "usbohci", "usbuhci",
            "iusb3xhc", "nusb3xhc", "asmtxhci", "amdxhc", "usb4hostrouter",
            "pci", "acpi", "storahci", "stornvme", "secnvme",
            "spaceport", "vdrvroot", "volmgr", "partmgr", "sdbus"
        };
        for (const char* s : kHubAndHostServices) {
            if (svc_low == s) {
                return true;
            }
        }
        if (svc_low.find("usbhub") != std::string::npos ||
            svc_low.find("roothub") != std::string::npos ||
            svc_low.rfind("usbxhc", 0) == 0 ||
            svc_low.rfind("usbehc", 0) == 0 ||
            svc_low.rfind("usbohc", 0) == 0 ||
            svc_low.rfind("usbuhc", 0) == 0 ||
            svc_low.rfind("iastor", 0) == 0) {
            return true;
        }
    }

    for (const ULONG id_prop : {static_cast<ULONG>(CM_DRP_HARDWAREID), static_cast<ULONG>(CM_DRP_COMPATIBLEIDS)}) {
        const auto ids = getDevInstStringListPropertyWin(inst, id_prop);
        for (const auto& wid : ids) {
            const std::string id_up = toUpperAscii(trimAscii(fromWideUtf8(wid.c_str())));
            if (id_up.rfind("USB\\CLASS_09", 0) == 0 ||
                id_up.rfind("USB\\USB20_HUB", 0) == 0 ||
                id_up.rfind("USB\\USB30_HUB", 0) == 0 ||
                id_up.rfind("USB4\\HUB", 0) == 0 ||
                id_up.find("ROOT_HUB") != std::string::npos ||
                id_up.rfind("PCI\\", 0) == 0 ||
                id_up.rfind("ACPI\\", 0) == 0) {
                return true;
            }
        }
    }

    return false;
}

bool isUsbCompositeParentDevInst(DEVINST inst) {
    if (inst == 0) return false;
    const std::string svc_low = toLowerAscii(getDevInstSingleStringPropertyWin(inst, CM_DRP_SERVICE));
    if (svc_low == "usbccgp") {
        return true;
    }
    const auto compat_ids = getDevInstStringListPropertyWin(inst, CM_DRP_COMPATIBLEIDS);
    for (const auto& wid : compat_ids) {
        const std::string id_up = toUpperAscii(trimAscii(fromWideUtf8(wid.c_str())));
        if (id_up == "USB\\COMPOSITE") {
            return true;
        }
    }
    return false;
}

std::vector<DEVINST> collectMinimalScopeRemovableTargetsWin(DEVINST disk_inst) {
    std::vector<DEVINST> targets;
    DEVINST cur = disk_inst;
    for (int depth = 0; depth < 6 && cur != 0; ++depth) {
        if (isControllerOrRootDevInst(cur)) {
            break;
        }
        // 複合USB機器で既に子機能側のリムーバブルノードを取得できている場合は親複合ノードへ拡大しない
        if (!targets.empty() && isUsbCompositeParentDevInst(cur)) {
            break;
        }
        if (isDevInstRemovable(cur)) {
            targets.push_back(cur);
        }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS || parent == 0 || parent == cur) {
            break;
        }
        cur = parent;
    }
    return targets;
}

bool localEjectDrive(const std::string& device_path, std::string* err_out) {
    ensureNotSystemDiskWin(device_path);
    const std::string trimmed = trimAscii(device_path);
    closeAllWinOpenDevices();
    const int disk_num = resolvePhysicalDiskNumberWin(trimmed);
    if (disk_num >= 0 || isDiskDeviceInterfacePathWin(trimmed)) {
        const std::wstring wdev_path = toWideUtf8(trimmed);

        // ディスマウントやメディアイジェクトで LUN 状態が変化する前に PnP デバイスノードを特定しておく
        const DEVINST disk_inst = findDiskDevInstByNumber(disk_num, trimmed);
        const std::vector<DEVINST> removable_targets =
            (disk_inst != 0) ? collectMinimalScopeRemovableTargetsWin(disk_inst) : std::vector<DEVINST>{};

        std::vector<LockedWinVolume> locked;
        const bool all_volumes_locked = (disk_num >= 0)
            ? lockVolumesForDiskWin(disk_num, trimmed, locked, false)
            : false;
        if (disk_num >= 0 && !all_volumes_locked) {
            unlockAndCloseVolumesWithoutDismount(locked);
            if (err_out) *err_out = Raw2DDManager::I18n::tr("OS側で使用中のため取り外せませんでした。");
            return false;
        }

        {
            DWORD disk_open_err = ERROR_SUCCESS;
            bool disk_writable = true;
            HANDLE hDisk = openWinDeviceWithSharingRetry(wdev_path, GENERIC_READ | GENERIC_WRITE, 0, disk_open_err, 4);
            if (hDisk == INVALID_HANDLE_VALUE) {
                disk_writable = false;
                hDisk = openWinDeviceWithSharingRetry(wdev_path, GENERIC_READ, 0, disk_open_err, 4);
            }
            if (hDisk != INVALID_HANDLE_VALUE) {
                if (disk_writable) {
                    (void)::FlushFileBuffers(hDisk);
                }
                DWORD bytes_ret = 0;
                PREVENT_MEDIA_REMOVAL pmr{};
                pmr.PreventMediaRemoval = FALSE;
                (void)::DeviceIoControl(hDisk, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &bytes_ret, nullptr);
                ::CloseHandle(hDisk);
            }
        }

        // PnP / メディアイジェクト前に必ず FSCTL_DISMOUNT -> FSCTL_UNLOCK -> CloseHandle の順で全ボリュームハンドルを解放する
        releaseLockedVolumes(locked);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        auto tryMediaEjectFallback = [&]() -> bool {
            if (!all_volumes_locked) {
                return false;
            }
            DWORD fb_open_err = ERROR_SUCCESS;
            HANDLE hDisk = openWinDeviceWithSharingRetry(wdev_path, GENERIC_READ | GENERIC_WRITE, 0, fb_open_err, 4);
            if (hDisk == INVALID_HANDLE_VALUE) {
                hDisk = openWinDeviceWithSharingRetry(wdev_path, GENERIC_READ, 0, fb_open_err, 4);
            }
            if (hDisk == INVALID_HANDLE_VALUE) {
                return false;
            }
            DWORD bytes_ret = 0;
            PREVENT_MEDIA_REMOVAL pmr{};
            pmr.PreventMediaRemoval = FALSE;
            (void)::DeviceIoControl(hDisk, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &bytes_ret, nullptr);
            bytes_ret = 0;
            const bool ok = (::DeviceIoControl(hDisk, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) != 0);
            ::CloseHandle(hDisk);
            return ok;
        };

        if (disk_inst == 0) {
            if (tryMediaEjectFallback()) return true;
            if (err_out) *err_out = Raw2DDManager::I18n::tr("PnPデバイスノードが見つかりませんでした。");
            return false;
        }

        // 内蔵非リムーバブル機器（またはハブ境界より下にリムーバブルノードが存在しない構成）への PnP 切り離しは抑止し、メディアイジェクトのみとする
        if (removable_targets.empty()) {
            if (tryMediaEjectFallback()) {
                return true;
            }
            if (err_out) {
                *err_out = Raw2DDManager::I18n::tr("ボリュームの取り外しに失敗しました。");
            }
            return false;
        }

        CONFIGRET last_cr = CR_FAILURE;
        PNP_VETO_TYPE last_veto = PNP_VetoTypeUnknown;
        wchar_t veto_name[MAX_PATH] = {};

        for (size_t idx = 0; idx < removable_targets.size(); ++idx) {
            const DEVINST target_inst = removable_targets[idx];
            for (int attempt = 0; attempt < 3; ++attempt) {
                veto_name[0] = L'\0';
                veto_name[MAX_PATH - 1] = L'\0';
                last_veto = PNP_VetoTypeUnknown;
                last_cr = ::CM_Request_Device_EjectW(target_inst, &last_veto, veto_name, MAX_PATH - 1, 0);
                veto_name[MAX_PATH - 1] = L'\0';
                if (last_cr == CR_SUCCESS && last_veto == PNP_VetoTypeUnknown) {
                    return true;
                }
                if (last_veto == PNP_VetoTypeUnknown && (idx + 1 < removable_targets.size())) {
                    // 子PDO単体がPnPイジェクト非対応の場合は親のリムーバブルノード（ハブ境界未満）へフォールバック
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            if (last_veto != PNP_VetoTypeUnknown) {
                // 使用中Veto発生時は親ノードへスコープを広げず停止する
                break;
            }
        }

        // OSによる使用中 Veto ではなく（全ボリュームロック・ディスマウント済み）、カードリーダー等で PnP 切り離し非対応の場合のみメディアイジェクトへフォールバック
        if (last_veto == PNP_VetoTypeUnknown && tryMediaEjectFallback()) {
            return true;
        }

        if (err_out) {
            std::string vname = fromWideUtf8(veto_name);
            if (last_veto != PNP_VetoTypeUnknown) {
                *err_out = Raw2DDManager::I18n::tr("OSにより取り外しが拒否されました (VetoType=") +
                           std::to_string(static_cast<int>(last_veto)) +
                           (vname.empty() ? ")" : (", " + vname + ")"));
            } else {
                *err_out = Raw2DDManager::I18n::tr("CM_Request_Device_EjectW に失敗しました (CR=") +
                           std::to_string(static_cast<unsigned int>(last_cr)) + ")";
            }
        }
        return false;
    }

    const std::wstring wvol_path = toWideUtf8(trimAscii(device_path));
    DWORD vol_open_err = ERROR_SUCCESS;
    bool vol_writable = true;
    HANDLE hVol = openWinDeviceWithSharingRetry(wvol_path, GENERIC_READ | GENERIC_WRITE, 0, vol_open_err, 4);
    if (hVol == INVALID_HANDLE_VALUE &&
        (vol_open_err == static_cast<DWORD>(ERROR_WRITE_PROTECT) || vol_open_err == ERROR_ACCESS_DENIED)) {
        vol_writable = false;
        hVol = openWinDeviceWithSharingRetry(wvol_path, GENERIC_READ, 0, vol_open_err, 4);
    }
    if (hVol == INVALID_HANDLE_VALUE) {
        (void)vol_open_err;
        if (err_out) *err_out = Raw2DDManager::I18n::tr("ボリュームの取り外しに失敗しました。");
        return false;
    }
    const bool locked_ok = tryLockLogicalVolumeHandleWin(hVol, 8, 75);
    if (!locked_ok) {
        ::CloseHandle(hVol);
        if (err_out) *err_out = Raw2DDManager::I18n::tr("OS側で使用中のため取り外せませんでした。");
        return false;
    }
    if (vol_writable) {
        (void)::FlushFileBuffers(hVol);
    }
    DWORD bytes_ret = 0;
    (void)::DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    PREVENT_MEDIA_REMOVAL pmr{};
    pmr.PreventMediaRemoval = FALSE;
    bytes_ret = 0;
    (void)::DeviceIoControl(hVol, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &bytes_ret, nullptr);
    bytes_ret = 0;
    const bool ejected = ::DeviceIoControl(hVol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) != 0;
    bytes_ret = 0;
    (void)::DeviceIoControl(hVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    ::CloseHandle(hVol);
    if (!ejected && err_out) {
        *err_out = Raw2DDManager::I18n::tr("ボリュームの取り外しに失敗しました。");
    }
    return ejected;
}

void validateWin64IoSpanOrThrow(uint64_t offset, size_t len) {
    if (offset > kMaxWin64FileOffset ||
        static_cast<uint64_t>(len) > kMaxWin64FileOffset - offset) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイスシークエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
}

size_t rawAlignedWinReadUnlocked(HANDLE hDev, uint64_t aligned_offset, uint8_t* dst, size_t aligned_len) {
    if (aligned_len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス読み込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(aligned_offset, aligned_len);

    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(aligned_offset);
    if (!::SetFilePointerEx(hDev, li, nullptr, FILE_BEGIN)) {
        const DWORD err = ::GetLastError();
        throw std::runtime_error(Raw2DDManager::I18n::tr("デバイスシークエラー: ") + formatWinError(err));
    }
    size_t total = 0;
    while (total < aligned_len) {
        if (g_isWorkerProcess.load() && g_workerParentExited.load()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス読み込みエラー: ") + std::string("Parent exited"));
        }
        const DWORD to_read = static_cast<DWORD>(std::min<size_t>(aligned_len - total, kRawIoParentCheckBytes));
        DWORD got = 0;
        if (!::ReadFile(hDev, dst + total, to_read, &got, nullptr)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス読み込みエラー: ") + formatWinError(err));
        }
        if (got == 0) break;
        total += static_cast<size_t>(got);
    }
    return total;
}

void rawAlignedWinWriteUnlocked(HANDLE hDev, uint64_t aligned_offset, const uint8_t* src, size_t aligned_len) {
    if (aligned_len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス書き込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(aligned_offset, aligned_len);

    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(aligned_offset);
    if (!::SetFilePointerEx(hDev, li, nullptr, FILE_BEGIN)) {
        const DWORD err = ::GetLastError();
        throw std::runtime_error(Raw2DDManager::I18n::tr("デバイスシークエラー: ") + formatWinError(err));
    }
    size_t total = 0;
    while (total < aligned_len) {
        // 親GUI終了検知時は3MB境界で安全に中断する
        if (g_isWorkerProcess.load() && g_workerParentExited.load()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
        }
        const DWORD to_write = static_cast<DWORD>(std::min<size_t>(aligned_len - total, kRawIoParentCheckBytes));
        DWORD written = 0;
        if (!::WriteFile(hDev, src + total, to_write, &written, nullptr)) {
            const DWORD err = ::GetLastError();
            throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みエラー: ") + formatWinError(err));
        }
        if (written == 0) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
        }
        total += static_cast<size_t>(written);
    }
}

void clearTrailingGptHeaderIfPresentWinUnlocked(HANDLE hDisk, uint64_t dev_size, uint32_t sec_sz) {
    if (hDisk == INVALID_HANDLE_VALUE || sec_sz < 512 || sec_sz > 4096 || dev_size < static_cast<uint64_t>(sec_sz) * 2) {
        return;
    }
    const uint64_t total_lbas = dev_size / sec_sz;
    if (total_lbas < 2) {
        return;
    }
    const uint64_t last_lba_off = (total_lbas - 1) * sec_sz;
    std::vector<uint8_t> tail_sec(sec_sz, 0);
    try {
        size_t got = rawAlignedWinReadUnlocked(hDisk, last_lba_off, tail_sec.data(), tail_sec.size());
        if (got == tail_sec.size() && std::memcmp(tail_sec.data(), "EFI PART", 8) == 0) {
            // Linux / macOS 版と対称に、最終 LBA のバックアップ GPT ヘッダと直前 33 セクタのパーティション配列（計最大 34 セクタ）を一括消去する
            const uint64_t wipe_lbas = std::min<uint64_t>(total_lbas - 1, 34ULL);
            const uint64_t wipe_off = (total_lbas - wipe_lbas) * sec_sz;
            const size_t wipe_bytes = static_cast<size_t>(wipe_lbas * sec_sz);
            std::vector<uint8_t> zero_gpt(wipe_bytes, 0x00);
            rawAlignedWinWriteUnlocked(hDisk, wipe_off, zero_gpt.data(), zero_gpt.size());
        }
    } catch (...) {
        // 末尾GPT署名確認のみのため、境界読取不可時は無視
    }
}

void wipeLayoutOnOpenDiskHandleUnlocked(
    HANDLE hDisk,
    uint64_t dev_size,
    uint32_t sec_sz,
    int disk_num,
    const std::string& device_path,
    std::vector<LockedWinVolume>& locked_volumes
) {
    if (shouldAbortWorkerDeviceIoWin()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
    }
    DWORD bytes_ret = 0;
    (void)::DeviceIoControl(hDisk, IOCTL_DISK_DELETE_DRIVE_LAYOUT, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);

    if (disk_num >= 0) {
        (void)lockVolumesForDiskWin(disk_num, device_path, locked_volumes, true, false, false);
    }
    if (shouldAbortWorkerDeviceIoWin()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
    }

    constexpr size_t kHeadWipeBytes = 2ULL * 1024ULL * 1024ULL;
    size_t head_zero_len = kHeadWipeBytes;
    if (dev_size > 0 && dev_size < head_zero_len) {
        head_zero_len = static_cast<size_t>((dev_size / sec_sz) * sec_sz);
    }
    if (head_zero_len > 0) {
        std::vector<uint8_t> zero_2m(head_zero_len, 0x00);
        try {
            rawAlignedWinWriteUnlocked(hDisk, 0, zero_2m.data(), zero_2m.size());
        } catch (const std::exception& e) {
            if (shouldAbortWorkerDeviceIoWin()) {
                throw;
            }
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("物理セクタのゼロクリアに失敗しました。USBが書き込み禁止の可能性があります: ") + std::string(e.what())
            );
        }
    }
    clearTrailingGptHeaderIfPresentWinUnlocked(hDisk, dev_size, sec_sz);
    if (!::FlushFileBuffers(hDisk)) {
        const DWORD err = ::GetLastError();
        if (err != ERROR_INVALID_FUNCTION) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("デバイスキャッシュの同期 (FlushFileBuffers) に失敗しました: ") + formatWinError(err)
            );
        }
    }

    // 物理ディスク上の先頭2MiB・末尾34セクタが完全にゼロ化された時点で、自プロセスが保持していた旧ボリュームロックを
    // 先行して FSCTL_DISMOUNT_VOLUME -> FSCTL_UNLOCK_VOLUME -> CloseHandle で解放し、旧ボリュームのピン留めを解除してから
    // IOCTL_DISK_UPDATE_PROPERTIES を発行してカーネル側の旧ボリューム解体を同期完了させる
    releaseLockedVolumes(locked_volumes);

    bytes_ret = 0;
    (void)::DeviceIoControl(hDisk, IOCTL_DISK_UPDATE_PROPERTIES, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);

    if (disk_num >= 0) {
        (void)lockVolumesForDiskWin(disk_num, device_path, locked_volumes, true, false, false);
    }
}

void wipeLayoutOnOpenFd(int fd, uint64_t dev_size) {
    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    HANDLE hRaw = INVALID_HANDLE_VALUE;
    uint32_t sec_sz = 512;
    int disk_num = -1;
    std::string dev_path;
    std::vector<LockedWinVolume> borrowed_locks;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto it = g_winOpenDevices.find(fd);
        if (it != g_winOpenDevices.end()) {
            hRaw = it->second.handle;
            sec_sz = it->second.sector_size;
            disk_num = it->second.disk_number;
            dev_path = it->second.device_path;
            borrowed_locks = std::move(it->second.locked_volumes);
        }
    }
    if (hRaw == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("無効なデバイスハンドルです。"));
    }

    struct ScopedRestoreLocksGuard {
        int fd_key = -1;
        std::vector<LockedWinVolume>* locks_ptr = nullptr;
        ~ScopedRestoreLocksGuard() {
            if (!locks_ptr) return;
            std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
            auto it = g_winOpenDevices.find(fd_key);
            if (it != g_winOpenDevices.end()) {
                it->second.locked_volumes = std::move(*locks_ptr);
            } else {
                releaseLockedVolumes(*locks_ptr);
            }
        }
    } restore_guard{fd, &borrowed_locks};

    wipeLayoutOnOpenDiskHandleUnlocked(hRaw, dev_size, sec_sz, disk_num, dev_path, borrowed_locks);
}

int localOpenDeviceReadOnly(const std::string& device_path) {
    // 読み取り専用オープン時はボリュームへの書き込みハンドルを一切開かない
    ensureNotSystemDiskWin(device_path);
    const std::string trimmed = trimAscii(device_path);
    const std::string guard_key = normalizeWinAutoMountGuardKey(trimmed);

    if (!guard_key.empty()) {
        std::lock_guard<std::mutex> io_lk(g_winIoMutex);
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto git = g_winAutoMountGuards.find(guard_key);
        if (git != g_winAutoMountGuards.end() &&
            !git->second.borrowed_by_ro_fd &&
            git->second.direct_handle != INVALID_HANDLE_VALUE &&
            git->second.direct_handle != nullptr) {
            const int fd = allocateNextWinFdLocked();
            WinOpenDevice entry;
            entry.handle = git->second.direct_handle;
            entry.sector_size = git->second.sector_size;
            entry.disk_number = git->second.disk_number;
            entry.device_path = trimmed;
            entry.borrowed_from_automount_guard = true;
            entry.automount_guard_key = guard_key;
            git->second.direct_handle = INVALID_HANDLE_VALUE;
            git->second.borrowed_by_ro_fd = true;
            g_winOpenDevices.insert_or_assign(fd, std::move(entry));
            return fd;
        }
    }

    DWORD err = ERROR_SUCCESS;
    HANDLE hDev = openWinDeviceWithSharingRetry(toWideUtf8(trimmed), GENERIC_READ, 0, err, 8);
    if (hDev == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("ドライブを開けません (") + device_path + "): " + formatWinError(err));
    }
    if (::GetFileType(hDev) != FILE_TYPE_DISK) {
        ::CloseHandle(hDev);
        throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }

    try {
        // 論理ドライブ (\\.\A: 等) で BPB クラスタ終端を超えた物理終端セクタまで確実に読み取れるよう拡張 DASD I/O を有効化
        DWORD dasd_ret = 0;
        (void)::DeviceIoControl(hDev, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &dasd_ret, nullptr);

        const uint32_t sec_sz = queryWinHandleSectorSize(hDev);
        const int disk_num = resolvePhysicalDiskNumberWin(trimmed);
        std::lock_guard<std::mutex> io_lk(g_winIoMutex);
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        const int fd = allocateNextWinFdLocked();
        WinOpenDevice entry;
        entry.handle = hDev;
        entry.sector_size = sec_sz;
        entry.disk_number = disk_num;
        entry.device_path = trimmed;
        g_winOpenDevices.insert_or_assign(fd, std::move(entry));
        return fd;
    } catch (...) {
        ::CloseHandle(hDev);
        throw;
    }
}

int localOpenDeviceReadWrite(const std::string& device_path, bool flush_locked_volumes = true) {
    ensureNotSystemDiskWin(device_path, true);
    const std::string trimmed = trimAscii(device_path);
    const std::wstring trimmed_w = toWideUtf8(trimmed);
    const int disk_num = resolvePhysicalDiskNumberWin(trimmed);
    {
        // ボリュームのロック・アンマウントを行う前にメタデータハンドルで外付けHDD/SSD・固定ディスク・実機FDDを確実に拒否する（Fail-Closed）
        DWORD pre_err = ERROR_SUCCESS;
        HANDLE hPre = openWinDeviceWithSharingRetry(trimmed_w, 0, 0, pre_err, 8, 50);
        if (hPre == INVALID_HANDLE_VALUE) {
            const DWORD report_pre_err = (pre_err != ERROR_SUCCESS) ? pre_err : ERROR_ACCESS_DENIED;
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ドライブを書き込みモードで開けません (") + device_path + "): " + formatWinError(report_pre_err)
            );
        }
        try {
            if (::GetFileType(hPre) != FILE_TYPE_DISK) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
            }
            verifyAllowedWinWriteTargetHandleOrThrow(hPre, trimmed_w, disk_num, trimmed, false);
        } catch (...) {
            ::CloseHandle(hPre);
            throw;
        }
        ::CloseHandle(hPre);
    }
    localReleaseTemporaryAutoMountGuard(trimmed);
    std::vector<LockedWinVolume> locked;
    (void)lockVolumesForDiskWin(disk_num, trimmed, locked, true, false, flush_locked_volumes);

    DWORD err = ERROR_SUCCESS;
    HANDLE hDev = openWinDeviceWithSharingRetry(
        trimmed_w, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_WRITE_THROUGH, err, 8
    );
    if (hDev == INVALID_HANDLE_VALUE) {
        unlockAndCloseVolumesWithoutDismount(locked);
        throw std::runtime_error(Raw2DDManager::I18n::tr("ドライブを書き込みモードで開けません (") + device_path + "): " + formatWinError(err));
    }
    if (::GetFileType(hDev) != FILE_TYPE_DISK) {
        ::CloseHandle(hDev);
        unlockAndCloseVolumesWithoutDismount(locked);
        throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }

    try {
        verifyAllowedWinWriteTargetHandleOrThrow(hDev, trimmed_w, disk_num, trimmed, true);
        DWORD dasd_ret = 0;
        (void)::DeviceIoControl(hDev, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &dasd_ret, nullptr);

        const uint32_t sec_sz = queryWinHandleSectorSize(hDev);
        std::lock_guard<std::mutex> io_lk(g_winIoMutex);
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        const int fd = allocateNextWinFdLocked();
        WinOpenDevice entry;
        entry.handle = hDev;
        entry.sector_size = sec_sz;
        entry.disk_number = disk_num;
        entry.device_path = trimmed;
        auto [it, inserted] = g_winOpenDevices.insert_or_assign(fd, std::move(entry));
        (void)inserted;
        it->second.locked_volumes = std::move(locked);
        return fd;
    } catch (...) {
        ::CloseHandle(hDev);
        unlockAndCloseVolumesWithoutDismount(locked);
        throw;
    }
}

void localCloseDevice(int fd) {
    if (fd < 0) return;
    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    WinOpenDevice entry;
    bool returned_to_guard = false;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto it = g_winOpenDevices.find(fd);
        if (it == g_winOpenDevices.end()) return;
        entry = std::move(it->second);
        g_winOpenDevices.erase(it);

        if (entry.borrowed_from_automount_guard &&
            !entry.automount_guard_key.empty() &&
            entry.handle != INVALID_HANDLE_VALUE &&
            entry.handle != nullptr) {
            auto git = g_winAutoMountGuards.find(entry.automount_guard_key);
            if (git != g_winAutoMountGuards.end() && git->second.borrowed_by_ro_fd) {
                git->second.direct_handle = entry.handle;
                git->second.borrowed_by_ro_fd = false;
                entry.handle = INVALID_HANDLE_VALUE;
                returned_to_guard = true;
            }
        }
    }
    if (!returned_to_guard && entry.handle != INVALID_HANDLE_VALUE && entry.handle != nullptr) {
        if (entry.borrowed_from_automount_guard) {
            dismountUnlockAndCloseGuardedHandleWin(entry.handle);
        } else {
            ::CloseHandle(entry.handle);
        }
    }
    releaseLockedVolumes(entry.locked_volumes);
}

size_t localReadAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス読み込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(offset, len);

    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    HANDLE hDev = INVALID_HANDLE_VALUE;
    uint64_t kSec = 512;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto it = g_winOpenDevices.find(fd);
        if (it != g_winOpenDevices.end()) {
            hDev = it->second.handle;
            kSec = (it->second.sector_size >= 512) ? it->second.sector_size : 512;
        }
    }
    if (hDev == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("無効なデバイスハンドルです。"));
    }
    if ((offset % kSec) == 0 && (len % kSec) == 0) {
        return rawAlignedWinReadUnlocked(hDev, offset, dst, len);
    }
    const uint64_t aligned_off = (offset / kSec) * kSec;
    const uint64_t lead64 = offset - aligned_off;
    const uint64_t aligned_len64 = ((lead64 + static_cast<uint64_t>(len) + kSec - 1) / kSec) * kSec;
    if (aligned_len64 > kMaxWin64FileOffset - aligned_off ||
        aligned_len64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイスシークエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    const size_t lead = static_cast<size_t>(lead64);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    std::vector<uint8_t> tmp(aligned_len, 0);
    size_t got = rawAlignedWinReadUnlocked(hDev, aligned_off, tmp.data(), aligned_len);
    if (got <= lead) return 0;
    size_t avail = std::min<size_t>(len, got - lead);
    std::memcpy(dst, tmp.data() + lead, avail);
    return avail;
}

void localWriteAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス書き込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(offset, len);

    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    HANDLE hDev = INVALID_HANDLE_VALUE;
    uint64_t kSec = 512;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto it = g_winOpenDevices.find(fd);
        if (it != g_winOpenDevices.end()) {
            hDev = it->second.handle;
            kSec = (it->second.sector_size >= 512) ? it->second.sector_size : 512;
        }
    }
    if (hDev == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("無効なデバイスハンドルです。"));
    }
    if ((offset % kSec) == 0 && (len % kSec) == 0) {
        rawAlignedWinWriteUnlocked(hDev, offset, src, len);
        return;
    }
    const uint64_t aligned_off = (offset / kSec) * kSec;
    const uint64_t lead64 = offset - aligned_off;
    const uint64_t aligned_len64 = ((lead64 + static_cast<uint64_t>(len) + kSec - 1) / kSec) * kSec;
    if (aligned_len64 > kMaxWin64FileOffset - aligned_off ||
        aligned_len64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイスシークエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    const size_t lead = static_cast<size_t>(lead64);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    std::vector<uint8_t> tmp(aligned_len, 0);
    size_t got = rawAlignedWinReadUnlocked(hDev, aligned_off, tmp.data(), aligned_len);
    if (got < aligned_len) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("非整列セクタ更新のための事前読み込みに失敗しました。"));
    }
    std::memcpy(tmp.data() + lead, src, len);
    rawAlignedWinWriteUnlocked(hDev, aligned_off, tmp.data(), aligned_len);
}

void localFsyncDevice(int fd) {
    if (fd < 0) return;
    std::lock_guard<std::mutex> io_lk(g_winIoMutex);
    HANDLE hDev = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
        auto it = g_winOpenDevices.find(fd);
        if (it != g_winOpenDevices.end()) hDev = it->second.handle;
    }
    if (hDev != INVALID_HANDLE_VALUE) {
        if (!::FlushFileBuffers(hDev)) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_INVALID_FUNCTION) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("デバイスキャッシュの同期 (FlushFileBuffers) に失敗しました: ") + formatWinError(err));
            }
        }
    }
}

void localWipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    const uint64_t total_wipe_bytes = static_cast<uint64_t>(MAX_BLOCKS_LIMIT) * STRIDE_2DD_SIZE;

    // localOpenDeviceReadWrite 内でシステムディスク検証・対象ドライブ検証・書き込みハンドルおよびボリュームロック取得を一括実行し、
    // ハンドルを保持したままスキャン〜先頭2MiB消去〜末尾バックアップGPT消去〜旧ボリューム解放〜検出スロット消去まで一貫処理する
    const int wfd = localOpenDeviceReadWrite(device_path, false);
    try {
        uint64_t dev_size = 0;
        uint32_t sec_sz = 512;
        {
            std::lock_guard<std::mutex> io_lk(g_winIoMutex);
            HANDLE hRaw = INVALID_HANDLE_VALUE;
            {
                std::lock_guard<std::mutex> dev_lk(g_winDevMutex);
                auto it = g_winOpenDevices.find(wfd);
                if (it != g_winOpenDevices.end()) {
                    hRaw = it->second.handle;
                    sec_sz = it->second.sector_size;
                }
            }
            if (hRaw != INVALID_HANDLE_VALUE) {
                dev_size = queryHandleSizeBytes(hRaw);
            }
        }
        if (dev_size == 0) {
            dev_size = localGetDeviceSize(device_path);
        }
        uint64_t target_bytes = (dev_size > 0) ? std::min(total_wipe_bytes, dev_size) : total_wipe_bytes;

        if (quick_mode) {
            const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, target_bytes / STRIDE_2DD_SIZE));
            std::vector<int> detected_slots;
            if (progress_cb) {
                progress_cb(10, 100, Raw2DDManager::I18n::tr("全スロット (") + std::to_string(max_slots) + Raw2DDManager::I18n::tr("枠) の使用状況をスキャン中..."));
            }

            std::vector<uint8_t> probe(4096);
            for (int i = 1; i < max_slots; ++i) {
                if (shouldAbortWorkerDeviceIoWin()) break;
                size_t got = 0;
                try {
                    got = localReadAt(wfd, static_cast<uint64_t>(i) * STRIDE_2DD_SIZE, probe.data(), probe.size());
                } catch (...) {
                    if (shouldAbortWorkerDeviceIoWin()) break;
                    detected_slots.clear();
                    for (int k = 1; k < max_slots; ++k) detected_slots.push_back(k);
                    break;
                }
                if (got < 512) break;
                std::vector<uint8_t> sub(probe.begin(), probe.begin() + static_cast<std::ptrdiff_t>(got));
                if (isNonemptySlotProbe(sub)) {
                    detected_slots.push_back(i);
                }
                if (progress_cb && ((i % 100 == 0) || (i == max_slots - 1))) {
                    const int pct = 10 + static_cast<int>((static_cast<double>(i) / std::max(1, max_slots)) * 35.0);
                    progress_cb(pct, 100,
                                Raw2DDManager::I18n::tr("スロット使用状況スキャン中... (") + std::to_string(i + 1) + " / " +
                                std::to_string(max_slots) + Raw2DDManager::I18n::tr(" 枠 / ") + std::to_string(detected_slots.size()) + Raw2DDManager::I18n::tr(" 枚検出)"));
                }
            }

            if (shouldAbortWorkerDeviceIoWin()) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
            }
            if (progress_cb) {
                progress_cb(50, 100, Raw2DDManager::I18n::tr("先頭パーティション署名および先頭スロット領域をクリア中..."));
            }
            // 先頭2MiBゼロ消去および末尾バックアップGPT消去を実行（オフセット0への重複ゼロ書き込みは省略）
            wipeLayoutOnOpenFd(wfd, dev_size);

            std::vector<uint8_t> mgmt_zero(QUICK_MGMT_CLEAR_SIZE, 0x00);
            const size_t total_det = detected_slots.size();
            if (total_det > 0) {
                for (size_t step = 0; step < total_det; ++step) {
                    const int slot_idx = detected_slots[step];
                    const uint64_t off = static_cast<uint64_t>(slot_idx) * STRIDE_2DD_SIZE;
                    if (dev_size > 0 && off + mgmt_zero.size() > dev_size) break;
                    localWriteAllAt(wfd, off, mgmt_zero.data(), mgmt_zero.size());
                    if (progress_cb && ((step % 10 == 0) || (step + 1 == total_det))) {
                        const int pct = 60 + static_cast<int>((static_cast<double>(step + 1) / static_cast<double>(total_det)) * 35.0);
                        progress_cb(pct, 100,
                                    Raw2DDManager::I18n::tr("検出スロットをピンポイント消去中... (") + std::to_string(step + 1) + " / " +
                                    std::to_string(total_det) + Raw2DDManager::I18n::tr(" 枚 / スロット ") + formatSlotIndex(slot_idx) + ")");
                    }
                }
            } else if (progress_cb) {
                progress_cb(90, 100, Raw2DDManager::I18n::tr("後続の使用済みスロットなし（先頭スロットのみクリア完了）"));
            }
            localFsyncDevice(wfd);
            localCloseDevice(wfd);
            if (progress_cb) progress_cb(100, 100, Raw2DDManager::I18n::tr("完了"));
            return;
        }

        wipeLayoutOnOpenFd(wfd, dev_size);
        target_bytes = (target_bytes / sec_sz) * sec_sz;

        const size_t batch_size = STRIDE_2DD_SIZE * 20;
        std::vector<uint8_t> zero_chunk(batch_size, 0x00);
        uint64_t written = 0;
        while (written < target_bytes) {
            const uint64_t remain = target_bytes - written;
            size_t chunk_len = (remain >= batch_size) ? batch_size : static_cast<size_t>(remain);
            chunk_len = (chunk_len / sec_sz) * sec_sz;
            if (chunk_len == 0) break;
            localWriteAllAt(wfd, written, zero_chunk.data(), chunk_len);
            written += chunk_len;
            if (progress_cb) {
                const int pct = std::min(99, static_cast<int>((static_cast<double>(written) / static_cast<double>(std::max<uint64_t>(1, target_bytes))) * 100.0));
                progress_cb(pct, 100,
                            Raw2DDManager::I18n::tr("全領域一括ゼロクリア中... (") + std::to_string(written / (1024ULL * 1024ULL)) + " / " +
                            std::to_string(target_bytes / (1024ULL * 1024ULL)) + " MB)");
            }
        }
        localFsyncDevice(wfd);
    } catch (...) {
        localCloseDevice(wfd);
        throw;
    }
    localCloseDevice(wfd);
    if (progress_cb) progress_cb(100, 100, Raw2DDManager::I18n::tr("一括ゼロクリア完了"));
}

std::wstring stripWinExtendedPathPrefix(const std::wstring& path) {
    std::wstring work = path;
    for (wchar_t& ch : work) {
        if (ch == L'/') ch = L'\\';
    }
    const std::wstring low = toLowerWideAscii(work);
    if (low.rfind(L"\\\\?\\unc\\", 0) == 0) {
        return L"\\\\" + work.substr(8);
    }
    if (low.rfind(L"\\\\?\\", 0) == 0) {
        std::wstring stripped = work.substr(4);
        if (stripped.size() == 2 &&
            ((stripped[0] >= L'A' && stripped[0] <= L'Z') || (stripped[0] >= L'a' && stripped[0] <= L'z')) &&
            stripped[1] == L':') {
            stripped.push_back(L'\\');
        }
        return stripped;
    }
    return work;
}

std::wstring resolveShellExecuteCompatiblePath(const std::wstring& exe_path) {
    if (exe_path.empty()) return {};
    const std::wstring stripped = stripWinExtendedPathPrefix(exe_path);
    if (stripped.size() < MAX_PATH) {
        return stripped;
    }

    std::wstring ext_query;
    if (exe_path.size() >= 4 && exe_path.compare(0, 4, L"\\\\?\\") == 0) {
        ext_query = exe_path;
    } else if (stripped.size() >= 2 && stripped.compare(0, 2, L"\\\\") == 0) {
        ext_query = L"\\\\?\\UNC\\" + stripped.substr(2);
    } else {
        ext_query = L"\\\\?\\" + stripped;
    }

    auto tryShorten = [](const std::wstring& src_path) -> std::wstring {
        const DWORD needed = ::GetShortPathNameW(src_path.c_str(), nullptr, 0);
        if (needed == 0) return {};
        std::wstring buf(static_cast<size_t>(needed), L'\0');
        const DWORD got = ::GetShortPathNameW(src_path.c_str(), buf.data(), needed);
        if (got == 0 || got >= needed) return {};
        buf.resize(got);
        return stripWinExtendedPathPrefix(buf);
    };

    std::wstring shortened = tryShorten(ext_query);
    if (!shortened.empty()) {
        return shortened;
    }
    shortened = tryShorten(exe_path);
    if (!shortened.empty()) {
        return shortened;
    }
    return stripped;
}

HANDLE openParentProcessWithDebugRetry(uint32_t parent_pid) {
    if (parent_pid == 0) return nullptr;
    HANDLE hParent = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parent_pid));
    if (hParent != nullptr) {
        return hParent;
    }
    const DWORD first_err = ::GetLastError();
    if (first_err != ERROR_ACCESS_DENIED) {
        return nullptr;
    }

    // 別管理者アカウント昇格（Over-the-Shoulder UAC）では親GUIプロセスの規定DACLが
    // 昇格先管理者に SYNCHRONIZE を許可しないため、一時的に SeDebugPrivilege を有効化して再取得する
    HANDLE hToken = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken) ||
        hToken == nullptr) {
        return nullptr;
    }

    LUID debug_luid{};
    if (!::LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &debug_luid)) {
        ::CloseHandle(hToken);
        return nullptr;
    }

    TOKEN_PRIVILEGES tp_enable{};
    tp_enable.PrivilegeCount = 1;
    tp_enable.Privileges[0].Luid = debug_luid;
    tp_enable.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    TOKEN_PRIVILEGES prev_tp{};
    DWORD prev_ret_len = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL adj_ok = ::AdjustTokenPrivileges(
        hToken, FALSE, &tp_enable, sizeof(prev_tp), &prev_tp, &prev_ret_len
    );
    const DWORD adj_err = ::GetLastError();
    if (adj_ok && adj_err == ERROR_SUCCESS) {
        hParent = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parent_pid));

        if (prev_ret_len >= sizeof(DWORD)) {
            if (prev_tp.PrivilegeCount > 0) {
                (void)::AdjustTokenPrivileges(hToken, FALSE, &prev_tp, 0, nullptr, nullptr);
            }
        } else {
            TOKEN_PRIVILEGES tp_disable{};
            tp_disable.PrivilegeCount = 1;
            tp_disable.Privileges[0].Luid = debug_luid;
            tp_disable.Privileges[0].Attributes = 0;
            (void)::AdjustTokenPrivileges(hToken, FALSE, &tp_disable, 0, nullptr, nullptr);
        }
    }

    ::CloseHandle(hToken);
    return hParent;
}

} // namespace

bool DeviceIo::initElevatedWorker(std::string* err_out, bool* user_canceled_out) {
    if (user_canceled_out) *user_canceled_out = false;
    if (isRoot()) return true;
    if (t_inWorkerRpc) {
        if (err_out) *err_out = Raw2DDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        return false;
    }
    {
        std::lock_guard<std::timed_mutex> lk(g_workerPipeMutex);
        if (g_workerPipe != INVALID_HANDLE_VALUE && !g_deferClosePipeOnBusyExit.load()) {
            return true;
        }
        if (g_deferClosePipeOnBusyExit.load()) {
            closeClientPipeUnlocked();
        }
    }

    const std::wstring raw_exe_path = getCurrentModulePathDynamic();
    const std::wstring exe_path_str = resolveShellExecuteCompatiblePath(raw_exe_path);
    if (exe_path_str.empty()) {
        if (err_out) *err_out = Raw2DDManager::I18n::tr("実行ファイルパスの取得に失敗しました。");
        return false;
    }

    const DWORD pid = ::GetCurrentProcessId();
    std::random_device rd;
    const uint64_t rnd_hi = (static_cast<uint64_t>(rd()) << 32) | rd();
    const uint64_t rnd_lo = (static_cast<uint64_t>(rd()) << 32) | rd();
    std::ostringstream pipe_oss;
    pipe_oss << kWorkerPipePrefix << pid << "_" << std::hex << rnd_hi << rnd_lo;
    const std::string pipe_name = pipe_oss.str();
    const std::wstring params = L"--io-worker \"" + toWideUtf8(pipe_name) + L"\" " + std::to_wstring(pid);

    const std::wstring sys_dir = getSystemDirectoryDynamic();

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe_path_str.c_str();
    sei.lpParameters = params.c_str();
    sei.lpDirectory = sys_dir.empty() ? nullptr : sys_dir.c_str();
    sei.nShow = SW_HIDE;

    if (!::ShellExecuteExW(&sei)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_CANCELLED) {
            if (user_canceled_out) *user_canceled_out = true;
            if (err_out) *err_out = Raw2DDManager::I18n::tr("ユーザーによってUAC昇格がキャンセルされました。");
        } else if (err_out) {
            *err_out = formatWinError(err);
        }
        return false;
    }

    const std::wstring wpipe = toWideUtf8(pipe_name);
    HANDLE hPipe = INVALID_HANDLE_VALUE;
    bool worker_exited_early = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
        hPipe = ::CreateFileW(
            wpipe.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr
        );
        if (hPipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (sei.hProcess && ::WaitForSingleObject(sei.hProcess, 0) == WAIT_OBJECT_0) {
            worker_exited_early = true;
            break;
        }
        if (err == ERROR_PIPE_BUSY) {
            const auto w0 = SteadyClock::now();
            (void)::WaitNamedPipeW(wpipe.c_str(), 100);
            const auto waited_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - w0).count();
            if (waited_ms < 20) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    if (hPipe == INVALID_HANDLE_VALUE) {
        if (sei.hProcess) {
            if (!worker_exited_early) {
                ::TerminateProcess(sei.hProcess, 1);
            }
            ::CloseHandle(sei.hProcess);
        }
        if (err_out) *err_out = Raw2DDManager::I18n::tr("管理者I/Oワーカーとの名前付きパイプ接続がタイムアウトしました。");
        return false;
    }

    if (sei.hProcess) {
        ::CloseHandle(sei.hProcess);
    }

    HANDLE hCancelEv = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hCancelEv == nullptr) {
        const DWORD ev_err = ::GetLastError();
        ::CloseHandle(hPipe);
        if (err_out) *err_out = formatWinError(ev_err);
        return false;
    }
    {
        std::lock_guard<std::timed_mutex> lk(g_workerPipeMutex);
        closeClientPipeUnlocked();
        g_workerPipe = hPipe;
        {
            std::lock_guard<std::mutex> clk(g_cancelEventMutex);
            g_clientCancelEvent = hCancelEv;
        }
        g_deferClosePipeOnBusyExit.store(false);
    }

    try {
        callWorkerRpc(OP_PING, {});
        return true;
    } catch (const std::exception& e) {
        if (err_out) *err_out = e.what();
        shutdownElevatedWorker();
        return false;
    }
}

void DeviceIo::shutdownElevatedWorker() {
    if (g_isWorkerProcess.load()) return;
    if (isRoot()) {
        try {
            closeAllWinOpenDevices();
        } catch (...) {
        }
    }
    if (t_inWorkerRpc) {
        g_deferClosePipeOnBusyExit.store(true);
        signalClientCancelEventSafe();
        return;
    }

    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(kExitRpcTimeoutMs);
    std::unique_lock<std::timed_mutex> lk(g_workerPipeMutex, std::chrono::milliseconds(kExitRpcTimeoutMs));
    if (!lk.owns_lock()) {
        g_deferClosePipeOnBusyExit.store(true);
        signalClientCancelEventSafe();
        return;
    }
    if (g_workerPipe == INVALID_HANDLE_VALUE || g_deferClosePipeOnBusyExit.load()) {
        closeClientPipeUnlocked();
        return;
    }

    bool timed_out = false;
    bool ok = pipeSendFrame(g_workerPipe, static_cast<uint32_t>(OP_SHUTDOWN), {}, nullptr, deadline, &timed_out);
    if (ok) {
        while (true) {
            uint32_t status = 0;
            std::vector<uint8_t> resp;
            if (!pipeRecvFrame(g_workerPipe, status, resp, nullptr, deadline, &timed_out)) {
                break;
            }
            if (status == RESP_PROGRESS) continue;
            break;
        }
    }
    // ミューテックス獲得済みかつ pipeSendFrame/pipeRecvFrame 内で Overlapped I/O は完了/キャンセル回収済みのため確実にクローズする
    closeClientPipeUnlocked();
}

void DeviceIo::setWorkerLanguage(bool is_english) {
    if (t_inWorkerRpc || g_deferClosePipeOnBusyExit.load()) return;
    if (!shouldUseWorkerProxy()) return;
    try {
        ByteWriter bw;
        bw.writeU8(is_english ? 1 : 0);
        callWorkerRpc(OP_SET_LANGUAGE, bw.data());
    } catch (...) {
    }
}

int DeviceIo::runElevatedWorkerServer(const std::string& pipe_name, uint32_t parent_pid) {
    g_isWorkerProcess.store(true);
    g_workerParentExited.store(false);
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    {
        const std::wstring sys_dir = getSystemDirectoryDynamic();
        if (!sys_dir.empty()) {
            (void)::SetCurrentDirectoryW(sys_dir.c_str());
        }
    }

    if (parent_pid == 0 || pipe_name.rfind(kWorkerPipePrefix, 0) != 0) {
        return 1;
    }

    // PID再利用防止のため親プロセスハンドルをワーカー終了まで保持する（別管理者昇格時は SeDebugPrivilege で再試行）
    HANDLE hParent = openParentProcessWithDebugRetry(parent_pid);
    if (hParent == nullptr) {
        return 1;
    }
    if (::WaitForSingleObject(hParent, 0) != WAIT_TIMEOUT) {
        ::CloseHandle(hParent);
        return 1;
    }

    HANDLE hStopWatch = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE hWorkerCancel = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hStopWatch == nullptr || hWorkerCancel == nullptr) {
        if (hStopWatch != nullptr) ::CloseHandle(hStopWatch);
        if (hWorkerCancel != nullptr) ::CloseHandle(hWorkerCancel);
        ::CloseHandle(hParent);
        return 1;
    }

    std::thread parent_watcher([hParent, hStopWatch, hWorkerCancel]() {
        HANDLE waits[2] = {hParent, hStopWatch};
        const DWORD res = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (res == WAIT_OBJECT_0) {
            // 親GUI終了検知: 非同期パイプ待機解除と3MB境界協調中断を通知し、8秒フェイルセーフで残留を確実に防止する
            g_workerParentExited.store(true);
            ::SetEvent(hWorkerCancel);
            if (::WaitForSingleObject(hStopWatch, kWorkerFailsafeExitMs) == WAIT_TIMEOUT) {
                tryCloseAllWinOpenDevicesFailsafe();
                ::ExitProcess(0);
            }
        }
    });

    auto stopWatcherCleanly = [&]() {
        ::SetEvent(hStopWatch);
        if (parent_watcher.joinable()) {
            parent_watcher.join();
        }
        ::CloseHandle(hWorkerCancel);
        ::CloseHandle(hStopWatch);
        ::CloseHandle(hParent);
    };

    // Medium Integrity（通常権限GUI）および別管理者昇格時の元ユーザーから接続できるようSDDLを設定
    PSECURITY_DESCRIPTOR pSD = nullptr;
    SECURITY_ATTRIBUTES sa{};
    SECURITY_ATTRIBUTES* pSA = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GRGW;;;AU)(A;;GRGW;;;IU)(A;;GA;;;BA)(A;;GA;;;SY)S:(ML;;NW;;;ME)",
            SDDL_REVISION_1, &pSD, nullptr)) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSD;
        sa.bInheritHandle = FALSE;
        pSA = &sa;
    } else {
        stopWatcherCleanly();
        return 1;
    }

    HANDLE hPipe = ::CreateNamedPipeW(
        toWideUtf8(pipe_name).c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,
        256 * 1024,
        256 * 1024,
        0,
        pSA
    );
    const DWORD create_pipe_err = (hPipe == INVALID_HANDLE_VALUE) ? ::GetLastError() : ERROR_SUCCESS;
    (void)create_pipe_err;
    if (pSD) ::LocalFree(pSD);

    if (hPipe == INVALID_HANDLE_VALUE) {
        stopWatcherCleanly();
        return 1;
    }

    // カーネル保証の接続元クライアントPIDを検証し、セキュリティソフト等の接触は切断して親GUIを再待受する
    const auto accept_deadline = SteadyClock::now() + std::chrono::seconds(15);
    bool verified_parent = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        if (g_workerParentExited.load() || ::WaitForSingleObject(hParent, 0) != WAIT_TIMEOUT) {
            break;
        }
        DWORD wait_ms = 0;
        if (!computeRemainingWaitMs(accept_deadline, wait_ms)) {
            break;
        }

        HANDLE hConnEv = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (hConnEv == nullptr) {
            break;
        }
        OVERLAPPED conn_ov{};
        conn_ov.hEvent = hConnEv;

        BOOL connected = ::ConnectNamedPipe(hPipe, &conn_ov);
        if (!connected) {
            const DWORD pipe_err = ::GetLastError();
            if (pipe_err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (pipe_err == ERROR_IO_PENDING) {
                HANDLE cwaits[2] = {hConnEv, hWorkerCancel};
                const DWORD cw = ::WaitForMultipleObjects(2, cwaits, FALSE, wait_ms);
                if (cw == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    if (::GetOverlappedResult(hPipe, &conn_ov, &dummy, TRUE)) {
                        connected = TRUE;
                    } else {
                        const DWORD ov_err = ::GetLastError();
                        if (ov_err == ERROR_PIPE_CONNECTED) {
                            connected = TRUE;
                        } else if (ov_err == ERROR_NO_DATA) {
                            ::CloseHandle(hConnEv);
                            ::DisconnectNamedPipe(hPipe);
                            continue;
                        }
                    }
                } else {
                    (void)::CancelIoEx(hPipe, &conn_ov);
                    DWORD dummy = 0;
                    (void)::GetOverlappedResult(hPipe, &conn_ov, &dummy, TRUE);
                    ::CloseHandle(hConnEv);
                    break;
                }
            } else if (pipe_err == ERROR_NO_DATA) {
                ::CloseHandle(hConnEv);
                ::DisconnectNamedPipe(hPipe);
                continue;
            } else {
                ::CloseHandle(hConnEv);
                break;
            }
        } else {
            DWORD dummy = 0;
            (void)::GetOverlappedResult(hPipe, &conn_ov, &dummy, TRUE);
        }
        ::CloseHandle(hConnEv);

        if (!connected) {
            break;
        }

        ULONG client_pid = 0;
        if (::GetNamedPipeClientProcessId(hPipe, &client_pid) &&
            static_cast<uint32_t>(client_pid) == parent_pid &&
            ::WaitForSingleObject(hParent, 0) == WAIT_TIMEOUT) {
            verified_parent = true;
            break;
        }

        ::DisconnectNamedPipe(hPipe);
    }

    if (!verified_parent) {
        ::CloseHandle(hPipe);
        stopWatcherCleanly();
        return 1;
    }

    bool clean_shutdown_ack = false;
    while (!g_workerParentExited.load()) {
        uint32_t op_raw = 0;
        std::vector<uint8_t> req;
        if (!pipeRecvFrame(hPipe, op_raw, req, hWorkerCancel)) {
            break;
        }
        const auto op = static_cast<WorkerOp>(op_raw);
        if (op == OP_SHUTDOWN) {
            closeAllWinOpenDevices();
            const auto ack_deadline = SteadyClock::now() + std::chrono::milliseconds(kExitRpcTimeoutMs);
            clean_shutdown_ack = pipeSendFrame(hPipe, RESP_OK, {}, hWorkerCancel, ack_deadline);
            break;
        }

        try {
            ByteWriter bw;
            switch (op) {
                case OP_PING:
                    break;
                case OP_RELEASE_AUTOMOUNT_GUARD: {
                    ByteReader br(req);
                    localReleaseTemporaryAutoMountGuard(br.readString());
                    break;
                }
                case OP_GET_SYSTEM_ROOT_DISKS: {
                    auto disks = localGetSystemRootDisks(false);
                    bw.writeU32(static_cast<uint32_t>(disks.size()));
                    for (const auto& d : disks) bw.writeString(d);
                    break;
                }
                case OP_LIST_USB_DRIVES: {
                    auto drives = localListUsbDrives();
                    bw.writeU32(static_cast<uint32_t>(drives.size()));
                    for (const auto& d : drives) {
                        bw.writeString(d.device_id);
                        bw.writeString(d.display_name);
                        bw.writeU64(d.size_bytes);
                    }
                    break;
                }
                case OP_LIST_REAL_FDD_DRIVES: {
                    auto drives = localListRealFddDrives();
                    bw.writeU32(static_cast<uint32_t>(drives.size()));
                    for (const auto& d : drives) {
                        bw.writeString(d.device_id);
                        bw.writeString(d.display_name);
                        bw.writeU64(d.size_bytes);
                    }
                    break;
                }
                case OP_GET_DEVICE_SIZE: {
                    ByteReader br(req);
                    std::string path = br.readString();
                    bw.writeU64(localGetDeviceSize(path));
                    break;
                }
                case OP_UNMOUNT_ONLY: {
                    ByteReader br(req);
                    localUnmountDeviceOnly(br.readString());
                    break;
                }
                case OP_EJECT_DRIVE: {
                    ByteReader br(req);
                    std::string err_msg;
                    bool ok = localEjectDrive(br.readString(), &err_msg);
                    bw.writeU8(ok ? 1 : 0);
                    bw.writeString(err_msg);
                    break;
                }
                case OP_WIPE_DEDICATED: {
                    ByteReader br(req);
                    std::string path = br.readString();
                    bool quick = (br.readU8() != 0);
                    localWipeDedicatedRawUsb(path, quick, [hPipe, hWorkerCancel](int cur, int tot, const std::string& msg) {
                        if (g_workerParentExited.load()) return;
                        ByteWriter pbw;
                        pbw.writeI32(cur);
                        pbw.writeI32(tot);
                        pbw.writeString(msg);
                        if (!pipeSendFrame(hPipe, RESP_PROGRESS, pbw.data(), hWorkerCancel)) {
                            g_workerParentExited.store(true);
                            (void)::SetEvent(hWorkerCancel);
                        }
                    });
                    break;
                }
                case OP_OPEN_RO: {
                    ByteReader br(req);
                    int fd = localOpenDeviceReadOnly(br.readString());
                    bw.writeI32(fd);
                    break;
                }
                case OP_OPEN_RW: {
                    ByteReader br(req);
                    int fd = localOpenDeviceReadWrite(br.readString());
                    bw.writeI32(fd);
                    break;
                }
                case OP_CLOSE: {
                    ByteReader br(req);
                    localCloseDevice(br.readI32());
                    break;
                }
                case OP_READ_AT: {
                    ByteReader br(req);
                    int fd = br.readI32();
                    uint64_t offset = br.readU64();
                    uint32_t len = br.readU32();
                    if (len > kMaxIpcRwChunkBytes) {
                        throw std::runtime_error(Raw2DDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    }
                    std::vector<uint8_t> tmp(len);
                    size_t got = localReadAt(fd, offset, tmp.data(), len);
                    bw.writeBytes(tmp.data(), got);
                    break;
                }
                case OP_WRITE_ALL_AT: {
                    ByteReader br(req);
                    int fd = br.readI32();
                    uint64_t offset = br.readU64();
                    std::vector<uint8_t> data = br.readBytes(kMaxIpcRwChunkBytes);
                    localWriteAllAt(fd, offset, data.data(), data.size());
                    break;
                }
                case OP_FSYNC: {
                    ByteReader br(req);
                    localFsyncDevice(br.readI32());
                    break;
                }
                case OP_SET_LANGUAGE: {
                    ByteReader br(req);
                    bool en = (br.readU8() != 0);
                    I18n::setLanguage(en ? AppLanguage::English : AppLanguage::Japanese);
                    break;
                }
                default:
                    throw std::runtime_error(Raw2DDManager::I18n::tr("未対応のIPCコマンドです。"));
            }
            if (!pipeSendFrame(hPipe, RESP_OK, bw.data(), hWorkerCancel)) break;
        } catch (const std::exception& e) {
            if (g_workerParentExited.load()) break;
            ByteWriter ebw;
            ebw.writeString(e.what());
            if (!pipeSendFrame(hPipe, RESP_ERR, ebw.data(), hWorkerCancel)) break;
        }
    }

    // デバイスクローズとパイプ解放をすべて完了した後の共通終了処理で親監視スレッドを停止する
    closeAllWinOpenDevices();
    if (clean_shutdown_ack && !g_workerParentExited.load()) {
        (void)::FlushFileBuffers(hPipe);
    }
    ::DisconnectNamedPipe(hPipe);
    ::CloseHandle(hPipe);
    stopWatcherCleanly();
    return 0;
}

namespace {

void appendWorkerSystemRootDisksWin(std::set<std::string>& disks) {
    if (!shouldUseWorkerProxy()) return;
    try {
        auto resp = callWorkerRpc(OP_GET_SYSTEM_ROOT_DISKS, {});
        ByteReader br(resp);
        const uint32_t cnt = br.readU32();
        if (cnt <= kMaxDriveReserveCount) {
            for (uint32_t i = 0; i < cnt; ++i) {
                disks.insert(br.readString());
            }
        }
    } catch (...) {
    }
}

void ensureNotSystemDiskGuiPrecheckWin(const std::string& device_path, bool require_whole_disk_for_write = false) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidWinRawWriteDiskPath(trimmed)
        : isValidWinRawDevicePath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    if (isDeviceInSystemDiskSetWin(trimmed, DeviceIo::getSystemRootDisks())) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? Raw2DDManager::I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : Raw2DDManager::I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
}

} // namespace

std::set<std::string> DeviceIo::getSystemRootDisks() {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxy()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }
    std::set<std::string> disks = localGetSystemRootDisks(false);
    appendWorkerSystemRootDisksWin(disks);
    if (!hasAnyProtectedPhysicalDiskNumberWin(disks)) {
        addProtectedDiskNumberWin(disks, 0);
    }
    return disks;
}

std::vector<UsbDriveInfo> DeviceIo::listUsbDrives() {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        const auto merged_sys_disks = getSystemRootDisks();
        auto resp = callWorkerRpc(OP_LIST_USB_DRIVES, {});
        ByteReader br(resp);
        uint32_t cnt = br.readU32();
        if (cnt > kMaxDriveReserveCount) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        std::vector<UsbDriveInfo> out;
        out.reserve(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            UsbDriveInfo info;
            info.device_id = br.readString();
            info.display_name = br.readString();
            info.size_bytes = br.readU64();
            if (!isDeviceInSystemDiskSetWin(info.device_id, merged_sys_disks)) {
                out.push_back(std::move(info));
            }
        }
        return out;
    }
    return localListUsbDrives();
}

std::vector<UsbDriveInfo> DeviceIo::listRealFddDrives() {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        const auto merged_sys_disks = getSystemRootDisks();
        auto resp = callWorkerRpc(OP_LIST_REAL_FDD_DRIVES, {});
        ByteReader br(resp);
        uint32_t cnt = br.readU32();
        if (cnt > kMaxDriveReserveCount) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        std::vector<UsbDriveInfo> out;
        out.reserve(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            UsbDriveInfo info;
            info.device_id = br.readString();
            info.display_name = br.readString();
            info.size_bytes = br.readU64();
            if (!isDeviceInSystemDiskSetWin(info.device_id, merged_sys_disks)) {
                out.push_back(std::move(info));
            }
        }
        return out;
    }
    return localListRealFddDrives();
}

uint64_t DeviceIo::getDeviceSize(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxy()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
        }
        if (!isValidWinRawDevicePath(device_path)) {
            return 0;
        }
        ByteWriter bw;
        bw.writeString(device_path);
        auto resp = callWorkerRpc(OP_GET_DEVICE_SIZE, bw.data());
        ByteReader br(resp);
        return br.readU64();
    }
    return localGetDeviceSize(device_path);
}

void DeviceIo::unmountDeviceOnly(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckWin(device_path);
        ByteWriter bw;
        bw.writeString(device_path);
        callWorkerRpc(OP_UNMOUNT_ONLY, bw.data());
        return;
    }
    localUnmountDeviceOnly(device_path);
}

void DeviceIo::releaseTemporaryAutoMountGuard(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty() || !isValidWinRawDevicePath(trimmed)) {
        return;
    }
    if (shouldUseWorkerProxy()) {
        if (t_inWorkerRpc || g_deferClosePipeOnBusyExit.load()) return;
        try {
            ByteWriter bw;
            bw.writeString(trimmed);
            (void)callWorkerRpc(OP_RELEASE_AUTOMOUNT_GUARD, bw.data());
        } catch (...) {
        }
        return;
    }
    if (isRoot() || g_isWorkerProcess.load()) {
        localReleaseTemporaryAutoMountGuard(trimmed);
    }
}

bool DeviceIo::ejectDrive(const std::string& device_path, std::string* err_out) {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxy()) {
        const std::string trimmed = trimAscii(device_path);
        if (trimmed.empty()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("対象デバイスパスが空です。"));
        }
        if (!isValidWinRawDevicePath(trimmed)) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
        }
        if (err_out) *err_out = Raw2DDManager::I18n::tr("管理者I/Oワーカーに接続されていません。");
        return false;
    }
    ensureNotSystemDiskGuiPrecheckWin(device_path);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ByteWriter bw;
        bw.writeString(device_path);
        try {
            auto resp = callWorkerRpc(OP_EJECT_DRIVE, bw.data());
            ByteReader br(resp);
            bool ok = (br.readU8() != 0);
            std::string emsg = br.readString();
            if (err_out) *err_out = emsg;
            return ok;
        } catch (const std::exception& ex) {
            if (err_out) *err_out = ex.what();
            return false;
        }
    }
    return localEjectDrive(device_path, err_out);
}

void DeviceIo::syncSystem() {
}

int DeviceIo::openDeviceReadOnly(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckWin(device_path);
        ByteWriter bw;
        bw.writeString(device_path);
        auto resp = callWorkerRpc(OP_OPEN_RO, bw.data());
        ByteReader br(resp);
        return br.readI32();
    }
    return localOpenDeviceReadOnly(device_path);
}

int DeviceIo::openDeviceReadWrite(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckWin(device_path, true);
        ByteWriter bw;
        bw.writeString(device_path);
        auto resp = callWorkerRpc(OP_OPEN_RW, bw.data());
        ByteReader br(resp);
        return br.readI32();
    }
    return localOpenDeviceReadWrite(device_path);
}

void DeviceIo::closeDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxy()) return;
        ByteWriter bw;
        bw.writeI32(fd);
        try {
            callWorkerRpc(OP_CLOSE, bw.data());
        } catch (...) {
        }
        return;
    }
    localCloseDevice(fd);
}

size_t DeviceIo::readAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス読み込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        size_t total = 0;
        while (total < len) {
            uint32_t req_len = static_cast<uint32_t>(std::min<size_t>(len - total, 4ULL * 1024ULL * 1024ULL));
            ByteWriter bw;
            bw.writeI32(fd);
            bw.writeU64(offset + total);
            bw.writeU32(req_len);
            auto resp = callWorkerRpc(OP_READ_AT, bw.data());
            ByteReader br(resp);
            auto chunk = br.readBytes(req_len);
            if (chunk.empty()) break;
            std::memcpy(dst + total, chunk.data(), chunk.size());
            total += chunk.size();
            if (chunk.size() < req_len) break;
        }
        return total;
    }
    return localReadAt(fd, offset, dst, len);
}

void DeviceIo::writeAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("デバイス書き込みエラー: ") + formatWinError(ERROR_INVALID_PARAMETER)
        );
    }
    validateWin64IoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        size_t total = 0;
        while (total < len) {
            size_t chunk_len = std::min<size_t>(len - total, 4ULL * 1024ULL * 1024ULL);
            ByteWriter bw;
            bw.writeI32(fd);
            bw.writeU64(offset + total);
            bw.writeBytes(src + total, chunk_len);
            callWorkerRpc(OP_WRITE_ALL_AT, bw.data());
            total += chunk_len;
        }
        return;
    }
    localWriteAllAt(fd, offset, src, len);
}

void DeviceIo::fsyncDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ByteWriter bw;
        bw.writeI32(fd);
        callWorkerRpc(OP_FSYNC, bw.data());
        return;
    }
    localFsyncDevice(fd);
}

void DeviceIo::wipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckWin(device_path, true);
        ByteWriter bw;
        bw.writeString(device_path);
        bw.writeU8(quick_mode ? 1 : 0);
        callWorkerRpc(OP_WIPE_DEDICATED, bw.data(), progress_cb);
        return;
    }
    localWipeDedicatedRawUsb(device_path, quick_mode, progress_cb);
}

void DeviceIo::setLastCommittedDrive(const std::string& device_path) {
    g_lastCommittedDrive = device_path;
}

void DeviceIo::releaseDriveOnExit() {
    g_lastCommittedDrive.clear();

    // ワーカー接続時は直後の shutdownElevatedWorker() (OP_SHUTDOWN) が closeAllWinOpenDevices() を一括実行するため、
    // ここでの二重同期パイプRPCと二段階タイムアウト待機は行わず、自プロセス直接保持ハンドルのみ確実に解放する
    if (g_isWorkerProcess.load() || isRoot()) {
        try {
            closeAllWinOpenDevices();
        } catch (...) {
        }
    }
}

} // namespace Raw2DDManager
