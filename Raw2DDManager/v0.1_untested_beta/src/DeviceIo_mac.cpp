#include "DeviceIo.h"
#include "Constants.h"
#include "I18n.h"
#include "Utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <poll.h>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <DiskArbitration/DiskArbitration.h>
#include <IOKit/IOKitLib.h>
#include <mach-o/dyld.h>

#ifndef SOL_LOCAL
#define SOL_LOCAL 0
#endif

namespace Raw2DDManager {

namespace {

std::string g_lastCommittedDrive;

// ==============================================================================
// 共通バイト列シリアライズ・逆シリアライズヘルパー (Unix ドメインソケット IPC 用)
// ==============================================================================
enum class IpcCmd : uint32_t {
    Ping = 1,
    SetLang = 2,
    GetDeviceSize = 3,
    UnmountDevice = 4,
    EjectDevice = 5,
    WipeDedicatedRawUsb = 7,
    OpenReadOnly = 8,
    OpenReadWrite = 9,
    CloseDevice = 10,
    ReadAt = 11,
    WriteAllAt = 12,
    FsyncDevice = 13,
    SyncSystem = 14,
    GetSystemRootDisks = 16,
    ProbeRawDeviceSize = 17,
    UnsuppressAutoMount = 18,
    Shutdown = 99
};

constexpr uint32_t IPC_STATUS_OK = 0;
constexpr uint32_t IPC_STATUS_ERR = 1;
constexpr uint32_t IPC_STATUS_PROGRESS = 2;

constexpr uint32_t kMaxIpcFramePayloadBytes = 64u * 1024u * 1024u; // 64 MiB
constexpr uint32_t kMaxIpcRwChunkBytes      = 16u * 1024u * 1024u; // 16 MiB
constexpr uint32_t kMaxDriveReserveCount    = 4096u;
constexpr int      kExitRpcTimeoutMs        = 2000;                // 2 seconds
constexpr int      kWorkerFailsafeExitMs    = 8000;                // 8 seconds
constexpr size_t   kRawIoAbortCheckBytes    = 3ULL * 1024ULL * 1024ULL; // 3 MiB chunk boundary
constexpr uint64_t kMaxMacFileOffset        = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
constexpr uint64_t kSkipApfsListMaxBytes    = 4ULL * 1024ULL * 1024ULL; // 4 MiB
constexpr const char* kIpcDirPrefixName     = "raw2dd_ipc_";
constexpr const char* kIpcAuxFileNamesMac[] = {
    "askpass.sh",
    "askpass.try",
    "askpass.cancel",
    "askpass.timeout",
    "askpass.err"
};

using SteadyClock = std::chrono::steady_clock;
using DeadlineOpt = std::optional<SteadyClock::time_point>;

std::timed_mutex g_ipcMutex;
int g_clientSock = -1;
std::atomic<int> g_clientSockAtomic{-1};
pid_t g_workerPid = -1;
std::string g_ipcDir;
std::string g_ipcSockPath;
std::atomic<bool> g_deferCloseSockOnBusyExit{false};
std::atomic<bool> g_isWorkerProcess{false};
std::atomic<bool> g_workerPeerDisconnected{false};
std::atomic<int> g_workerSigPipeWriteFd{-1};
volatile sig_atomic_t g_workerTerminateRequested = 0;
thread_local bool t_inWorkerRpc = false;
std::mutex g_macOpenFdsMutex;
std::set<int> g_macDirectOpenFds;

void registerDirectOpenFdMac(int fd) {
    if (fd < 0) return;
    std::lock_guard<std::mutex> lk(g_macOpenFdsMutex);
    g_macDirectOpenFds.insert(fd);
}

void unregisterDirectOpenFdMac(int fd) noexcept {
    if (fd < 0) return;
    std::lock_guard<std::mutex> lk(g_macOpenFdsMutex);
    g_macDirectOpenFds.erase(fd);
}

void directCloseDeviceMac(int fd) noexcept {
    if (fd < 0) return;
    unregisterDirectOpenFdMac(fd);
    ::close(fd);
}

void closeAllDirectOpenDevicesMac() noexcept {
    std::set<int> copy;
    {
        std::lock_guard<std::mutex> lk(g_macOpenFdsMutex);
        copy.swap(g_macDirectOpenFds);
    }
    for (int fd : copy) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
}

void tryCloseAllDirectOpenDevicesFailsafeMac() noexcept {
    std::unique_lock<std::mutex> lk(g_macOpenFdsMutex, std::try_to_lock);
    if (!lk.owns_lock()) return;
    for (int fd : g_macDirectOpenFds) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    g_macDirectOpenFds.clear();
}

void workerSignalHandlerMac(int) {
    const int saved_errno = errno;
    g_workerTerminateRequested = 1;
    const int wfd = g_workerSigPipeWriteFd.load();
    if (wfd >= 0) {
        const uint8_t b = 1;
        const ssize_t wr = ::write(wfd, &b, 1);
        (void)wr;
    }
    errno = saved_errno;
}

bool shouldAbortWorkerDeviceIoMac() {
    return g_isWorkerProcess.load() &&
           (g_workerTerminateRequested != 0 || g_workerPeerDisconnected.load());
}

void setFdCloexecMac(int fd) {
    if (fd < 0) return;
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

bool createCloexecNonblockPipeMac(int fds[2]) {
    fds[0] = -1;
    fds[1] = -1;
    if (::pipe(fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        setFdCloexecMac(fds[i]);
        const int fl = ::fcntl(fds[i], F_GETFL, 0);
        if (fl >= 0) {
            (void)::fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
    return true;
}

// 子プロセス標準出力・標準エラー用パイプ：親の読み取り端 [0] のみ O_NONBLOCK とし、
// 子プロセスへ継承される書き込み端 [1] は標準ブロッキングのまま維持して大容量 plist 出力時の EAGAIN 欠損を防止する
bool createCloexecProcessOutputPipeMac(int fds[2]) {
    fds[0] = -1;
    fds[1] = -1;
    if (::pipe(fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        setFdCloexecMac(fds[i]);
    }
    const int r_fl = ::fcntl(fds[0], F_GETFL, 0);
    if (r_fl >= 0) {
        (void)::fcntl(fds[0], F_SETFL, r_fl | O_NONBLOCK);
    }
    const int w_fl = ::fcntl(fds[1], F_GETFL, 0);
    if (w_fl >= 0 && (w_fl & O_NONBLOCK) != 0) {
        (void)::fcntl(fds[1], F_SETFL, w_fl & ~O_NONBLOCK);
    }
    return true;
}

void setSocketIoTimeoutsMsMac(int fd, int timeout_ms) {
    if (fd < 0) return;
    timeval tv{};
    if (timeout_ms > 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    }
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

bool computeRemainingDeadlineMsMac(const DeadlineOpt& deadline, int& out_ms) {
    if (!deadline.has_value()) {
        out_ms = -1;
        return true;
    }
    const auto now = SteadyClock::now();
    if (now >= *deadline) {
        out_ms = 0;
        return false;
    }
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
    out_ms = (rem <= 0) ? 1 : static_cast<int>(std::min<long long>(rem, 0x7FFFFFFFLL));
    return true;
}

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void appendU64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void appendString(std::vector<uint8_t>& buf, const std::string& s) {
    appendU32(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

bool readU32(const std::vector<uint8_t>& buf, size_t& pos, uint32_t& out) {
    if (buf.size() - pos < 4) return false;
    out = static_cast<uint32_t>(buf[pos])
        | (static_cast<uint32_t>(buf[pos + 1]) << 8)
        | (static_cast<uint32_t>(buf[pos + 2]) << 16)
        | (static_cast<uint32_t>(buf[pos + 3]) << 24);
    pos += 4;
    return true;
}

bool readU64(const std::vector<uint8_t>& buf, size_t& pos, uint64_t& out) {
    if (buf.size() - pos < 8) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out |= (static_cast<uint64_t>(buf[pos + i]) << (i * 8));
    }
    pos += 8;
    return true;
}

bool readString(const std::vector<uint8_t>& buf, size_t& pos, std::string& out) {
    uint32_t len = 0;
    if (!readU32(buf, pos, len) || static_cast<size_t>(len) > buf.size() - pos) return false;
    out.assign(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
}

bool writeExactFd(
    int fd,
    const void* data,
    size_t len,
    int cancel_pipe_fd = -1,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (len == 0) return true;
    if (fd < 0) return false;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        if (cancel_pipe_fd >= 0 && shouldAbortWorkerDeviceIoMac()) {
            return false;
        }
        int wait_ms = -1;
        if (!computeRemainingDeadlineMsMac(deadline, wait_ms)) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        if (cancel_pipe_fd >= 0 || deadline.has_value()) {
            pollfd pfds[2]{};
            pfds[0].fd = fd;
            pfds[0].events = POLLOUT;
            nfds_t nfds = 1;
            if (cancel_pipe_fd >= 0) {
                pfds[1].fd = cancel_pipe_fd;
                pfds[1].events = POLLIN;
                nfds = 2;
            }
            const int prc = ::poll(pfds, nfds, wait_ms);
            if (prc == 0) {
                if (out_timed_out) *out_timed_out = true;
                return false;
            }
            if (prc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                return false;
            }
            if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
                (pfds[0].revents & POLLOUT) == 0) {
                return false;
            }
            if (deadline.has_value()) {
                int rem_ms = 1;
                if (!computeRemainingDeadlineMsMac(deadline, rem_ms)) {
                    if (out_timed_out) *out_timed_out = true;
                    return false;
                }
                setSocketIoTimeoutsMsMac(fd, rem_ms);
            }
        }
        const ssize_t n = ::send(fd, p + done, len - done, 0);
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR) continue;
            if (deadline.has_value() &&
                (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK || saved_errno == ETIMEDOUT)) {
                if (out_timed_out) *out_timed_out = true;
            }
            return false;
        }
        if (n == 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool readExactFd(
    int fd,
    void* data,
    size_t len,
    int cancel_pipe_fd = -1,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (len == 0) return true;
    if (fd < 0) return false;
    auto* p = static_cast<uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        if (cancel_pipe_fd >= 0 && shouldAbortWorkerDeviceIoMac()) {
            return false;
        }
        int wait_ms = -1;
        if (!computeRemainingDeadlineMsMac(deadline, wait_ms)) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        if (cancel_pipe_fd >= 0 || deadline.has_value()) {
            pollfd pfds[2]{};
            pfds[0].fd = fd;
            pfds[0].events = POLLIN;
            nfds_t nfds = 1;
            if (cancel_pipe_fd >= 0) {
                pfds[1].fd = cancel_pipe_fd;
                pfds[1].events = POLLIN;
                nfds = 2;
            }
            const int prc = ::poll(pfds, nfds, wait_ms);
            if (prc == 0) {
                if (out_timed_out) *out_timed_out = true;
                return false;
            }
            if (prc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                return false;
            }
            if ((pfds[0].revents & POLLNVAL) != 0) {
                return false;
            }
            if (deadline.has_value()) {
                int rem_ms = 1;
                if (!computeRemainingDeadlineMsMac(deadline, rem_ms)) {
                    if (out_timed_out) *out_timed_out = true;
                    return false;
                }
                setSocketIoTimeoutsMsMac(fd, rem_ms);
            }
        }
        const ssize_t n = ::recv(fd, p + done, len - done, 0);
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR) continue;
            if (deadline.has_value() &&
                (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK || saved_errno == ETIMEDOUT)) {
                if (out_timed_out) *out_timed_out = true;
            }
            return false;
        }
        if (n == 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool sendFrame(
    int fd,
    uint32_t code,
    const std::vector<uint8_t>& payload,
    int cancel_pipe_fd = -1,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    if (payload.size() > kMaxIpcFramePayloadBytes) return false;
    uint32_t hdr[2] = { code, static_cast<uint32_t>(payload.size()) };
    if (!writeExactFd(fd, hdr, sizeof(hdr), cancel_pipe_fd, deadline, out_timed_out)) return false;
    if (!payload.empty() && !writeExactFd(fd, payload.data(), payload.size(), cancel_pipe_fd, deadline, out_timed_out)) return false;
    return true;
}

bool recvFrame(
    int fd,
    uint32_t& code,
    std::vector<uint8_t>& payload,
    int cancel_pipe_fd = -1,
    DeadlineOpt deadline = std::nullopt,
    bool* out_timed_out = nullptr
) {
    uint32_t hdr[2] = {0, 0};
    if (!readExactFd(fd, hdr, sizeof(hdr), cancel_pipe_fd, deadline, out_timed_out)) return false;
    code = hdr[0];
    const uint32_t len = hdr[1];
    if (len > kMaxIpcFramePayloadBytes) return false;
    payload.resize(len);
    if (len > 0 && !readExactFd(fd, payload.data(), len, cancel_pipe_fd, deadline, out_timed_out)) return false;
    return true;
}

void removeIpcDirAndKnownFilesMac(const std::string& dir_path, const std::string& explicit_sock_path = {}) noexcept {
    if (!explicit_sock_path.empty()) {
        (void)::unlink(explicit_sock_path.c_str());
    }
    if (dir_path.empty()) return;
    for (const char* aux_name : kIpcAuxFileNamesMac) {
        const std::string aux_full = dir_path + "/" + aux_name;
        (void)::unlink(aux_full.c_str());
    }
    const std::string default_sock = dir_path + "/io.sock";
    (void)::unlink(default_sock.c_str());
    (void)::rmdir(dir_path.c_str());
}

void cleanupIpcClientFiles() {
    removeIpcDirAndKnownFilesMac(g_ipcDir, g_ipcSockPath);
    g_ipcSockPath.clear();
    g_ipcDir.clear();
}

void closeClientSockUnlockedMac() {
    if (g_clientSock >= 0) {
        const int fd = g_clientSock;
        g_clientSock = -1;
        g_clientSockAtomic.store(-1);
        ::close(fd);
    } else {
        g_clientSockAtomic.store(-1);
    }
    cleanupIpcClientFiles();
    g_deferCloseSockOnBusyExit.store(false);
}

bool shouldUseWorkerProxyMac() {
    if (g_isWorkerProcess.load() || isRoot()) return false;
    if (t_inWorkerRpc) return true;
    if (g_deferCloseSockOnBusyExit.load()) return false;
    std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
    return g_clientSock >= 0 && !g_deferCloseSockOnBusyExit.load();
}

bool sendIpcRequest(IpcCmd cmd, const std::vector<uint8_t>& req, std::vector<uint8_t>& resp,
                    std::string* err_out = nullptr, ProgressCallback progress_cb = nullptr) {
    resp.clear();

    // QApplication::processEvents() 経由の同一スレッド再入時は即座にエラー返却し、自己デッドロックとフレーム混線を防止
    if (t_inWorkerRpc) {
        if (err_out) *err_out = I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        return false;
    }

    std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
    if (g_clientSock < 0 || g_deferCloseSockOnBusyExit.load()) {
        if (err_out) *err_out = I18n::tr("管理者I/Oワーカーに接続されていません。");
        return false;
    }

    struct ScopedRpcReentrancyGuard {
        ScopedRpcReentrancyGuard() { t_inWorkerRpc = true; }
        ~ScopedRpcReentrancyGuard() {
            t_inWorkerRpc = false;
            if (g_deferCloseSockOnBusyExit.load()) {
                closeClientSockUnlockedMac();
            }
        }
    } reentrancy_guard;

    if (!sendFrame(g_clientSock, static_cast<uint32_t>(cmd), req)) {
        closeClientSockUnlockedMac();
        if (err_out) *err_out = I18n::tr("管理者I/Oワーカーへのコマンド送信に失敗しました（接続切断）。");
        return false;
    }
    while (true) {
        uint32_t status = 0;
        resp.clear();
        if (!recvFrame(g_clientSock, status, resp)) {
            closeClientSockUnlockedMac();
            if (err_out) *err_out = I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。");
            return false;
        }
        if (status == IPC_STATUS_PROGRESS) {
            if (progress_cb) {
                size_t pos = 0;
                uint32_t cur = 0, tot = 0;
                std::string msg;
                if (readU32(resp, pos, cur) && readU32(resp, pos, tot) && readString(resp, pos, msg)) {
                    progress_cb(static_cast<int>(cur), static_cast<int>(tot), msg);
                }
            }
            if (g_deferCloseSockOnBusyExit.load()) {
                resp.clear();
                closeClientSockUnlockedMac();
                if (err_out) *err_out = I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。");
                return false;
            }
            continue;
        }
        if (status == IPC_STATUS_OK) {
            return true;
        }
        size_t pos = 0;
        std::string emsg;
        if (!readString(resp, pos, emsg) || emsg.empty()) {
            emsg = I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        }
        resp.clear();
        if (err_out) *err_out = emsg;
        return false;
    }
}

// ==============================================================================
// macOS デバイスパス変換・DiskArbitration 自動マウント抑止
// ==============================================================================
std::string toBlockDiskPath(const std::string& path) {
    std::string s = trimAscii(path);
    if (s.rfind("/dev/rdisk", 0) == 0) {
        return "/dev/disk" + s.substr(10);
    }
    if (s.rfind("/dev/", 0) == 0) {
        return s;
    }
    if (s.rfind("rdisk", 0) == 0) {
        return "/dev/disk" + s.substr(5);
    }
    if (s.rfind("disk", 0) == 0) {
        return "/dev/" + s;
    }
    return s;
}

std::string toRawDiskPath(const std::string& path) {
    std::string blk = toBlockDiskPath(path);
    if (blk.rfind("/dev/disk", 0) == 0) {
        return "/dev/rdisk" + blk.substr(9);
    }
    return blk;
}

std::string extractWholeDiskName(const std::string& dev_or_id) {
    std::string s = trimAscii(dev_or_id);
    if (const size_t at_pos = s.rfind('@'); at_pos != std::string::npos) {
        s = trimAscii(s.substr(at_pos + 1));
    }
    if (s.rfind("/dev/rdisk", 0) == 0) s = "disk" + s.substr(10);
    else if (s.rfind("/dev/disk", 0) == 0) s = "disk" + s.substr(9);
    else if (s.rfind("rdisk", 0) == 0) s = "disk" + s.substr(5);

    if (s.rfind("disk", 0) != 0 || s.size() <= 4) return {};
    size_t pos = 4;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
        ++pos;
    }
    if (pos == 4) return {};
    return s.substr(0, pos);
}

bool isValidMacDiskPath(const std::string& path) {
    if (path.find("..") != std::string::npos) return false;
    std::string blk = toBlockDiskPath(path);
    if (blk.rfind("/dev/disk", 0) != 0 || blk.size() <= 9) return false;
    size_t i = 9;
    if (!std::isdigit(static_cast<unsigned char>(blk[i]))) return false;
    while (i < blk.size() && std::isdigit(static_cast<unsigned char>(blk[i]))) ++i;
    if (i == blk.size()) return true;
    while (i < blk.size()) {
        if (blk[i] != 's' || i + 1 >= blk.size() || !std::isdigit(static_cast<unsigned char>(blk[i + 1]))) {
            return false;
        }
        ++i;
        while (i < blk.size() && std::isdigit(static_cast<unsigned char>(blk[i]))) ++i;
    }
    return true;
}

bool isValidMacWholeDiskWritePath(const std::string& path) {
    if (!isValidMacDiskPath(path)) return false;
    const std::string whole = extractWholeDiskName(path);
    return !whole.empty() && (toBlockDiskPath(path) == ("/dev/" + whole));
}



std::mutex g_daMutex;
std::set<std::string> g_suppressedWholeDisks;
std::map<std::string, std::set<std::string>> g_suppressedCompanionContainersByPhys;

void suppressWholeAndCompanionsLockedMac(const std::string& phys_whole, const std::vector<std::string>& companion_containers) {
    if (phys_whole.empty()) return;
    g_suppressedWholeDisks.insert(phys_whole);
    for (const auto& c : companion_containers) {
        if (!c.empty() && c != phys_whole) {
            g_suppressedWholeDisks.insert(c);
            g_suppressedCompanionContainersByPhys[phys_whole].insert(c);
        }
    }
}

void unsuppressWholeAndCompanionsLockedMac(const std::string& whole) {
    if (whole.empty()) return;
    g_suppressedWholeDisks.erase(whole);
    auto it = g_suppressedCompanionContainersByPhys.find(whole);
    if (it != g_suppressedCompanionContainersByPhys.end()) {
        for (const auto& comp : it->second) {
            g_suppressedWholeDisks.erase(comp);
        }
        g_suppressedCompanionContainersByPhys.erase(it);
    }
}

void clearAllSuppressedAutoMountsMac() {
    std::lock_guard<std::mutex> lk(g_daMutex);
    g_suppressedWholeDisks.clear();
    g_suppressedCompanionContainersByPhys.clear();
}

struct MacPriorAutoMountState {
    std::string whole;
    bool had_whole = false;
    std::set<std::string> prior_companions;
};

MacPriorAutoMountState capturePriorAutoMountStateMac(const std::string& device_path) {
    MacPriorAutoMountState st;
    st.whole = extractWholeDiskName(device_path);
    if (st.whole.empty()) return st;
    std::lock_guard<std::mutex> lk(g_daMutex);
    st.had_whole = (g_suppressedWholeDisks.count(st.whole) > 0);
    auto it = g_suppressedCompanionContainersByPhys.find(st.whole);
    if (it != g_suppressedCompanionContainersByPhys.end()) {
        st.prior_companions = it->second;
    }
    return st;
}

void restorePriorAutoMountStateMac(const MacPriorAutoMountState& st) {
    if (st.whole.empty()) return;
    std::lock_guard<std::mutex> lk(g_daMutex);
    if (!st.had_whole) {
        unsuppressWholeAndCompanionsLockedMac(st.whole);
        return;
    }
    // 既に接続・抑止中だったドライブで物理抜去 (onMacDiskDisappeared) 済みでない場合は whole の抑止を維持し、
    // 今回の失敗操作で新規追加された連動コンテナのみを取り除く
    if (g_suppressedWholeDisks.count(st.whole) == 0) {
        return;
    }
    auto it = g_suppressedCompanionContainersByPhys.find(st.whole);
    if (it != g_suppressedCompanionContainersByPhys.end()) {
        for (auto cit = it->second.begin(); cit != it->second.end(); ) {
            if (st.prior_companions.count(*cit) == 0) {
                g_suppressedWholeDisks.erase(*cit);
                cit = it->second.erase(cit);
            } else {
                ++cit;
            }
        }
        if (it->second.empty()) {
            g_suppressedCompanionContainersByPhys.erase(it);
        }
    }
}

struct ScopedAutoMountRollbackGuardMac {
    MacPriorAutoMountState prior_state;
    bool committed = false;

    explicit ScopedAutoMountRollbackGuardMac(const std::string& device_path)
        : prior_state(capturePriorAutoMountStateMac(device_path)) {}

    ScopedAutoMountRollbackGuardMac(const ScopedAutoMountRollbackGuardMac&) = delete;
    ScopedAutoMountRollbackGuardMac& operator=(const ScopedAutoMountRollbackGuardMac&) = delete;

    void commit() noexcept { committed = true; }

    ~ScopedAutoMountRollbackGuardMac() {
        if (!committed && !prior_state.whole.empty()) {
            try {
                restorePriorAutoMountStateMac(prior_state);
            } catch (...) {
            }
        }
    }
};

DADissenterRef onMacMountApproval(DADiskRef disk, void* /*context*/) {
    if (!disk) return nullptr;
    const char* bsd_name = DADiskGetBSDName(disk);
    if (!bsd_name) return nullptr;
    std::string whole = extractWholeDiskName(bsd_name);
    if (whole.empty()) return nullptr;
    bool block_mount = false;
    {
        std::lock_guard<std::mutex> lk(g_daMutex);
        block_mount = (g_suppressedWholeDisks.count(whole) > 0);
    }
    if (block_mount) {
        return DADissenterCreate(kCFAllocatorDefault, kDAReturnExclusiveAccess,
                                 CFSTR("Managed by RAW 2DD FDD Block Manager"));
    }
    return nullptr;
}

void onMacDiskDisappeared(DADiskRef disk, void* /*context*/) {
    if (!disk) return;
    const char* bsd_name = DADiskGetBSDName(disk);
    if (!bsd_name) return;
    std::string bsd_str = trimAscii(bsd_name);
    if (bsd_str.rfind("/dev/", 0) == 0) {
        bsd_str = bsd_str.substr(5);
    }
    std::string whole = extractWholeDiskName(bsd_str);
    // 物理ディスク全体 (diskN) または専属合成コンテナ全体が消滅した場合に抑止リスト（連動コンテナ含む）から解除
    if (!whole.empty() && bsd_str == whole) {
        std::lock_guard<std::mutex> lk(g_daMutex);
        unsuppressWholeAndCompanionsLockedMac(whole);
    }
}

void onStopDaRunLoopSource(void* /*info*/) {
    CFRunLoopStop(CFRunLoopGetCurrent());
}

class MacDaSessionController {
public:
    MacDaSessionController() = default;
    ~MacDaSessionController() {
        stopCleanly();
    }
    MacDaSessionController(const MacDaSessionController&) = delete;
    MacDaSessionController& operator=(const MacDaSessionController&) = delete;

    void ensureStarted() {
        std::lock_guard<std::mutex> ctrl_lk(m_ctrlMtx);
        if (m_running) {
            return;
        }
        std::mutex init_mtx;
        std::condition_variable init_cv;
        bool init_done = false;
        m_stopRequested.store(false);
        m_loop = nullptr;
        m_stopSource = nullptr;

        m_thread = std::thread([this, &init_mtx, &init_cv, &init_done]() {
            DASessionRef session = DASessionCreate(kCFAllocatorDefault);
            CFRunLoopRef loop = CFRunLoopGetCurrent();
            CFRunLoopSourceRef stop_src = nullptr;
            if (session && loop) {
                CFRunLoopSourceContext src_ctx{};
                src_ctx.version = 0;
                src_ctx.perform = onStopDaRunLoopSource;
                stop_src = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &src_ctx);
                if (stop_src) {
                    CFRunLoopAddSource(loop, stop_src, kCFRunLoopDefaultMode);
                }
                DARegisterDiskMountApprovalCallback(session, nullptr, onMacMountApproval, nullptr);
                DARegisterDiskDisappearedCallback(session, nullptr, onMacDiskDisappeared, nullptr);
                DASessionScheduleWithRunLoop(session, loop, kCFRunLoopDefaultMode);
                CFRetain(loop);
            }
            {
                std::lock_guard<std::mutex> lk(init_mtx);
                m_loop = (session && loop) ? loop : nullptr;
                m_stopSource = stop_src;
                init_done = true;
            }
            init_cv.notify_one();
            if (session && loop) {
                while (!m_stopRequested.load()) {
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
                }
                DASessionUnscheduleFromRunLoop(session, loop, kCFRunLoopDefaultMode);
                if (stop_src) {
                    CFRunLoopRemoveSource(loop, stop_src, kCFRunLoopDefaultMode);
                }
            }
            if (session) {
                CFRelease(session);
            }
        });

        {
            std::unique_lock<std::mutex> lk(init_mtx);
            init_cv.wait(lk, [&]() { return init_done; });
        }
        m_running = true;
    }

    void stopCleanly() {
        std::lock_guard<std::mutex> ctrl_lk(m_ctrlMtx);
        if (!m_running && !m_thread.joinable()) {
            return;
        }
        m_stopRequested.store(true);
        if (m_stopSource) {
            CFRunLoopSourceSignal(m_stopSource);
        }
        if (m_loop) {
            CFRunLoopStop(m_loop);
            CFRunLoopWakeUp(m_loop);
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_stopSource) {
            CFRelease(m_stopSource);
            m_stopSource = nullptr;
        }
        if (m_loop) {
            CFRelease(m_loop);
            m_loop = nullptr;
        }
        m_running = false;
    }

private:
    std::mutex m_ctrlMtx;
    std::thread m_thread;
    std::atomic<bool> m_stopRequested{false};
    CFRunLoopRef m_loop = nullptr;
    CFRunLoopSourceRef m_stopSource = nullptr;
    bool m_running = false;
};

MacDaSessionController g_macDaController;

void closeAllFdsFrom3AsyncSafeMac(long max_fd_hint) noexcept {
    const int limit = (max_fd_hint > 3 && max_fd_hint <= 65536) ? static_cast<int>(max_fd_hint) : 4096;
    for (int fd = 3; fd < limit; ++fd) {
        ::close(fd);
    }
}

int runProcessWithTimeoutMac(const std::string& program, const std::vector<std::string>& args,
                             int timeout_ms, std::string* stdout_out = nullptr, std::string* stderr_out = nullptr) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (!createCloexecProcessOutputPipeMac(out_pipe)) {
        if (stderr_out) *stderr_out = Raw2DDManager::I18n::tr("コマンド起動失敗: ") + program;
        return -1;
    }
    if (!createCloexecProcessOutputPipeMac(err_pipe)) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        if (stderr_out) *stderr_out = Raw2DDManager::I18n::tr("コマンド起動失敗: ") + program;
        return -1;
    }

    // fork 前に argv と FD 上限を構築完了し、子プロセスでのヒープ確保と FD 漏洩を防ぐ
    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(program.c_str()));
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    const long max_fd_hint = ::sysconf(_SC_OPEN_MAX);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        if (stderr_out) *stderr_out = Raw2DDManager::I18n::tr("コマンド起動失敗: ") + program;
        return -1;
    }
    if (pid == 0) {
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        (void)::dup2(out_pipe[1], STDOUT_FILENO);
        (void)::dup2(err_pipe[1], STDERR_FILENO);
        closeAllFdsFrom3AsyncSafeMac(max_fd_hint);
        ::execv(program.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    std::string out_buf;
    std::string err_buf;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool out_open = true;
    bool err_open = true;
    int status = 0;
    bool child_reaped = false;
    bool have_valid_status = false;

    while (out_open || err_open || !child_reaped) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (!child_reaped) {
                ::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            }
            if (out_open) ::close(out_pipe[0]);
            if (err_open) ::close(err_pipe[0]);
            if (stderr_out) *stderr_out = Raw2DDManager::I18n::tr("コマンド実行タイムアウト: ") + program;
            return -1;
        }
        int remain_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfds[2]{};
        pfds[0].fd = out_open ? out_pipe[0] : -1;
        pfds[0].events = POLLIN;
        pfds[1].fd = err_open ? err_pipe[0] : -1;
        pfds[1].events = POLLIN;

        (void)::poll(pfds, 2, std::max(1, std::min(remain_ms, 50)));

        char tmp[4096];
        if (out_open) {
            while (true) {
                ssize_t n = ::read(out_pipe[0], tmp, sizeof(tmp));
                if (n > 0) {
                    out_buf.append(tmp, static_cast<size_t>(n));
                } else if (n == 0) {
                    ::close(out_pipe[0]);
                    out_open = false;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    ::close(out_pipe[0]);
                    out_open = false;
                    break;
                }
            }
        }
        if (err_open) {
            while (true) {
                ssize_t n = ::read(err_pipe[0], tmp, sizeof(tmp));
                if (n > 0) {
                    err_buf.append(tmp, static_cast<size_t>(n));
                } else if (n == 0) {
                    ::close(err_pipe[0]);
                    err_open = false;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    ::close(err_pipe[0]);
                    err_open = false;
                    break;
                }
            }
        }
        if (!child_reaped) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                child_reaped = true;
                have_valid_status = true;
            } else if (w < 0 && errno == ECHILD) {
                child_reaped = true;
                have_valid_status = false;
            }
        }
    }

    if (stdout_out) *stdout_out = std::move(out_buf);
    if (stderr_out) *stderr_out = std::move(err_buf);
    if (have_valid_status && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 127 && stderr_out && stderr_out->empty()) {
            *stderr_out = Raw2DDManager::I18n::tr("コマンド起動失敗: ") + program;
            return -1;
        }
        return code;
    }
    return -1;
}

constexpr const char* diskutilProgramPathMac() noexcept {
    return "/usr/sbin/diskutil";
}

// ==============================================================================
// IOKit + DiskArbitration ネイティブC++エンジン（外部コマンド列挙・XMLパーサ非依存）
// ==============================================================================
std::string cfStringToUtf8Mac(CFStringRef str) {
    if (!str) return {};
    if (const char* fast = CFStringGetCStringPtr(str, kCFStringEncodingUTF8)) {
        return std::string(fast);
    }
    const CFIndex len = CFStringGetLength(str);
    if (len <= 0) return {};
    const CFIndex max_sz = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 2;
    if (max_sz <= 0 || max_sz > 65536) return {};
    std::string buf(static_cast<size_t>(max_sz), '\0');
    if (!CFStringGetCString(str, buf.data(), max_sz, kCFStringEncodingUTF8)) {
        return {};
    }
    return std::string(buf.c_str());
}

bool cfTypeToBoolMac(CFTypeRef ref, bool& out_val) noexcept {
    if (!ref) return false;
    const CFTypeID tid = CFGetTypeID(ref);
    if (tid == CFBooleanGetTypeID()) {
        out_val = (CFBooleanGetValue(static_cast<CFBooleanRef>(ref)) != 0);
        return true;
    }
    if (tid == CFNumberGetTypeID()) {
        int64_t iv = 0;
        if (CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt64Type, &iv)) {
            out_val = (iv != 0);
            return true;
        }
    }
    return false;
}

bool cfTypeToInt64Mac(CFTypeRef ref, int64_t& out_val) noexcept {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return false;
    return CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt64Type, &out_val) != 0;
}

std::string cfDictGetStringMac(CFDictionaryRef dict, CFStringRef key) {
    if (!dict || !key) return {};
    CFTypeRef val = CFDictionaryGetValue(dict, key);
    if (!val || CFGetTypeID(val) != CFStringGetTypeID()) return {};
    return cfStringToUtf8Mac(static_cast<CFStringRef>(val));
}

bool cfDictGetBoolMac(CFDictionaryRef dict, CFStringRef key, bool& out_val) noexcept {
    if (!dict || !key) return false;
    return cfTypeToBoolMac(CFDictionaryGetValue(dict, key), out_val);
}

bool cfDictGetInt64Mac(CFDictionaryRef dict, CFStringRef key, int64_t& out_val) noexcept {
    if (!dict || !key) return false;
    return cfTypeToInt64Mac(CFDictionaryGetValue(dict, key), out_val);
}

std::string ioEntryGetStringPropMac(io_registry_entry_t entry, CFStringRef key) {
    if (!entry || !key) return {};
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!ref) return {};
    std::string out;
    if (CFGetTypeID(ref) == CFStringGetTypeID()) {
        out = cfStringToUtf8Mac(static_cast<CFStringRef>(ref));
    }
    CFRelease(ref);
    return out;
}

bool ioEntryGetBoolPropMac(io_registry_entry_t entry, CFStringRef key, bool& out_val) noexcept {
    if (!entry || !key) return false;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!ref) return false;
    const bool ok = cfTypeToBoolMac(ref, out_val);
    CFRelease(ref);
    return ok;
}

bool ioEntryGetInt64PropMac(io_registry_entry_t entry, CFStringRef key, int64_t& out_val) noexcept {
    if (!entry || !key) return false;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!ref) return false;
    const bool ok = cfTypeToInt64Mac(ref, out_val);
    CFRelease(ref);
    return ok;
}

struct MacNativeWholeDiskRecord {
    std::string whole_name;
    std::string model;
    std::string bus_protocol;
    uint64_t size_bytes = 0;
    bool is_internal = false;
    bool is_removable = false;
    bool is_ejectable = false;
    bool is_apfs_container = false;
    bool is_apfs_fusion = false;
    bool is_virtual_or_optical = false;
    bool is_usb_ufi_floppy = false;
    bool is_usb_uasp = false;
    bool is_rotational_hdd = false;
    std::set<std::string> backing_physical_wholes;
};

void inspectIoMediaParentsMac(io_registry_entry_t media_entry, MacNativeWholeDiskRecord& rec) {
    rec.is_apfs_container = (IOObjectConformsTo(media_entry, "AppleAPFSMedia") != 0);
    if (IOObjectConformsTo(media_entry, "IOCDMedia") ||
        IOObjectConformsTo(media_entry, "IODVDMedia") ||
        IOObjectConformsTo(media_entry, "IOBDMedia")) {
        rec.is_virtual_or_optical = true;
    }

    bool fusion_flag = false;
    if (ioEntryGetBoolPropMac(media_entry, CFSTR("Fusion"), fusion_flag) && fusion_flag) {
        rec.is_apfs_fusion = true;
    }

    struct ParentWalkItem {
        io_registry_entry_t obj = 0;
        int depth = 0;
        bool crossed_usb_boundary = false;
    };
    std::vector<ParentWalkItem> queue;
    std::set<uint64_t> visited_ids;

    uint64_t root_id = 0;
    if (IORegistryEntryGetRegistryEntryID(media_entry, &root_id) == KERN_SUCCESS && root_id != 0) {
        visited_ids.insert(root_id);
    }

    io_iterator_t init_iter = 0;
    if (IORegistryEntryGetParentIterator(media_entry, kIOServicePlane, &init_iter) == KERN_SUCCESS && init_iter != 0) {
        while (io_registry_entry_t p = IOIteratorNext(init_iter)) {
            queue.push_back(ParentWalkItem{p, 1, false});
        }
        IOObjectRelease(init_iter);
    }

    std::string io_interconnect;
    std::string io_location;
    std::string io_dev_vendor;
    std::string io_dev_product;
    std::string io_usb_vendor;
    std::string io_usb_product;
    bool saw_usb_host = false;

    size_t q_idx = 0;
    while (q_idx < queue.size()) {
        const ParentWalkItem cur = queue[q_idx++];
        uint64_t eid = 0;
        if (IORegistryEntryGetRegistryEntryID(cur.obj, &eid) == KERN_SUCCESS && eid != 0) {
            if (!visited_ids.insert(eid).second) {
                continue;
            }
        }

        if (IOObjectConformsTo(cur.obj, "AppleAPFSContainer") ||
            IOObjectConformsTo(cur.obj, "AppleAPFSContainerScheme") ||
            IOObjectConformsTo(cur.obj, "AppleAPFSMedia")) {
            rec.is_apfs_container = true;
            bool f_val = false;
            if ((ioEntryGetBoolPropMac(cur.obj, CFSTR("Fusion"), f_val) ||
                 ioEntryGetBoolPropMac(cur.obj, CFSTR("IsFusion"), f_val)) && f_val) {
                rec.is_apfs_fusion = true;
            }
        }

        if (IOObjectConformsTo(cur.obj, "IOHDIXController") ||
            IOObjectConformsTo(cur.obj, "AppleDiskImagesController") ||
            IOObjectConformsTo(cur.obj, "AppleDiskImageDevice") ||
            IOObjectConformsTo(cur.obj, "IOVirtualBlockStorageDevice") ||
            IOObjectConformsTo(cur.obj, "IOCDMedia") ||
            IOObjectConformsTo(cur.obj, "IODVDMedia") ||
            IOObjectConformsTo(cur.obj, "IOBDMedia")) {
            rec.is_virtual_or_optical = true;
        }

        if (IOObjectConformsTo(cur.obj, "IOMedia")) {
            const std::string anc_bsd = ioEntryGetStringPropMac(cur.obj, CFSTR("BSD Name"));
            const std::string anc_whole = extractWholeDiskName(anc_bsd);
            if (!anc_whole.empty() && anc_whole != rec.whole_name) {
                rec.backing_physical_wholes.insert(anc_whole);
            }
        }

        if (!cur.crossed_usb_boundary &&
            (IOObjectConformsTo(cur.obj, "IOUSBAttachedSCSI") ||
             IOObjectConformsTo(cur.obj, "IOUSBMassStorageUASDriver"))) {
            rec.is_usb_uasp = true;
        }

        bool next_crossed_usb = cur.crossed_usb_boundary;
        if (!cur.crossed_usb_boundary) {
            int64_t ic = -1;
            int64_t isc = -1;
            int64_t iproto = -1;
            const bool has_ic = ioEntryGetInt64PropMac(cur.obj, CFSTR("bInterfaceClass"), ic);
            const bool has_isc = ioEntryGetInt64PropMac(cur.obj, CFSTR("bInterfaceSubClass"), isc);
            const bool has_ip = ioEntryGetInt64PropMac(cur.obj, CFSTR("bInterfaceProtocol"), iproto);
            if (has_ic || has_isc || has_ip ||
                IOObjectConformsTo(cur.obj, "IOUSBHostInterface") ||
                IOObjectConformsTo(cur.obj, "IOUSBInterface")) {
                saw_usb_host = true;
                if (has_ic && has_isc && ic == 8 && isc == 4) {
                    rec.is_usb_ufi_floppy = true;
                }
                if (has_ic && has_ip && ic == 8 && iproto == 0x62) {
                    rec.is_usb_uasp = true;
                }
                next_crossed_usb = true;
            }
        }

        int64_t vid_dummy = 0;
        if (IOObjectConformsTo(cur.obj, "IOUSBHostDevice") ||
            IOObjectConformsTo(cur.obj, "IOUSBDevice") ||
            ioEntryGetInt64PropMac(cur.obj, CFSTR("idVendor"), vid_dummy)) {
            saw_usb_host = true;
            next_crossed_usb = true;
            if (io_usb_vendor.empty()) {
                io_usb_vendor = ioEntryGetStringPropMac(cur.obj, CFSTR("USB Vendor Name"));
                if (io_usb_vendor.empty()) io_usb_vendor = ioEntryGetStringPropMac(cur.obj, CFSTR("kUSBVendorString"));
            }
            if (io_usb_product.empty()) {
                io_usb_product = ioEntryGetStringPropMac(cur.obj, CFSTR("USB Product Name"));
                if (io_usb_product.empty()) io_usb_product = ioEntryGetStringPropMac(cur.obj, CFSTR("kUSBProductString"));
            }
        }

        if (io_interconnect.empty() || io_location.empty()) {
            CFTypeRef pdict = IORegistryEntryCreateCFProperty(cur.obj, CFSTR("Protocol Characteristics"), kCFAllocatorDefault, 0);
            if (pdict && CFGetTypeID(pdict) == CFDictionaryGetTypeID()) {
                auto cdf = static_cast<CFDictionaryRef>(pdict);
                if (io_interconnect.empty()) {
                    io_interconnect = cfDictGetStringMac(cdf, CFSTR("Physical Interconnect"));
                }
                if (io_location.empty()) {
                    io_location = cfDictGetStringMac(cdf, CFSTR("Physical Interconnect Location"));
                }
            }
            if (pdict) CFRelease(pdict);
        }

        if (!cur.crossed_usb_boundary) {
            CFTypeRef ddict = IORegistryEntryCreateCFProperty(cur.obj, CFSTR("Device Characteristics"), kCFAllocatorDefault, 0);
            if (ddict && CFGetTypeID(ddict) == CFDictionaryGetTypeID()) {
                auto cdf = static_cast<CFDictionaryRef>(ddict);
                if (io_dev_vendor.empty()) io_dev_vendor = cfDictGetStringMac(cdf, CFSTR("Vendor Name"));
                if (io_dev_product.empty()) io_dev_product = cfDictGetStringMac(cdf, CFSTR("Product Name"));
                const std::string med_low = toLowerAscii(trimAscii(cfDictGetStringMac(cdf, CFSTR("Medium Type"))));
                if (med_low == "rotational") {
                    rec.is_rotational_hdd = true;
                }
                int64_t rot_rate = 0;
                if (cfDictGetInt64Mac(cdf, CFSTR("Rotation Rate"), rot_rate) && rot_rate > 0) {
                    rec.is_rotational_hdd = true;
                }
            }
            if (ddict) CFRelease(ddict);
        }

        if (cur.depth < 24) {
            io_iterator_t piter = 0;
            if (IORegistryEntryGetParentIterator(cur.obj, kIOServicePlane, &piter) == KERN_SUCCESS && piter != 0) {
                while (io_registry_entry_t next_p = IOIteratorNext(piter)) {
                    queue.push_back(ParentWalkItem{next_p, cur.depth + 1, next_crossed_usb});
                }
                IOObjectRelease(piter);
            }
        }
    }

    for (const auto& item : queue) {
        if (item.obj != 0) {
            IOObjectRelease(item.obj);
        }
    }

    if (rec.bus_protocol.empty()) {
        if (!io_interconnect.empty()) {
            rec.bus_protocol = toLowerAscii(trimAscii(io_interconnect));
        } else if (saw_usb_host) {
            rec.bus_protocol = "usb";
        }
    }
    const std::string loc_low = toLowerAscii(trimAscii(io_location));
    if (loc_low == "internal") {
        rec.is_internal = true;
    }
    if (rec.model.empty()) {
        rec.model = combineVendorAndModelAscii(io_dev_vendor, io_dev_product);
        if (rec.model.empty()) {
            rec.model = combineVendorAndModelAscii(io_usb_vendor, io_usb_product);
        }
    }
}

std::vector<MacNativeWholeDiskRecord> enumerateMacWholeDisksNative() {
    std::vector<MacNativeWholeDiskRecord> out;
    CFMutableDictionaryRef matching = IOServiceMatching("IOMedia");
    if (!matching) {
        return out;
    }
    CFDictionarySetValue(matching, CFSTR("Whole"), kCFBooleanTrue);

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS || iter == 0) {
        return out;
    }

    DASessionRef da_session = DASessionCreate(kCFAllocatorDefault);
    std::map<std::string, MacNativeWholeDiskRecord> by_whole;

    while (io_registry_entry_t media = IOIteratorNext(iter)) {
        const std::string bsd = trimAscii(ioEntryGetStringPropMac(media, CFSTR("BSD Name")));
        const std::string whole = extractWholeDiskName(bsd);
        if (whole.empty() || bsd != whole) {
            IOObjectRelease(media);
            continue;
        }

        MacNativeWholeDiskRecord rec;
        rec.whole_name = whole;
        int64_t io_sz = 0;
        if (ioEntryGetInt64PropMac(media, CFSTR("Size"), io_sz) && io_sz > 0) {
            rec.size_bytes = static_cast<uint64_t>(io_sz);
        }
        bool rm_b = false;
        if (ioEntryGetBoolPropMac(media, CFSTR("Removable"), rm_b)) {
            rec.is_removable = rm_b;
        }
        bool ej_b = false;
        if (ioEntryGetBoolPropMac(media, CFSTR("Ejectable"), ej_b)) {
            rec.is_ejectable = ej_b;
        }

        std::string da_vendor;
        std::string da_model;
        std::string da_media_name;
        bool has_da_internal = false;
        bool da_internal_val = false;

        if (da_session) {
            DADiskRef da_disk = DADiskCreateFromBSDName(kCFAllocatorDefault, da_session, whole.c_str());
            if (da_disk) {
                CFDictionaryRef desc = DADiskCopyDescription(da_disk);
                if (desc) {
                    if (cfDictGetBoolMac(desc, kDADiskDescriptionDeviceInternalKey, da_internal_val)) {
                        has_da_internal = true;
                    }
                    bool da_rm = false;
                    if (cfDictGetBoolMac(desc, kDADiskDescriptionMediaRemovableKey, da_rm) && da_rm) {
                        rec.is_removable = true;
                    }
                    bool da_ej = false;
                    if (cfDictGetBoolMac(desc, kDADiskDescriptionMediaEjectableKey, da_ej) && da_ej) {
                        rec.is_ejectable = true;
                    }
                    int64_t da_sz = 0;
                    if (cfDictGetInt64Mac(desc, kDADiskDescriptionMediaSizeKey, da_sz) && da_sz > 0) {
                        rec.size_bytes = static_cast<uint64_t>(da_sz);
                    }
                    const std::string da_proto = toLowerAscii(trimAscii(cfDictGetStringMac(desc, kDADiskDescriptionDeviceProtocolKey)));
                    if (!da_proto.empty()) {
                        rec.bus_protocol = da_proto;
                    }
                    da_vendor = cfDictGetStringMac(desc, kDADiskDescriptionDeviceVendorKey);
                    da_model = cfDictGetStringMac(desc, kDADiskDescriptionDeviceModelKey);
                    da_media_name = cfDictGetStringMac(desc, kDADiskDescriptionMediaNameKey);
                    const std::string da_kind = toLowerAscii(cfDictGetStringMac(desc, kDADiskDescriptionMediaKindKey));
                    if (da_kind.find("apfs") != std::string::npos || da_model == "Apple APFS Media") {
                        rec.is_apfs_container = true;
                    }
                    if (da_proto.find("disk image") != std::string::npos || da_proto == "virtual interface") {
                        rec.is_virtual_or_optical = true;
                    }
                    CFRelease(desc);
                }
                CFRelease(da_disk);
            }
        }

        inspectIoMediaParentsMac(media, rec);
        if (has_da_internal) {
            rec.is_internal = da_internal_val;
        } else if (whole == "disk0") {
            rec.is_internal = true;
        }
        if (rec.bus_protocol.find("disk image") != std::string::npos || rec.bus_protocol == "virtual interface") {
            rec.is_virtual_or_optical = true;
        }

        if (da_model != "Apple APFS Media") {
            const std::string combined_da = combineVendorAndModelAscii(da_vendor, da_model);
            if (!combined_da.empty()) {
                rec.model = combined_da;
            }
        }
        if (rec.model.empty() && !da_media_name.empty() && da_media_name != "Apple APFS Media") {
            rec.model = sanitizeDriveModelAscii(da_media_name);
        }
        if (rec.model.empty()) {
            io_name_t entry_name{};
            if (IORegistryEntryGetName(media, entry_name) == KERN_SUCCESS) {
                const std::string en = sanitizeDriveModelAscii(entry_name);
                if (!en.empty() && en != "AppleAPFSMedia") {
                    rec.model = en;
                }
            }
        }

        IOObjectRelease(media);
        if (by_whole.size() < kMaxDriveReserveCount) {
            by_whole[whole] = std::move(rec);
        }
    }

    if (da_session) {
        CFRelease(da_session);
    }
    IOObjectRelease(iter);

    out.reserve(by_whole.size());
    for (auto& kv : by_whole) {
        out.push_back(std::move(kv.second));
    }
    std::sort(out.begin(), out.end(), [](const MacNativeWholeDiskRecord& a, const MacNativeWholeDiskRecord& b) {
        uint64_t na = 0, nb = 0;
        try { na = std::stoull(a.whole_name.substr(4)); } catch (...) {}
        try { nb = std::stoull(b.whole_name.substr(4)); } catch (...) {}
        if (na != nb) return na < nb;
        return a.whole_name < b.whole_name;
    });
    return out;
}

bool hasAnyMountedVolumeForWholeDiskMac(const std::string& whole_disk, bool* has_critical_system_mount_out = nullptr) {
    if (has_critical_system_mount_out) *has_critical_system_mount_out = false;
    if (whole_disk.empty()) return false;
    const int count = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    if (count <= 0) return false;

    std::vector<struct statfs> mnts(static_cast<size_t>(count) + 4);
    const int got = ::getfsstat(
        mnts.data(),
        static_cast<int>(mnts.size() * sizeof(struct statfs)),
        MNT_NOWAIT
    );
    if (got <= 0) return false;

    bool any_mounted = false;
    const int lim = std::min<int>(got, static_cast<int>(mnts.size()));
    for (int i = 0; i < lim; ++i) {
        const std::string from = trimAscii(mnts[static_cast<size_t>(i)].f_mntfromname);
        if (extractWholeDiskName(from) == whole_disk) {
            any_mounted = true;
            const std::string on = trimAscii(mnts[static_cast<size_t>(i)].f_mntonname);
            if (on == "/" || on.rfind("/System/", 0) == 0) {
                if (has_critical_system_mount_out) *has_critical_system_mount_out = true;
            }
        }
    }
    return any_mounted;
}

struct SyncDaOpContextMac {
    bool done = false;
    bool has_dissenter = false;
    DAReturn status = kDAReturnSuccess;
};

void onSyncDaCompletionMac(DADiskRef /*disk*/, DADissenterRef dissenter, void* context) {
    auto* ctx = static_cast<SyncDaOpContextMac*>(context);
    if (!ctx) return;
    if (dissenter) {
        ctx->has_dissenter = true;
        ctx->status = DADissenterGetStatus(dissenter);
    }
    ctx->done = true;
}

bool daRunWholeDiskSyncOpMac(const std::string& whole_disk, bool is_eject, int timeout_ms, SyncDaOpContextMac& out_ctx) {
    out_ctx = SyncDaOpContextMac{};
    if (whole_disk.empty() || whole_disk == "disk0") return false;

    DASessionRef session = DASessionCreate(kCFAllocatorDefault);
    if (!session) return false;
    DADiskRef disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, whole_disk.c_str());
    if (!disk) {
        CFRelease(session);
        return false;
    }

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    const CFStringRef mode = CFSTR("Raw2DDManagerSyncDAMode");
    DASessionScheduleWithRunLoop(session, rl, mode);

    if (is_eject) {
        DADiskEject(disk, kDADiskEjectOptionDefault, onSyncDaCompletionMac, &out_ctx);
    } else {
        // 他プロセス使用中ボリュームの強制切断を行わないよう kDADiskUnmountOptionForce は付与しない
        DADiskUnmount(disk, kDADiskUnmountOptionWhole, onSyncDaCompletionMac, &out_ctx);
    }

    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(500, timeout_ms));
    while (!out_ctx.done && SteadyClock::now() < deadline) {
        CFRunLoopRunInMode(mode, 0.05, true);
    }

    DASessionUnscheduleFromRunLoop(session, rl, mode);
    CFRelease(disk);
    CFRelease(session);
    return true;
}

bool daUnmountWholeDiskSyncMac(const std::string& whole_disk, int timeout_ms, bool* out_busy = nullptr) {
    if (out_busy) *out_busy = false;
    if (whole_disk.empty() || whole_disk == "disk0") return false;

    bool has_crit = false;
    if (!hasAnyMountedVolumeForWholeDiskMac(whole_disk, &has_crit)) {
        return true;
    }
    if (has_crit) {
        if (out_busy) *out_busy = true;
        return false;
    }

    SyncDaOpContextMac ctx{};
    if (!daRunWholeDiskSyncOpMac(whole_disk, false, timeout_ms, ctx) || !ctx.done) {
        return !hasAnyMountedVolumeForWholeDiskMac(whole_disk);
    }
    if (!ctx.has_dissenter || ctx.status == kDAReturnSuccess || ctx.status == kDAReturnNotMounted) {
        return true;
    }
    if (ctx.status == kDAReturnBusy && out_busy) {
        *out_busy = true;
    }
    return !hasAnyMountedVolumeForWholeDiskMac(whole_disk);
}

bool daEjectWholeDiskSyncMac(const std::string& whole_disk, int timeout_ms, bool* out_busy = nullptr) {
    if (out_busy) *out_busy = false;
    SyncDaOpContextMac ctx{};
    if (!daRunWholeDiskSyncOpMac(whole_disk, true, timeout_ms, ctx) || !ctx.done) {
        return false;
    }
    if (!ctx.has_dissenter || ctx.status == kDAReturnSuccess) {
        return true;
    }
    if (ctx.status == kDAReturnBusy && out_busy) {
        *out_busy = true;
    }
    return false;
}

std::string getExecutablePathMac() {
    uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    if (size == 0 || size > 65536U) return "";
    std::string buf(static_cast<size_t>(size) + 2, '\0');
    uint32_t cap = size;
    if (::_NSGetExecutablePath(buf.data(), &cap) != 0) {
        if (cap <= size || cap > 65536U) return "";
        size = cap;
        buf.assign(static_cast<size_t>(size) + 2, '\0');
        if (::_NSGetExecutablePath(buf.data(), &cap) != 0) return "";
    }
    buf[static_cast<size_t>(size)] = '\0';
    buf.back() = '\0';
    buf.resize(std::strlen(buf.c_str()));
    if (buf.empty()) return "";
    char real_buf[PATH_MAX];
    if (::realpath(buf.c_str(), real_buf) != nullptr) {
        return std::string(real_buf);
    }
    return buf;
}

std::string shellSingleQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}

std::string appleScriptEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

// ==============================================================================
// App Translocation 3段 statfs 解決（読み取り専用検知時の無痕跡メモリ保持）および
// /System/Volumes/Data・/System/Volumes/VM 分離コンテナ保護
// ==============================================================================
struct MacStatfsResolution {
    std::string bsd_device;
    std::string whole_disk;
    std::string fstype;
    std::string resolved_host_path;
    bool is_read_only = false;
    bool is_translocated = false;
};

MacStatfsResolution resolveStatfs3StageMac(const std::string& initial_path) {
    MacStatfsResolution res;
    if (initial_path.empty() || initial_path[0] != '/') {
        return res;
    }

    std::string cur = initial_path;
    res.resolved_host_path = cur;
    if (cur.find("/AppTranslocation/") != std::string::npos) {
        res.is_translocated = true;
    }

    // 最大 3 段の statfs 遡及により App Translocation (nullfs -> 元 .app パス -> 実ボリューム /dev/diskNsM) をメモリ上のみで解決
    for (int hop = 0; hop < 3; ++hop) {
        struct statfs sfs{};
        if (::statfs(cur.c_str(), &sfs) != 0) {
            // 対象ファイル未生成時は親ディレクトリを1回だけ試行
            const size_t slash = cur.rfind('/');
            if (slash == std::string::npos || slash == 0) {
                break;
            }
            const std::string parent = cur.substr(0, slash);
            if (::statfs(parent.c_str(), &sfs) != 0) {
                break;
            }
        }

        const std::string fstype = toLowerAscii(trimAscii(sfs.f_fstypename));
        std::string mntfrom = trimAscii(sfs.f_mntfromname);
        const std::string mnton = trimAscii(sfs.f_mntonname);

        if ((sfs.f_flags & MNT_RDONLY) != 0) {
            res.is_read_only = true;
        }
        if (fstype == "nullfs" || mnton.find("/AppTranslocation/") != std::string::npos) {
            res.is_translocated = true;
        }
        if (mntfrom.rfind("nullfs:", 0) == 0) {
            res.is_translocated = true;
            mntfrom = trimAscii(mntfrom.substr(7));
        }

        res.fstype = fstype;
        if (const size_t at_dev = mntfrom.rfind("@/dev/"); at_dev != std::string::npos) {
            mntfrom = trimAscii(mntfrom.substr(at_dev + 1));
        }
        if (mntfrom.rfind("/dev/", 0) == 0) {
            res.bsd_device = mntfrom;
            res.whole_disk = extractWholeDiskName(mntfrom);
            break;
        }

        if (!mntfrom.empty() && mntfrom[0] == '/' && mntfrom != cur) {
            cur = mntfrom;
            res.resolved_host_path = cur;
            continue;
        }
        break;
    }

    return res;
}

std::set<std::string> collectSystemRootDisksFromSnapshotMac(const std::vector<MacNativeWholeDiskRecord>& all_disks) {
    std::set<std::string> sys_disks;
    sys_disks.insert("disk0");
    std::map<std::string, const MacNativeWholeDiskRecord*> by_whole;
    for (const auto& d : all_disks) {
        by_whole[d.whole_name] = &d;
        const bool is_builtin_sd_slot = (d.bus_protocol == "secure digital" && d.is_removable && !d.is_apfs_container);
        const bool is_multi_disk_aggregate = d.is_apfs_fusion || (d.backing_physical_wholes.size() > 1);
        if ((d.is_internal && !is_builtin_sd_slot) || is_multi_disk_aggregate) {
            sys_disks.insert(d.whole_name);
            for (const auto& bw : d.backing_physical_wholes) {
                sys_disks.insert(bw);
            }
        }
    }

    auto protectWholeAndBackingStores = [&](const std::string& w) {
        if (w.empty()) return;
        sys_disks.insert(w);
        auto it = by_whole.find(w);
        if (it != by_whole.end()) {
            for (const auto& bw : it->second->backing_physical_wholes) {
                sys_disks.insert(bw);
            }
        }
    };

    for (const char* crit_mp : {"/", "/System/Volumes/Data", "/System/Volumes/VM", "/private/var/vm", "/tmp"}) {
        const MacStatfsResolution sfs = resolveStatfs3StageMac(crit_mp);
        protectWholeAndBackingStores(sfs.whole_disk);
    }

    const std::string exe_path = getExecutablePathMac();
    if (!exe_path.empty()) {
        const MacStatfsResolution exe_sfs = resolveStatfs3StageMac(exe_path);
        protectWholeAndBackingStores(exe_sfs.whole_disk);
    }

    return sys_disks;
}

std::set<std::string> localGetSystemRootDisksMac() {
    return collectSystemRootDisksFromSnapshotMac(enumerateMacWholeDisksNative());
}

void ensureNotSystemDiskAgainstSetMac(
    const std::string& device_path,
    const std::set<std::string>& sys_disks,
    bool require_whole_disk_for_write = false
) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidMacWholeDiskWritePath(trimmed)
        : isValidMacDiskPath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string whole = extractWholeDiskName(trimmed);
    if (whole.empty() || sys_disks.count(whole) > 0) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
}

bool isExcludedMacUsbHddOrSsd(const MacNativeWholeDiskRecord& d) {
    if (!d.is_removable) {
        return true;
    }
    // 物理回転HDDおよび明示的なHDD/SSD/NVMe/SATA/変換ブリッジ型番はカードリーダー名で打ち消さず常に除外する
    if (d.is_rotational_hdd || isLikelyUsbHddOrSsdModel(d.model)) {
        return true;
    }
    if (d.is_usb_uasp && !isLikelySdOrMultiCardReaderModel(d.model)) {
        return true;
    }
    return false;
}

uint64_t probeRawDeviceSizeMac(const std::string& device_path);

void ensureAllowedMacWriteTargetFromSnapshotOrThrow(
    const std::string& device_path,
    const std::vector<MacNativeWholeDiskRecord>& snapshot_disks,
    std::optional<uint64_t> open_fd_size_override = std::nullopt
) {
    const std::string whole = extractWholeDiskName(device_path);
    for (const auto& d : snapshot_disks) {
        if (d.whole_name != whole) continue;
        if (d.is_apfs_container || d.is_virtual_or_optical) break;
        const bool is_usb_proto = (d.bus_protocol == "usb" && !d.is_internal);
        const bool is_sd_proto = (d.bus_protocol == "secure digital" && d.is_removable);
        if (!is_usb_proto && !is_sd_proto) break;
        if (is_usb_proto && (d.is_usb_ufi_floppy || isExcludedMacUsbHddOrSsd(d))) break;
        if (isLikelyFloppyModel(d.model)) break;

        uint64_t size_bytes = 0;
        if (open_fd_size_override.has_value()) {
            size_bytes = *open_fd_size_override;
        } else {
            size_bytes = d.size_bytes;
            if (size_bytes == 0) {
                size_bytes = probeRawDeviceSizeMac("/dev/" + d.whole_name);
            }
        }
        if (size_bytes <= MIN_USB_STORAGE_BYTES) break;
        return;
    }
    throw std::runtime_error(
        I18n::tr("対象ドライブはリムーバブルUSBフラッシュメモリまたはSDカードではないため（外付けHDD/SSD・固定ディスク・実機FDD等）、書き込み・消去操作は安全ガードにより拒否されました: ") +
        device_path
    );
}

uint64_t findSnapshotWholeSizeHintMac(
    const std::vector<MacNativeWholeDiskRecord>& snapshot_disks,
    const std::string& whole
) {
    for (const auto& d : snapshot_disks) {
        if (d.whole_name == whole && d.size_bytes > 0) {
            return d.size_bytes;
        }
    }
    return 0;
}

std::vector<MacNativeWholeDiskRecord> ensureNotSystemDiskAndSnapshotMac(
    const std::string& device_path,
    bool require_whole_disk_for_write = false
) {
    auto snapshot_disks = enumerateMacWholeDisksNative();
    ensureNotSystemDiskAgainstSetMac(
        device_path,
        collectSystemRootDisksFromSnapshotMac(snapshot_disks),
        require_whole_disk_for_write
    );
    if (require_whole_disk_for_write) {
        ensureAllowedMacWriteTargetFromSnapshotOrThrow(device_path, snapshot_disks);
    }
    return snapshot_disks;
}

// ==============================================================================
// ProbeRawDeviceSize（ioctl のみでの実容量再検証）＆ 専属合成 APFS コンテナ検出
// ==============================================================================
uint64_t queryOpenFdSizeBytesMac(int fd) {
    if (fd < 0) return 0;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode))) {
        return 0;
    }
    for (int io_try = 0; io_try < 3; ++io_try) {
        uint64_t block_count = 0;
        uint32_t block_size = 0;
        const bool ok_cnt = (::ioctl(fd, DKIOCGETBLOCKCOUNT, &block_count) == 0);
        const int cnt_err = ok_cnt ? 0 : errno;
        const bool ok_sz  = ok_cnt && (::ioctl(fd, DKIOCGETBLOCKSIZE, &block_size) == 0);
        const int sz_err  = (ok_cnt && !ok_sz) ? errno : 0;
        if (ok_cnt && ok_sz) {
            if (block_count > 0 && block_size > 0 &&
                block_count <= std::numeric_limits<uint64_t>::max() / static_cast<uint64_t>(block_size)) {
                return block_count * static_cast<uint64_t>(block_size);
            }
            break;
        }
        const int err = ok_cnt ? sz_err : cnt_err;
        if (err == EINTR || err == EBUSY || err == EAGAIN) {
            if (io_try + 1 < 3) {
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            continue;
        }
        break;
    }
    return 0;
}

uint64_t directProbeRawDeviceSize(const std::string& device_path) {
    if (!isValidMacDiskPath(device_path)) return 0;
    const std::string raw = toRawDiskPath(device_path);
    for (int attempt = 0; attempt < 6; ++attempt) {
        int fd = ::open(raw.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        int open_err = (fd < 0) ? errno : 0;
        if (fd < 0 && (attempt == 5 || (open_err != EBUSY && open_err != EAGAIN && open_err != EINTR))) {
            fd = ::open(raw.c_str(), O_RDONLY | O_CLOEXEC);
            open_err = (fd < 0) ? errno : 0;
        }
        if (fd >= 0) {
            setFdCloexecMac(fd);
            const uint64_t sz = queryOpenFdSizeBytesMac(fd);
            ::close(fd);
            if (sz > 0) {
                return sz;
            }
            break;
        }
        if (open_err == EINTR) {
            continue;
        }
        if (open_err != EBUSY && open_err != EAGAIN) {
            break;
        }
        if (attempt + 1 < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
    }
    return 0;
}

uint64_t probeRawDeviceSizeMac(const std::string& device_path) {
    if (!isValidMacDiskPath(device_path)) return 0;
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req, resp;
        appendString(req, device_path);
        std::string err;
        if (!sendIpcRequest(IpcCmd::ProbeRawDeviceSize, req, resp, &err)) {
            if (!shouldUseWorkerProxyMac()) {
                throw std::runtime_error(err);
            }
            return 0;
        }
        size_t pos = 0;
        uint64_t sz = 0;
        if (readU64(resp, pos, sz)) return sz;
        return 0;
    }
    return directProbeRawDeviceSize(device_path);
}

bool isWholeDiskDirectlyMountedMac(const std::string& whole_disk) {
    if (whole_disk.empty()) return false;
    const int count = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    if (count <= 0) return false;

    std::vector<struct statfs> mnts(static_cast<size_t>(count) + 4);
    const int got = ::getfsstat(
        mnts.data(),
        static_cast<int>(mnts.size() * sizeof(struct statfs)),
        MNT_NOWAIT
    );
    if (got <= 0) return false;

    const std::string blk_dev = "/dev/" + whole_disk;
    const std::string raw_dev = "/dev/r" + whole_disk;
    const int lim = std::min<int>(got, static_cast<int>(mnts.size()));
    for (int i = 0; i < lim; ++i) {
        const std::string from = trimAscii(mnts[static_cast<size_t>(i)].f_mntfromname);
        if (from == blk_dev || from == raw_dev) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> findExclusiveApfsContainersMac(
    const std::string& target_whole,
    uint64_t size_hint_bytes = 0,
    const std::vector<MacNativeWholeDiskRecord>* known_snapshot = nullptr
) {
    std::vector<std::string> exclusive;
    if (target_whole.empty()) return exclusive;

    uint64_t probe_sz = size_hint_bytes;
    if (probe_sz == 0 && known_snapshot) {
        for (const auto& d : *known_snapshot) {
            if (d.whole_name == target_whole && d.size_bytes > 0) {
                probe_sz = d.size_bytes;
                break;
            }
        }
    }
    if (probe_sz == 0) {
        probe_sz = directProbeRawDeviceSize("/dev/" + target_whole);
    }
    if (probe_sz > 0 && probe_sz <= kSkipApfsListMaxBytes) {
        return exclusive;
    }
    if (isWholeDiskDirectlyMountedMac(target_whole)) {
        return exclusive;
    }

    std::vector<MacNativeWholeDiskRecord> local_disks;
    const std::vector<MacNativeWholeDiskRecord>* disks_ptr = known_snapshot;
    if (!disks_ptr) {
        local_disks = enumerateMacWholeDisksNative();
        disks_ptr = &local_disks;
    }
    for (const auto& rec : *disks_ptr) {
        if (!rec.is_apfs_container || rec.is_apfs_fusion) continue;
        if (rec.whole_name.empty() || rec.whole_name == target_whole || rec.whole_name == "disk0") continue;
        if (rec.backing_physical_wholes.size() == 1 && *rec.backing_physical_wholes.begin() == target_whole) {
            exclusive.push_back(rec.whole_name);
        }
    }
    return exclusive;
}

std::vector<std::string> suppressAutoMountAndExclusiveApfsMac(
    const std::string& device_path,
    uint64_t size_hint_bytes = 0,
    const std::vector<MacNativeWholeDiskRecord>* known_snapshot = nullptr
) {
    const std::string whole = extractWholeDiskName(device_path);
    if (whole.empty()) return {};
    if (isRoot() || g_isWorkerProcess.load()) {
        g_macDaController.ensureStarted();
    }
    {
        std::lock_guard<std::mutex> lk(g_daMutex);
        g_suppressedWholeDisks.insert(whole);
    }
    const auto exclusive_containers = findExclusiveApfsContainersMac(whole, size_hint_bytes, known_snapshot);
    if (!exclusive_containers.empty()) {
        std::lock_guard<std::mutex> lk(g_daMutex);
        suppressWholeAndCompanionsLockedMac(whole, exclusive_containers);
    }
    return exclusive_containers;
}

void unsuppressAutoMountMac(const std::string& device_path) {
    const std::string whole = extractWholeDiskName(device_path);
    if (whole.empty()) return;
    std::lock_guard<std::mutex> lk(g_daMutex);
    unsuppressWholeAndCompanionsLockedMac(whole);
}

bool daUnmountWholeDiskWithBusyRetryMac(const std::string& whole_disk, int timeout_ms, bool* out_busy = nullptr) {
    if (out_busy) *out_busy = false;
    for (int retry = 0; retry < 4; ++retry) {
        bool busy = false;
        if (daUnmountWholeDiskSyncMac(whole_disk, timeout_ms, &busy)) {
            if (out_busy) *out_busy = false;
            return true;
        }
        if (out_busy) *out_busy = busy;
        // kDAReturnBusy 以外（タイムアウト等）は多重待機せず即座に打ち切る
        if (!busy || retry + 1 >= 4) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return false;
}

bool hasAnyMountedVolumeForTargetOrCompanionsMac(
    const std::string& whole_disk,
    const std::vector<std::string>& exclusive_containers
) {
    if (hasAnyMountedVolumeForWholeDiskMac(whole_disk)) {
        return true;
    }
    for (const auto& c : exclusive_containers) {
        if (!c.empty() && hasAnyMountedVolumeForWholeDiskMac(c)) {
            return true;
        }
    }
    return false;
}

bool directUnmountDeviceWithKnownContainersMac(
    const std::string& device_path,
    const std::vector<std::string>* known_exclusive_containers,
    bool* out_busy = nullptr
) {
    if (out_busy) *out_busy = false;
    if (!isValidMacDiskPath(device_path)) return false;
    const std::string whole = extractWholeDiskName(device_path);
    if (whole.empty()) return false;

    std::vector<std::string> local_containers;
    const std::vector<std::string>* containers_ptr = known_exclusive_containers;
    if (!containers_ptr) {
        local_containers = findExclusiveApfsContainersMac(whole);
        containers_ptr = &local_containers;
    }

    bool all_ok = true;
    for (const auto& c : *containers_ptr) {
        bool c_busy = false;
        if (!daUnmountWholeDiskWithBusyRetryMac(c, 15000, &c_busy)) {
            all_ok = false;
            if (c_busy && out_busy) *out_busy = true;
        }
    }
    bool w_busy = false;
    if (!daUnmountWholeDiskWithBusyRetryMac(whole, 15000, &w_busy)) {
        all_ok = false;
        if (w_busy && out_busy) *out_busy = true;
    }
    return all_ok;
}

void directUnmountDevice(const std::string& device_path) {
    const auto snapshot_disks = ensureNotSystemDiskAndSnapshotMac(device_path, false);
    const std::string whole = extractWholeDiskName(device_path);
    ScopedAutoMountRollbackGuardMac rollback_guard(device_path);
    const auto exclusive_containers = suppressAutoMountAndExclusiveApfsMac(
        device_path, findSnapshotWholeSizeHintMac(snapshot_disks, whole), &snapshot_disks
    );
    bool umount_busy = false;
    // Windows 版と対称に、Finder や他アプリが使用中でアンマウントできない場合は強制切断せず即座にエラー中断する
    if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &umount_busy)) {
        const int err_code = umount_busy ? EBUSY : EIO;
        throw std::runtime_error(I18n::tr("ドライブを開けません (") + toRawDiskPath(device_path) + "): " + std::strerror(err_code));
    }
    rollback_guard.commit();
}

bool directEjectDevice(
    const std::string& device_path,
    std::string* err_out,
    const std::function<void()>& pre_unmount_close_cb = nullptr
) {
    const auto snapshot_disks = ensureNotSystemDiskAndSnapshotMac(device_path, false);
    const std::string whole = extractWholeDiskName(device_path);
    // FD クローズ〜アンマウント〜DADiskEject 完了までマウント承認拒否を維持し、150ms 待機中の Finder 自動再マウント競合を防ぐ
    struct ScopedEjectAutoMountReleaseMac {
        std::string target_path;
        ~ScopedEjectAutoMountReleaseMac() {
            if (!target_path.empty()) {
                unsuppressAutoMountMac(target_path);
            }
        }
    } guard_release{device_path};
    const auto exclusive_containers = suppressAutoMountAndExclusiveApfsMac(
        device_path, findSnapshotWholeSizeHintMac(snapshot_disks, whole), &snapshot_disks
    );

    if (pre_unmount_close_cb) {
        pre_unmount_close_cb();
    } else {
        closeAllDirectOpenDevicesMac();
    }
    ::sync();
    bool umount_busy = false;
    if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &umount_busy)) {
        if (err_out) {
            *err_out = umount_busy
                ? I18n::tr("OS側で使用中のため取り外せませんでした。")
                : I18n::tr("ボリュームの取り外しに失敗しました。");
        }
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    bool eject_busy = false;
    if (daEjectWholeDiskSyncMac(whole, 20000, &eject_busy)) {
        return true;
    }
    if (err_out) {
        *err_out = eject_busy
            ? I18n::tr("OS側で使用中のため取り外せませんでした。")
            : I18n::tr("ボリュームの取り外しに失敗しました。");
    }
    return false;
}

uint64_t directGetDeviceSize(const std::string& device_path) {
    if (!isValidMacDiskPath(device_path)) return 0;
    const uint64_t raw_probed = directProbeRawDeviceSize(device_path);
    if (raw_probed > 0) {
        return raw_probed;
    }
    const std::string whole = extractWholeDiskName(device_path);
    for (const auto& d : enumerateMacWholeDisksNative()) {
        if (d.whole_name == whole && d.size_bytes > 0) {
            return d.size_bytes;
        }
    }
    return 0;
}

void verifyOpenReadOnlyFdStatAndSysDisksMacOrThrow(
    mode_t st_mode,
    const std::string& device_path,
    const std::set<std::string>& sys_disks
) {
    if (!S_ISCHR(st_mode) && !S_ISBLK(st_mode)) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    ensureNotSystemDiskAgainstSetMac(device_path, sys_disks, false);
}

void verifyOpenReadOnlyFdMacOrThrow(int fd, const std::string& device_path) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode))) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    verifyOpenReadOnlyFdStatAndSysDisksMacOrThrow(st.st_mode, device_path, localGetSystemRootDisksMac());
}

std::string formatMacRawOpenFailureMessage(const char* prefix_jp_key, const std::string& raw, int err_code) {
    std::string msg = std::string(I18n::tr(prefix_jp_key)) + raw + "): " + std::strerror(err_code);
    if (err_code == EPERM || err_code == EACCES) {
        const std::string exe_p = getExecutablePathMac();
        const bool translocated = !exe_p.empty() && resolveStatfs3StageMac(exe_p).is_translocated;
        msg += translocated
            ? I18n::tr("\n\n【macOS Gatekeeper 隔離実行の解除が必要です】\n現在アプリが読み取り専用の一時隔離領域（App Translocation）から起動されているため、フルディスクアクセス権限を適用できません。\n1. 本アプリを終了し、展開先フォルダで「xattr -cr ./Raw2DDManager.app」を実行して隔離状態を解除してください。\n2. 「システム設定」→「プライバシーとセキュリティ」→「フルディスクアクセス」で「Raw2DDManager」を追加してオンにし、起動し直してください。\n※詳しい手順は MANUAL.md を参照してください。")
            : I18n::tr("\n\n【macOS フルディスクアクセス権限の確認】\nmacOS の保護機能により物理ドライブへの直接アクセスがブロックされました。\n1. 「システム設定」→「プライバシーとセキュリティ」→「フルディスクアクセス」を開き、「Raw2DDManager」（ターミナルから起動した場合は「ターミナル」）を追加してオンにしてください（※更新や再ビルドで .app を置き換えた場合は、一度一覧から「-」で削除して追加し直してください）。\n2. 本アプリを一度終了し、起動し直してください。\n※解決しない場合のコマンド起動手順は MANUAL.md を参照してください。");
    }
    return msg;
}

int directOpenReadOnly(const std::string& device_path) {
    const auto snapshot_disks = ensureNotSystemDiskAndSnapshotMac(device_path, false);
    ScopedAutoMountRollbackGuardMac rollback_guard(device_path);
    const std::string whole = extractWholeDiskName(device_path);
    const std::string raw = toRawDiskPath(device_path);
    const auto exclusive_containers = suppressAutoMountAndExclusiveApfsMac(
        device_path, findSnapshotWholeSizeHintMac(snapshot_disks, whole), &snapshot_disks
    );
    bool umount_busy = false;
    if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &umount_busy)) {
        throw std::runtime_error(I18n::tr("ドライブを開けません (") + raw + "): " + std::strerror(umount_busy ? EBUSY : EIO));
    }

    int fd = -1;
    int last_err = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        fd = ::open(raw.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            try {
                setFdCloexecMac(fd);
                verifyOpenReadOnlyFdMacOrThrow(fd, device_path);
                registerDirectOpenFdMac(fd);
                rollback_guard.commit();
                return fd;
            } catch (...) {
                ::close(fd);
                throw;
            }
        }
        const int saved_errno = errno;
        last_err = saved_errno;
        if (saved_errno == EINTR) {
            continue;
        }
        if (saved_errno != EBUSY && saved_errno != EAGAIN) {
            break;
        }
        if (attempt + 1 < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            if (hasAnyMountedVolumeForTargetOrCompanionsMac(whole, exclusive_containers)) {
                bool retry_busy = false;
                if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &retry_busy)) {
                    last_err = retry_busy ? EBUSY : EIO;
                    break;
                }
            }
        }
    }
    throw std::runtime_error(formatMacRawOpenFailureMessage("ドライブを開けません (", raw, last_err));
}

void verifyOpenWriteFdStatAndSnapshotMacOrThrow(
    mode_t st_mode,
    uint64_t open_fd_bytes,
    const std::string& device_path,
    const std::vector<MacNativeWholeDiskRecord>& post_snapshot
) {
    if (!S_ISCHR(st_mode) && !S_ISBLK(st_mode)) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    ensureNotSystemDiskAgainstSetMac(
        device_path,
        collectSystemRootDisksFromSnapshotMac(post_snapshot),
        true
    );
    ensureAllowedMacWriteTargetFromSnapshotOrThrow(device_path, post_snapshot, open_fd_bytes);
}

void verifyOpenWriteFdMacOrThrow(int fd, const std::string& device_path) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode))) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const uint64_t open_fd_bytes = queryOpenFdSizeBytesMac(fd);
    const auto post_snapshot = enumerateMacWholeDisksNative();
    verifyOpenWriteFdStatAndSnapshotMacOrThrow(st.st_mode, open_fd_bytes, device_path, post_snapshot);
}

int directOpenReadWriteAfterUnmountMac(
    const std::string& device_path,
    const std::vector<std::string>& exclusive_containers
) {
    const std::string whole = extractWholeDiskName(device_path);
    const std::string raw = toRawDiskPath(device_path);
    int fd = -1;
    int last_err = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        fd = ::open(raw.c_str(), O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            try {
                setFdCloexecMac(fd);
                verifyOpenWriteFdMacOrThrow(fd, device_path);
                registerDirectOpenFdMac(fd);
                return fd;
            } catch (...) {
                ::close(fd);
                throw;
            }
        }
        const int saved_errno = errno;
        last_err = saved_errno;
        if (saved_errno == EINTR) {
            continue;
        }
        if (last_err != EBUSY && last_err != EAGAIN) {
            break;
        }
        if (attempt + 1 < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (hasAnyMountedVolumeForTargetOrCompanionsMac(whole, exclusive_containers)) {
                bool retry_busy = false;
                if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &retry_busy)) {
                    last_err = retry_busy ? EBUSY : EIO;
                    break;
                }
            }
        }
    }
    throw std::runtime_error(formatMacRawOpenFailureMessage("ドライブを書き込みモードで開けません (", raw, last_err));
}

int directOpenReadWrite(const std::string& device_path) {
    const auto snapshot_disks = ensureNotSystemDiskAndSnapshotMac(device_path, true);
    const std::string whole = extractWholeDiskName(device_path);
    const uint64_t size_hint = findSnapshotWholeSizeHintMac(snapshot_disks, whole);
    ScopedAutoMountRollbackGuardMac rollback_guard(device_path);
    const std::string raw = toRawDiskPath(device_path);
    const auto exclusive_containers =
        suppressAutoMountAndExclusiveApfsMac(device_path, size_hint, &snapshot_disks);
    bool umount_busy = false;
    if (!directUnmountDeviceWithKnownContainersMac(device_path, &exclusive_containers, &umount_busy)) {
        throw std::runtime_error(
            I18n::tr("ドライブを書き込みモードで開けません (") + raw + "): " + std::strerror(umount_busy ? EBUSY : EIO)
        );
    }
    const int fd = directOpenReadWriteAfterUnmountMac(device_path, exclusive_containers);
    rollback_guard.commit();
    return fd;
}

uint64_t queryMacSectorAlign(int fd) {
    uint32_t bsz = 0;
    if (fd >= 0 && ::ioctl(fd, DKIOCGETBLOCKSIZE, &bsz) == 0 && bsz >= 512 && bsz <= 4096 && (bsz & (bsz - 1)) == 0) {
        return static_cast<uint64_t>(bsz);
    }
    return 512;
}

void validateMacIoSpanOrThrow(uint64_t offset, size_t len) {
    if (offset > kMaxMacFileOffset ||
        static_cast<uint64_t>(len) > kMaxMacFileOffset - offset) {
        throw std::runtime_error(
            std::string(I18n::tr("デバイスシークエラー: ")) + std::strerror(EINVAL)
        );
    }
}

size_t directReadAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(std::string(I18n::tr("デバイス読み込みエラー: ")) + std::strerror(EINVAL));
    }
    validateMacIoSpanOrThrow(offset, len);

    const uint64_t kSector = queryMacSectorAlign(fd);
    if ((offset % kSector) == 0 && (len % kSector) == 0) {
        size_t total = 0;
        while (total < len) {
            if (shouldAbortWorkerDeviceIoMac()) {
                throw std::runtime_error(std::string(I18n::tr("デバイス読み込みエラー: ")) + "Peer disconnected");
            }
            const size_t chunk = std::min<size_t>(len - total, kRawIoAbortCheckBytes);
            const ssize_t n = ::pread(fd, dst + total, chunk, static_cast<off_t>(offset + total));
            if (n < 0) {
                const int saved_errno = errno;
                if (saved_errno == EINTR) continue;
                throw std::runtime_error(std::string(I18n::tr("デバイス読み込みエラー: ")) + std::strerror(saved_errno));
            }
            if (n == 0) break;
            total += static_cast<size_t>(n);
        }
        return total;
    }

    const uint64_t aligned_off = (offset / kSector) * kSector;
    const uint64_t lead64 = offset - aligned_off;
    const uint64_t aligned_len64 = ((lead64 + static_cast<uint64_t>(len) + kSector - 1) / kSector) * kSector;
    if (aligned_len64 > kMaxMacFileOffset - aligned_off ||
        aligned_len64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        throw std::runtime_error(std::string(I18n::tr("デバイスシークエラー: ")) + std::strerror(EINVAL));
    }
    const size_t lead = static_cast<size_t>(lead64);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    std::vector<uint8_t> tmp(aligned_len, 0);
    size_t got = directReadAt(fd, aligned_off, tmp.data(), aligned_len);
    if (got <= lead) return 0;
    size_t avail = std::min(len, got - lead);
    std::memcpy(dst, tmp.data() + lead, avail);
    return avail;
}

void directWriteAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(std::string(I18n::tr("デバイス書き込みエラー: ")) + std::strerror(EINVAL));
    }
    validateMacIoSpanOrThrow(offset, len);

    const uint64_t kSector = queryMacSectorAlign(fd);
    if ((offset % kSector) == 0 && (len % kSector) == 0) {
        size_t total = 0;
        while (total < len) {
            if (shouldAbortWorkerDeviceIoMac()) {
                throw std::runtime_error(I18n::tr("デバイス書き込みが途中で中断されました。"));
            }
            const size_t chunk = std::min<size_t>(len - total, kRawIoAbortCheckBytes);
            const ssize_t n = ::pwrite(fd, src + total, chunk, static_cast<off_t>(offset + total));
            if (n < 0) {
                const int saved_errno = errno;
                if (saved_errno == EINTR) continue;
                throw std::runtime_error(std::string(I18n::tr("デバイス書き込みエラー: ")) + std::strerror(saved_errno));
            }
            if (n == 0) {
                throw std::runtime_error(I18n::tr("デバイス書き込みが途中で中断されました。"));
            }
            total += static_cast<size_t>(n);
        }
        return;
    }

    const uint64_t aligned_off = (offset / kSector) * kSector;
    const uint64_t lead64 = offset - aligned_off;
    const uint64_t aligned_len64 = ((lead64 + static_cast<uint64_t>(len) + kSector - 1) / kSector) * kSector;
    if (aligned_len64 > kMaxMacFileOffset - aligned_off ||
        aligned_len64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        throw std::runtime_error(std::string(I18n::tr("デバイスシークエラー: ")) + std::strerror(EINVAL));
    }
    const size_t lead = static_cast<size_t>(lead64);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    std::vector<uint8_t> tmp(aligned_len, 0);
    size_t got = directReadAt(fd, aligned_off, tmp.data(), aligned_len);
    if (got < aligned_len) {
        throw std::runtime_error(I18n::tr("非整列セクタ更新のための事前読み込みに失敗しました。"));
    }
    std::memcpy(tmp.data() + lead, src, len);
    directWriteAllAt(fd, aligned_off, tmp.data(), aligned_len);
}

void directFsyncDevice(int fd) {
    if (fd < 0) return;
    if (::ioctl(fd, DKIOCSYNCHRONIZECACHE) != 0) {
        const int saved_errno = errno;
        if (saved_errno != ENOTTY && saved_errno != ENOTSUP && saved_errno != EINVAL) {
            throw std::runtime_error(std::string(I18n::tr("デバイスキャッシュ同期 (DKIOCSYNCHRONIZECACHE) エラー: ")) + std::strerror(saved_errno));
        }
    }
    while (true) {
        if (::fsync(fd) == 0) {
            break;
        }
        const int saved_errno = errno;
        if (saved_errno == EINTR) {
            continue;
        }
        throw std::runtime_error(std::string(I18n::tr("デバイスキャッシュ同期 (fsync) エラー: ")) + std::strerror(saved_errno));
    }
}

void clearTrailingGptHeaderIfPresentMac(int fd, uint64_t dev_size) {
    const uint64_t sec_sz = queryMacSectorAlign(fd);
    if (dev_size < sec_sz * 2) return;
    const uint64_t total_lbas = dev_size / sec_sz;
    const uint64_t last_lba_off = (total_lbas - 1) * sec_sz;
    std::vector<uint8_t> tail_sec(static_cast<size_t>(sec_sz), 0);
    try {
        if (directReadAt(fd, last_lba_off, tail_sec.data(), tail_sec.size()) == tail_sec.size() &&
            std::memcmp(tail_sec.data(), "EFI PART", 8) == 0) {
            const uint64_t wipe_lbas = std::min<uint64_t>(total_lbas > 1 ? (total_lbas - 1) : 1, 34ULL);
            const uint64_t wipe_off = (total_lbas - wipe_lbas) * sec_sz;
            std::vector<uint8_t> zero_tail(static_cast<size_t>(wipe_lbas * sec_sz), 0x00);
            directWriteAllAt(fd, wipe_off, zero_tail.data(), zero_tail.size());
        }
    } catch (...) {
    }
}

std::vector<std::string> dismantleExclusiveApfsContainersBeforeWipeMac(
    const std::string& device_path,
    const std::set<std::string>& sys_disks,
    const std::vector<MacNativeWholeDiskRecord>& snapshot_disks,
    uint64_t size_hint_bytes = 0
) {
    const std::string whole = extractWholeDiskName(device_path);
    const std::string raw = toRawDiskPath(device_path);
    std::vector<std::string> exclusive_containers;
    if (!whole.empty() &&
        !(size_hint_bytes > 0 && size_hint_bytes <= kSkipApfsListMaxBytes) &&
        !isWholeDiskDirectlyMountedMac(whole)) {
        for (const auto& rec : snapshot_disks) {
            if (!rec.is_apfs_container || rec.is_apfs_fusion) continue;
            if (rec.whole_name.empty() || rec.whole_name == whole || rec.whole_name == "disk0") continue;
            if (rec.backing_physical_wholes.size() == 1 && *rec.backing_physical_wholes.begin() == whole) {
                exclusive_containers.push_back(rec.whole_name);
            }
        }
    }

    if (!whole.empty()) {
        if (isRoot() || g_isWorkerProcess.load()) {
            g_macDaController.ensureStarted();
        }
        std::lock_guard<std::mutex> lk(g_daMutex);
        suppressWholeAndCompanionsLockedMac(whole, exclusive_containers);
    }

    std::vector<std::string> remaining_containers;
    for (const auto& c : exclusive_containers) {
        if (c.empty() || sys_disks.count(c) > 0) {
            continue;
        }
        bool c_busy = false;
        if (!daUnmountWholeDiskWithBusyRetryMac(c, 15000, &c_busy)) {
            throw std::runtime_error(
                I18n::tr("ドライブを書き込みモードで開けません (") + raw + "): " + std::strerror(c_busy ? EBUSY : EIO)
            );
        }
        // APFS.framework は非公開のため、対象USB上に専属APFSコンテナが実在し非使用中アンマウント完了済みの時のみ deleteContainer を実行
        if (runProcessWithTimeoutMac(diskutilProgramPathMac(), {"apfs", "deleteContainer", "/dev/" + c}, 30000) != 0) {
            remaining_containers.push_back(c);
        }
    }
    if (!whole.empty()) {
        bool w_busy = false;
        if (!daUnmountWholeDiskWithBusyRetryMac(whole, 15000, &w_busy)) {
            throw std::runtime_error(
                I18n::tr("ドライブを書き込みモードで開けません (") + raw + "): " + std::strerror(w_busy ? EBUSY : EIO)
            );
        }
    }
    return remaining_containers;
}

void wipeLayoutOnOpenFdMac(int wfd, uint64_t dev_size) {
    try {
        constexpr size_t kHeadWipeBytes = 2ULL * 1024ULL * 1024ULL;
        const uint64_t sec_sz = queryMacSectorAlign(wfd);
        size_t head_zero_len = kHeadWipeBytes;
        if (dev_size > 0 && dev_size < head_zero_len) {
            head_zero_len = static_cast<size_t>((dev_size / sec_sz) * sec_sz);
        }
        if (head_zero_len > 0) {
            std::vector<uint8_t> zero_2m(head_zero_len, 0);
            directWriteAllAt(wfd, 0, zero_2m.data(), zero_2m.size());
        }
        clearTrailingGptHeaderIfPresentMac(wfd, dev_size);
        directFsyncDevice(wfd);
    } catch (const std::exception& e) {
        if (shouldAbortWorkerDeviceIoMac()) {
            throw;
        }
        throw std::runtime_error(
            std::string(I18n::tr("物理セクタのゼロクリアに失敗しました。USBが書き込み禁止の可能性があります: ")) + e.what()
        );
    }
}

void directWipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    const auto snapshot_disks = enumerateMacWholeDisksNative();
    const auto sys_disks = collectSystemRootDisksFromSnapshotMac(snapshot_disks);
    ensureNotSystemDiskAgainstSetMac(device_path, sys_disks, true);
    ensureAllowedMacWriteTargetFromSnapshotOrThrow(device_path, snapshot_disks);

    const std::string whole = extractWholeDiskName(device_path);
    const uint64_t total_wipe_bytes = static_cast<uint64_t>(MAX_BLOCKS_LIMIT) * STRIDE_2DD_SIZE;
    uint64_t dev_size = findSnapshotWholeSizeHintMac(snapshot_disks, whole);
    if (dev_size == 0) {
        dev_size = directProbeRawDeviceSize(device_path);
    }
    ScopedAutoMountRollbackGuardMac wipe_rollback_guard(device_path);
    // 1回のスナップショットで専属合成 APFS コンテナの非使用中確認・解体とアンマウント・DiskArbitration 抑止を完了させる
    const auto remaining_containers =
        dismantleExclusiveApfsContainersBeforeWipeMac(device_path, sys_disks, snapshot_disks, dev_size);

    // /dev/rdiskN の書き込みFDを1回取得したままスキャン〜先頭2MiB消去〜末尾バックアップGPT消去〜
    // 検出スロット消去（または全領域ゼロ消去）まで一貫保持し、途中クローズによる DiskArbitration 再マウント競合を防止する
    const int wfd = directOpenReadWriteAfterUnmountMac(device_path, remaining_containers);
    try {
        const uint64_t open_sz = queryOpenFdSizeBytesMac(wfd);
        if (open_sz > 0) {
            dev_size = open_sz;
        }
        uint64_t target_bytes = (dev_size > 0) ? std::min(total_wipe_bytes, dev_size) : total_wipe_bytes;

        if (quick_mode) {
            const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, target_bytes / STRIDE_2DD_SIZE));
            std::vector<int> detected_slots;
            if (progress_cb) {
                progress_cb(10, 100, I18n::tr("全スロット (") + std::to_string(max_slots) + I18n::tr("枠) の使用状況をスキャン中..."));
            }

            std::vector<uint8_t> probe(4096, 0);
            for (int i = 1; i < max_slots; ++i) {
                if (shouldAbortWorkerDeviceIoMac()) break;
                size_t got = 0;
                try {
                    got = directReadAt(wfd, static_cast<uint64_t>(i) * STRIDE_2DD_SIZE, probe.data(), probe.size());
                } catch (...) {
                    if (shouldAbortWorkerDeviceIoMac()) break;
                    detected_slots.clear();
                    for (int k = 1; k < max_slots; ++k) detected_slots.push_back(k);
                    break;
                }
                if (got < 512) break;
                if (isNonemptySlotProbe(std::vector<uint8_t>(probe.begin(), probe.begin() + static_cast<ptrdiff_t>(got)))) {
                    detected_slots.push_back(i);
                }
                if (progress_cb && ((i % 100 == 0) || (i == max_slots - 1))) {
                    const int pct = 10 + static_cast<int>((static_cast<double>(i) / std::max(1, max_slots)) * 35.0);
                    progress_cb(pct, 100,
                                I18n::tr("スロット使用状況スキャン中... (") + std::to_string(i + 1) + " / " +
                                std::to_string(max_slots) + I18n::tr(" 枠 / ") +
                                std::to_string(detected_slots.size()) + I18n::tr(" 枚検出)"));
                }
            }

            if (shouldAbortWorkerDeviceIoMac()) {
                throw std::runtime_error(I18n::tr("デバイス書き込みが途中で中断されました。"));
            }
            if (progress_cb) {
                progress_cb(50, 100, I18n::tr("先頭パーティション署名および先頭スロット領域をクリア中..."));
            }
            // 先頭 2MiB ゼロクリア + 末尾バックアップ GPT 消去（オフセット0への重複ゼロ書き込みは省略）
            wipeLayoutOnOpenFdMac(wfd, dev_size);

            const size_t total_det = detected_slots.size();
            if (total_det > 0) {
                std::vector<uint8_t> mgmt_zero(QUICK_MGMT_CLEAR_SIZE, 0);
                for (size_t step = 0; step < total_det; ++step) {
                    const int slot_idx = detected_slots[step];
                    const uint64_t off = static_cast<uint64_t>(slot_idx) * STRIDE_2DD_SIZE;
                    if (dev_size > 0 && off + mgmt_zero.size() > dev_size) break;
                    directWriteAllAt(wfd, off, mgmt_zero.data(), mgmt_zero.size());
                    if (progress_cb && ((step % 10 == 0) || (step + 1 == total_det))) {
                        const int pct = 60 + static_cast<int>((static_cast<double>(step + 1) / static_cast<double>(total_det)) * 35.0);
                        progress_cb(pct, 100,
                                    I18n::tr("検出スロットをピンポイント消去中... (") + std::to_string(step + 1) +
                                    " / " + std::to_string(total_det) + I18n::tr(" 枚 / スロット ") +
                                    formatSlotIndex(slot_idx) + ")");
                    }
                }
            } else if (progress_cb) {
                progress_cb(90, 100, I18n::tr("後続の使用済みスロットなし（先頭スロットのみクリア完了）"));
            }
            directFsyncDevice(wfd);
            directCloseDeviceMac(wfd);
            wipe_rollback_guard.commit();
            if (progress_cb) progress_cb(100, 100, I18n::tr("完了"));
            return;
        }

        // 正確性優先モード：全領域一括ゼロクリア
        wipeLayoutOnOpenFdMac(wfd, dev_size);
        const uint64_t sec_align = queryMacSectorAlign(wfd);
        target_bytes = (target_bytes / sec_align) * sec_align;
        const size_t batch_size = STRIDE_2DD_SIZE * 20;
        std::vector<uint8_t> zero_chunk(batch_size, 0);
        uint64_t written = 0;
        while (written < target_bytes) {
            const uint64_t remain = target_bytes - written;
            size_t req = static_cast<size_t>(std::min<uint64_t>(batch_size, remain));
            req = static_cast<size_t>((static_cast<uint64_t>(req) / sec_align) * sec_align);
            if (req == 0) break;
            directWriteAllAt(wfd, written, zero_chunk.data(), req);
            written += req;
            if (progress_cb) {
                const int pct = std::min(99, static_cast<int>((static_cast<double>(written) / static_cast<double>(std::max<uint64_t>(1, target_bytes))) * 100.0));
                progress_cb(pct, 100,
                            I18n::tr("全領域一括ゼロクリア中... (") +
                            std::to_string(written / (1024ULL * 1024ULL)) + " / " +
                            std::to_string(target_bytes / (1024ULL * 1024ULL)) + " MB)");
            }
        }
        directFsyncDevice(wfd);
    } catch (...) {
        directCloseDeviceMac(wfd);
        throw;
    }
    directCloseDeviceMac(wfd);
    wipe_rollback_guard.commit();
    if (progress_cb) progress_cb(100, 100, I18n::tr("一括ゼロクリア完了"));
}

} // namespace

// ==============================================================================
// DeviceIo パブリック実装 (macOS arm64)
// ==============================================================================

namespace {

void cleanupStaleIpcDirsInDirPosix(const std::string& tmp_root) noexcept {
    if (tmp_root.empty()) return;
    DIR* dirp = ::opendir(tmp_root.c_str());
    if (!dirp) return;

    const uid_t self_uid = ::geteuid();
    const pid_t self_pid = ::getpid();
    const std::string pfx(kIpcDirPrefixName);

    while (struct dirent* dent = ::readdir(dirp)) {
        if (!dent->d_name[0] || dent->d_name[0] == '.') continue;
        const std::string name(dent->d_name);
        if (name.rfind(pfx, 0) != 0) continue;

        const std::string rest = name.substr(pfx.size());
        const size_t sep = rest.find('_');
        if (sep == std::string::npos || sep == 0 || sep > 10 || sep + 1 >= rest.size()) {
            continue;
        }

        bool pid_digits_ok = true;
        for (size_t i = 0; i < sep; ++i) {
            if (rest[i] < '0' || rest[i] > '9') {
                pid_digits_ok = false;
                break;
            }
        }
        if (!pid_digits_ok) continue;

        bool hex_ok = true;
        for (size_t i = sep + 1; i < rest.size(); ++i) {
            const char c = rest[i];
            const bool is_hex = (c >= '0' && c <= '9') ||
                                (c >= 'a' && c <= 'f') ||
                                (c >= 'A' && c <= 'F');
            if (!is_hex) {
                hex_ok = false;
                break;
            }
        }
        if (!hex_ok) continue;

        errno = 0;
        char* end_p = nullptr;
        const unsigned long long pid_u64 = std::strtoull(rest.substr(0, sep).c_str(), &end_p, 10);
        if (errno != 0 || !end_p || *end_p != '\0' ||
            pid_u64 <= 1ULL ||
            pid_u64 > static_cast<unsigned long long>(std::numeric_limits<pid_t>::max())) {
            continue;
        }
        const pid_t cand_pid = static_cast<pid_t>(pid_u64);
        if (cand_pid == self_pid) continue;

        // カーネル上で該当 PID が完全に消滅している (ESRCH) 場合のみ対象とする
        if (::kill(cand_pid, 0) == 0 || errno != ESRCH) {
            continue;
        }

        const std::string dir_full = (tmp_root.back() == '/')
            ? (tmp_root + name)
            : (tmp_root + "/" + name);
        struct stat dir_st{};
        if (::lstat(dir_full.c_str(), &dir_st) != 0) continue;
        if (!S_ISDIR(dir_st.st_mode)) continue;
        if (dir_st.st_uid != self_uid || (dir_st.st_mode & 0777) != 0700) continue;

        for (const char* aux_name : kIpcAuxFileNamesMac) {
            const std::string aux_full = dir_full + "/" + aux_name;
            struct stat aux_st{};
            if (::lstat(aux_full.c_str(), &aux_st) == 0 && S_ISREG(aux_st.st_mode)) {
                (void)::unlink(aux_full.c_str());
            }
        }
        const std::string sock_full = dir_full + "/io.sock";
        struct stat sock_st{};
        if (::lstat(sock_full.c_str(), &sock_st) == 0 && S_ISSOCK(sock_st.st_mode)) {
            (void)::unlink(sock_full.c_str());
        }
        (void)::rmdir(dir_full.c_str());
    }
    ::closedir(dirp);
}

bool writeTempAskpassScriptMac(
    const std::string& askpass_path,
    const std::string& try_path,
    const std::string& cancel_path,
    const std::string& timeout_path,
    const std::string& osa_err_path
) {
    const std::string cancel_btn = I18n::isEnglish() ? "Cancel" : "キャンセル";
    const std::string prompt_first = I18n::tr("物理ドライブ操作用の管理者ワーカーを起動します。Mac のログインパスワードを入力してください。");
    const std::string prompt_retry = I18n::tr("パスワードが正しくありません。Mac のログインパスワードを再入力してください。");

    auto buildOsaDialogLine = [&](const std::string& prompt_text) -> std::string {
        const std::string dlg_stmt =
            "set dlgRes to display dialog \"" + appleScriptEscape(prompt_text) +
            "\" default answer \"\" with title \"RAW 2DD FDD Block Manager\" buttons {\"" +
            appleScriptEscape(cancel_btn) + "\", \"OK\"} default button \"OK\" cancel button \"" +
            appleScriptEscape(cancel_btn) + "\" with hidden answer giving up after 110";
        return "/usr/bin/osascript -e 'try' -e 'activate' -e 'end try' -e " +
               shellSingleQuote(dlg_stmt) +
               " -e 'if gave up of dlgRes then error number -1712' -e 'return text returned of dlgRes'";
    };

    std::string script = "#!/bin/sh\n";
    script += "LC_CTYPE=UTF-8\n";
    script += "export LC_CTYPE\n";
    script += "TRY_F=" + shellSingleQuote(try_path) + "\n";
    script += "CAN_F=" + shellSingleQuote(cancel_path) + "\n";
    script += "TMO_F=" + shellSingleQuote(timeout_path) + "\n";
    script += "ERR_F=" + shellSingleQuote(osa_err_path) + "\n";
    script += "if [ -f \"$TRY_F\" ]; then\n";
    script += "  " + buildOsaDialogLine(prompt_retry) + " 2>\"$ERR_F\"\n";
    script += "else\n";
    script += "  : > \"$TRY_F\"\n";
    script += "  " + buildOsaDialogLine(prompt_first) + " 2>\"$ERR_F\"\n";
    script += "fi\n";
    script += "RC=$?\n";
    script += "if [ \"$RC\" -ne 0 ]; then\n";
    script += "  if /usr/bin/grep -q -- '-128' \"$ERR_F\" 2>/dev/null; then\n";
    script += "    : > \"$CAN_F\"\n";
    script += "  elif /usr/bin/grep -q -- '-1712' \"$ERR_F\" 2>/dev/null; then\n";
    script += "    : > \"$TMO_F\"\n";
    script += "  fi\n";
    script += "  exit 1\n";
    script += "fi\n";
    script += "exit 0\n";

    int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int fd = ::open(askpass_path.c_str(), flags, 0700);
    if (fd < 0) return false;
    setFdCloexecMac(fd);

    size_t written = 0;
    while (written < script.size()) {
        const ssize_t n = ::write(fd, script.data() + written, script.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            (void)::unlink(askpass_path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::fchmod(fd, 0700) != 0) {
        ::close(fd);
        (void)::unlink(askpass_path.c_str());
        return false;
    }
    ::close(fd);
    return true;
}

std::vector<std::string> buildSanitizedSudoAskpassEnvMac(const std::string& askpass_path) {
    std::vector<std::string> env_list;
    env_list.reserve(11);
    env_list.push_back("PATH=/usr/bin:/bin:/usr/sbin:/sbin");
    env_list.push_back("SUDO_ASKPASS=" + askpass_path);
    env_list.push_back("LANG=en_US.UTF-8");
    env_list.push_back("LC_CTYPE=UTF-8");
    env_list.push_back("LC_MESSAGES=C");
    for (const char* key : {"HOME", "USER", "LOGNAME", "__CF_USER_TEXT_ENCODING", "SECURITYSESSIONID"}) {
        const char* val = std::getenv(key);
        if (val && val[0] != '\0') {
            env_list.push_back(std::string(key) + "=" + val);
        }
    }
    return env_list;
}

pid_t spawnSudoAskpassWorkerMac(
    const std::string& sudo_path,
    const std::string& askpass_path,
    const std::string& exe_path,
    const std::string& sock_path,
    uint32_t my_pid,
    int& out_err_read_fd
) {
    out_err_read_fd = -1;
    int err_pipe[2] = {-1, -1};
    if (!createCloexecProcessOutputPipeMac(err_pipe)) {
        return -1;
    }

    const std::string pid_str = std::to_string(my_pid);
    std::vector<char*> argv;
    argv.reserve(7);
    argv.push_back(const_cast<char*>(sudo_path.c_str()));
    argv.push_back(const_cast<char*>("-A"));
    argv.push_back(const_cast<char*>(exe_path.c_str()));
    argv.push_back(const_cast<char*>("--io-worker"));
    argv.push_back(const_cast<char*>(sock_path.c_str()));
    argv.push_back(const_cast<char*>(pid_str.c_str()));
    argv.push_back(nullptr);

    std::vector<std::string> env_storage = buildSanitizedSudoAskpassEnvMac(askpass_path);
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& e : env_storage) {
        envp.push_back(e.data());
    }
    envp.push_back(nullptr);

    const long max_fd_hint = ::sysconf(_SC_OPEN_MAX);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGTTIN, SIG_IGN);
        ::signal(SIGTTOU, SIG_IGN);
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            (void)::dup2(devnull, STDOUT_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        (void)::dup2(err_pipe[1], STDERR_FILENO);
        (void)::chdir("/");
        closeAllFdsFrom3AsyncSafeMac(max_fd_hint);
        ::execve(sudo_path.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }

    ::close(err_pipe[1]);
    out_err_read_fd = err_pipe[0];
    return pid;
}

} // namespace

bool DeviceIo::initElevatedWorker(std::string* err_out, bool* user_canceled_out) {
    if (user_canceled_out) *user_canceled_out = false;
    cleanupStaleIpcDirsInDirPosix("/tmp");
    if (isRoot()) return true;
    if (t_inWorkerRpc) {
        if (err_out) *err_out = I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        return false;
    }

    {
        std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
        if (g_clientSock >= 0 && !g_deferCloseSockOnBusyExit.load()) return true;
        if (g_deferCloseSockOnBusyExit.load()) {
            closeClientSockUnlockedMac();
        }
    }

    std::string exe_path = getExecutablePathMac();
    struct stat exe_st{};
    if (exe_path.empty() || exe_path[0] != '/' ||
        ::stat(exe_path.c_str(), &exe_st) != 0 || !S_ISREG(exe_st.st_mode) ||
        ::access(exe_path.c_str(), X_OK) != 0) {
        if (err_out) *err_out = I18n::tr("実行ファイルパスの取得に失敗しました。");
        return false;
    }

    uint32_t my_pid = static_cast<uint32_t>(::getpid());
    std::random_device rd;
    uint32_t rnd = rd();

    std::ostringstream dir_oss;
    dir_oss << "/tmp/" << kIpcDirPrefixName << my_pid << "_" << std::hex << rnd;
    std::string ipc_dir = dir_oss.str();
    if (::mkdir(ipc_dir.c_str(), 0700) != 0) {
        const int saved_errno = errno;
        if (err_out) *err_out = std::string(I18n::tr("IPC用一時フォルダの作成に失敗しました: ")) + std::strerror(saved_errno);
        return false;
    }
    std::string sock_path = ipc_dir + "/io.sock";
    if (sock_path.size() >= sizeof(sockaddr_un{}.sun_path)) {
        ::rmdir(ipc_dir.c_str());
        if (err_out) *err_out = std::string(I18n::tr("IPCソケットパスが上限長を超えています: ")) + sock_path;
        return false;
    }

    auto tryConnectWorkerSocketOnce = [&]() -> int {
        int s = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) return -1;
        setFdCloexecMac(s);
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            return s;
        }
        ::close(s);
        return -1;
    };

    // Raw2DDManager.app からの TCC（フルディスクアクセス）責任プロセス連鎖を維持するため、
    // 一時 0700 IPC ディレクトリ内の SUDO_ASKPASS ヘルパーを用いた直接 /usr/bin/sudo -A 起動を行う（認証直後に即時削除して無痕跡化）
    std::string sudo_path;
    struct stat sudo_st{};
    if (::stat("/usr/bin/sudo", &sudo_st) == 0 && S_ISREG(sudo_st.st_mode) && ::access("/usr/bin/sudo", X_OK) == 0) {
        sudo_path = "/usr/bin/sudo";
    } else if (::stat("/bin/sudo", &sudo_st) == 0 && S_ISREG(sudo_st.st_mode) && ::access("/bin/sudo", X_OK) == 0) {
        sudo_path = "/bin/sudo";
    }
    if (sudo_path.empty()) {
        removeIpcDirAndKnownFilesMac(ipc_dir, sock_path);
        if (err_out) *err_out = I18n::tr("コマンド起動失敗: ") + std::string("/usr/bin/sudo");
        return false;
    }

    const std::string askpass_path = ipc_dir + "/askpass.sh";
    const std::string try_path     = ipc_dir + "/askpass.try";
    const std::string cancel_path  = ipc_dir + "/askpass.cancel";
    const std::string timeout_path = ipc_dir + "/askpass.timeout";
    const std::string osa_err_path = ipc_dir + "/askpass.err";

    struct ScopedAskpassCleanupMac {
        std::string p1, p2, p3, p4, p5;
        void cleanupNow() noexcept {
            for (std::string* p : {&p1, &p2, &p3, &p4, &p5}) {
                if (!p->empty()) {
                    (void)::unlink(p->c_str());
                    p->clear();
                }
            }
        }
        ~ScopedAskpassCleanupMac() {
            cleanupNow();
        }
    } askpass_guard{askpass_path, try_path, cancel_path, timeout_path, osa_err_path};

    int sudo_err_fd = -1;
    pid_t active_worker_pid = -1;
    if (writeTempAskpassScriptMac(askpass_path, try_path, cancel_path, timeout_path, osa_err_path)) {
        active_worker_pid = spawnSudoAskpassWorkerMac(
            sudo_path, askpass_path, exe_path, sock_path, my_pid, sudo_err_fd
        );
    }
    if (active_worker_pid <= 0) {
        if (sudo_err_fd >= 0) ::close(sudo_err_fd);
        askpass_guard.cleanupNow();
        removeIpcDirAndKnownFilesMac(ipc_dir, sock_path);
        if (err_out) *err_out = I18n::tr("コマンド起動失敗: ") + sudo_path;
        return false;
    }

    std::string sudo_err_buf;
    auto drainSudoErr = [&]() {
        if (sudo_err_fd < 0) return;
        char tmp[1024];
        while (true) {
            const ssize_t n = ::read(sudo_err_fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (sudo_err_buf.size() < 8192) {
                    sudo_err_buf.append(tmp, std::min<size_t>(static_cast<size_t>(n), 8192 - sudo_err_buf.size()));
                }
            } else if (n == 0) {
                ::close(sudo_err_fd);
                sudo_err_fd = -1;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                ::close(sudo_err_fd);
                sudo_err_fd = -1;
                break;
            }
        }
    };

    // 各パスワードダイアログは 110 秒放置で自発終了 (-1712) して sudo を即時終了させるため、
    // 親ループは最大 3 回の再試行 (3 x 110s + 余裕) をカバーする 360 秒上限で待機する
    int sock = -1;
    bool sudo_exited = false;
    for (int attempt = 0; attempt < 3600; ++attempt) {
        drainSudoErr();
        sock = tryConnectWorkerSocketOnce();
        if (sock >= 0) {
            break;
        }
        int wstatus = 0;
        const pid_t w = ::waitpid(active_worker_pid, &wstatus, WNOHANG);
        if (w == active_worker_pid) {
            sudo_exited = true;
            active_worker_pid = -1;
            drainSudoErr();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (sudo_err_fd >= 0) {
        ::close(sudo_err_fd);
        sudo_err_fd = -1;
    }

    struct stat marker_st{};
    const bool was_canceled  = (::lstat(cancel_path.c_str(), &marker_st) == 0);
    const bool was_timed_out = (::lstat(timeout_path.c_str(), &marker_st) == 0);
    askpass_guard.cleanupNow();

    if (sock < 0) {
        removeIpcDirAndKnownFilesMac(ipc_dir, sock_path);
        if (active_worker_pid > 0) {
            (void)::kill(active_worker_pid, SIGTERM);
            for (int i = 0; i < 5; ++i) {
                int wst = 0;
                if (::waitpid(active_worker_pid, &wst, WNOHANG) == active_worker_pid) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            active_worker_pid = -1;
        }
        if (was_canceled) {
            if (user_canceled_out) *user_canceled_out = true;
            if (err_out) *err_out = I18n::tr("ユーザーによって管理者認証がキャンセルされました。");
            return false;
        }
        if (err_out) {
            const std::string low_err = toLowerAscii(sudo_err_buf);
            if (was_timed_out) {
                *err_out = I18n::tr("管理者認証がタイムアウトしました。");
            } else if (!sudo_exited) {
                *err_out = I18n::tr("管理者I/Oワーカーとのソケット接続がタイムアウトしました。");
            } else if (low_err.find("sudoers") != std::string::npos ||
                       low_err.find("not allowed") != std::string::npos ||
                       low_err.find("may not run sudo") != std::string::npos) {
                *err_out = I18n::tr("現在のユーザーアカウントには管理者権限（sudo 権限）がありません。Mac の管理者アカウントにログインして起動するか、MANUAL.md のターミナル起動手順を参照してください。");
            } else if (low_err.find("incorrect password") != std::string::npos ||
                       low_err.find("sorry, try again") != std::string::npos ||
                       low_err.find("password is required") != std::string::npos ||
                       low_err.find("no password was provided") != std::string::npos) {
                *err_out = I18n::tr("管理者パスワードの認証に失敗しました。");
            } else {
                const std::string trimmed_err = trimAscii(sudo_err_buf);
                *err_out = trimmed_err.empty()
                    ? I18n::tr("管理者I/Oワーカーでエラーが発生しました。")
                    : trimmed_err;
            }
        }
        return false;
    }

    {
        std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
        closeClientSockUnlockedMac();
        g_clientSock = sock;
        g_clientSockAtomic.store(sock);
        g_workerPid = active_worker_pid;
        g_ipcDir = ipc_dir;
        g_ipcSockPath = sock_path;
        g_deferCloseSockOnBusyExit.store(false);
    }

    std::vector<uint8_t> req, resp;
    if (!sendIpcRequest(IpcCmd::Ping, req, resp, err_out)) {
        shutdownElevatedWorker();
        return false;
    }
    return true;
}

void DeviceIo::shutdownElevatedWorker() {
    if (g_isWorkerProcess.load()) return;
    if (isRoot()) {
        closeAllDirectOpenDevicesMac();
        clearAllSuppressedAutoMountsMac();
        g_macDaController.stopCleanly();
    }

    if (t_inWorkerRpc) {
        g_deferCloseSockOnBusyExit.store(true);
        const int s = g_clientSockAtomic.load();
        if (s >= 0) {
            (void)::shutdown(s, SHUT_RDWR);
        }
        return;
    }

    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(kExitRpcTimeoutMs);
    std::unique_lock<std::timed_mutex> lock(g_ipcMutex, std::chrono::milliseconds(kExitRpcTimeoutMs));
    if (!lock.owns_lock()) {
        g_deferCloseSockOnBusyExit.store(true);
        const int s = g_clientSockAtomic.load();
        if (s >= 0) {
            (void)::shutdown(s, SHUT_RDWR);
        }
        return;
    }

    pid_t pid_to_reap = g_workerPid;
    g_workerPid = -1;
    bool timed_out = false;

    if (g_clientSock >= 0) {
        if (g_deferCloseSockOnBusyExit.load()) {
            timed_out = true;
            closeClientSockUnlockedMac();
        } else {
            const std::vector<uint8_t> empty;
            bool ok = sendFrame(g_clientSock, static_cast<uint32_t>(IpcCmd::Shutdown), empty, -1, deadline, &timed_out);
            if (ok) {
                while (true) {
                    uint32_t st = 0;
                    std::vector<uint8_t> resp;
                    if (!recvFrame(g_clientSock, st, resp, -1, deadline, &timed_out)) {
                        ok = false;
                        break;
                    }
                    if (st == IPC_STATUS_PROGRESS) continue;
                    break;
                }
            }
            setSocketIoTimeoutsMsMac(g_clientSock, 0);
            if (timed_out) {
                (void)::shutdown(g_clientSock, SHUT_RDWR);
            }
            closeClientSockUnlockedMac();
        }
    } else {
        cleanupIpcClientFiles();
    }
    lock.unlock();

    if (pid_to_reap > 0) {
        if (timed_out) {
            (void)::waitpid(pid_to_reap, nullptr, WNOHANG);
        } else {
            while (true) {
                if (::waitpid(pid_to_reap, nullptr, WNOHANG) == pid_to_reap) {
                    break;
                }
                int rem_ms = 0;
                if (!computeRemainingDeadlineMsMac(deadline, rem_ms)) {
                    (void)::waitpid(pid_to_reap, nullptr, WNOHANG);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(rem_ms, 25)));
            }
        }
    }
}

void DeviceIo::setWorkerLanguage(bool is_english) {
    if (isRoot() || g_isWorkerProcess.load() || t_inWorkerRpc || g_deferCloseSockOnBusyExit.load()) return;
    if (!shouldUseWorkerProxyMac()) return;
    std::vector<uint8_t> req, resp;
    appendU32(req, is_english ? 1u : 0u);
    (void)sendIpcRequest(IpcCmd::SetLang, req, resp, nullptr);
}

int DeviceIo::runElevatedWorkerServer(const std::string& sock_path, uint32_t parent_pid) {
    g_isWorkerProcess.store(true);
    g_workerPeerDisconnected.store(false);
    g_workerTerminateRequested = 0;
    ::signal(SIGPIPE, SIG_IGN);
    ::unsetenv("SUDO_ASKPASS");
    (void)::chdir("/");
    {
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            (void)::dup2(devnull, STDOUT_FILENO);
            (void)::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
    }

    if (parent_pid <= 1) {
        return 1;
    }
    const size_t slash_pos = sock_path.rfind('/');
    if (slash_pos == std::string::npos || slash_pos == 0) {
        return 1;
    }
    const std::string dir_path = sock_path.substr(0, slash_pos);
    const size_t dir_base_slash = dir_path.rfind('/');
    const std::string dir_base = (dir_base_slash == std::string::npos)
                                     ? dir_path
                                     : dir_path.substr(dir_base_slash + 1);
    if (dir_base.rfind(kIpcDirPrefixName, 0) != 0) {
        return 1;
    }

    struct stat st{};
    // シンボリックリンク追従を防ぐため lstat で正規 0700 ディレクトリであることを厳格検証（フェイルクローズ）
    if (::lstat(dir_path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) != 0700) {
        return 1;
    }
    const uid_t allowed_uid = st.st_uid;
    const gid_t allowed_gid = st.st_gid;

    int sig_pipe[2] = {-1, -1};
    int watch_stop_pipe[2] = {-1, -1};
    if (!createCloexecNonblockPipeMac(sig_pipe) || !createCloexecNonblockPipeMac(watch_stop_pipe)) {
        if (sig_pipe[0] >= 0) ::close(sig_pipe[0]);
        if (sig_pipe[1] >= 0) ::close(sig_pipe[1]);
        if (watch_stop_pipe[0] >= 0) ::close(watch_stop_pipe[0]);
        if (watch_stop_pipe[1] >= 0) ::close(watch_stop_pipe[1]);
        return 1;
    }

    g_workerSigPipeWriteFd.store(sig_pipe[1]);
    struct sigaction sa_new{};
    struct sigaction sa_old_term{};
    struct sigaction sa_old_int{};
    struct sigaction sa_old_hup{};
    sa_new.sa_handler = workerSignalHandlerMac;
    sigemptyset(&sa_new.sa_mask);
    sa_new.sa_flags = 0;
    (void)::sigaction(SIGTERM, &sa_new, &sa_old_term);
    (void)::sigaction(SIGINT, &sa_new, &sa_old_int);
    (void)::sigaction(SIGHUP, &sa_new, &sa_old_hup);

    struct ScopedWorkerSignalAndPipeGuard {
        int* sp = nullptr;
        int* wp = nullptr;
        struct sigaction* old_term = nullptr;
        struct sigaction* old_int = nullptr;
        struct sigaction* old_hup = nullptr;
        ~ScopedWorkerSignalAndPipeGuard() {
            (void)::sigaction(SIGTERM, old_term, nullptr);
            (void)::sigaction(SIGINT, old_int, nullptr);
            (void)::sigaction(SIGHUP, old_hup, nullptr);
            g_workerSigPipeWriteFd.store(-1);
            if (sp) {
                if (sp[0] >= 0) ::close(sp[0]);
                if (sp[1] >= 0) ::close(sp[1]);
            }
            if (wp) {
                if (wp[0] >= 0) ::close(wp[0]);
                if (wp[1] >= 0) ::close(wp[1]);
            }
        }
    } sig_guard{sig_pipe, watch_stop_pipe, &sa_old_term, &sa_old_int, &sa_old_hup};

    ::unlink(sock_path.c_str());
    int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) return 1;
    setFdCloexecMac(listen_fd);
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void)::setsockopt(listen_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        ::close(listen_fd);
        return 1;
    }
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(listen_fd);
        return 1;
    }
    if (::chown(sock_path.c_str(), allowed_uid, allowed_gid) != 0 || ::chmod(sock_path.c_str(), 0600) != 0) {
        ::close(listen_fd);
        ::unlink(sock_path.c_str());
        return 1;
    }

    if (::listen(listen_fd, 1) != 0) {
        ::close(listen_fd);
        ::unlink(sock_path.c_str());
        return 1;
    }

    // 親プロセスからの接続待機（クライアント側 20 秒リトライを十分カバーする 25 秒上限）
    int client_fd = -1;
    const auto accept_deadline = SteadyClock::now() + std::chrono::seconds(25);
    while (SteadyClock::now() < accept_deadline) {
        if (g_workerTerminateRequested != 0) {
            break;
        }
        if (::kill(static_cast<pid_t>(parent_pid), 0) != 0 && errno == ESRCH) {
            ::close(listen_fd);
            removeIpcDirAndKnownFilesMac(dir_path, sock_path);
            return 0;
        }
        pollfd pfds[2]{};
        pfds[0].fd = listen_fd;
        pfds[0].events = POLLIN;
        pfds[1].fd = sig_pipe[0];
        pfds[1].events = POLLIN;
        const int prc = ::poll(pfds, 2, 200);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc > 0 && (pfds[1].revents & POLLIN)) {
            break;
        }
        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd >= 0) {
                setFdCloexecMac(cfd);
#ifdef SO_NOSIGPIPE
                int one = 1;
                (void)::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
                uid_t peer_uid = 0;
                gid_t peer_gid = 0;
                if (::getpeereid(cfd, &peer_uid, &peer_gid) != 0 || peer_uid != allowed_uid) {
                    ::close(cfd);
                    continue;
                }
#ifdef LOCAL_PEERPID
                pid_t peer_pid = 0;
                socklen_t pid_len = sizeof(peer_pid);
                if (::getsockopt(cfd, SOL_LOCAL, LOCAL_PEERPID, &peer_pid, &pid_len) != 0 ||
                    static_cast<uint32_t>(peer_pid) != parent_pid) {
                    ::close(cfd);
                    continue;
                }
#endif
                client_fd = cfd;
                break;
            }
        }
    }

    ::close(listen_fd);
    if (client_fd < 0) {
        removeIpcDirAndKnownFilesMac(dir_path, sock_path);
        return 1;
    }

    // DiskArbitration 自動マウント抑止コントローラを起動（ワーカーおよび root 直接実行で共通使用）
    g_macDaController.ensureStarted();
    auto stopDaThreadCleanly = [&]() {
        g_macDaController.stopCleanly();
    };

    // 親プロセスおよびピア切断・シグナル監視スレッド
    std::atomic<bool> stop_watch{false};
    std::atomic<bool> handling_normal_shutdown{false};
    std::thread watchdog([&]() {
        bool peer_aborted = false;
        auto triggerPeerAbort = [&]() {
            if (handling_normal_shutdown.load()) return;
            peer_aborted = true;
            g_workerPeerDisconnected.store(true);
            const uint8_t b = 1;
            const ssize_t wr = ::write(sig_pipe[1], &b, 1);
            (void)wr;
            (void)::shutdown(client_fd, SHUT_RDWR);
        };

        while (!stop_watch.load()) {
            if (g_workerTerminateRequested != 0) {
                triggerPeerAbort();
                break;
            }
            if (::kill(static_cast<pid_t>(parent_pid), 0) != 0 && errno == ESRCH) {
                triggerPeerAbort();
                break;
            }
            pollfd wpfd[2]{};
            wpfd[0].fd = watch_stop_pipe[0];
            wpfd[0].events = POLLIN;
            wpfd[1].fd = client_fd;
            wpfd[1].events = POLLERR | POLLHUP;
            const int prc = ::poll(wpfd, 2, 250);
            if (stop_watch.load()) {
                break;
            }
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc > 0 && (wpfd[0].revents & POLLIN)) {
                break;
            }
            if (prc > 0 && (wpfd[1].revents & (POLLERR | POLLHUP)) && !handling_normal_shutdown.load()) {
                char peek_b = 0;
                const ssize_t pn = ::recv(client_fd, &peek_b, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    triggerPeerAbort();
                    break;
                }
            }
        }

        // Windows 版と同様に、親GUI終了・切断検知後に8秒経過してもメインスレッドが終了しない場合はフェイルセーフで残留を防止
        if (peer_aborted && !stop_watch.load()) {
            const auto failsafe_deadline = SteadyClock::now() + std::chrono::milliseconds(kWorkerFailsafeExitMs);
            while (!stop_watch.load()) {
                int rem_ms = 0;
                if (!computeRemainingDeadlineMsMac(failsafe_deadline, rem_ms)) {
                    break;
                }
                pollfd spfd{};
                spfd.fd = watch_stop_pipe[0];
                spfd.events = POLLIN;
                const int prc = ::poll(&spfd, 1, rem_ms);
                if (stop_watch.load() || (prc > 0 && (spfd.revents & POLLIN))) {
                    break;
                }
                if (prc < 0 && errno != EINTR) {
                    break;
                }
            }
            if (!stop_watch.load()) {
                tryCloseAllDirectOpenDevicesFailsafeMac();
                removeIpcDirAndKnownFilesMac(dir_path, sock_path);
                ::_exit(0);
            }
        }
    });

    auto stopWatchdogCleanly = [&]() {
        stop_watch.store(true);
        const uint8_t b = 1;
        const ssize_t wr = ::write(watch_stop_pipe[1], &b, 1);
        (void)wr;
        if (watchdog.joinable()) {
            watchdog.join();
        }
    };

    std::map<int, int> open_fds;
    int next_id = 1;
    auto allocateWorkerFdId = [&]() -> int {
        constexpr int kMinId = 1;
        constexpr int kMaxId = std::numeric_limits<int>::max() - 1;
        const size_t max_probes = open_fds.size() + 16;
        for (size_t i = 0; i < max_probes; ++i) {
            if (next_id < kMinId || next_id >= kMaxId) {
                next_id = kMinId;
            }
            const int cand = next_id++;
            if (open_fds.find(cand) == open_fds.end()) {
                return cand;
            }
        }
        throw std::runtime_error(I18n::tr("無効なデバイスハンドルです。"));
    };
    bool worker_wrote_any = false;
    auto closeAllOpenFds = [&]() {
        for (auto& kv : open_fds) {
            if (kv.second >= 0) directCloseDeviceMac(kv.second);
        }
        open_fds.clear();
        closeAllDirectOpenDevicesMac();
    };

    while (!shouldAbortWorkerDeviceIoMac()) {
        uint32_t cmd_raw = 0;
        std::vector<uint8_t> req;
        if (!recvFrame(client_fd, cmd_raw, req, sig_pipe[0])) {
            break;
        }
        const IpcCmd cmd = static_cast<IpcCmd>(cmd_raw);
        if (cmd == IpcCmd::Shutdown) {
            handling_normal_shutdown.store(true);
            closeAllOpenFds();
            clearAllSuppressedAutoMountsMac();
            if (worker_wrote_any) {
                ::sync();
            }
            const auto ack_deadline = SteadyClock::now() + std::chrono::milliseconds(kExitRpcTimeoutMs);
            (void)sendFrame(client_fd, IPC_STATUS_OK, {}, sig_pipe[0], ack_deadline);
            break;
        }

        std::vector<uint8_t> resp;
        uint32_t status = IPC_STATUS_OK;
        try {
            size_t pos = 0;
            switch (cmd) {
            case IpcCmd::Ping:
                appendU32(resp, 1);
                break;

            case IpcCmd::SetLang: {
                uint32_t en = 0;
                if (readU32(req, pos, en)) {
                    I18n::setLanguage(en ? AppLanguage::English : AppLanguage::Japanese);
                }
                break;
            }

            case IpcCmd::GetSystemRootDisks: {
                const auto disks = localGetSystemRootDisksMac();
                appendU32(resp, static_cast<uint32_t>(disks.size()));
                for (const auto& d : disks) appendString(resp, d);
                break;
            }

            case IpcCmd::ProbeRawDeviceSize: {
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                appendU64(resp, directProbeRawDeviceSize(dev));
                break;
            }

            case IpcCmd::UnsuppressAutoMount: {
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                unsuppressAutoMountMac(dev);
                break;
            }

            case IpcCmd::GetDeviceSize: {
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                appendU64(resp, directGetDeviceSize(dev));
                break;
            }

            case IpcCmd::UnmountDevice: {
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                directUnmountDevice(dev);
                break;
            }

            case IpcCmd::EjectDevice: {
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                std::string eerr;
                // ワーカー自身のオープン済みFDで DADiskEject が拒否されないよう自動マウント抑止下で事前にすべて閉じる
                const bool ok = directEjectDevice(dev, &eerr, closeAllOpenFds);
                appendU32(resp, ok ? 1u : 0u);
                appendString(resp, eerr);
                break;
            }

            case IpcCmd::WipeDedicatedRawUsb: {
                worker_wrote_any = true;
                std::string dev;
                uint32_t quick_u = 1;
                if (!readString(req, pos, dev) || !readU32(req, pos, quick_u)) {
                    throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                }
                const int cancel_rfd = sig_pipe[0];
                directWipeDedicatedRawUsb(dev, quick_u != 0, [client_fd, cancel_rfd](int cur, int tot, const std::string& msg) {
                    if (shouldAbortWorkerDeviceIoMac()) return;
                    std::vector<uint8_t> pbuf;
                    appendU32(pbuf, static_cast<uint32_t>(std::max(0, cur)));
                    appendU32(pbuf, static_cast<uint32_t>(std::max(1, tot)));
                    appendString(pbuf, msg);
                    if (!sendFrame(client_fd, IPC_STATUS_PROGRESS, pbuf, cancel_rfd)) {
                        g_workerPeerDisconnected.store(true);
                    }
                });
                break;
            }

            case IpcCmd::OpenReadOnly:
            case IpcCmd::OpenReadWrite: {
                if (cmd == IpcCmd::OpenReadWrite) worker_wrote_any = true;
                std::string dev;
                if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                ScopedAutoMountRollbackGuardMac ipc_open_rollback(dev);
                const int real_fd = (cmd == IpcCmd::OpenReadWrite)
                    ? directOpenReadWrite(dev)
                    : directOpenReadOnly(dev);
                int assigned_id = -1;
                try {
                    assigned_id = allocateWorkerFdId();
                    resp.reserve(resp.size() + 4);
                    open_fds.insert_or_assign(assigned_id, real_fd);
                    appendU32(resp, static_cast<uint32_t>(assigned_id));
                    ipc_open_rollback.commit();
                } catch (...) {
                    if (assigned_id >= 0) {
                        open_fds.erase(assigned_id);
                    }
                    directCloseDeviceMac(real_fd);
                    throw;
                }
                break;
            }

            case IpcCmd::CloseDevice: {
                uint32_t id = 0;
                if (readU32(req, pos, id) && id > 0 &&
                    id <= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
                    auto it = open_fds.find(static_cast<int>(id));
                    if (it != open_fds.end()) {
                        directCloseDeviceMac(it->second);
                        open_fds.erase(it);
                    }
                }
                break;
            }

            case IpcCmd::ReadAt: {
                uint32_t id = 0;
                uint64_t off = 0;
                uint32_t len = 0;
                if (!readU32(req, pos, id) || !readU64(req, pos, off) || !readU32(req, pos, len) || len > kMaxIpcRwChunkBytes) {
                    throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                }
                auto it = open_fds.find(static_cast<int>(id));
                if (it == open_fds.end()) throw std::runtime_error(I18n::tr("無効なデバイスハンドルです。"));
                std::vector<uint8_t> buf(len, 0);
                size_t got = directReadAt(it->second, off, buf.data(), len);
                appendU32(resp, static_cast<uint32_t>(got));
                resp.insert(resp.end(), buf.begin(), buf.begin() + static_cast<ptrdiff_t>(got));
                break;
            }

            case IpcCmd::WriteAllAt: {
                worker_wrote_any = true;
                uint32_t id = 0;
                uint64_t off = 0;
                uint32_t len = 0;
                if (!readU32(req, pos, id) || !readU64(req, pos, off) || !readU32(req, pos, len) ||
                    len > kMaxIpcRwChunkBytes || static_cast<size_t>(len) > req.size() - pos) {
                    throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                }
                auto it = open_fds.find(static_cast<int>(id));
                if (it == open_fds.end()) throw std::runtime_error(I18n::tr("無効なデバイスハンドルです。"));
                directWriteAllAt(it->second, off, req.data() + pos, len);
                break;
            }

            case IpcCmd::FsyncDevice: {
                worker_wrote_any = true;
                uint32_t id = 0;
                if (!readU32(req, pos, id)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                auto it = open_fds.find(static_cast<int>(id));
                if (it != open_fds.end()) {
                    directFsyncDevice(it->second);
                }
                break;
            }

            case IpcCmd::SyncSystem:
                ::sync();
                break;

            default:
                throw std::runtime_error(I18n::tr("未対応のIPCコマンドです。"));
            }
        } catch (const std::exception& ex) {
            if (shouldAbortWorkerDeviceIoMac()) break;
            status = IPC_STATUS_ERR;
            resp.clear();
            appendString(resp, ex.what());
        }

        if (!sendFrame(client_fd, status, resp, sig_pipe[0])) {
            break;
        }
    }

    // デバイスクローズ・抑止解除・DA スレッド停止をすべて完了した後に watchdog を停止する順序を厳守
    closeAllOpenFds();
    clearAllSuppressedAutoMountsMac();
    stopDaThreadCleanly();
    stopWatchdogCleanly();

    ::close(client_fd);
    removeIpcDirAndKnownFilesMac(dir_path, sock_path);
    return 0;
}

namespace {

void appendWorkerSystemRootDisksMac(std::set<std::string>& sys_disks) {
    if (!shouldUseWorkerProxyMac()) return;
    std::vector<uint8_t> req, resp;
    if (sendIpcRequest(IpcCmd::GetSystemRootDisks, req, resp, nullptr)) {
        size_t pos = 0;
        uint32_t cnt = 0;
        if (readU32(resp, pos, cnt) && cnt <= kMaxDriveReserveCount) {
            for (uint32_t i = 0; i < cnt; ++i) {
                std::string s;
                if (!readString(resp, pos, s)) break;
                sys_disks.insert(std::move(s));
            }
        }
    }
}

void ensureNotSystemDiskGuiPrecheckMac(const std::string& device_path, bool require_whole_disk_for_write = false) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidMacWholeDiskWritePath(trimmed)
        : isValidMacDiskPath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string whole = extractWholeDiskName(trimmed);
    if (whole.empty() || DeviceIo::getSystemRootDisks().count(whole) > 0) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
}

int callWorkerOpenDeviceMac(const std::string& device_path, bool writable) {
    ensureNotSystemDiskGuiPrecheckMac(device_path, writable);
    std::vector<uint8_t> req, resp;
    appendString(req, device_path);
    std::string err;
    if (!sendIpcRequest(writable ? IpcCmd::OpenReadWrite : IpcCmd::OpenReadOnly, req, resp, &err)) {
        throw std::runtime_error(err);
    }
    size_t pos = 0;
    uint32_t id = 0;
    if (!readU32(resp, pos, id)) {
        throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
    }
    return static_cast<int>(id);
}

} // namespace

std::set<std::string> DeviceIo::getSystemRootDisks() {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxyMac()) {
        throw std::runtime_error(I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }
    std::set<std::string> sys_disks = localGetSystemRootDisksMac();
    appendWorkerSystemRootDisksMac(sys_disks);
    return sys_disks;
}

std::vector<UsbDriveInfo> DeviceIo::listUsbDrives() {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxyMac()) {
        throw std::runtime_error(I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }
    std::vector<UsbDriveInfo> result;
    const auto sys_disks = getSystemRootDisks();
    const auto disks = enumerateMacWholeDisksNative();
    result.reserve(disks.size());

    for (const auto& d : disks) {
        if (d.whole_name.empty() || sys_disks.count(d.whole_name) > 0) continue;
        if (d.is_apfs_container || d.is_virtual_or_optical) continue;

        const bool is_usb_proto = (d.bus_protocol == "usb" && !d.is_internal);
        const bool is_sd_proto = (d.bus_protocol == "secure digital" && d.is_removable);
        if (!is_usb_proto && !is_sd_proto) continue;

        if (is_usb_proto && (d.is_usb_ufi_floppy || isExcludedMacUsbHddOrSsd(d))) continue;
        if (isLikelyFloppyModel(d.model)) continue;

        uint64_t size_bytes = d.size_bytes;
        if (size_bytes == 0) {
            size_bytes = probeRawDeviceSizeMac("/dev/" + d.whole_name);
        }
        if (size_bytes <= MIN_USB_STORAGE_BYTES) continue;

        const std::string model = d.model.empty() ? (is_sd_proto ? "SD Storage" : "USB Storage") : d.model;
        const std::string size_display = formatSizeDisplay(size_bytes);
        const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, size_bytes / STRIDE_2DD_SIZE));
        const std::string device_id = "/dev/" + d.whole_name;

        UsbDriveInfo uinfo;
        uinfo.device_id = device_id;
        uinfo.size_bytes = size_bytes;
        uinfo.display_name = "[ " + size_display + I18n::tr(" / 最大") + std::to_string(max_slots) +
                             I18n::tr("枚 ] ") + device_id + " (" + model + ")";
        result.push_back(std::move(uinfo));
    }
    return result;
}

std::vector<UsbDriveInfo> DeviceIo::listRealFddDrives() {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxyMac()) {
        throw std::runtime_error(I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }
    std::vector<UsbDriveInfo> result;
    const auto sys_disks = getSystemRootDisks();
    const auto disks = enumerateMacWholeDisksNative();
    result.reserve(disks.size());

    for (const auto& d : disks) {
        if (d.whole_name.empty() || sys_disks.count(d.whole_name) > 0) continue;
        if (d.is_internal || d.is_apfs_container || d.is_virtual_or_optical) continue;
        if (d.bus_protocol != "usb") continue;
        if (!d.is_usb_ufi_floppy && isLikelyCardReaderModel(d.model)) continue;

        uint64_t size_bytes = d.size_bytes;
        if (size_bytes == 0) {
            size_bytes = probeRawDeviceSizeMac("/dev/" + d.whole_name);
        }
        if (size_bytes > MIN_USB_STORAGE_BYTES) continue;

        const bool is_fdd_name = isLikelyFloppyModel(d.model);
        const bool is_small_media = (size_bytes > 0 && size_bytes <= MIN_USB_STORAGE_BYTES);
        if (!is_fdd_name && !d.is_usb_ufi_floppy && !is_small_media) continue;

        std::string size_display;
        if (size_bytes > 0) {
            if (size_bytes % 1024 == 0) {
                size_display = std::to_string(size_bytes / 1024) + "KB";
            } else {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(1) << (static_cast<double>(size_bytes) / 1024.0) << "KB";
                size_display = oss.str();
            }
        } else {
            size_display = I18n::tr("メディア未挿入 / 待機中");
        }

        const std::string model_disp = d.model.empty() ? "USB-FDD" : d.model;
        const std::string device_id = "/dev/" + d.whole_name;

        UsbDriveInfo uinfo;
        uinfo.device_id = device_id;
        uinfo.size_bytes = size_bytes;
        uinfo.display_name = "[ " + size_display + " ] " + device_id + " (" + model_disp + ")";
        result.push_back(std::move(uinfo));
    }
    return result;
}

uint64_t DeviceIo::getDeviceSize(const std::string& device_path) {
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxyMac()) {
            throw std::runtime_error(I18n::tr("管理者I/Oワーカーに接続されていません。"));
        }
        if (!isValidMacDiskPath(device_path)) return 0;
        std::vector<uint8_t> req, resp;
        appendString(req, device_path);
        std::string err;
        if (!sendIpcRequest(IpcCmd::GetDeviceSize, req, resp, &err)) {
            throw std::runtime_error(err);
        }
        size_t pos = 0;
        uint64_t sz = 0;
        if (!readU64(resp, pos, sz)) {
            throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        return sz;
    }
    return directGetDeviceSize(device_path);
}

void DeviceIo::unmountDeviceOnly(const std::string& device_path) {
    ensureNotSystemDiskGuiPrecheckMac(device_path);
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req, resp;
        appendString(req, device_path);
        std::string err;
        if (!sendIpcRequest(IpcCmd::UnmountDevice, req, resp, &err)) {
            throw std::runtime_error(err);
        }
        return;
    }
    directUnmountDevice(device_path);
}

void DeviceIo::releaseTemporaryAutoMountGuard(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty() || !isValidMacDiskPath(trimmed)) {
        return;
    }
    if (shouldUseWorkerProxyMac()) {
        if (t_inWorkerRpc || g_deferCloseSockOnBusyExit.load()) return;
        std::vector<uint8_t> req, resp;
        appendString(req, trimmed);
        (void)sendIpcRequest(IpcCmd::UnsuppressAutoMount, req, resp, nullptr);
        return;
    }
    if (isRoot() || g_isWorkerProcess.load()) {
        unsuppressAutoMountMac(trimmed);
    }
}

bool DeviceIo::ejectDrive(const std::string& device_path, std::string* err_out) {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxyMac()) {
        const std::string trimmed = trimAscii(device_path);
        if (trimmed.empty()) {
            throw std::runtime_error(I18n::tr("対象デバイスパスが空です。"));
        }
        if (!isValidMacDiskPath(trimmed)) {
            throw std::runtime_error(I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
        }
        if (err_out) *err_out = I18n::tr("管理者I/Oワーカーに接続されていません。");
        return false;
    }
    ensureNotSystemDiskGuiPrecheckMac(device_path);
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req, resp;
        appendString(req, device_path);
        std::string ipc_err;
        if (sendIpcRequest(IpcCmd::EjectDevice, req, resp, &ipc_err)) {
            size_t pos = 0;
            uint32_t ok_u = 0;
            std::string eerr;
            if (readU32(resp, pos, ok_u)) {
                (void)readString(resp, pos, eerr);
                if (err_out) *err_out = eerr;
                return ok_u != 0;
            }
        } else {
            if (err_out) *err_out = ipc_err;
            return false;
        }
    }
    return directEjectDevice(device_path, err_out);
}

void DeviceIo::syncSystem() {
    if (shouldUseWorkerProxyMac()) {
        std::vector<uint8_t> req, resp;
        (void)sendIpcRequest(IpcCmd::SyncSystem, req, resp, nullptr);
        return;
    }
    ::sync();
}

int DeviceIo::openDeviceReadOnly(const std::string& device_path) {
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerOpenDeviceMac(device_path, false);
    }
    return directOpenReadOnly(device_path);
}

int DeviceIo::openDeviceReadWrite(const std::string& device_path) {
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerOpenDeviceMac(device_path, true);
    }
    return directOpenReadWrite(device_path);
}

void DeviceIo::closeDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxyMac()) return;
        std::vector<uint8_t> req, resp;
        appendU32(req, static_cast<uint32_t>(fd));
        (void)sendIpcRequest(IpcCmd::CloseDevice, req, resp, nullptr);
        return;
    }
    directCloseDeviceMac(fd);
}

size_t DeviceIo::readAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(std::string(I18n::tr("デバイス読み込みエラー: ")) + std::strerror(EINVAL));
    }
    validateMacIoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        constexpr size_t kMaxChunk = 4ULL * 1024ULL * 1024ULL;
        size_t total = 0;
        while (total < len) {
            uint32_t req_len = static_cast<uint32_t>(std::min<size_t>(len - total, kMaxChunk));
            std::vector<uint8_t> req, resp;
            appendU32(req, static_cast<uint32_t>(fd));
            appendU64(req, offset + total);
            appendU32(req, req_len);
            std::string err;
            if (!sendIpcRequest(IpcCmd::ReadAt, req, resp, &err)) {
                throw std::runtime_error(err);
            }
            size_t pos = 0;
            uint32_t got = 0;
            if (!readU32(resp, pos, got) || got > resp.size() - pos || got > req_len) {
                throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
            }
            if (got == 0) break;
            std::memcpy(dst + total, resp.data() + pos, got);
            total += got;
            if (got < req_len) break;
        }
        return total;
    }
    return directReadAt(fd, offset, dst, len);
}

void DeviceIo::writeAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(std::string(I18n::tr("デバイス書き込みエラー: ")) + std::strerror(EINVAL));
    }
    validateMacIoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        constexpr size_t kMaxChunk = 4ULL * 1024ULL * 1024ULL;
        size_t total = 0;
        while (total < len) {
            size_t chunk_len = std::min<size_t>(len - total, kMaxChunk);
            std::vector<uint8_t> req, resp;
            req.reserve(16 + chunk_len);
            appendU32(req, static_cast<uint32_t>(fd));
            appendU64(req, offset + total);
            appendU32(req, static_cast<uint32_t>(chunk_len));
            req.insert(req.end(), src + total, src + total + chunk_len);
            std::string err;
            if (!sendIpcRequest(IpcCmd::WriteAllAt, req, resp, &err)) {
                throw std::runtime_error(err);
            }
            total += chunk_len;
        }
        return;
    }
    directWriteAllAt(fd, offset, src, len);
}

void DeviceIo::fsyncDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req, resp;
        appendU32(req, static_cast<uint32_t>(fd));
        std::string err;
        if (!sendIpcRequest(IpcCmd::FsyncDevice, req, resp, &err)) {
            throw std::runtime_error(err);
        }
        return;
    }
    directFsyncDevice(fd);
}

void DeviceIo::wipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    if (shouldUseWorkerProxyMac() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckMac(device_path, true);
        std::vector<uint8_t> req, resp;
        appendString(req, device_path);
        appendU32(req, quick_mode ? 1u : 0u);
        std::string err;
        if (!sendIpcRequest(IpcCmd::WipeDedicatedRawUsb, req, resp, &err, progress_cb)) {
            throw std::runtime_error(err);
        }
        return;
    }
    directWipeDedicatedRawUsb(device_path, quick_mode, progress_cb);
}

void DeviceIo::setLastCommittedDrive(const std::string& device_path) {
    g_lastCommittedDrive = device_path;
}

void DeviceIo::releaseDriveOnExit() {
    const bool had_committed = !g_lastCommittedDrive.empty();
    g_lastCommittedDrive.clear();

    // Windows 版と対称に、ワーカー接続時は直後の shutdownElevatedWorker() (IpcCmd::Shutdown) が
    // オープン済みFD解放・DiskArbitration抑止解除・sync を一括実行するため、ここでの二重同期ソケットRPCは行わず、
    // 自プロセス直接保持リソースのみ確実に解放する
    if (g_isWorkerProcess.load() || isRoot()) {
        closeAllDirectOpenDevicesMac();
        clearAllSuppressedAutoMountsMac();
        if (isRoot() && !g_isWorkerProcess.load()) {
            g_macDaController.stopCleanly();
        }
        if (had_committed) {
            ::sync();
        }
    }
}

} // namespace Raw2DDManager
