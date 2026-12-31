#include "DeviceIo.h"
#include "Constants.h"
#include "I18n.h"
#include "Utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>

#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif
#include <sys/types.h>
#include <sys/un.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>
#include <scsi/sg.h>
#include <linux/cdrom.h>
#include <linux/dm-ioctl.h>
#include <linux/fd.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <linux/raid/md_u.h>

extern "C" char** environ;

namespace Raw2HDManager {

namespace {

std::string g_lastCommittedDrive;

bool hasSpinningHddVpdB1AtSysfsLinux(const std::filesystem::path& vpd_b1_path) {
    std::ifstream ifs(vpd_b1_path, std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[8] = {};
    ifs.read(reinterpret_cast<char*>(hdr), 6);
    if (ifs.gcount() < 6) return false;
    if (hdr[1] != 0xB1u) return false;
    const uint16_t page_len = static_cast<uint16_t>((static_cast<uint16_t>(hdr[2]) << 8) | hdr[3]);
    if (page_len < 4u) return false;
    const uint16_t rpm = static_cast<uint16_t>((static_cast<uint16_t>(hdr[4]) << 8) | hdr[5]);
    // SBC-3 VPD 0xB1: 0x0000=未報告, 0x0001=非回転フラッシュ, 0x0401..0xFFFE=物理HDD回転数(RPM)
    return (rpm >= 0x0401u && rpm <= 0xFFFEu);
}

bool isCriticalLinuxMountpoint(const std::string& mp) {
    if (mp.empty()) return false;
    if (mp == "/" || mp == "/boot" || mp == "/boot/efi" || mp == "/home" ||
        mp == "/usr" || mp == "/var" || mp == "/opt" || mp == "/etc" ||
        mp == "/nix" || mp == "/snap" || mp == "[SWAP]" || mp == "/cdrom" || mp == "/isodevice") {
        return true;
    }
    if (mp.rfind("/run/live", 0) == 0 || mp.rfind("/rofs", 0) == 0 || mp.rfind("/boot/", 0) == 0) {
        return true;
    }
    return false;
}

std::string readFirstLineTrimmedLinux(const std::filesystem::path& p) {
    std::ifstream ifs(p);
    if (!ifs) return {};
    std::string line;
    if (!std::getline(ifs, line)) return {};
    return trimAscii(line);
}

// 直挿しSDカード判定: sysfs の device/type が "SD" のみ許可し、基板実装 eMMC ("MMC") や boot/rpmb 領域は厳格除外
bool isLinuxRemovableSdCardAtSysfs(const std::string& dev_name, const std::filesystem::path& sysfs_root) {
    if (dev_name.empty() || dev_name.find("boot") != std::string::npos || dev_name.find("rpmb") != std::string::npos) {
        return false;
    }
    return toLowerAscii(readFirstLineTrimmedLinux(sysfs_root / "class/block" / u8Path(dev_name) / "device/type")) == "sd";
}

// ==============================================================================
// Unix ドメインソケット IPC ヘルパー（通常ユーザーGUI + 特権I/Oワーカー分離用）
// ==============================================================================
enum class IpcCmd : uint32_t {
    Ping = 1,
    SetLang = 2,
    GetSystemRootDisks = 3,
    ListUsbDrives = 4,
    ListRealFddDrives = 5,
    GetDeviceSize = 6,
    UnmountDevice = 7,
    EjectDevice = 8,
    WipeDedicatedRawUsb = 10,
    OpenReadOnly = 11,
    OpenReadWrite = 12,
    CloseDevice = 13,
    ReadAt = 14,
    WriteAllAt = 15,
    FsyncDevice = 16,
    SyncSystem = 17,
    UnsuppressAutoMount = 19,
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
constexpr uint64_t kMaxLinuxFileOffset      = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
constexpr const char* kIpcDirPrefixName     = "raw2hd_ipc_";
constexpr const char* kUdevSuppressPrefix   = "99-raw2hd-suppress-";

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
std::mutex g_linuxOpenFdsMutex;
std::set<int> g_linuxDirectOpenFds;

void registerDirectOpenFdLinux(int fd) {
    if (fd < 0) return;
    std::lock_guard<std::mutex> lk(g_linuxOpenFdsMutex);
    g_linuxDirectOpenFds.insert(fd);
}

void unregisterDirectOpenFdLinux(int fd) noexcept {
    if (fd < 0) return;
    std::lock_guard<std::mutex> lk(g_linuxOpenFdsMutex);
    g_linuxDirectOpenFds.erase(fd);
}

void closeAllDirectOpenDevicesLinux() noexcept {
    std::set<int> copy;
    {
        std::lock_guard<std::mutex> lk(g_linuxOpenFdsMutex);
        copy.swap(g_linuxDirectOpenFds);
    }
    for (int fd : copy) {
        if (fd >= 0) {
            (void)::flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
}

void tryCloseAllDirectOpenDevicesFailsafeLinux() noexcept {
    std::unique_lock<std::mutex> lk(g_linuxOpenFdsMutex, std::try_to_lock);
    if (!lk.owns_lock()) return;
    for (int fd : g_linuxDirectOpenFds) {
        if (fd >= 0) {
            (void)::flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
    g_linuxDirectOpenFds.clear();
}

void workerSignalHandler(int) {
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

bool shouldAbortWorkerDeviceIo() {
    return g_isWorkerProcess.load() &&
           (g_workerTerminateRequested != 0 || g_workerPeerDisconnected.load());
}

bool createCloexecNonblockPipe(int fds[2]) {
    fds[0] = -1;
    fds[1] = -1;
    if (::pipe(fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        const int fd_flags = ::fcntl(fds[i], F_GETFD, 0);
        if (fd_flags >= 0) {
            (void)::fcntl(fds[i], F_SETFD, fd_flags | FD_CLOEXEC);
        }
        const int fl_flags = ::fcntl(fds[i], F_GETFL, 0);
        if (fl_flags >= 0) {
            (void)::fcntl(fds[i], F_SETFL, fl_flags | O_NONBLOCK);
        }
    }
    return true;
}

void setFdCloexec(int fd) {
    if (fd < 0) return;
    const int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void invalidateLinuxCleanPageCacheReadOnly(int fd) noexcept {
    if (fd < 0) return;
#if defined(POSIX_FADV_DONTNEED)
    // 物理ドライブへの書き込みやダーティページ書き戻しを一切伴わず、RAM上の旧クリーンページキャッシュのみを破棄する
    (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
}

void setSocketIoTimeoutsMs(int fd, int timeout_ms) {
    if (fd < 0) return;
    timeval tv{};
    if (timeout_ms > 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    }
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

bool computeRemainingDeadlineMs(const DeadlineOpt& deadline, int& out_ms) {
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
        if (cancel_pipe_fd >= 0 && shouldAbortWorkerDeviceIo()) {
            return false;
        }
        int wait_ms = -1;
        if (!computeRemainingDeadlineMs(deadline, wait_ms)) {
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
                if (!computeRemainingDeadlineMs(deadline, rem_ms)) {
                    if (out_timed_out) *out_timed_out = true;
                    return false;
                }
                setSocketIoTimeoutsMs(fd, rem_ms);
            }
        }
        const ssize_t n = ::send(fd, p + done, len - done, MSG_NOSIGNAL);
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
        if (cancel_pipe_fd >= 0 && shouldAbortWorkerDeviceIo()) {
            return false;
        }
        int wait_ms = -1;
        if (!computeRemainingDeadlineMs(deadline, wait_ms)) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        if (cancel_pipe_fd >= 0 || deadline.has_value()) {
            pollfd pfds[2]{};
            pfds[0].fd = fd;
            pfds[0].events = POLLIN | POLLRDHUP;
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
                if (!computeRemainingDeadlineMs(deadline, rem_ms)) {
                    if (out_timed_out) *out_timed_out = true;
                    return false;
                }
                setSocketIoTimeoutsMs(fd, rem_ms);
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

void cleanupIpcClientFiles() {
    if (!g_ipcSockPath.empty()) {
        ::unlink(g_ipcSockPath.c_str());
        g_ipcSockPath.clear();
    }
    if (!g_ipcDir.empty()) {
        ::rmdir(g_ipcDir.c_str());
        g_ipcDir.clear();
    }
}

void closeClientSockUnlocked(bool reap_worker_nonblocking = false) {
    if (g_clientSock >= 0) {
        const int fd = g_clientSock;
        g_clientSock = -1;
        g_clientSockAtomic.store(-1);
        ::close(fd);
    } else {
        g_clientSockAtomic.store(-1);
    }
    cleanupIpcClientFiles();
    if (reap_worker_nonblocking && g_workerPid > 0) {
        int wstatus = 0;
        if (::waitpid(g_workerPid, &wstatus, WNOHANG) == g_workerPid) {
            g_workerPid = -1;
        }
    }
    g_deferCloseSockOnBusyExit.store(false);
}

bool shouldUseWorkerProxy() {
    if (g_isWorkerProcess.load() || isRoot()) return false;
    if (t_inWorkerRpc) return true;
    if (g_deferCloseSockOnBusyExit.load()) return false;
    std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
    return g_clientSock >= 0 && !g_deferCloseSockOnBusyExit.load();
}

std::vector<uint8_t> callWorkerRpc(IpcCmd cmd, const std::vector<uint8_t>& req, ProgressCallback progress_cb = nullptr) {
    // QApplication::processEvents() 経由の同一スレッド再入時は即座にエラー返却し、自己デッドロックとフレーム混線を防止
    if (t_inWorkerRpc) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。"));
    }

    std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
    if (g_clientSock < 0 || g_deferCloseSockOnBusyExit.load()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }

    struct ScopedRpcReentrancyGuard {
        ScopedRpcReentrancyGuard() { t_inWorkerRpc = true; }
        ~ScopedRpcReentrancyGuard() {
            t_inWorkerRpc = false;
            if (g_deferCloseSockOnBusyExit.load()) {
                closeClientSockUnlocked(true);
            }
        }
    } reentrancy_guard;

    if (!sendFrame(g_clientSock, static_cast<uint32_t>(cmd), req)) {
        closeClientSockUnlocked(true);
        throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーへのコマンド送信に失敗しました（接続切断）。"));
    }
    while (true) {
        uint32_t status = 0;
        std::vector<uint8_t> resp;
        if (!recvFrame(g_clientSock, status, resp)) {
            closeClientSockUnlocked(true);
            throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。"));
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
                closeClientSockUnlocked(true);
                throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーからの応答受信に失敗しました（接続切断）。"));
            }
            continue;
        }
        if (status == IPC_STATUS_OK) {
            return resp;
        }
        size_t pos = 0;
        std::string emsg;
        if (!readString(resp, pos, emsg) || emsg.empty()) {
            emsg = Raw2HDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        }
        throw std::runtime_error(emsg);
    }
}

void closeAllFdsFrom3AsyncSafe(long max_fd_hint) noexcept {
#if defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3u, ~0u, 0u) == 0) {
        return;
    }
#elif defined(__NR_close_range)
    if (::syscall(__NR_close_range, 3u, ~0u, 0u) == 0) {
        return;
    }
#endif
    const int limit = (max_fd_hint > 3 && max_fd_hint <= 65536) ? static_cast<int>(max_fd_hint) : 4096;
    for (int fd = 3; fd < limit; ++fd) {
        ::close(fd);
    }
}

std::string getExecutablePathLinux();

std::string normalizeDirTokenLinux(std::string p) {
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

void registerBundledDirVariantsLinux(const std::string& raw_dir, std::set<std::string>& out_set) {
    const std::string norm = normalizeDirTokenLinux(trimAscii(raw_dir));
    if (norm.empty() || norm == "/") return;
    out_set.insert(norm);
    std::error_code ec;
    const auto canon = std::filesystem::canonical(u8Path(norm), ec);
    if (!ec && !canon.empty()) {
        const std::string c_str = normalizeDirTokenLinux(pathToUtf8(canon));
        if (!c_str.empty() && c_str != "/") {
            out_set.insert(c_str);
        }
    }
}

std::string filterColonPathListLinux(const std::string& raw_list, const std::set<std::string>& strip_set) {
    if (raw_list.empty()) return {};
    std::string out;
    size_t pos = 0;
    while (pos <= raw_list.size()) {
        const size_t colon = raw_list.find(':', pos);
        const std::string seg = (colon == std::string::npos)
            ? raw_list.substr(pos)
            : raw_list.substr(pos, colon - pos);
        const std::string norm = normalizeDirTokenLinux(seg);
        if (!norm.empty()) {
            bool should_strip = (strip_set.count(norm) > 0);
            if (!should_strip && !strip_set.empty()) {
                std::error_code ec;
                const auto canon = std::filesystem::canonical(u8Path(norm), ec);
                if (!ec && !canon.empty()) {
                    should_strip = (strip_set.count(normalizeDirTokenLinux(pathToUtf8(canon))) > 0);
                }
            }
            if (!should_strip) {
                if (!out.empty()) out.push_back(':');
                out += seg;
            }
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return out;
}

// ポータブル版が同梱する共有ライブラリ / Qt6 プラグイン群が特権昇格コマンド (pkexec / sudo) に
// 継承されて ABI 衝突を起こすのを防ぐため、fork 前に同梱 lib / plugins パスを除去した環境変数配列を構築する
std::vector<std::string> buildSanitizedHostCommandEnvLinux() {
    std::set<std::string> strip_lib_dirs;
    std::set<std::string> strip_plugin_dirs;

    if (const char* env_lib = std::getenv("RAW2HD_BUNDLED_LIB_DIR")) {
        registerBundledDirVariantsLinux(env_lib, strip_lib_dirs);
    }
    if (const char* env_plug = std::getenv("RAW2HD_BUNDLED_PLUGIN_DIR")) {
        registerBundledDirVariantsLinux(env_plug, strip_plugin_dirs);
    }
    const std::string exe_p = getExecutablePathLinux();
    if (!exe_p.empty()) {
        const auto exe_dir = u8Path(exe_p).parent_path();
        if (!exe_dir.empty()) {
            registerBundledDirVariantsLinux(pathToUtf8(exe_dir / "lib"), strip_lib_dirs);
            registerBundledDirVariantsLinux(pathToUtf8(exe_dir / "plugins"), strip_plugin_dirs);
        }
    }

    std::vector<std::string> env_out;
    if (!::environ) return env_out;
    for (char** ep = ::environ; *ep != nullptr; ++ep) {
        const std::string entry(*ep);
        if (entry.rfind("RAW2HD_BUNDLED_LIB_DIR=", 0) == 0 ||
            entry.rfind("RAW2HD_BUNDLED_PLUGIN_DIR=", 0) == 0 ||
            entry.rfind("QT_QPA_PLATFORM_PLUGIN_PATH=", 0) == 0) {
            continue;
        }
        if (entry.rfind("LD_LIBRARY_PATH=", 0) == 0) {
            const std::string filtered = filterColonPathListLinux(entry.substr(16), strip_lib_dirs);
            if (!filtered.empty()) {
                env_out.push_back("LD_LIBRARY_PATH=" + filtered);
            }
            continue;
        }
        if (entry.rfind("QT_PLUGIN_PATH=", 0) == 0) {
            const std::string filtered = filterColonPathListLinux(entry.substr(15), strip_plugin_dirs);
            if (!filtered.empty()) {
                env_out.push_back("QT_PLUGIN_PATH=" + filtered);
            }
            continue;
        }
        env_out.push_back(entry);
    }
    return env_out;
}

// ==============================================================================
// /proc/swaps・/proc/self/mountinfo・sysfs 照合および直接物理I/O実装
// ==============================================================================
std::string readSymlinkDynamicLinux(const char* link_path, size_t initial_cap = 4096) {
    if (!link_path || link_path[0] == '\0') return {};
    const size_t start_cap = std::clamp<size_t>(initial_cap, 16, 65536);
    std::vector<char> buf(start_cap, '\0');
    while (buf.size() <= 65536) {
        const ssize_t n = ::readlink(link_path, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return {};
        }
        if (n == 0) {
            return {};
        }
        if (static_cast<size_t>(n) < buf.size()) {
            return std::string(buf.data(), static_cast<size_t>(n));
        }
        if (buf.size() >= 65536) {
            break;
        }
        buf.assign(std::min<size_t>(buf.size() * 2, 65536), '\0');
    }
    return {};
}

std::string stripDeletedProcSuffixLinux(std::string s) {
    static constexpr const char* kDeletedSuffix = " (deleted)";
    constexpr size_t kDeletedLen = 10;
    if (s.size() > kDeletedLen &&
        s.compare(s.size() - kDeletedLen, kDeletedLen, kDeletedSuffix) == 0) {
        s.resize(s.size() - kDeletedLen);
    }
    return s;
}

std::string getExecutablePathLinux() {
    return stripDeletedProcSuffixLinux(readSymlinkDynamicLinux("/proc/self/exe"));
}

std::string unescapeLinuxProcOctal(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size() &&
            raw[i + 1] >= '0' && raw[i + 1] <= '3' &&
            raw[i + 2] >= '0' && raw[i + 2] <= '7' &&
            raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            const unsigned int val =
                (static_cast<unsigned int>(raw[i + 1] - '0') << 6) |
                (static_cast<unsigned int>(raw[i + 2] - '0') << 3) |
                static_cast<unsigned int>(raw[i + 3] - '0');
            out.push_back(static_cast<char>(val));
            i += 3;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

std::vector<std::string> splitLinuxAsciiWhitespace(const std::string& line) {
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) {
            ++i;
        }
        if (i >= line.size()) break;
        const size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
            ++i;
        }
        toks.push_back(line.substr(start, i - start));
    }
    return toks;
}

struct LinuxMountInfoEntry {
    unsigned int maj = 0;
    unsigned int min = 0;
    bool has_dev_num = false;
    std::string mount_point;
    std::string fstype;
    std::string mount_source;
};

bool parseMajorMinorPairLinux(const std::string& token, unsigned int& out_maj, unsigned int& out_min) {
    const size_t colon = token.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= token.size()) {
        return false;
    }
    const std::string a = token.substr(0, colon);
    const std::string b = token.substr(colon + 1);
    for (char c : a) if (c < '0' || c > '9') return false;
    for (char c : b) if (c < '0' || c > '9') return false;
    try {
        out_maj = static_cast<unsigned int>(std::stoul(a));
        out_min = static_cast<unsigned int>(std::stoul(b));
        return true;
    } catch (...) {
        return false;
    }
}

std::string normalizeLinuxMountPath(std::string p) {
    while (p.size() > 1 && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

std::vector<LinuxMountInfoEntry> parseLinuxMountInfoFile(const std::string& mountinfo_path) {
    std::vector<LinuxMountInfoEntry> entries;
    std::ifstream ifs(u8Path(mountinfo_path));
    if (!ifs) return entries;

    std::string line;
    while (std::getline(ifs, line)) {
        const auto toks = splitLinuxAsciiWhitespace(line);
        if (toks.size() < 7) continue;

        size_t dash_idx = std::string::npos;
        for (size_t i = 6; i < toks.size(); ++i) {
            if (toks[i] == "-") {
                dash_idx = i;
                break;
            }
        }
        if (dash_idx == std::string::npos || dash_idx + 2 >= toks.size()) {
            continue;
        }

        LinuxMountInfoEntry ent;
        ent.has_dev_num = parseMajorMinorPairLinux(toks[2], ent.maj, ent.min);
        ent.mount_point = normalizeLinuxMountPath(unescapeLinuxProcOctal(toks[4]));
        ent.fstype = toks[dash_idx + 1];
        ent.mount_source = unescapeLinuxProcOctal(toks[dash_idx + 2]);
        entries.push_back(std::move(ent));
    }
    return entries;
}

const LinuxMountInfoEntry* findBestMountForPathLinux(
    const std::vector<LinuxMountInfoEntry>& mounts,
    const std::string& target_path
) {
    if (target_path.empty() || target_path[0] != '/') {
        return nullptr;
    }
    const std::string norm = normalizeLinuxMountPath(target_path);
    const LinuxMountInfoEntry* best = nullptr;
    size_t best_len = 0;

    for (const auto& m : mounts) {
        if (m.mount_point.empty() || m.mount_point[0] != '/') continue;
        bool matches = false;
        if (m.mount_point == "/") {
            matches = true;
        } else if (norm == m.mount_point) {
            matches = true;
        } else if (norm.size() > m.mount_point.size() &&
                   norm.compare(0, m.mount_point.size(), m.mount_point) == 0 &&
                   norm[m.mount_point.size()] == '/') {
            matches = true;
        }
        if (matches && (best == nullptr || m.mount_point.size() >= best_len)) {
            best = &m;
            best_len = m.mount_point.size();
        }
    }
    return best;
}

void collectSysfsSlavesWithLoopSupport(
    const std::filesystem::path& block_dir,
    int depth,
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxMountInfoEntry>& mounts,
    std::set<std::string>& sys_disks
);

void protectMountEntryBackingDisksLinux(
    const LinuxMountInfoEntry& m,
    int depth,
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxMountInfoEntry>& mounts,
    std::set<std::string>& sys_disks
) {
    if (depth > 6) return;
    namespace fs = std::filesystem;
    if (m.has_dev_num && m.maj != 0) {
        const std::string maj_min = std::to_string(m.maj) + ":" + std::to_string(m.min);
        collectSysfsSlavesWithLoopSupport(sysfs_root / "dev/block" / u8Path(maj_min), depth + 1, sysfs_root, mounts, sys_disks);
    }
    std::string source_kname;
    if (m.mount_source.rfind("/dev/", 0) == 0) {
        struct stat st{};
        if (::stat(m.mount_source.c_str(), &st) == 0 && S_ISBLK(st.st_mode)) {
            const std::string maj_min = std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
            collectSysfsSlavesWithLoopSupport(sysfs_root / "dev/block" / u8Path(maj_min), depth + 1, sysfs_root, mounts, sys_disks);
        }
        std::error_code ec;
        fs::path canon = fs::canonical(u8Path(m.mount_source), ec);
        source_kname = pathToUtf8((!ec ? canon : u8Path(m.mount_source)).filename());
        if (!source_kname.empty()) {
            sys_disks.insert(source_kname);
            collectSysfsSlavesWithLoopSupport(sysfs_root / "class/block" / u8Path(source_kname), depth + 1, sysfs_root, mounts, sys_disks);
        }
    }

    // Btrfs マルチデバイス構成: mountinfo の mount_source には代表1デバイスしか現れないため /sys/fs/btrfs/*/devices から全構成ディスクを追跡
    if (toLowerAscii(m.fstype) == "btrfs") {
        std::error_code ec;
        const fs::path btrfs_root = sysfs_root / "fs/btrfs";
        if (fs::is_directory(btrfs_root, ec)) {
            for (const auto& uuid_ent : fs::directory_iterator(btrfs_root, ec)) {
                if (ec) break;
                const std::string uuid_name = pathToUtf8(uuid_ent.path().filename());
                if (uuid_name.empty() || uuid_name == "features") continue;
                const fs::path devs_dir = uuid_ent.path() / "devices";
                std::error_code dec;
                if (!fs::is_directory(devs_dir, dec)) continue;

                const bool matches_pool = source_kname.empty() || fs::exists(devs_dir / u8Path(source_kname), dec);
                if (!matches_pool) continue;

                for (const auto& dev_ent : fs::directory_iterator(devs_dir, dec)) {
                    if (dec) break;
                    const std::string member_kname = pathToUtf8(dev_ent.path().filename());
                    if (!member_kname.empty()) {
                        sys_disks.insert(member_kname);
                        collectSysfsSlavesWithLoopSupport(
                            sysfs_root / "class/block" / u8Path(member_kname),
                            depth + 1,
                            sysfs_root,
                            mounts,
                            sys_disks
                        );
                    }
                }
            }
        }
    }
}

void collectSysfsSlavesWithLoopSupport(
    const std::filesystem::path& block_dir,
    int depth,
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxMountInfoEntry>& mounts,
    std::set<std::string>& sys_disks
) {
    if (depth > 8) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(block_dir, ec)) return;
    fs::path canon = fs::canonical(block_dir, ec);
    if (ec) return;

    const std::string dev_name = pathToUtf8(canon.filename());
    if (!dev_name.empty()) {
        sys_disks.insert(dev_name);
    }

    const fs::path parent = canon.parent_path();
    if (fs::exists(canon / "partition", ec) || pathToUtf8(parent.parent_path().filename()) == "block") {
        const std::string parent_disk = pathToUtf8(parent.filename());
        if (!parent_disk.empty()) {
            sys_disks.insert(parent_disk);
        }
        const fs::path parent_slaves = parent / "slaves";
        if (fs::is_directory(parent_slaves, ec)) {
            for (const auto& ent : fs::directory_iterator(parent_slaves, ec)) {
                collectSysfsSlavesWithLoopSupport(ent.path(), depth + 1, sysfs_root, mounts, sys_disks);
            }
        }
    }

    const fs::path loop_backing = canon / "loop/backing_file";
    if (fs::is_regular_file(loop_backing, ec)) {
        std::ifstream lifs(loop_backing);
        std::string bfile;
        if (lifs && std::getline(lifs, bfile)) {
            while (!bfile.empty() && (bfile.back() == '\r' || bfile.back() == '\n')) {
                bfile.pop_back();
            }
            bfile = stripDeletedProcSuffixLinux(std::move(bfile));
            if (const auto* mp = findBestMountForPathLinux(mounts, bfile)) {
                protectMountEntryBackingDisksLinux(*mp, depth + 1, sysfs_root, mounts, sys_disks);
            }
        }
    }

    const fs::path slaves_dir = canon / "slaves";
    if (fs::is_directory(slaves_dir, ec)) {
        for (const auto& ent : fs::directory_iterator(slaves_dir, ec)) {
            collectSysfsSlavesWithLoopSupport(ent.path(), depth + 1, sysfs_root, mounts, sys_disks);
        }
    }
}

void protectArbitraryPathOnLinux(
    const std::string& raw_path,
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxMountInfoEntry>& mounts,
    std::set<std::string>& sys_disks,
    bool allow_host_stat = true
) {
    if (raw_path.empty() || raw_path[0] != '/') return;
    namespace fs = std::filesystem;

    if (raw_path.rfind("/dev/", 0) == 0) {
        if (allow_host_stat) {
            struct stat st{};
            if (::stat(raw_path.c_str(), &st) == 0 && S_ISBLK(st.st_mode)) {
                const std::string maj_min = std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
                collectSysfsSlavesWithLoopSupport(sysfs_root / "dev/block" / u8Path(maj_min), 0, sysfs_root, mounts, sys_disks);
            }
        }
        std::error_code ec;
        fs::path resolved = allow_host_stat ? fs::canonical(u8Path(raw_path), ec) : u8Path(raw_path);
        if (ec) resolved = u8Path(raw_path);
        const std::string kname = pathToUtf8(resolved.filename());
        if (!kname.empty()) {
            if (fs::exists(sysfs_root / "class/block" / u8Path(kname), ec)) {
                collectSysfsSlavesWithLoopSupport(sysfs_root / "class/block" / u8Path(kname), 0, sysfs_root, mounts, sys_disks);
            } else {
                sys_disks.insert(kname);
            }
        }
        return;
    }

    if (allow_host_stat) {
        struct stat st{};
        if (::stat(raw_path.c_str(), &st) == 0) {
            if (S_ISBLK(st.st_mode)) {
                const std::string maj_min = std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
                collectSysfsSlavesWithLoopSupport(sysfs_root / "dev/block" / u8Path(maj_min), 0, sysfs_root, mounts, sys_disks);
                return;
            }
            const unsigned int d_maj = major(st.st_dev);
            const unsigned int d_min = minor(st.st_dev);
            if (d_maj != 0) {
                const std::string maj_min = std::to_string(d_maj) + ":" + std::to_string(d_min);
                collectSysfsSlavesWithLoopSupport(sysfs_root / "dev/block" / u8Path(maj_min), 0, sysfs_root, mounts, sys_disks);
            }
            for (const auto& m : mounts) {
                if (m.has_dev_num && m.maj == d_maj && m.min == d_min) {
                    protectMountEntryBackingDisksLinux(m, 0, sysfs_root, mounts, sys_disks);
                }
            }
        }
    }

    if (const auto* mp = findBestMountForPathLinux(mounts, raw_path)) {
        protectMountEntryBackingDisksLinux(*mp, 0, sysfs_root, mounts, sys_disks);
    }
}

void scanProcSwapsAndMountInfoLinux(
    const std::string& swaps_path,
    const std::string& mountinfo_path,
    const std::filesystem::path& sysfs_root,
    std::set<std::string>& sys_disks,
    bool allow_host_stat = true
) {
    const auto mounts = parseLinuxMountInfoFile(mountinfo_path);

    // /proc/self/mountinfo 上の重要システムマウントポイントも直接保護
    for (const auto& m : mounts) {
        if (isCriticalLinuxMountpoint(m.mount_point)) {
            protectMountEntryBackingDisksLinux(m, 0, sysfs_root, mounts, sys_disks);
        }
    }

    std::ifstream sifs(u8Path(swaps_path));
    if (!sifs) return;

    std::string line;
    bool first_line = true;
    while (std::getline(sifs, line)) {
        const auto toks = splitLinuxAsciiWhitespace(line);
        if (toks.empty()) continue;
        if (first_line) {
            first_line = false;
            if (toks[0] == "Filename") {
                continue;
            }
        }

        const std::string unescaped = unescapeLinuxProcOctal(toks[0]);
        if (unescaped.empty() || unescaped[0] != '/') {
            continue;
        }

        protectArbitraryPathOnLinux(unescaped, sysfs_root, mounts, sys_disks, allow_host_stat);

        const std::string stripped = stripDeletedProcSuffixLinux(unescaped);
        if (stripped != unescaped) {
            protectArbitraryPathOnLinux(stripped, sysfs_root, mounts, sys_disks, allow_host_stat);
        }
    }
}

void collectBasePhysicalDisksForSysfsNodeLinux(
    const std::filesystem::path& block_dir,
    int depth,
    std::set<std::string>& out_base_disks
);

// 複数物理ディスクに跨がる LVM VG / MD RAID / dm 仮想ボリュームおよびマルチデバイス Btrfs 構成ディスクを保護集合へ登録
void protectMultiDiskAggregatesAtSysfsLinux(
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxMountInfoEntry>& mounts,
    std::set<std::string>& sys_disks
) {
    namespace fs = std::filesystem;
    std::error_code ec_dir;
    const fs::path cls_blk = sysfs_root / "class/block";
    std::map<std::string, std::set<std::string>> vg_uuid_to_base_disks;

    if (fs::is_directory(cls_blk, ec_dir)) {
        std::error_code ec_it;
        for (const auto& ent : fs::directory_iterator(cls_blk, ec_it)) {
            if (ec_it) break;
            std::error_code ec;
            const fs::path canon = fs::canonical(ent.path(), ec);
            if (ec || canon.empty()) continue;

            const std::string kname = pathToUtf8(canon.filename());
            const bool is_dm = fs::is_directory(canon / "dm", ec);
            ec.clear();
            const bool is_md = !is_dm && (kname.rfind("md", 0) == 0 || fs::is_directory(canon / "md", ec));
            if (!is_dm && !is_md) {
                continue;
            }

            std::set<std::string> base_disks;
            collectBasePhysicalDisksForSysfsNodeLinux(canon, 0, base_disks);
            if (base_disks.size() > 1) {
                if (!kname.empty()) sys_disks.insert(kname);
                for (const auto& bd : base_disks) {
                    sys_disks.insert(bd);
                }
            }
            if (is_dm) {
                const std::string uuid = readFirstLineTrimmedLinux(canon / "dm/uuid");
                if (uuid.rfind("LVM-", 0) == 0 && uuid.size() >= 36) {
                    const std::string vg_uuid = uuid.substr(4, 32);
                    vg_uuid_to_base_disks[vg_uuid].insert(base_disks.begin(), base_disks.end());
                }
            }
        }
    }

    for (const auto& [vg_uuid, disks_set] : vg_uuid_to_base_disks) {
        (void)vg_uuid;
        if (disks_set.size() > 1) {
            for (const auto& bd : disks_set) {
                sys_disks.insert(bd);
            }
        }
    }

    ec_dir.clear();
    const fs::path btrfs_root = sysfs_root / "fs/btrfs";
    if (fs::is_directory(btrfs_root, ec_dir)) {
        std::error_code ec_bit;
        for (const auto& uuid_ent : fs::directory_iterator(btrfs_root, ec_bit)) {
            if (ec_bit) break;
            const std::string uuid_name = pathToUtf8(uuid_ent.path().filename());
            if (uuid_name.empty() || uuid_name == "features") continue;

            const fs::path devs_dir = uuid_ent.path() / "devices";
            std::error_code dec;
            if (!fs::is_directory(devs_dir, dec)) continue;

            std::set<std::string> pool_base_disks;
            std::vector<std::string> member_knames;
            for (const auto& dev_ent : fs::directory_iterator(devs_dir, dec)) {
                if (dec) break;
                const std::string mk = pathToUtf8(dev_ent.path().filename());
                if (!mk.empty()) {
                    member_knames.push_back(mk);
                }
                collectBasePhysicalDisksForSysfsNodeLinux(dev_ent.path(), 0, pool_base_disks);
            }
            if (pool_base_disks.size() > 1) {
                for (const auto& bd : pool_base_disks) {
                    sys_disks.insert(bd);
                }
                for (const auto& mk : member_knames) {
                    sys_disks.insert(mk);
                    collectSysfsSlavesWithLoopSupport(
                        sysfs_root / "class/block" / u8Path(mk), 0, sysfs_root, mounts, sys_disks
                    );
                }
            }
        }
    }
}

std::set<std::string> localGetSystemRootDisks() {
    std::set<std::string> sys_disks;
    const auto sysfs_root = u8Path("/sys");
    const auto mounts = parseLinuxMountInfoFile("/proc/self/mountinfo");

    // "/", 一時領域, および起動中バイナリ配置先ディスクを mountinfo + sysfs (slaves / loop / Btrfs 構成要素) から直接遡及保護
    for (const char* crit_path : {"/", "/tmp", "/var/tmp"}) {
        protectArbitraryPathOnLinux(crit_path, sysfs_root, mounts, sys_disks, true);
    }
    const std::string exe_path = getExecutablePathLinux();
    if (!exe_path.empty()) {
        protectArbitraryPathOnLinux(exe_path, sysfs_root, mounts, sys_disks, true);
    }

    // /proc/self/mountinfo の全重要マウントポイント・/proc/swaps・複数ディスク跨ぎ VG/RAID/Btrfs の直接走査保護
    scanProcSwapsAndMountInfoLinux("/proc/swaps", "/proc/self/mountinfo", sysfs_root, sys_disks, true);
    protectMultiDiskAggregatesAtSysfsLinux(sysfs_root, mounts, sys_disks);
    return sys_disks;
}

bool isValidLinuxRawDevicePath(const std::string& device_path) {
    const std::string s = trimAscii(device_path);
    if (s.size() < 6 || s.rfind("/dev/", 0) != 0 || s.back() == '/') {
        return false;
    }
    if (s.find("..") != std::string::npos) {
        return false;
    }
    static const char* const kBlockedDevSubdirs[] = {
        "/dev/shm/", "/dev/pts/", "/dev/fd/", "/dev/mqueue/", "/dev/proc/", "/dev/sys/"
    };
    for (const char* sub : kBlockedDevSubdirs) {
        if (s.rfind(sub, 0) == 0) {
            return false;
        }
    }
    for (unsigned char uc : s) {
        if (uc < 0x20u || uc == 0x7Fu) {
            return false;
        }
    }
    return true;
}

bool isExcludedVirtualOrNonDiskKnameLinux(const std::string& kname) {
    if (kname.empty()) return true;
    static const char* const kBlockedPrefixes[] = {
        "loop", "ram", "zram", "dm-", "md", "sr", "scd", "pktcdvd", "nbd", "drbd", "rbd", "mtdblock"
    };
    for (const char* pfx : kBlockedPrefixes) {
        if (kname.rfind(pfx, 0) == 0) {
            return true;
        }
    }
    return false;
}

// 書き込み・消去専用ホワイトリスト：Windows 版 isValidWinRawWriteDiskPath と対称に、
// レガシーFDD (/dev/fd*)・光学ドライブ・仮想デバイス・パーティション単体を拒否し、物理ホールディスクのみ許可する
bool isValidLinuxRawWriteDiskPathAtSysfs(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root,
    bool verify_dev_blk_stat = true
) {
    if (!isValidLinuxRawDevicePath(device_path)) {
        return false;
    }
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.rfind("/dev/mapper/", 0) == 0 || trimmed.rfind("/dev/fd/", 0) == 0) {
        return false;
    }
    if (verify_dev_blk_stat) {
        struct stat st{};
        if (::stat(trimmed.c_str(), &st) == 0 && !S_ISBLK(st.st_mode)) {
            return false;
        }
    }

    std::error_code ec_dev;
    const auto canon_dev = verify_dev_blk_stat ? std::filesystem::canonical(u8Path(trimmed), ec_dev) : u8Path(trimmed);
    const std::string kname = pathToUtf8((!ec_dev && !canon_dev.empty() ? canon_dev : u8Path(trimmed)).filename());
    if (kname.empty() || kname.rfind("fd", 0) == 0 || isExcludedVirtualOrNonDiskKnameLinux(kname)) {
        return false;
    }
    if (kname.find("boot") != std::string::npos || kname.find("rpmb") != std::string::npos) {
        return false;
    }

    const auto sys_blk = sysfs_root / "class/block" / u8Path(kname);
    std::error_code ec_ex;
    if (std::filesystem::exists(sys_blk, ec_ex) && !ec_ex) {
        std::error_code ec_cb, ec_pt;
        const auto canon_blk = std::filesystem::canonical(sys_blk, ec_cb);
        const auto& check_blk = (!ec_cb && !canon_blk.empty()) ? canon_blk : sys_blk;
        if (std::filesystem::exists(check_blk / "partition", ec_pt) && !ec_pt) {
            return false;
        }
    }
    return true;
}

bool isDeviceInSystemDiskSetAtSysfsLinux(
    const std::string& device_path,
    const std::set<std::string>& sys_disks,
    const std::filesystem::path& sysfs_root,
    bool resolve_dev_canonical = true
) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) return false;
    if (sys_disks.count(trimmed) > 0) return true;

    const std::string base = pathToUtf8(u8Path(trimmed).filename());
    if (!base.empty() && (sys_disks.count(base) > 0 || sys_disks.count("/dev/" + base) > 0)) {
        return true;
    }

    std::error_code ec;
    const auto canon = resolve_dev_canonical ? std::filesystem::canonical(u8Path(trimmed), ec) : u8Path(trimmed);
    const std::string canon_base = (!ec && !canon.empty()) ? pathToUtf8(canon.filename()) : base;
    if (!canon_base.empty()) {
        if (sys_disks.count(canon_base) > 0 || sys_disks.count("/dev/" + canon_base) > 0) {
            return true;
        }
        std::set<std::string> target_lineage;
        collectSysfsSlavesWithLoopSupport(sysfs_root / "class/block" / u8Path(canon_base), 0, sysfs_root, {}, target_lineage);
        for (const auto& anc : target_lineage) {
            if (sys_disks.count(anc) > 0 || sys_disks.count("/dev/" + anc) > 0) {
                return true;
            }
        }
    }
    return false;
}

bool isDeviceInSystemDiskSetLinux(const std::string& device_path, const std::set<std::string>& sys_disks) {
    return isDeviceInSystemDiskSetAtSysfsLinux(device_path, sys_disks, u8Path("/sys"), true);
}

void ensureAllowedLinuxWriteTargetAtSysfsOrThrow(
    const std::string& trimmed_device_path,
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root
);

void ensureNotSystemDiskLinux(const std::string& device_path, bool require_whole_disk_for_write = false) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidLinuxRawWriteDiskPathAtSysfs(trimmed, u8Path("/sys"), true)
        : isValidLinuxRawDevicePath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    struct stat st{};
    if (::stat(trimmed.c_str(), &st) == 0 && !S_ISBLK(st.st_mode)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    if (isDeviceInSystemDiskSetLinux(trimmed, localGetSystemRootDisks())) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? Raw2HDManager::I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : Raw2HDManager::I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
    if (require_whole_disk_for_write) {
        ensureAllowedLinuxWriteTargetAtSysfsOrThrow(trimmed, u8Path("/sys"), u8Path("/dev"));
    }
}

uint64_t queryOpenFdSizeBytesLinux(int fd) {
    if (fd < 0) return 0;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode)) {
        return 0;
    }
    for (int io_try = 0; io_try < 3; ++io_try) {
        uint64_t bytes = 0;
        if (::ioctl(fd, BLKGETSIZE64, &bytes) == 0) {
            if (bytes > 0) {
                return bytes;
            }
            break;
        }
        const int io_err = errno;
        if (io_err == EINTR || io_err == EBUSY || io_err == EAGAIN) {
            if (io_try + 1 < 3) {
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            continue;
        }
        break;
    }
    return 0;
}

struct LinuxSysfsWholeDiskRecord {
    std::string kname;
    std::string model;
    uint64_t size_bytes = 0;
    bool is_removable = false;
    bool is_usb_bus = false;
    bool is_sd_card = false;
    bool is_ufi_floppy = false;
    bool is_usb_hdd_or_ssd = false;
};

// /sys/block および /sys/class/block を直接走査してホールディスク属性を収集（外部 lsblk プロセス・JSONパーサ非依存）
std::vector<LinuxSysfsWholeDiskRecord> enumerateLinuxSysfsWholeDisksAt(
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root,
    bool require_dev_node_exists,
    const std::string& only_kname = std::string()
) {
    namespace fs = std::filesystem;
    std::vector<LinuxSysfsWholeDiskRecord> out;
    std::error_code ec_dir;

    fs::path block_dir = sysfs_root / "block";
    if (!fs::is_directory(block_dir, ec_dir)) {
        ec_dir.clear();
        block_dir = sysfs_root / "class/block";
        if (!fs::is_directory(block_dir, ec_dir)) {
            return out;
        }
    }

    std::vector<std::string> knames;
    if (!only_kname.empty()) {
        if (only_kname[0] != '.' &&
            only_kname.find('/') == std::string::npos) {
            std::error_code ec_one;
            if (fs::exists(block_dir / u8Path(only_kname), ec_one) && !ec_one) {
                knames.push_back(only_kname);
            } else {
                ec_one.clear();
                const fs::path alt_dir = sysfs_root / "class/block";
                if (fs::exists(alt_dir / u8Path(only_kname), ec_one) && !ec_one) {
                    block_dir = alt_dir;
                    knames.push_back(only_kname);
                }
            }
        }
    } else {
        std::error_code ec_it;
        for (const auto& ent : fs::directory_iterator(block_dir, ec_it)) {
            if (ec_it) break;
            const std::string name = pathToUtf8(ent.path().filename());
            if (!name.empty() && name[0] != '.') {
                knames.push_back(name);
            }
        }
        std::sort(knames.begin(), knames.end());
    }

    std::error_code ec_sys;
    const fs::path canon_sys_root = fs::canonical(sysfs_root, ec_sys);

    for (const auto& name : knames) {
        if (isExcludedVirtualOrNonDiskKnameLinux(name)) {
            continue;
        }
        if (name.find("boot") != std::string::npos || name.find("rpmb") != std::string::npos) {
            continue;
        }

        std::error_code ec_cb, ec_pt;
        const fs::path canon_blk = fs::canonical(block_dir / u8Path(name), ec_cb);
        if (ec_cb || canon_blk.empty()) {
            continue;
        }
        if (fs::exists(canon_blk / "partition", ec_pt) && !ec_pt) {
            continue;
        }

        if (require_dev_node_exists) {
            const std::string dev_node_str = pathToUtf8(dev_root / u8Path(name));
            struct stat dst{};
            if (::stat(dev_node_str.c_str(), &dst) != 0 || !S_ISBLK(dst.st_mode)) {
                continue;
            }
        }

        // SCSI CD/DVD (TYPE_ROM == 5) 等の非ディスク周辺機器を除外（SD/MMC の文字列 "SD"/"MMC" は維持）
        const std::string dev_type_raw = readFirstLineTrimmedLinux(canon_blk / "device/type");
        if (!dev_type_raw.empty() &&
            std::all_of(dev_type_raw.begin(), dev_type_raw.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            try {
                const int scsi_type = std::stoi(dev_type_raw);
                if (scsi_type != 0 && scsi_type != 7 && scsi_type != 14) {
                    continue;
                }
            } catch (...) {
            }
        }

        LinuxSysfsWholeDiskRecord rec;
        rec.kname = name;

        const std::string sz_str = readFirstLineTrimmedLinux(canon_blk / "size");
        if (!sz_str.empty()) {
            try {
                const uint64_t sectors_512 = std::stoull(sz_str);
                if (sectors_512 <= (std::numeric_limits<uint64_t>::max() / 512ULL)) {
                    rec.size_bytes = sectors_512 * 512ULL;
                }
            } catch (...) {
                rec.size_bytes = 0;
            }
        }

        const std::string rm_str = readFirstLineTrimmedLinux(canon_blk / "removable");
        rec.is_removable = (rm_str == "1" || toLowerAscii(rm_str) == "true");

        std::string vendor = readFirstLineTrimmedLinux(canon_blk / "device/vendor");
        std::string model = readFirstLineTrimmedLinux(canon_blk / "device/model");
        if (model.empty()) {
            model = readFirstLineTrimmedLinux(canon_blk / "device/name");
        }

        std::string usb_mfg;
        std::string usb_prod;
        bool saw_uas = false;
        bool saw_ufi = false;
        bool saw_usb_interface = false;
        std::error_code ec_dev_link;
        fs::path cur = fs::canonical(canon_blk / "device", ec_dev_link);
        if (ec_dev_link || cur.empty()) {
            cur = canon_blk;
        }
        for (int depth = 0; depth < 16 && !cur.empty() && cur != cur.root_path(); ++depth) {
            if (!ec_sys && !canon_sys_root.empty() && cur == canon_sys_root) {
                break;
            }
            std::error_code ec_sub;
            const fs::path sub_link = fs::read_symlink(cur / "subsystem", ec_sub);
            if (!ec_sub && pathToUtf8(sub_link.filename()) == "usb") {
                rec.is_usb_bus = true;
            }
            if (!saw_usb_interface) {
                std::error_code ec_drv;
                const fs::path drv_link = fs::read_symlink(cur / "driver", ec_drv);
                if (!ec_drv && toLowerAscii(pathToUtf8(drv_link.filename())) == "uas") {
                    saw_uas = true;
                }
                std::error_code ec_ic;
                if (fs::exists(cur / "bInterfaceClass", ec_ic) && !ec_ic) {
                    saw_usb_interface = true;
                    const std::string ic_low = toLowerAscii(readFirstLineTrimmedLinux(cur / "bInterfaceClass"));
                    const std::string isc_low = toLowerAscii(readFirstLineTrimmedLinux(cur / "bInterfaceSubClass"));
                    const std::string ip_low = toLowerAscii(readFirstLineTrimmedLinux(cur / "bInterfaceProtocol"));
                    if (ic_low == "08") {
                        if (isc_low == "04") {
                            saw_ufi = true;
                        }
                        if (ip_low == "62") {
                            saw_uas = true;
                        }
                    }
                }
            }
            std::error_code ec_v, ec_p;
            if (fs::is_regular_file(cur / "idVendor", ec_v) && !ec_v &&
                fs::is_regular_file(cur / "idProduct", ec_p) && !ec_p) {
                rec.is_usb_bus = true;
                if (usb_mfg.empty()) usb_mfg = readFirstLineTrimmedLinux(cur / "manufacturer");
                if (usb_prod.empty()) usb_prod = readFirstLineTrimmedLinux(cur / "product");
                break;
            }
            cur = cur.parent_path();
        }

        rec.model = combineVendorAndModelAscii(vendor, model);
        if (rec.model.empty()) {
            rec.model = combineVendorAndModelAscii(usb_mfg, usb_prod);
        }
        rec.is_sd_card = isLinuxRemovableSdCardAtSysfs(name, sysfs_root);
        rec.is_ufi_floppy = rec.is_usb_bus && saw_ufi;
        if (rec.is_usb_bus) {
            if (!rec.is_removable) {
                rec.is_usb_hdd_or_ssd = true;
            } else {
                std::error_code ec_v89;
                const bool saw_sat_vpd89 = fs::exists(canon_blk / "device/vpd_pg89", ec_v89) && !ec_v89;
                const bool saw_hdd_rpm = hasSpinningHddVpdB1AtSysfsLinux(canon_blk / "device/vpd_pgb1");
                if (saw_sat_vpd89 || saw_hdd_rpm || isLikelyUsbHddOrSsdModel(rec.model)) {
                    rec.is_usb_hdd_or_ssd = true;
                } else if (saw_uas && !isLikelySdOrMultiCardReaderModel(rec.model)) {
                    rec.is_usb_hdd_or_ssd = true;
                }
            }
        }
        out.push_back(std::move(rec));
    }
    return out;
}

std::vector<UsbDriveInfo> listUsbDrivesFromSysfsLinux(
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root,
    const std::set<std::string>& sys_disks,
    bool require_dev_node_exists
) {
    std::vector<UsbDriveInfo> result;
    const auto disks = enumerateLinuxSysfsWholeDisksAt(sysfs_root, dev_root, require_dev_node_exists);
    for (const auto& d : disks) {
        const std::string device_id = "/dev/" + d.kname;
        if (isDeviceInSystemDiskSetAtSysfsLinux(device_id, sys_disks, sysfs_root, require_dev_node_exists)) {
            continue;
        }
        if (!d.is_usb_bus && !d.is_sd_card) {
            continue;
        }
        if (d.size_bytes <= MIN_USB_STORAGE_BYTES) {
            continue;
        }
        if (d.is_usb_bus && (!d.is_removable || d.is_usb_hdd_or_ssd)) {
            continue;
        }
        if (isLikelyFloppyModel(d.model) || d.is_ufi_floppy) {
            continue;
        }

        const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, d.size_bytes / STRIDE_2HD_SIZE));
        const std::string size_display = formatSizeDisplay(d.size_bytes);
        const std::string model_disp = d.model.empty() ? (d.is_sd_card ? "SD Storage" : "USB Storage") : d.model;
        const std::string display_name =
            "[ " + size_display + Raw2HDManager::I18n::tr(" / 最大") + std::to_string(max_slots) +
            Raw2HDManager::I18n::tr("枚 ] ") + device_id + " (" + model_disp + ")";

        UsbDriveInfo info;
        info.device_id = device_id;
        info.display_name = display_name;
        info.size_bytes = d.size_bytes;
        result.push_back(std::move(info));
    }
    return result;
}

void ensureAllowedLinuxWriteTargetByKnameAtSysfsOrThrow(
    const std::string& kname,
    const std::string& display_device_path,
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root,
    std::optional<uint64_t> open_fd_size_override = std::nullopt
) {
    if (kname.empty()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + display_device_path);
    }

    const auto disks = enumerateLinuxSysfsWholeDisksAt(sysfs_root, dev_root, false, kname);
    for (const auto& d : disks) {
        if (d.kname != kname) continue;
        const uint64_t eff_size = open_fd_size_override.has_value() ? *open_fd_size_override : d.size_bytes;
        const bool allowed =
            (d.is_usb_bus || d.is_sd_card) &&
            (eff_size > MIN_USB_STORAGE_BYTES) &&
            !(d.is_usb_bus && (!d.is_removable || d.is_usb_hdd_or_ssd)) &&
            !(isLikelyFloppyModel(d.model) || d.is_ufi_floppy);
        if (!allowed) {
            break;
        }
        return;
    }
    throw std::runtime_error(
        Raw2HDManager::I18n::tr("対象ドライブはリムーバブルUSBフラッシュメモリまたはSDカードではないため（外付けHDD/SSD・固定ディスク・実機FDD等）、書き込み・消去操作は安全ガードにより拒否されました: ") +
        display_device_path
    );
}

void ensureAllowedLinuxWriteTargetAtSysfsOrThrow(
    const std::string& trimmed_device_path,
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root
) {
    namespace fs = std::filesystem;
    std::error_code ec_dev;
    const fs::path canon_dev = fs::canonical(u8Path(trimmed_device_path), ec_dev);
    const std::string kname = pathToUtf8((!ec_dev && !canon_dev.empty() ? canon_dev : u8Path(trimmed_device_path)).filename());
    ensureAllowedLinuxWriteTargetByKnameAtSysfsOrThrow(kname, trimmed_device_path, sysfs_root, dev_root);
}

void verifyOpenWriteBlockStatAndSysfsLinuxOrThrow(
    mode_t st_mode,
    dev_t st_rdev,
    uint64_t open_fd_bytes,
    const std::string& device_path,
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root,
    const std::set<std::string>& sys_disks
) {
    namespace fs = std::filesystem;
    if (!S_ISBLK(st_mode)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string maj_min =
        std::to_string(major(st_rdev)) + ":" + std::to_string(minor(st_rdev));
    std::error_code ec_rdev;
    const fs::path canon_rdev = fs::canonical(sysfs_root / "dev/block" / u8Path(maj_min), ec_rdev);
    if (ec_rdev || canon_rdev.empty()) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("対象ドライブはリムーバブルUSBフラッシュメモリまたはSDカードではないため（外付けHDD/SSD・固定ディスク・実機FDD等）、書き込み・消去操作は安全ガードにより拒否されました: ") +
            device_path
        );
    }
    std::error_code ec_pt;
    if (fs::exists(canon_rdev / "partition", ec_pt) && !ec_pt) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string actual_kname = pathToUtf8(canon_rdev.filename());
    if (actual_kname.empty() ||
        actual_kname.rfind("fd", 0) == 0 ||
        isExcludedVirtualOrNonDiskKnameLinux(actual_kname) ||
        actual_kname.find("boot") != std::string::npos ||
        actual_kname.find("rpmb") != std::string::npos) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string actual_dev_id = "/dev/" + actual_kname;
    if (isDeviceInSystemDiskSetAtSysfsLinux(actual_dev_id, sys_disks, sysfs_root, false)) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
        );
    }
    ensureAllowedLinuxWriteTargetByKnameAtSysfsOrThrow(
        actual_kname, device_path, sysfs_root, dev_root, open_fd_bytes
    );
}

std::vector<UsbDriveInfo> listRealFddDrivesFromSysfsLinux(
    const std::filesystem::path& sysfs_root,
    const std::filesystem::path& dev_root,
    const std::set<std::string>& sys_disks,
    bool require_dev_node_exists
) {
    std::vector<UsbDriveInfo> result;
    const auto disks = enumerateLinuxSysfsWholeDisksAt(sysfs_root, dev_root, require_dev_node_exists);
    for (const auto& d : disks) {
        if (d.kname.rfind("mmcblk", 0) == 0) {
            continue;
        }
        const std::string device_id = "/dev/" + d.kname;
        if (isDeviceInSystemDiskSetAtSysfsLinux(device_id, sys_disks, sysfs_root, require_dev_node_exists)) {
            continue;
        }
        // Windows 版と対称に USB バス接続が確認された実機 USB-FDD のみを対象とし、非 USB のレガシー /dev/fd* 等を除外する
        if (!d.is_usb_bus) {
            continue;
        }
        if (!d.is_ufi_floppy && isLikelyCardReaderModel(d.model)) {
            continue;
        }
        const bool is_fdd_name = isLikelyFloppyModel(d.model);

        uint64_t size_bytes = d.size_bytes;
        if (size_bytes == 0 && require_dev_node_exists && (d.is_ufi_floppy || is_fdd_name)) {
            const std::string real_dev = pathToUtf8(dev_root / u8Path(d.kname));
            const int pfd = ::open(real_dev.c_str(), O_RDONLY | O_CLOEXEC);
            if (pfd >= 0) {
                setFdCloexec(pfd);
                size_bytes = queryOpenFdSizeBytesLinux(pfd);
                ::close(pfd);
            }
        }
        if (size_bytes > MIN_USB_STORAGE_BYTES) {
            continue;
        }

        const bool is_small_media = (size_bytes > 0 && size_bytes <= MIN_USB_STORAGE_BYTES);
        if (!is_fdd_name && !is_small_media && !d.is_ufi_floppy) {
            continue;
        }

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
            size_display = Raw2HDManager::I18n::tr("メディア未挿入 / 待機中");
        }

        const std::string model_disp = d.model.empty() ? "USB-FDD" : d.model;
        const std::string display_name = "[ " + size_display + " ] " + device_id + " (" + model_disp + ")";

        UsbDriveInfo info;
        info.device_id = device_id;
        info.display_name = display_name;
        info.size_bytes = size_bytes;
        result.push_back(std::move(info));
    }
    return result;
}

std::vector<UsbDriveInfo> localListUsbDrives() {
    return listUsbDrivesFromSysfsLinux(u8Path("/sys"), u8Path("/dev"), localGetSystemRootDisks(), true);
}

std::vector<UsbDriveInfo> localListRealFddDrives() {
    return listRealFddDrivesFromSysfsLinux(u8Path("/sys"), u8Path("/dev"), localGetSystemRootDisks(), true);
}

uint64_t localGetDeviceSize(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    if (!isValidLinuxRawDevicePath(trimmed)) return 0;
    struct stat pre_st{};
    if (::stat(trimmed.c_str(), &pre_st) != 0 || !S_ISBLK(pre_st.st_mode)) {
        return 0;
    }
    for (int attempt = 0; attempt < 6; ++attempt) {
        const int fd = ::open(trimmed.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            setFdCloexec(fd);
            const uint64_t bytes = queryOpenFdSizeBytesLinux(fd);
            ::close(fd);
            return bytes;
        }
        const int open_err = errno;
        if (open_err == EINTR) {
            continue;
        }
        if (open_err == ENOMEDIUM) {
            return 0;
        }
        if (open_err != EBUSY && open_err != EAGAIN) {
            break;
        }
        if (attempt + 1 < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
    }
    if (isValidLinuxRawDevicePath(trimmed)) {
        std::error_code ec;
        const auto canon = std::filesystem::canonical(u8Path(trimmed), ec);
        const std::string kname = pathToUtf8((!ec && !canon.empty() ? canon : u8Path(trimmed)).filename());
        if (!kname.empty()) {
            const std::string sz_str = readFirstLineTrimmedLinux(u8Path("/sys/class/block") / u8Path(kname) / "size");
            if (!sz_str.empty()) {
                try {
                    const uint64_t sectors_512 = std::stoull(sz_str);
                    if (sectors_512 <= (std::numeric_limits<uint64_t>::max() / 512ULL)) {
                        return sectors_512 * 512ULL;
                    }
                } catch (...) {
                }
            }
        }
    }
    return 0;
}

uint32_t queryLinuxSectorSize(int fd) {
    int sec_sz = 512;
    if (fd >= 0 && ::ioctl(fd, BLKSSZGET, &sec_sz) == 0) {
        if (sec_sz >= 512 && sec_sz <= 4096 && (sec_sz & (sec_sz - 1)) == 0) {
            return static_cast<uint32_t>(sec_sz);
        }
    }
    return 512;
}

// ==============================================================================
// /run/udev/rules.d 一時自動マウント抑止ルール管理・異常終了PID残骸清掃
// ==============================================================================
constexpr const char* kUdevRulesDirLinux = "/run/udev/rules.d";
std::mutex g_udevSuppressMutex;
std::map<std::string, std::string> g_activeUdevRuleFilesByDisk;
std::atomic<bool> g_cleanedStaleUdevRulesOnce{false};

void reloadUdevRulesLinux() noexcept {
    // systemd-udevd は /run/udev/rules.d の inotify イベントおよびディレクトリ mtime 更新をイベント処理前に自動検知する
    (void)::utimensat(AT_FDCWD, kUdevRulesDirLinux, nullptr, 0);
}

void waitForUdevQueueEmptyLinux(int timeout_ms = 3000) noexcept {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
    while (::access("/run/udev/queue", F_OK) == 0) {
        if (shouldAbortWorkerDeviceIo() || SteadyClock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

bool isSafeUdevLiteralAttr(const std::string& val) {
    if (val.empty() || val.size() > 128) return false;
    for (unsigned char c : val) {
        if (c < 0x20 || c > 0x7E) return false;
        if (c == '"' || c == '\\' || c == '*' || c == '?' || c == '[' || c == ']') {
            return false;
        }
    }
    return true;
}

std::string sanitizeUdevRuleFilenameToken(const std::string& kname) {
    std::string out;
    out.reserve(kname.size());
    for (unsigned char c : kname) {
        if (std::isalnum(c) || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

std::string resolveWholeDiskKnameAtSysfsLinux(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root
) {
    namespace fs = std::filesystem;
    const std::string trimmed = trimAscii(device_path);
    if (!isValidLinuxRawDevicePath(trimmed)) return {};

    std::error_code ec;
    fs::path dev_p = fs::canonical(u8Path(trimmed), ec);
    if (ec) dev_p = u8Path(trimmed);
    const std::string kname = pathToUtf8(dev_p.filename());
    if (kname.empty()) return {};

    const fs::path sys_blk = sysfs_root / "class/block" / u8Path(kname);
    if (fs::exists(sys_blk, ec)) {
        const fs::path canon_blk = fs::canonical(sys_blk, ec);
        if (!ec) {
            if (fs::exists(canon_blk / "partition", ec)) {
                const std::string parent_kname = pathToUtf8(canon_blk.parent_path().filename());
                if (!parent_kname.empty()) {
                    return parent_kname;
                }
            }
            return pathToUtf8(canon_blk.filename());
        }
    }
    return kname;
}

bool isLiveSameToolProcessLinux(pid_t pid, const std::string& self_comm, const std::string& self_exe_name) {
    if (pid <= 1) return false;
    if (pid == ::getpid()) return true;
    if (::kill(pid, 0) != 0 && errno == ESRCH) {
        return false;
    }
    namespace fs = std::filesystem;
    const fs::path proc_dir = u8Path("/proc") / u8Path(std::to_string(pid));
    std::error_code ec;
    if (!fs::exists(proc_dir, ec)) {
        return false;
    }
    // PID再利用による異種プロセスへの誤一致を防ぐため comm / exe 名を照合（権限不足で読めない場合は生存扱い）
    if (!self_exe_name.empty()) {
        const fs::path exe_link = fs::read_symlink(proc_dir / "exe", ec);
        if (!ec && !exe_link.empty()) {
            std::string target_name = pathToUtf8(exe_link.filename());
            static constexpr const char* kDel = " (deleted)";
            if (target_name.size() > 10 && target_name.compare(target_name.size() - 10, 10, kDel) == 0) {
                target_name.resize(target_name.size() - 10);
            }
            return target_name == self_exe_name;
        }
    }
    if (!self_comm.empty()) {
        const std::string comm = readFirstLineTrimmedLinux(proc_dir / "comm");
        if (!comm.empty()) {
            return comm == self_comm;
        }
    }
    return true;
}

void cleanupStaleUdevSuppressRulesInDirLinux(const std::string& rules_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(u8Path(rules_dir), ec)) {
        return;
    }

    const std::string self_comm = readFirstLineTrimmedLinux(u8Path("/proc/self/comm"));
    const std::string self_exe = getExecutablePathLinux();
    const std::string self_exe_name = self_exe.empty() ? std::string() : pathToUtf8(u8Path(self_exe).filename());
    const std::string pfx(kUdevSuppressPrefix);
    bool removed_any = false;

    for (const auto& ent : fs::directory_iterator(u8Path(rules_dir), ec)) {
        if (ec) break;
        const std::string fname = pathToUtf8(ent.path().filename());
        if (fname.rfind(pfx, 0) != 0) continue;

        const bool is_tmp = (fname.size() > 4 && fname.compare(fname.size() - 4, 4, ".tmp") == 0);
        const bool is_rules = (fname.size() > 6 && fname.compare(fname.size() - 6, 6, ".rules") == 0);
        if (!is_rules && !is_tmp) continue;

        const std::string rest = fname.substr(pfx.size());
        const size_t sep = rest.find_first_of("-.");
        if (sep == std::string::npos || sep == 0 || sep > 10) continue;
        const std::string pid_str = rest.substr(0, sep);
        bool digits_ok = true;
        for (char c : pid_str) {
            if (c < '0' || c > '9') {
                digits_ok = false;
                break;
            }
        }
        if (!digits_ok) continue;

        pid_t rule_pid = -1;
        try {
            rule_pid = static_cast<pid_t>(std::stol(pid_str));
        } catch (...) {
            continue;
        }

        if (!isLiveSameToolProcessLinux(rule_pid, self_comm, self_exe_name)) {
            if (::unlink(ent.path().c_str()) == 0) {
                removed_any = true;
            }
        }
    }

    if (removed_any) {
        reloadUdevRulesLinux();
    }
}

void ensureStaleUdevSuppressRulesCleanedOnceLinux() {
    bool expected = false;
    if (g_cleanedStaleUdevRulesOnce.compare_exchange_strong(expected, true)) {
        std::lock_guard<std::mutex> lk(g_udevSuppressMutex);
        cleanupStaleUdevSuppressRulesInDirLinux(kUdevRulesDirLinux);
    }
}

std::string buildStrictUdevSuppressRuleContentLinux(
    const std::string& disk_kname,
    const std::filesystem::path& sysfs_root
) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path sys_blk = sysfs_root / "class/block" / u8Path(disk_kname);
    std::string devpath;
    std::string hw_clause;

    if (fs::exists(sys_blk, ec)) {
        const fs::path canon_blk = fs::canonical(sys_blk, ec);
        if (!ec) {
            const fs::path canon_sys = fs::canonical(sysfs_root, ec);
            const std::string sys_prefix = !ec ? pathToUtf8(canon_sys) : pathToUtf8(sysfs_root);
            const std::string full_blk = pathToUtf8(canon_blk);
            if (full_blk.size() > sys_prefix.size() &&
                full_blk.compare(0, sys_prefix.size(), sys_prefix) == 0 &&
                full_blk[sys_prefix.size()] == '/') {
                devpath = full_blk.substr(sys_prefix.size());
            }

            // 同一 USB ポートへの別個体挿し替えや異ポート同型機との混同を防ぐため、
            // DEVPATH に加えて単一親ノード上の USB (idVendor/idProduct/serial) または SD (cid) 属性を併用する
            fs::path cur = canon_blk;
            for (int depth = 0; depth < 12 && !cur.empty() && cur != cur.root_path(); ++depth) {
                if (fs::is_regular_file(cur / "idVendor", ec) && fs::is_regular_file(cur / "idProduct", ec)) {
                    const std::string vid = readFirstLineTrimmedLinux(cur / "idVendor");
                    const std::string pid = readFirstLineTrimmedLinux(cur / "idProduct");
                    const std::string ser = readFirstLineTrimmedLinux(cur / "serial");
                    if (isSafeUdevLiteralAttr(vid) && isSafeUdevLiteralAttr(pid)) {
                        hw_clause = "ATTRS{idVendor}==\"" + vid + "\", ATTRS{idProduct}==\"" + pid + "\", ";
                        if (isSafeUdevLiteralAttr(ser)) {
                            hw_clause += "ATTRS{serial}==\"" + ser + "\", ";
                        }
                    }
                    break;
                }
                if (fs::is_regular_file(cur / "cid", ec)) {
                    const std::string cid = readFirstLineTrimmedLinux(cur / "cid");
                    if (isSafeUdevLiteralAttr(cid)) {
                        hw_clause = "ATTRS{cid}==\"" + cid + "\", ";
                    }
                    break;
                }
                if (cur == canon_sys) break;
                cur = cur.parent_path();
            }
        }
    }

    static constexpr const char* kSuppressEnv =
        "ENV{UDISKS_IGNORE}=\"1\", ENV{UDISKS_AUTO}=\"0\", ENV{UDISKS_AUTOMOUNT_HINT}=\"never\"";

    std::ostringstream oss;
    if (!devpath.empty() && isSafeUdevLiteralAttr(devpath)) {
        oss << "SUBSYSTEM==\"block\", DEVPATH==\"" << devpath << "\", " << hw_clause << kSuppressEnv << "\n";
        oss << "SUBSYSTEM==\"block\", DEVPATH==\"" << devpath << "/*\", " << hw_clause << kSuppressEnv << "\n";
    } else if (isSafeUdevLiteralAttr(disk_kname)) {
        oss << "SUBSYSTEM==\"block\", KERNEL==\"" << disk_kname << "\", " << hw_clause << kSuppressEnv << "\n";
    }
    return oss.str();
}

void suppressTemporaryAutoMountAtSysfsLinux(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root
) {
    if (!isRoot()) {
        return;
    }
    ensureStaleUdevSuppressRulesCleanedOnceLinux();

    const std::string disk_kname = resolveWholeDiskKnameAtSysfsLinux(device_path, sysfs_root);
    if (disk_kname.empty()) return;

    const std::string content = buildStrictUdevSuppressRuleContentLinux(disk_kname, sysfs_root);
    if (content.empty()) return;

    std::lock_guard<std::mutex> lk(g_udevSuppressMutex);
    const std::string rules_dir(kUdevRulesDirLinux);
    std::error_code ec;
    if (!std::filesystem::is_directory(u8Path(rules_dir), ec)) {
        return;
    }

    const std::string rule_path =
        rules_dir + "/" + kUdevSuppressPrefix + std::to_string(::getpid()) + "-" +
        sanitizeUdevRuleFilenameToken(disk_kname) + ".rules";

    auto it = g_activeUdevRuleFilesByDisk.find(disk_kname);
    if (it != g_activeUdevRuleFilesByDisk.end() && it->second == rule_path) {
        std::ifstream existing_ifs(u8Path(rule_path), std::ios::binary);
        if (existing_ifs) {
            std::string cur((std::istreambuf_iterator<char>(existing_ifs)), std::istreambuf_iterator<char>());
            if (cur == content) {
                return;
            }
        }
    }

    const std::string tmp_path = rule_path + ".tmp";
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    size_t written = 0;
    bool write_ok = true;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            write_ok = false;
            break;
        }
        if (n == 0) {
            write_ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    (void)::fchmod(fd, 0644);
    ::close(fd);

    if (!write_ok || ::rename(tmp_path.c_str(), rule_path.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        return;
    }

    g_activeUdevRuleFilesByDisk[disk_kname] = rule_path;
    reloadUdevRulesLinux();
}

void suppressTemporaryAutoMountLinux(const std::string& device_path) {
    suppressTemporaryAutoMountAtSysfsLinux(device_path, u8Path("/sys"));
}

void localReleaseTemporaryAutoMountGuardAtSysfs(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root
) {
    const std::string disk_kname = resolveWholeDiskKnameAtSysfsLinux(device_path, sysfs_root);
    if (disk_kname.empty()) return;

    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(g_udevSuppressMutex);
        auto it = g_activeUdevRuleFilesByDisk.find(disk_kname);
        if (it != g_activeUdevRuleFilesByDisk.end()) {
            if (::unlink(it->second.c_str()) == 0) {
                removed = true;
            }
            g_activeUdevRuleFilesByDisk.erase(it);
        } else {
            const std::string candidate =
                std::string(kUdevRulesDirLinux) + "/" + kUdevSuppressPrefix +
                std::to_string(::getpid()) + "-" + sanitizeUdevRuleFilenameToken(disk_kname) + ".rules";
            if (::unlink(candidate.c_str()) == 0) {
                removed = true;
            }
        }
    }
    if (removed) {
        reloadUdevRulesLinux();
    }
}

void localReleaseTemporaryAutoMountGuard(const std::string& device_path) {
    localReleaseTemporaryAutoMountGuardAtSysfs(device_path, u8Path("/sys"));
}

bool isDiskAutoMountSuppressedAtSysfsLinux(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root
) {
    const std::string disk_kname = resolveWholeDiskKnameAtSysfsLinux(device_path, sysfs_root);
    if (disk_kname.empty()) return false;
    std::lock_guard<std::mutex> lk(g_udevSuppressMutex);
    auto it = g_activeUdevRuleFilesByDisk.find(disk_kname);
    if (it == g_activeUdevRuleFilesByDisk.end()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(u8Path(it->second), ec) && !ec;
}


// 今回の呼び出しで新規に一時 udev 自動マウント抑止を開始した場合のみエラー時に解除し、
// 既に接続・抑止中だったドライブの抑止ルールは失敗時も維持するロールバックガード
struct ScopedAutoMountRollbackGuardLinux {
    std::string trimmed_path;
    std::filesystem::path sysfs_root;
    bool had_prior_suppression = false;
    bool committed = false;

    explicit ScopedAutoMountRollbackGuardLinux(
        const std::string& raw_device_path,
        std::filesystem::path sysfs = u8Path("/sys")
    )
        : trimmed_path(trimAscii(raw_device_path)),
          sysfs_root(std::move(sysfs)),
          had_prior_suppression(isDiskAutoMountSuppressedAtSysfsLinux(trimmed_path, sysfs_root)) {}

    ScopedAutoMountRollbackGuardLinux(const ScopedAutoMountRollbackGuardLinux&) = delete;
    ScopedAutoMountRollbackGuardLinux& operator=(const ScopedAutoMountRollbackGuardLinux&) = delete;

    void commit() noexcept { committed = true; }

    ~ScopedAutoMountRollbackGuardLinux() {
        if (!committed && !had_prior_suppression && !trimmed_path.empty()) {
            try {
                localReleaseTemporaryAutoMountGuardAtSysfs(trimmed_path, sysfs_root);
            } catch (...) {
            }
        }
    }
};

void clearAllSuppressedAutoMountsLinux() {
    bool removed_any = false;
    {
        std::lock_guard<std::mutex> lk(g_udevSuppressMutex);
        for (const auto& kv : g_activeUdevRuleFilesByDisk) {
            if (::unlink(kv.second.c_str()) == 0) {
                removed_any = true;
            }
        }
        g_activeUdevRuleFilesByDisk.clear();

        // 万一マップ外に自PIDのルールが残っていた場合も一掃する
        const std::string rules_dir(kUdevRulesDirLinux);
        std::error_code ec;
        if (std::filesystem::is_directory(u8Path(rules_dir), ec)) {
            const std::string my_pfx = std::string(kUdevSuppressPrefix) + std::to_string(::getpid()) + "-";
            for (const auto& ent : std::filesystem::directory_iterator(u8Path(rules_dir), ec)) {
                if (ec) break;
                const std::string fname = pathToUtf8(ent.path().filename());
                if (fname.rfind(my_pfx, 0) == 0) {
                    if (::unlink(ent.path().c_str()) == 0) {
                        removed_any = true;
                    }
                }
            }
        }
    }
    if (removed_any) {
        reloadUdevRulesLinux();
    }
}

// ==============================================================================
// 対象ディスク単体に閉じた末端からのマウント・スワップ・LUKS・LVM・md ホルダー解放
// ==============================================================================
enum class LinuxHolderKind {
    DiskOrPart,
    LvmLv,
    LuksCrypt,
    DmGeneric,
    MdRaid
};

struct LinuxDiskStackNode {
    std::string kname;
    std::string dev_path;
    std::string dm_name;
    std::string dm_uuid;
    unsigned int maj = 0;
    unsigned int min = 0;
    bool has_dev_num = false;
    LinuxHolderKind kind = LinuxHolderKind::DiskOrPart;
    bool closed_to_target_disk = true;
};

void collectBasePhysicalDisksForSysfsNodeLinux(
    const std::filesystem::path& block_dir,
    int depth,
    std::set<std::string>& out_base_disks
) {
    if (depth > 10) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path canon = fs::canonical(block_dir, ec);
    if (ec) return;

    const fs::path slaves_dir = canon / "slaves";
    bool has_slaves = false;
    if (fs::is_directory(slaves_dir, ec)) {
        for (const auto& ent : fs::directory_iterator(slaves_dir, ec)) {
            if (ec) break;
            has_slaves = true;
            collectBasePhysicalDisksForSysfsNodeLinux(ent.path(), depth + 1, out_base_disks);
        }
    }
    if (has_slaves) {
        return;
    }

    if (fs::exists(canon / "partition", ec)) {
        const std::string parent_kname = pathToUtf8(canon.parent_path().filename());
        if (!parent_kname.empty()) {
            out_base_disks.insert(parent_kname);
            return;
        }
    }
    const std::string kname = pathToUtf8(canon.filename());
    if (!kname.empty()) {
        out_base_disks.insert(kname);
    }
}

LinuxDiskStackNode buildStackNodeInfoAtSysfsLinux(
    const std::string& kname,
    const std::string& target_disk_kname,
    const std::filesystem::path& sysfs_root
) {
    namespace fs = std::filesystem;
    LinuxDiskStackNode node;
    node.kname = kname;
    node.dev_path = "/dev/" + kname;

    std::error_code ec;
    const fs::path blk_dir = fs::canonical(sysfs_root / "class/block" / u8Path(kname), ec);
    if (ec) {
        return node;
    }

    const std::string dev_num_s = readFirstLineTrimmedLinux(blk_dir / "dev");
    node.has_dev_num = parseMajorMinorPairLinux(dev_num_s, node.maj, node.min);

    if (fs::is_directory(blk_dir / "dm", ec)) {
        node.dm_name = readFirstLineTrimmedLinux(blk_dir / "dm/name");
        node.dm_uuid = readFirstLineTrimmedLinux(blk_dir / "dm/uuid");
        if (node.dm_uuid.rfind("LVM-", 0) == 0) {
            node.kind = LinuxHolderKind::LvmLv;
        } else if (node.dm_uuid.rfind("CRYPT-", 0) == 0) {
            node.kind = LinuxHolderKind::LuksCrypt;
        } else {
            node.kind = LinuxHolderKind::DmGeneric;
        }
    } else if (kname.rfind("md", 0) == 0 || fs::is_directory(blk_dir / "md", ec)) {
        node.kind = LinuxHolderKind::MdRaid;
    }

    if (node.kind != LinuxHolderKind::DiskOrPart) {
        std::set<std::string> base_disks;
        collectBasePhysicalDisksForSysfsNodeLinux(blk_dir, 0, base_disks);
        if (base_disks.empty() || base_disks.size() != 1 || base_disks.count(target_disk_kname) == 0) {
            node.closed_to_target_disk = false;
        }
    }
    return node;
}

void collectPostOrderHoldersDfsLinux(
    const std::string& kname,
    const std::string& target_disk_kname,
    const std::filesystem::path& sysfs_root,
    int depth,
    std::set<std::string>& visited,
    std::vector<LinuxDiskStackNode>& out_post_order
) {
    if (depth > 10 || kname.empty() || !visited.insert(kname).second) {
        return;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path blk_dir = fs::canonical(sysfs_root / "class/block" / u8Path(kname), ec);
    if (!ec) {
        // ホールディスク直下のパーティションを先に辿る
        if (kname == target_disk_kname) {
            std::vector<std::string> part_names;
            for (const auto& ent : fs::directory_iterator(blk_dir, ec)) {
                if (ec) break;
                if (ent.is_directory(ec) && fs::exists(ent.path() / "partition", ec)) {
                    part_names.push_back(pathToUtf8(ent.path().filename()));
                }
            }
            std::sort(part_names.begin(), part_names.end());
            for (const auto& pn : part_names) {
                collectPostOrderHoldersDfsLinux(pn, target_disk_kname, sysfs_root, depth + 1, visited, out_post_order);
            }
        }

        // 上位に積まれた holders (LUKS / LVM / md 等) を末端まで先に辿る（帰りがけ順で末端から解放）
        const fs::path holders_dir = blk_dir / "holders";
        if (fs::is_directory(holders_dir, ec)) {
            std::vector<std::string> holder_names;
            for (const auto& ent : fs::directory_iterator(holders_dir, ec)) {
                if (ec) break;
                holder_names.push_back(pathToUtf8(ent.path().filename()));
            }
            std::sort(holder_names.begin(), holder_names.end());
            for (const auto& hn : holder_names) {
                collectPostOrderHoldersDfsLinux(hn, target_disk_kname, sysfs_root, depth + 1, visited, out_post_order);
            }
        }
    }

    out_post_order.push_back(buildStackNodeInfoAtSysfsLinux(kname, target_disk_kname, sysfs_root));
}

// LVM ホルダーが存在する場合のみ、/sys/class/block/*/dm/uuid の VG UUID (先頭32文字) から
// 同一 VG に属する全アクティブ LV の基底物理ディスクを逆引きし、複数ディスク跨ぎ VG を外部コマンドなしで除外する
std::set<std::string> querySingleDiskClosedLvmDmNamesLinux(
    const std::string& target_disk_kname,
    const std::filesystem::path& sysfs_root,
    const std::vector<LinuxDiskStackNode>& nodes
) {
    namespace fs = std::filesystem;
    std::set<std::string> allowed_dm_names;
    std::map<std::string, std::string> candidate_dm_to_vg_uuid;

    for (const auto& n : nodes) {
        if (n.kind == LinuxHolderKind::LvmLv && n.closed_to_target_disk && !n.dm_name.empty()) {
            if (n.dm_uuid.rfind("LVM-", 0) == 0 && n.dm_uuid.size() >= 36) {
                candidate_dm_to_vg_uuid[n.dm_name] = n.dm_uuid.substr(4, 32);
            } else {
                allowed_dm_names.insert(n.dm_name);
            }
        }
    }
    if (candidate_dm_to_vg_uuid.empty()) {
        return allowed_dm_names;
    }

    std::set<std::string> multi_disk_vg_uuids;
    std::error_code ec_dir;
    const fs::path cls_blk = sysfs_root / "class/block";
    if (fs::is_directory(cls_blk, ec_dir)) {
        std::error_code ec_it;
        for (const auto& ent : fs::directory_iterator(cls_blk, ec_it)) {
            if (ec_it) break;
            std::error_code ec_cb;
            const fs::path canon = fs::canonical(ent.path(), ec_cb);
            if (ec_cb || canon.empty()) {
                continue;
            }
            const std::string uuid = readFirstLineTrimmedLinux(canon / "dm/uuid");
            if (uuid.rfind("LVM-", 0) != 0 || uuid.size() < 36) {
                continue;
            }
            const std::string vg_uuid = uuid.substr(4, 32);
            std::set<std::string> base_disks;
            collectBasePhysicalDisksForSysfsNodeLinux(canon, 0, base_disks);
            if (base_disks.empty() || base_disks.size() != 1 || base_disks.count(target_disk_kname) == 0) {
                multi_disk_vg_uuids.insert(vg_uuid);
            }
        }
    }

    for (const auto& [dm_name, vg_uuid] : candidate_dm_to_vg_uuid) {
        if (multi_disk_vg_uuids.count(vg_uuid) == 0) {
            allowed_dm_names.insert(dm_name);
        }
    }
    return allowed_dm_names;
}

bool removeDeviceMapperNodeIoctlLinux(const std::string& dm_name) noexcept {
    if (dm_name.empty() || dm_name.size() >= DM_NAME_LEN) {
        return false;
    }
    const int ctl_fd = ::open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
    if (ctl_fd < 0) {
        return false;
    }
    setFdCloexec(ctl_fd);
    bool ok = false;
    for (int retry = 0; retry < 5; ++retry) {
        dm_ioctl dmi{};
        dmi.version[0] = DM_VERSION_MAJOR;
        dmi.version[1] = 0;
        dmi.version[2] = 0;
        dmi.data_size = sizeof(dmi);
        dmi.data_start = sizeof(dmi);
        std::strncpy(dmi.name, dm_name.c_str(), DM_NAME_LEN - 1);
        dmi.name[DM_NAME_LEN - 1] = '\0';
        if (::ioctl(ctl_fd, DM_DEV_REMOVE, &dmi) == 0) {
            ok = true;
            break;
        }
        const int err = errno;
        if (err == ENXIO || err == ENODEV || err == ENOENT) {
            ok = true;
            break;
        }
        if (err != EBUSY && err != EAGAIN && err != EINTR) {
            break;
        }
        if (retry + 1 < 5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
    }
    ::close(ctl_fd);
    return ok;
}

bool stopMdRaidArrayIoctlLinux(const std::string& dev_path) noexcept {
    if (dev_path.empty()) return false;
    const int md_fd = ::open(dev_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (md_fd < 0) {
        return false;
    }
    setFdCloexec(md_fd);
    const bool ok = (::ioctl(md_fd, STOP_ARRAY, 0) == 0);
    ::close(md_fd);
    return ok;
}

void releaseDiskHoldersAndMountsAtSysfsLinux(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root,
    const std::string& mountinfo_path,
    const std::string& swaps_path
) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.rfind("/dev/", 0) != 0) {
        return;
    }

    const std::string target_disk = resolveWholeDiskKnameAtSysfsLinux(trimmed, sysfs_root);
    if (target_disk.empty()) {
        return;
    }

    std::set<std::string> visited;
    std::vector<LinuxDiskStackNode> post_order;
    collectPostOrderHoldersDfsLinux(target_disk, target_disk, sysfs_root, 0, visited, post_order);

    const auto mounts = parseLinuxMountInfoFile(mountinfo_path);

    auto findMountsForNode = [&](const LinuxDiskStackNode& n) -> std::vector<std::string> {
        std::vector<std::string> mps;
        for (const auto& m : mounts) {
            bool match = false;
            if (n.has_dev_num && m.has_dev_num && m.maj != 0 && n.maj == m.maj && n.min == m.min) {
                match = true;
            } else if (m.mount_source == n.dev_path) {
                match = true;
            } else if (!n.dm_name.empty() && m.mount_source == ("/dev/mapper/" + n.dm_name)) {
                match = true;
            }
            if (match && !m.mount_point.empty()) {
                mps.push_back(m.mount_point);
            }
        }
        std::sort(mps.begin(), mps.end(), [](const std::string& a, const std::string& b) {
            return a.size() > b.size();
        });
        mps.erase(std::unique(mps.begin(), mps.end()), mps.end());
        return mps;
    };

    std::map<std::string, std::string> active_swap_path_by_kname;
    {
        std::ifstream sifs(u8Path(swaps_path));
        std::string line;
        bool first = true;
        while (sifs && std::getline(sifs, line)) {
            const auto toks = splitLinuxAsciiWhitespace(line);
            if (toks.empty()) continue;
            if (first) {
                first = false;
                if (toks[0] == "Filename") continue;
            }
            const std::string sp = unescapeLinuxProcOctal(toks[0]);
            if (sp.rfind("/dev/", 0) == 0) {
                std::error_code ec;
                const auto c = std::filesystem::canonical(u8Path(sp), ec);
                const std::string kname = pathToUtf8((!ec ? c : u8Path(sp)).filename());
                if (!kname.empty()) {
                    active_swap_path_by_kname[kname] = sp;
                }
            }
        }
    }

    bool has_any_work = false;
    for (const auto& n : post_order) {
        if (n.kind != LinuxHolderKind::DiskOrPart ||
            active_swap_path_by_kname.count(n.kname) > 0 ||
            !findMountsForNode(n).empty()) {
            has_any_work = true;
            break;
        }
    }
    if (!has_any_work || !isRoot()) {
        return;
    }

    const auto allowed_lvm_dm_names = querySingleDiskClosedLvmDmNamesLinux(target_disk, sysfs_root, post_order);
    bool tore_down_holder_or_mount = false;

    for (const auto& n : post_order) {
        if (n.kind != LinuxHolderKind::DiskOrPart && !n.closed_to_target_disk) {
            continue;
        }
        if (n.kind == LinuxHolderKind::LvmLv &&
            (n.dm_name.empty() || allowed_lvm_dm_names.count(n.dm_name) == 0)) {
            continue;
        }

        const auto node_mps = findMountsForNode(n);
        for (const auto& mp : node_mps) {
            if (isCriticalLinuxMountpoint(mp)) {
                continue;
            }
            for (int retry = 0; retry < 8; ++retry) {
                if (::umount2(mp.c_str(), 0) == 0 || errno == EINVAL || errno == ENOENT) {
                    tore_down_holder_or_mount = true;
                    break;
                }
                if (errno != EBUSY && errno != EAGAIN && errno != EINTR) {
                    break;
                }
                if (retry + 1 < 8) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(75));
                }
            }
        }

        auto sw_it = active_swap_path_by_kname.find(n.kname);
        if (sw_it != active_swap_path_by_kname.end()) {
            if (::swapoff(sw_it->second.c_str()) == 0 || ::swapoff(n.dev_path.c_str()) == 0) {
                tore_down_holder_or_mount = true;
            }
        }

        if ((n.kind == LinuxHolderKind::LvmLv ||
             n.kind == LinuxHolderKind::LuksCrypt ||
             n.kind == LinuxHolderKind::DmGeneric) &&
            !n.dm_name.empty()) {
            if (removeDeviceMapperNodeIoctlLinux(n.dm_name)) {
                tore_down_holder_or_mount = true;
            }
        } else if (n.kind == LinuxHolderKind::MdRaid) {
            if (stopMdRaidArrayIoctlLinux(n.dev_path)) {
                tore_down_holder_or_mount = true;
            }
        }
    }

    if (tore_down_holder_or_mount) {
        waitForUdevQueueEmptyLinux(3000);
    }
}

bool hasRemainingActiveMountsOnDiskLinux(
    const std::string& device_path,
    const std::filesystem::path& sysfs_root,
    const std::string& mountinfo_path,
    const std::string& swaps_path = "/proc/swaps"
) {
    const std::string target_disk = resolveWholeDiskKnameAtSysfsLinux(device_path, sysfs_root);
    if (target_disk.empty()) return false;

    std::set<std::string> visited;
    std::vector<LinuxDiskStackNode> nodes;
    collectPostOrderHoldersDfsLinux(target_disk, target_disk, sysfs_root, 0, visited, nodes);
    const auto mounts = parseLinuxMountInfoFile(mountinfo_path);

    std::set<std::string> active_swap_knames;
    if (!swaps_path.empty()) {
        std::ifstream sifs(u8Path(swaps_path));
        std::string line;
        bool first = true;
        while (sifs && std::getline(sifs, line)) {
            const auto toks = splitLinuxAsciiWhitespace(line);
            if (toks.empty()) continue;
            if (first) {
                first = false;
                if (toks[0] == "Filename") continue;
            }
            const std::string sp = unescapeLinuxProcOctal(toks[0]);
            if (sp.rfind("/dev/", 0) == 0) {
                std::error_code ec;
                const auto c = std::filesystem::canonical(u8Path(sp), ec);
                const std::string kname = pathToUtf8((!ec ? c : u8Path(sp)).filename());
                if (!kname.empty()) {
                    active_swap_knames.insert(kname);
                }
            }
        }
    }

    std::set<std::string> target_node_knames;
    for (const auto& n : nodes) {
        if (!n.kname.empty()) {
            target_node_knames.insert(n.kname);
        }
        // ホルダー解放処理後もカーネル上に残存している dm-* / md* ホルダー（使用中または複数ディスク跨ぎ）を検出
        if (n.kind != LinuxHolderKind::DiskOrPart) {
            return true;
        }
        if (active_swap_knames.count(n.kname) > 0) {
            return true;
        }
        for (const auto& m : mounts) {
            if ((n.has_dev_num && m.has_dev_num && m.maj != 0 && n.maj == m.maj && n.min == m.min) ||
                m.mount_source == n.dev_path ||
                (!n.dm_name.empty() && m.mount_source == ("/dev/mapper/" + n.dm_name))) {
                return true;
            }
        }
    }

    // マルチデバイス Btrfs では mountinfo の mount_source に代表1デバイスのみ記載されるため /sys/fs/btrfs/*/devices を照合
    if (!target_node_knames.empty()) {
        std::set<std::string> mounted_btrfs_source_knames;
        for (const auto& m : mounts) {
            if (toLowerAscii(m.fstype) == "btrfs" && m.mount_source.rfind("/dev/", 0) == 0) {
                std::error_code ec;
                const auto c = std::filesystem::canonical(u8Path(m.mount_source), ec);
                const std::string mk = pathToUtf8((!ec ? c : u8Path(m.mount_source)).filename());
                if (!mk.empty()) {
                    mounted_btrfs_source_knames.insert(mk);
                }
            }
        }
        if (!mounted_btrfs_source_knames.empty()) {
            std::error_code ec_b;
            const auto btrfs_root = sysfs_root / "fs/btrfs";
            if (std::filesystem::is_directory(btrfs_root, ec_b)) {
                for (const auto& uuid_ent : std::filesystem::directory_iterator(btrfs_root, ec_b)) {
                    if (ec_b) break;
                    const std::string uuid_name = pathToUtf8(uuid_ent.path().filename());
                    if (uuid_name.empty() || uuid_name == "features") continue;
                    const auto devs_dir = uuid_ent.path() / "devices";
                    std::error_code dec;
                    if (!std::filesystem::is_directory(devs_dir, dec)) continue;

                    bool has_target_member = false;
                    bool has_mounted_member = false;
                    for (const auto& dev_ent : std::filesystem::directory_iterator(devs_dir, dec)) {
                        if (dec) break;
                        const std::string mk = pathToUtf8(dev_ent.path().filename());
                        if (target_node_knames.count(mk) > 0) has_target_member = true;
                        if (mounted_btrfs_source_knames.count(mk) > 0) has_mounted_member = true;
                    }
                    if (has_target_member && has_mounted_member) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

void unmountAndVerifyReleasedLinux(const std::string& device_path, bool for_write) {
    const std::string trimmed = trimAscii(device_path);
    ensureNotSystemDiskLinux(device_path, for_write);
    suppressTemporaryAutoMountLinux(trimmed);
    releaseDiskHoldersAndMountsAtSysfsLinux(trimmed, u8Path("/sys"), "/proc/self/mountinfo", "/proc/swaps");
    // Windows 版と対称に、他プロセスが使用中でマウントまたはスワップが解放できなかった場合は強制切断せず即座にエラー中断する
    if (hasRemainingActiveMountsOnDiskLinux(trimmed, u8Path("/sys"), "/proc/self/mountinfo", "/proc/swaps")) {
        const char* err_prefix = for_write
            ? Raw2HDManager::I18n::tr("ドライブを書き込みモードで開けません (")
            : Raw2HDManager::I18n::tr("ドライブを開けません (");
        throw std::runtime_error(std::string(err_prefix) + device_path + "): " + std::strerror(EBUSY));
    }
}

void localUnmountDeviceOnly(const std::string& device_path) {
    ScopedAutoMountRollbackGuardLinux rollback_guard(device_path);
    unmountAndVerifyReleasedLinux(device_path, false);
    rollback_guard.commit();
}

void verifyOpenReadOnlyBlockStatAndSysfsLinuxOrThrow(
    mode_t st_mode,
    dev_t st_rdev,
    const std::string& device_path,
    const std::filesystem::path& sysfs_root,
    const std::set<std::string>& sys_disks
) {
    namespace fs = std::filesystem;
    if (!S_ISBLK(st_mode)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const std::string maj_min =
        std::to_string(major(st_rdev)) + ":" + std::to_string(minor(st_rdev));
    std::error_code ec_rdev;
    const fs::path canon_rdev = fs::canonical(sysfs_root / "dev/block" / u8Path(maj_min), ec_rdev);
    if (!ec_rdev && !canon_rdev.empty()) {
        const std::string actual_kname = pathToUtf8(canon_rdev.filename());
        if (!actual_kname.empty() &&
            isDeviceInSystemDiskSetAtSysfsLinux("/dev/" + actual_kname, sys_disks, sysfs_root, false)) {
            throw std::runtime_error(
                Raw2HDManager::I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
            );
        }
    }
}

void verifyOpenReadOnlyBlockFdLinuxOrThrow(int fd, const std::string& device_path) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    verifyOpenReadOnlyBlockStatAndSysfsLinuxOrThrow(
        st.st_mode, st.st_rdev, device_path, u8Path("/sys"), localGetSystemRootDisks()
    );
}

int localOpenDeviceReadOnly(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    ScopedAutoMountRollbackGuardLinux rollback_guard(trimmed);
    unmountAndVerifyReleasedLinux(device_path, false);
    int fd = -1;
    int last_err = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        fd = ::open(trimmed.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            try {
                setFdCloexec(fd);
                verifyOpenReadOnlyBlockFdLinuxOrThrow(fd, device_path);
                invalidateLinuxCleanPageCacheReadOnly(fd);
                registerDirectOpenFdLinux(fd);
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
            unmountAndVerifyReleasedLinux(device_path, false);
        }
    }
    throw std::runtime_error(Raw2HDManager::I18n::tr("ドライブを開けません (") + device_path + "): " + std::strerror(last_err));
}

void verifyOpenWriteBlockFdLinuxOrThrow(int fd, const std::string& device_path) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    const uint64_t open_fd_bytes = S_ISBLK(st.st_mode) ? queryOpenFdSizeBytesLinux(fd) : 0;
    verifyOpenWriteBlockStatAndSysfsLinuxOrThrow(
        st.st_mode,
        st.st_rdev,
        open_fd_bytes,
        device_path,
        u8Path("/sys"),
        u8Path("/dev"),
        localGetSystemRootDisks()
    );
}

int localOpenDeviceReadWrite(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    ScopedAutoMountRollbackGuardLinux rollback_guard(trimmed);
    unmountAndVerifyReleasedLinux(device_path, true);
    int fd = -1;
    int last_err = 0;
    constexpr int open_flags = O_RDWR | O_EXCL | O_CLOEXEC;
    // O_EXCL + flock(LOCK_EX) でマウント中ファイルシステムおよび systemd-udevd 自動プローブとの競合を防止
    for (int attempt = 0; attempt < 6; ++attempt) {
        fd = ::open(trimmed.c_str(), open_flags);
        if (fd >= 0) {
            setFdCloexec(fd);
            bool locked_ok = false;
            for (int lretry = 0; lretry < 10; ++lretry) {
                if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                    locked_ok = true;
                    break;
                }
                const int flock_err = errno;
                if (flock_err != EWOULDBLOCK && flock_err != EAGAIN && flock_err != EINTR) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            if (locked_ok) {
                try {
                    verifyOpenWriteBlockFdLinuxOrThrow(fd, device_path);
                    invalidateLinuxCleanPageCacheReadOnly(fd);
                    registerDirectOpenFdLinux(fd);
                    rollback_guard.commit();
                    return fd;
                } catch (...) {
                    (void)::flock(fd, LOCK_UN);
                    ::close(fd);
                    throw;
                }
            }
            ::close(fd);
            fd = -1;
            last_err = EBUSY;
        } else {
            const int saved_errno = errno;
            last_err = saved_errno;
            if (saved_errno == EINTR) {
                continue;
            }
        }
        if (last_err != EBUSY && last_err != EAGAIN) {
            break;
        }
        if (attempt + 1 < 6) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            unmountAndVerifyReleasedLinux(device_path, true);
        }
    }
    throw std::runtime_error(Raw2HDManager::I18n::tr("ドライブを書き込みモードで開けません (") + device_path + "): " + std::strerror(last_err));
}

void localCloseDevice(int fd) {
    if (fd < 0) return;
    unregisterDirectOpenFdLinux(fd);
    (void)::flock(fd, LOCK_UN);
    ::close(fd);
}

void validateLinuxIoSpanOrThrow(uint64_t offset, size_t len) {
    if (offset > kMaxLinuxFileOffset ||
        static_cast<uint64_t>(len) > kMaxLinuxFileOffset - offset) {
        throw std::runtime_error(
            std::string(Raw2HDManager::I18n::tr("デバイスシークエラー: ")) + std::strerror(EINVAL)
        );
    }
}

size_t localReadAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス読み込みエラー: ")) + std::strerror(EINVAL));
    }
    validateLinuxIoSpanOrThrow(offset, len);

    size_t total = 0;
    while (total < len) {
        if (shouldAbortWorkerDeviceIo()) {
            throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス読み込みエラー: ")) + "Peer disconnected");
        }
        const size_t chunk = std::min<size_t>(len - total, kRawIoAbortCheckBytes);
        const ssize_t n = ::pread(fd, dst + total, chunk, static_cast<off_t>(offset + total));
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR) continue;
            throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス読み込みエラー: ")) + std::strerror(saved_errno));
        }
        if (n == 0) break;
        total += static_cast<size_t>(n);
    }
    return total;
}

void localWriteAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス書き込みエラー: ")) + std::strerror(EINVAL));
    }
    validateLinuxIoSpanOrThrow(offset, len);

    size_t total = 0;
    while (total < len) {
        if (shouldAbortWorkerDeviceIo()) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
        }
        const size_t chunk = std::min<size_t>(len - total, kRawIoAbortCheckBytes);
        const ssize_t n = ::pwrite(fd, src + total, chunk, static_cast<off_t>(offset + total));
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR) continue;
            throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス書き込みエラー: ")) + std::strerror(saved_errno));
        }
        if (n == 0) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
        }
        total += static_cast<size_t>(n);
    }
}

void localFsyncDevice(int fd) {
    if (fd < 0) return;
    while (true) {
        if (::fsync(fd) == 0) {
            (void)::ioctl(fd, BLKFLSBUF, 0);
            return;
        }
        const int saved_errno = errno;
        if (saved_errno == EINTR) {
            continue;
        }
        throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイスキャッシュ同期 (fsync) エラー: ")) + std::strerror(saved_errno));
    }
}

void clearTrailingGptHeaderIfPresentLinux(int wfd, uint64_t dev_size) {
    const uint32_t sec_sz = queryLinuxSectorSize(wfd);
    if (dev_size < static_cast<uint64_t>(sec_sz) * 2) return;
    const uint64_t total_lbas = dev_size / sec_sz;
    const uint64_t last_lba_off = (total_lbas - 1) * sec_sz;
    std::vector<uint8_t> tail_sec(sec_sz, 0);
    try {
        if (localReadAt(wfd, last_lba_off, tail_sec.data(), tail_sec.size()) == tail_sec.size() &&
            std::memcmp(tail_sec.data(), "EFI PART", 8) == 0) {
            const uint64_t wipe_lbas = std::min<uint64_t>(total_lbas > 1 ? (total_lbas - 1) : 1, 34ULL);
            const uint64_t wipe_off = (total_lbas - wipe_lbas) * sec_sz;
            std::vector<uint8_t> zero_tail(static_cast<size_t>(wipe_lbas * sec_sz), 0x00);
            localWriteAllAt(wfd, wipe_off, zero_tail.data(), zero_tail.size());
        }
    } catch (...) {
    }
}

bool issueScsiSgSimpleCmdLinux(int fd, uint8_t* cdb, uint8_t cdb_len, int timeout_ms) noexcept {
    uint8_t sense[32] = {};
    sg_io_hdr_t io_hdr{};
    io_hdr.interface_id = 'S';
    io_hdr.dxfer_direction = SG_DXFER_NONE;
    io_hdr.cmd_len = cdb_len;
    io_hdr.mx_sb_len = sizeof(sense);
    io_hdr.cmdp = cdb;
    io_hdr.sbp = sense;
    io_hdr.timeout = static_cast<unsigned int>(std::max(1000, timeout_ms));
    if (::ioctl(fd, SG_IO, &io_hdr) != 0) {
        return false;
    }
    return (io_hdr.masked_status == 0) && (io_hdr.host_status == 0) && (io_hdr.driver_status == 0);
}

// 単一機能の専用USBストレージに限り、ハブおよび複合USB機器・複数LUNカードリーダーを巻き込まないことを
// sysfs で検証した上で USB ポートの切り離し (remove) を実行する
bool trySafeSysfsUsbPortPowerOffLinux(
    const std::string& target_disk_kname,
    const std::filesystem::path& sysfs_root
) noexcept {
    if (target_disk_kname.empty() || !isRoot()) return false;
    namespace fs = std::filesystem;
    std::error_code ec_dev;

    const fs::path blk_dev = fs::canonical(sysfs_root / "class/block" / u8Path(target_disk_kname) / "device", ec_dev);
    if (ec_dev || blk_dev.empty()) return false;

    fs::path usb_dev_dir;
    for (fs::path cur = blk_dev; !cur.empty() && cur != cur.root_path(); cur = cur.parent_path()) {
        std::error_code ec1, ec2, ec3;
        if (fs::is_regular_file(cur / "idVendor", ec1) && !ec1 &&
            fs::is_regular_file(cur / "idProduct", ec2) && !ec2 &&
            fs::is_regular_file(cur / "remove", ec3) && !ec3) {
            usb_dev_dir = cur;
            break;
        }
    }
    if (usb_dev_dir.empty()) return false;

    const std::string usb_node_name = pathToUtf8(usb_dev_dir.filename());
    if (usb_node_name.empty() || usb_node_name.rfind("usb", 0) == 0) {
        return false;
    }
    if (toLowerAscii(readFirstLineTrimmedLinux(usb_dev_dir / "bDeviceClass")) == "09") {
        return false;
    }

    std::error_code ec_it;
    for (const auto& ent : fs::directory_iterator(usb_dev_dir, ec_it)) {
        if (ec_it) return false;
        std::error_code ec_d, ec_f;
        if (!ent.is_directory(ec_d) || ec_d) continue;
        const fs::path if_cls_p = ent.path() / "bInterfaceClass";
        if (fs::is_regular_file(if_cls_p, ec_f) && !ec_f) {
            if (toLowerAscii(readFirstLineTrimmedLinux(if_cls_p)) != "08") {
                return false;
            }
        }
    }

    const std::string usb_prefix = pathToUtf8(usb_dev_dir) + "/";
    const fs::path cls_blk = sysfs_root / "class/block";
    std::error_code ec_cls;
    if (fs::is_directory(cls_blk, ec_cls)) {
        std::error_code ec_bit;
        for (const auto& ent : fs::directory_iterator(cls_blk, ec_bit)) {
            if (ec_bit) return false;
            std::error_code ec_cb, ec_pt;
            const fs::path cblk = fs::canonical(ent.path(), ec_cb);
            if (ec_cb || cblk.empty()) continue;
            if (fs::exists(cblk / "partition", ec_pt) && !ec_pt) continue;
            const std::string other_kname = pathToUtf8(cblk.filename());
            if (other_kname.empty() || other_kname == target_disk_kname) continue;
            if (pathToUtf8(cblk).rfind(usb_prefix, 0) == 0) {
                return false;
            }
        }
    }

    const std::string remove_path = pathToUtf8(usb_dev_dir / "remove");
    const int rfd = ::open(remove_path.c_str(), O_WRONLY | O_CLOEXEC);
    if (rfd < 0) return false;
    setFdCloexec(rfd);
    const ssize_t wr = ::write(rfd, "1\n", 2);
    ::close(rfd);
    return wr > 0;
}

bool localEjectDrive(
    const std::string& device_path,
    std::string* err_out,
    const std::function<void()>& pre_unmount_close_cb = nullptr
) {
    ensureNotSystemDiskLinux(device_path);
    const std::string trimmed = trimAscii(device_path);
    // sysfs remove 実行後は /dev シンボリックリンクや sysfs ノードが消滅するため、先にホールディスク名と解除ガードを確定し、
    // FD クローズ〜アンマウント〜SG_IO〜USBポート切り離し完了まで一時 udev 自動マウント抑止を維持する
    const std::string whole_kname = resolveWholeDiskKnameAtSysfsLinux(trimmed, u8Path("/sys"));
    struct ScopedEjectAutoMountReleaseLinux {
        std::string raw_dev;
        std::string whole_dev;
        ~ScopedEjectAutoMountReleaseLinux() {
            if (!whole_dev.empty() && whole_dev != raw_dev) {
                localReleaseTemporaryAutoMountGuard(whole_dev);
            }
            if (!raw_dev.empty()) {
                localReleaseTemporaryAutoMountGuard(raw_dev);
            }
        }
    } guard_release{trimmed, whole_kname.empty() ? std::string() : ("/dev/" + whole_kname)};
    suppressTemporaryAutoMountLinux(trimmed);

    if (pre_unmount_close_cb) {
        pre_unmount_close_cb();
    } else {
        closeAllDirectOpenDevicesLinux();
    }
    ::sync();
    releaseDiskHoldersAndMountsAtSysfsLinux(trimmed, u8Path("/sys"), "/proc/self/mountinfo", "/proc/swaps");
    if (hasRemainingActiveMountsOnDiskLinux(trimmed, u8Path("/sys"), "/proc/self/mountinfo", "/proc/swaps")) {
        if (err_out) *err_out = Raw2HDManager::I18n::tr("OS側で使用中のため取り外せませんでした。");
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    bool scsi_or_ioctl_stopped = false;
    const int fd = ::open(trimmed.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        setFdCloexec(fd);
        struct stat ej_st{};
        if (::fstat(fd, &ej_st) != 0 || !S_ISBLK(ej_st.st_mode)) {
            ::close(fd);
            if (err_out) *err_out = Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path;
            return false;
        }
        (void)::ioctl(fd, BLKFLSBUF, 0);
        uint8_t cdb_sync[10] = {0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        (void)issueScsiSgSimpleCmdLinux(fd, cdb_sync, sizeof(cdb_sync), 5000);
        uint8_t cdb_allow[6] = {0x1E, 0, 0, 0, 0, 0};
        (void)issueScsiSgSimpleCmdLinux(fd, cdb_allow, sizeof(cdb_allow), 3000);
        uint8_t cdb_eject[6] = {0x1B, 0, 0, 0, 0x02, 0};
        uint8_t cdb_stop[6]  = {0x1B, 0, 0, 0, 0x00, 0};
        if (issueScsiSgSimpleCmdLinux(fd, cdb_eject, sizeof(cdb_eject), 8000) ||
            issueScsiSgSimpleCmdLinux(fd, cdb_stop, sizeof(cdb_stop), 8000) ||
            ::ioctl(fd, CDROMEJECT, 0) == 0 ||
            ::ioctl(fd, FDEJECT, 0) == 0) {
            scsi_or_ioctl_stopped = true;
        }
        ::close(fd);
    }

    if (trySafeSysfsUsbPortPowerOffLinux(whole_kname, u8Path("/sys"))) {
        waitForUdevQueueEmptyLinux(2000);
        return true;
    }
    if (scsi_or_ioctl_stopped) {
        return true;
    }
    if (err_out) {
        *err_out = Raw2HDManager::I18n::tr("ボリュームの取り外しに失敗しました。");
    }
    return false;
}

void wipeLayoutOnOpenFdLinux(int wfd, uint64_t dev_size) {
    try {
        constexpr size_t kHeadWipeBytes = 2ULL * 1024ULL * 1024ULL;
        const uint32_t sec_sz = queryLinuxSectorSize(wfd);
        size_t head_zero_len = kHeadWipeBytes;
        if (dev_size > 0 && dev_size < head_zero_len) {
            head_zero_len = static_cast<size_t>((dev_size / sec_sz) * sec_sz);
        }
        if (head_zero_len > 0) {
            std::vector<uint8_t> zero_2m(head_zero_len, 0x00);
            localWriteAllAt(wfd, 0, zero_2m.data(), zero_2m.size());
        }
        clearTrailingGptHeaderIfPresentLinux(wfd, dev_size);
        localFsyncDevice(wfd);
        // 先頭2MiBと末尾GPTをゼロクリアした状態でカーネル上の旧パーティションノード (/dev/sdXN) を即時再読込・消滅させる
        (void)::ioctl(wfd, BLKRRPART, 0);
    } catch (const std::exception& e) {
        if (shouldAbortWorkerDeviceIo()) {
            throw;
        }
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("物理セクタのゼロクリアに失敗しました。USBが書き込み禁止の可能性があります: ") +
            std::string(e.what())
        );
    }
}

void localWipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    ScopedAutoMountRollbackGuardLinux wipe_rollback_guard(device_path);
    const uint64_t total_wipe_bytes = static_cast<uint64_t>(MAX_BLOCKS_LIMIT) * STRIDE_2HD_SIZE;

    // localOpenDeviceReadWrite 内でシステムディスク検証・一時udev自動マウント抑止・ホルダー解放・使用中判定を一括実行し、
    // 書き込みFD (O_RDWR | O_EXCL + flock(LOCK_EX)) を保持したままスキャン〜消去まで一貫処理する
    const int wfd = localOpenDeviceReadWrite(device_path);
    try {
        uint64_t dev_size = queryOpenFdSizeBytesLinux(wfd);
        if (dev_size == 0) {
            dev_size = localGetDeviceSize(device_path);
        }
        uint64_t target_bytes = (dev_size > 0) ? std::min(total_wipe_bytes, dev_size) : total_wipe_bytes;

        if (quick_mode) {
            const int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, target_bytes / STRIDE_2HD_SIZE));
            std::vector<int> detected_slots;
            if (progress_cb) {
                progress_cb(10, 100, Raw2HDManager::I18n::tr("全スロット (") + std::to_string(max_slots) + Raw2HDManager::I18n::tr("枠) の使用状況をスキャン中..."));
            }

            std::vector<uint8_t> probe(4096);
            for (int i = 1; i < max_slots; ++i) {
                if (shouldAbortWorkerDeviceIo()) break;
                size_t got = 0;
                try {
                    got = localReadAt(wfd, static_cast<uint64_t>(i) * STRIDE_2HD_SIZE, probe.data(), probe.size());
                } catch (...) {
                    if (shouldAbortWorkerDeviceIo()) break;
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
                                Raw2HDManager::I18n::tr("スロット使用状況スキャン中... (") + std::to_string(i + 1) + " / " +
                                std::to_string(max_slots) + Raw2HDManager::I18n::tr(" 枠 / ") + std::to_string(detected_slots.size()) + Raw2HDManager::I18n::tr(" 枚検出)"));
                }
            }

            if (shouldAbortWorkerDeviceIo()) {
                throw std::runtime_error(Raw2HDManager::I18n::tr("デバイス書き込みが途中で中断されました。"));
            }
            if (progress_cb) {
                progress_cb(50, 100, Raw2HDManager::I18n::tr("先頭パーティション署名および先頭スロット領域をクリア中..."));
            }
            // 先頭2MiBゼロクリアおよび末尾バックアップGPT消去を実行（直後のオフセット0への重複ゼロ書き込みは省略）
            wipeLayoutOnOpenFdLinux(wfd, dev_size);

            const size_t total_det = detected_slots.size();
            if (total_det > 0) {
                std::vector<uint8_t> mgmt_zero(QUICK_MGMT_CLEAR_SIZE, 0x00);
                for (size_t step = 0; step < total_det; ++step) {
                    const int slot_idx = detected_slots[step];
                    const uint64_t off = static_cast<uint64_t>(slot_idx) * STRIDE_2HD_SIZE;
                    if (dev_size > 0 && off + mgmt_zero.size() > dev_size) break;
                    localWriteAllAt(wfd, off, mgmt_zero.data(), mgmt_zero.size());
                    if (progress_cb && ((step % 10 == 0) || (step + 1 == total_det))) {
                        const int pct = 60 + static_cast<int>((static_cast<double>(step + 1) / static_cast<double>(total_det)) * 35.0);
                        progress_cb(pct, 100,
                                    Raw2HDManager::I18n::tr("検出スロットをピンポイント消去中... (") + std::to_string(step + 1) + " / " +
                                    std::to_string(total_det) + Raw2HDManager::I18n::tr(" 枚 / スロット ") + formatSlotIndex(slot_idx) + ")");
                    }
                }
            } else if (progress_cb) {
                progress_cb(90, 100, Raw2HDManager::I18n::tr("後続の使用済みスロットなし（先頭スロットのみクリア完了）"));
            }
            localFsyncDevice(wfd);
            localCloseDevice(wfd);
            waitForUdevQueueEmptyLinux(3000);
            ::sync();
            wipe_rollback_guard.commit();
            if (progress_cb) progress_cb(100, 100, Raw2HDManager::I18n::tr("完了"));
            return;
        }

        // 正確性優先モード：最初にパーティション署名と末尾GPT署名を確実に除去してから対象全領域へ実ゼロ書き込みを実行
        wipeLayoutOnOpenFdLinux(wfd, dev_size);

        const uint32_t sec_sz = queryLinuxSectorSize(wfd);
        target_bytes = (target_bytes / sec_sz) * sec_sz;
        const size_t batch_size = STRIDE_2HD_SIZE * 20;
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
                            Raw2HDManager::I18n::tr("全領域一括ゼロクリア中... (") + std::to_string(written / (1024ULL * 1024ULL)) + " / " +
                            std::to_string(target_bytes / (1024ULL * 1024ULL)) + " MB)");
            }
        }
        localFsyncDevice(wfd);
    } catch (...) {
        localCloseDevice(wfd);
        throw;
    }
    localCloseDevice(wfd);

    waitForUdevQueueEmptyLinux(3000);
    ::sync();
    wipe_rollback_guard.commit();
    if (progress_cb) progress_cb(100, 100, Raw2HDManager::I18n::tr("一括ゼロクリア完了"));
}

bool isForegroundInteractiveTtyLinux() noexcept {
    if (::isatty(STDIN_FILENO) == 0) {
        return false;
    }
    const pid_t fg_pgrp = ::tcgetpgrp(STDIN_FILENO);
    if (fg_pgrp <= 0) {
        return false;
    }
    return fg_pgrp == ::getpgrp();
}

pid_t spawnEscalatedWorkerProcess(
    const std::string& escalator_abs_path,
    bool is_sudo,
    bool non_interactive_sudo,
    const std::string& exe_path,
    const std::string& sock_path,
    uint32_t my_pid
) {
    if (escalator_abs_path.empty() || escalator_abs_path[0] != '/') {
        return -1;
    }
    // fork 前に argv・浄化済み envp・上限 FD 数をすべて構築完了する（fork 後のヒープ確保ゼロ）
    const std::string pid_str = std::to_string(my_pid);
    std::vector<char*> argv;
    argv.reserve(7);
    argv.push_back(const_cast<char*>(escalator_abs_path.c_str()));
    if (is_sudo && non_interactive_sudo) {
        argv.push_back(const_cast<char*>("-n"));
    }
    argv.push_back(const_cast<char*>(exe_path.c_str()));
    argv.push_back(const_cast<char*>("--io-worker"));
    argv.push_back(const_cast<char*>(sock_path.c_str()));
    argv.push_back(const_cast<char*>(pid_str.c_str()));
    argv.push_back(nullptr);

    std::vector<std::string> clean_env_storage = buildSanitizedHostCommandEnvLinux();
    std::vector<char*> envp;
    envp.reserve(clean_env_storage.size() + 1);
    for (auto& e_str : clean_env_storage) {
        envp.push_back(e_str.data());
    }
    envp.push_back(nullptr);

    const long max_fd_hint = ::sysconf(_SC_OPEN_MAX);

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        if (non_interactive_sudo || !is_sudo) {
            // バックグラウンド起動や pkexec 起動時の端末読み取りによる SIGTTIN 停止を確実に防止
            ::signal(SIGTTIN, SIG_IGN);
            ::signal(SIGTTOU, SIG_IGN);
            const int devnull = ::open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                (void)::dup2(devnull, STDIN_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
        }
        (void)::chdir("/");
        closeAllFdsFrom3AsyncSafe(max_fd_hint);
        ::execve(escalator_abs_path.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    return pid;
}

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

        const std::string sock_full = dir_full + "/io.sock";
        struct stat sock_st{};
        if (::lstat(sock_full.c_str(), &sock_st) == 0 && S_ISSOCK(sock_st.st_mode)) {
            (void)::unlink(sock_full.c_str());
        }
        (void)::rmdir(dir_full.c_str());
    }
    ::closedir(dirp);
}

} // namespace

bool DeviceIo::initElevatedWorker(std::string* err_out, bool* user_canceled_out) {
    if (user_canceled_out) *user_canceled_out = false;
    cleanupStaleIpcDirsInDirPosix("/tmp");
    if (isRoot()) return true;
    if (t_inWorkerRpc) {
        if (err_out) *err_out = Raw2HDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
        return false;
    }
    {
        std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
        if (g_clientSock >= 0 && !g_deferCloseSockOnBusyExit.load()) return true;
        if (g_deferCloseSockOnBusyExit.load()) {
            closeClientSockUnlocked(true);
        }
    }

    std::string exe_path = getExecutablePathLinux();
    struct stat exe_st{};
    if (exe_path.empty() || exe_path[0] != '/' ||
        ::stat(exe_path.c_str(), &exe_st) != 0 || !S_ISREG(exe_st.st_mode) ||
        ::access(exe_path.c_str(), X_OK) != 0) {
        if (err_out) *err_out = Raw2HDManager::I18n::tr("実行ファイルパスの取得に失敗しました。");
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
        if (err_out) *err_out = std::string(Raw2HDManager::I18n::tr("IPC用一時フォルダの作成に失敗しました: ")) + std::strerror(saved_errno);
        return false;
    }
    std::string sock_path = ipc_dir + "/io.sock";
    if (sock_path.size() >= sizeof(sockaddr_un{}.sun_path)) {
        ::rmdir(ipc_dir.c_str());
        if (err_out) *err_out = std::string(Raw2HDManager::I18n::tr("IPCソケットパスが上限長を超えています: ")) + sock_path;
        return false;
    }

    const char* disp = std::getenv("DISPLAY");
    const char* wdisp = std::getenv("WAYLAND_DISPLAY");
    const bool has_gui_session = (disp && disp[0] != '\0') || (wdisp && wdisp[0] != '\0');
    auto isExecutableRegularFileLinux = [](const char* path) noexcept -> bool {
        struct stat st{};
        return path && (::stat(path, &st) == 0) && S_ISREG(st.st_mode) && (::access(path, X_OK) == 0);
    };
    const std::string pkexec_path = isExecutableRegularFileLinux("/usr/bin/pkexec")
        ? std::string("/usr/bin/pkexec")
        : std::string();
    const bool has_pkexec = !pkexec_path.empty();
    const bool is_fg_tty = isForegroundInteractiveTtyLinux();
    std::string sudo_path;
    if (isExecutableRegularFileLinux("/usr/bin/sudo")) {
        sudo_path = "/usr/bin/sudo";
    } else if (isExecutableRegularFileLinux("/bin/sudo")) {
        sudo_path = "/bin/sudo";
    }
    const bool has_sudo = !sudo_path.empty();

    auto waitForConnectOrExit = [&](pid_t child_pid, int& out_sock, int& out_exit_code) -> bool {
        out_sock = -1;
        out_exit_code = -1;
        for (int attempt = 0; attempt < 600; ++attempt) {
            int s = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (s >= 0) {
                sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
                if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                    setFdCloexec(s);
                    out_sock = s;
                    return true;
                }
                ::close(s);
            }
            int wstatus = 0;
            pid_t w = ::waitpid(child_pid, &wstatus, WNOHANG);
            if (w == child_pid) {
                if (WIFEXITED(wstatus)) {
                    out_exit_code = WEXITSTATUS(wstatus);
                } else {
                    out_exit_code = 128;
                }
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        // setuid-root の pkexec に対する非特権親からの SIGTERM は EPERM になり得るため、
        // 先に IPC ディレクトリを除去して遅延起動ワーカーをフェイルクローズさせた上で非ブロッキング回収する
        ::unlink(sock_path.c_str());
        ::rmdir(ipc_dir.c_str());
        (void)::kill(child_pid, SIGTERM);
        for (int i = 0; i < 5; ++i) {
            int wstatus = 0;
            if (::waitpid(child_pid, &wstatus, WNOHANG) == child_pid) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };

    int sock = -1;
    pid_t active_pid = -1;
    int exit_code = -1;
    bool tried_interactive_sudo = false;

    if (has_gui_session && has_pkexec) {
        active_pid = spawnEscalatedWorkerProcess(pkexec_path, false, false, exe_path, sock_path, my_pid);
        if (active_pid > 0) {
            if (!waitForConnectOrExit(active_pid, sock, exit_code)) {
                active_pid = -1;
                if (exit_code == 126) {
                    ::unlink(sock_path.c_str());
                    ::rmdir(ipc_dir.c_str());
                    if (user_canceled_out) *user_canceled_out = true;
                    if (err_out) *err_out = Raw2HDManager::I18n::tr("ユーザーによって管理者認証がキャンセルされました。");
                    return false;
                }
                // Polkit エージェント不在等で即時失敗した場合、フォアグラウンドTTYなら対話 sudo、非TTYなら SIGTTIN を防ぐ sudo -n でフォールバック
                if (exit_code > 0 && is_fg_tty && has_sudo) {
                    tried_interactive_sudo = true;
                    active_pid = spawnEscalatedWorkerProcess(sudo_path, true, false, exe_path, sock_path, my_pid);
                    if (active_pid > 0 && !waitForConnectOrExit(active_pid, sock, exit_code)) {
                        active_pid = -1;
                    }
                } else if (exit_code > 0 && !is_fg_tty) {
                    if (has_sudo) {
                        active_pid = spawnEscalatedWorkerProcess(sudo_path, true, true, exe_path, sock_path, my_pid);
                        if (active_pid > 0 && !waitForConnectOrExit(active_pid, sock, exit_code)) {
                            active_pid = -1;
                        }
                    }
                    if (sock < 0) {
                        ::unlink(sock_path.c_str());
                        ::rmdir(ipc_dir.c_str());
                        if (err_out) *err_out = Raw2HDManager::I18n::tr("Polkit (pkexec) が利用できない環境です。ターミナルから起動してください。");
                        return false;
                    }
                }
            }
        }
    } else if (is_fg_tty && has_sudo) {
        tried_interactive_sudo = true;
        active_pid = spawnEscalatedWorkerProcess(sudo_path, true, false, exe_path, sock_path, my_pid);
        if (active_pid > 0 && !waitForConnectOrExit(active_pid, sock, exit_code)) {
            active_pid = -1;
        }
    } else if (has_sudo) {
        // バックグラウンドTTY起動 (./Raw2HDManager &) や非TTY起動では SIGTTIN 停止を防ぐため必ず非対話 sudo -n のみ試行する
        active_pid = spawnEscalatedWorkerProcess(sudo_path, true, true, exe_path, sock_path, my_pid);
        if (active_pid > 0 && !waitForConnectOrExit(active_pid, sock, exit_code)) {
            active_pid = -1;
            ::unlink(sock_path.c_str());
            ::rmdir(ipc_dir.c_str());
            if (err_out) *err_out = Raw2HDManager::I18n::tr("Polkit (pkexec) が利用できない環境です。ターミナルから起動してください。");
            return false;
        }
    } else {
        ::rmdir(ipc_dir.c_str());
        if (err_out) *err_out = Raw2HDManager::I18n::tr("Polkit (pkexec) が利用できない環境です。ターミナルから起動してください。");
        return false;
    }

    if (sock < 0) {
        ::unlink(sock_path.c_str());
        ::rmdir(ipc_dir.c_str());
        const bool is_cancel = (exit_code == 126) || (tried_interactive_sudo && exit_code == 1);
        if (user_canceled_out) *user_canceled_out = is_cancel;
        if (err_out) {
            if (is_cancel) {
                *err_out = Raw2HDManager::I18n::tr("ユーザーによって管理者認証がキャンセルされました。");
            } else if (exit_code > 0) {
                *err_out = Raw2HDManager::I18n::tr("管理者I/Oワーカーでエラーが発生しました。");
            } else {
                *err_out = Raw2HDManager::I18n::tr("管理者I/Oワーカーとのソケット接続がタイムアウトしました。");
            }
        }
        return false;
    }

    {
        std::lock_guard<std::timed_mutex> lock(g_ipcMutex);
        closeClientSockUnlocked(false);
        g_clientSock = sock;
        g_clientSockAtomic.store(sock);
        g_workerPid = active_pid;
        g_ipcDir = ipc_dir;
        g_ipcSockPath = sock_path;
        g_deferCloseSockOnBusyExit.store(false);
    }

    try {
        (void)callWorkerRpc(IpcCmd::Ping, {});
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
        closeAllDirectOpenDevicesLinux();
        clearAllSuppressedAutoMountsLinux();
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
            // 既にタイムアウト・SHUT_RDWR 済みの場合は二重待機せず遅延クローズを完了
            timed_out = true;
            closeClientSockUnlocked(false);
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
            setSocketIoTimeoutsMs(g_clientSock, 0);
            if (timed_out) {
                (void)::shutdown(g_clientSock, SHUT_RDWR);
            }
            closeClientSockUnlocked(false);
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
                if (!computeRemainingDeadlineMs(deadline, rem_ms)) {
                    (void)::waitpid(pid_to_reap, nullptr, WNOHANG);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(rem_ms, 25)));
            }
        }
    }
}

void DeviceIo::setWorkerLanguage(bool is_english) {
    if (t_inWorkerRpc || g_deferCloseSockOnBusyExit.load()) return;
    if (!shouldUseWorkerProxy()) return;
    try {
        std::vector<uint8_t> req;
        appendU32(req, is_english ? 1u : 0u);
        (void)callWorkerRpc(IpcCmd::SetLang, req);
    } catch (...) {
    }
}

int DeviceIo::runElevatedWorkerServer(const std::string& sock_path, uint32_t parent_pid) {
    g_isWorkerProcess.store(true);
    g_workerPeerDisconnected.store(false);
    g_workerTerminateRequested = 0;
    ::signal(SIGPIPE, SIG_IGN);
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
    // シンボリックリンク追従を防ぐため lstat で正規 0700 ディレクトリであることを厳格検証
    if (::lstat(dir_path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) != 0700) {
        return 1;
    }
    const uid_t allowed_uid = st.st_uid;
    const gid_t allowed_gid = st.st_gid;

    int sig_pipe[2] = {-1, -1};
    int watch_stop_pipe[2] = {-1, -1};
    if (!createCloexecNonblockPipe(sig_pipe) || !createCloexecNonblockPipe(watch_stop_pipe)) {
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
    sa_new.sa_handler = workerSignalHandler;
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
    setFdCloexec(listen_fd);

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

    int client_fd = -1;
    const auto accept_deadline = SteadyClock::now() + std::chrono::seconds(15);
    while (SteadyClock::now() < accept_deadline) {
        if (g_workerTerminateRequested != 0) {
            break;
        }
        if (::kill(static_cast<pid_t>(parent_pid), 0) != 0 && errno == ESRCH) {
            ::close(listen_fd);
            ::unlink(sock_path.c_str());
            ::rmdir(dir_path.c_str());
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
                setFdCloexec(cfd);
                ucred cred{};
                socklen_t cred_len = sizeof(cred);
                if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
                    cred.uid != allowed_uid ||
                    static_cast<uint32_t>(cred.pid) != parent_pid) {
                    ::close(cfd);
                    continue;
                }
                client_fd = cfd;
                break;
            }
        }
    }

    ::close(listen_fd);
    if (client_fd < 0) {
        ::unlink(sock_path.c_str());
        ::rmdir(dir_path.c_str());
        return 1;
    }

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
            wpfd[1].events = POLLERR | POLLHUP | POLLRDHUP;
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
            if (prc > 0 && (wpfd[1].revents & (POLLERR | POLLHUP | POLLRDHUP)) && !handling_normal_shutdown.load()) {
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
                if (!computeRemainingDeadlineMs(failsafe_deadline, rem_ms)) {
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
                tryCloseAllDirectOpenDevicesFailsafeLinux();
                {
                    std::unique_lock<std::mutex> ulk(g_udevSuppressMutex, std::try_to_lock);
                    if (ulk.owns_lock()) {
                        for (const auto& kv : g_activeUdevRuleFilesByDisk) {
                            (void)::unlink(kv.second.c_str());
                        }
                    }
                }
                (void)::unlink(sock_path.c_str());
                (void)::rmdir(dir_path.c_str());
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

    if (isRoot()) {
        ensureStaleUdevSuppressRulesCleanedOnceLinux();
    }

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
            if (kv.second >= 0) localCloseDevice(kv.second);
        }
        open_fds.clear();
        closeAllDirectOpenDevicesLinux();
    };

    while (!shouldAbortWorkerDeviceIo()) {
        uint32_t cmd_raw = 0;
        std::vector<uint8_t> req;
        if (!recvFrame(client_fd, cmd_raw, req, sig_pipe[0])) {
            break;
        }
        const IpcCmd cmd = static_cast<IpcCmd>(cmd_raw);
        if (cmd == IpcCmd::Shutdown) {
            handling_normal_shutdown.store(true);
            closeAllOpenFds();
            clearAllSuppressedAutoMountsLinux();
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
                    auto disks = localGetSystemRootDisks();
                    appendU32(resp, static_cast<uint32_t>(disks.size()));
                    for (const auto& d : disks) appendString(resp, d);
                    break;
                }
                case IpcCmd::ListUsbDrives:
                case IpcCmd::ListRealFddDrives: {
                    const auto drives = (cmd == IpcCmd::ListUsbDrives)
                        ? localListUsbDrives()
                        : localListRealFddDrives();
                    appendU32(resp, static_cast<uint32_t>(drives.size()));
                    for (const auto& d : drives) {
                        appendString(resp, d.device_id);
                        appendString(resp, d.display_name);
                        appendU64(resp, d.size_bytes);
                    }
                    break;
                }
                case IpcCmd::GetDeviceSize: {
                    std::string dev;
                    if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    appendU64(resp, localGetDeviceSize(dev));
                    break;
                }
                case IpcCmd::UnmountDevice: {
                    std::string dev;
                    if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    localUnmountDeviceOnly(dev);
                    break;
                }
                case IpcCmd::EjectDevice: {
                    std::string dev;
                    if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    std::string eerr;
                    const bool ok = localEjectDrive(dev, &eerr, closeAllOpenFds);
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
                    localWipeDedicatedRawUsb(dev, quick_u != 0, [client_fd, cancel_rfd](int cur, int tot, const std::string& msg) {
                        if (shouldAbortWorkerDeviceIo()) return;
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
                    ScopedAutoMountRollbackGuardLinux ipc_open_rollback(dev);
                    const int real_fd = (cmd == IpcCmd::OpenReadWrite)
                        ? localOpenDeviceReadWrite(dev)
                        : localOpenDeviceReadOnly(dev);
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
                        localCloseDevice(real_fd);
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
                            localCloseDevice(it->second);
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
                    size_t got = localReadAt(it->second, off, buf.data(), len);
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
                    localWriteAllAt(it->second, off, req.data() + pos, len);
                    break;
                }
                case IpcCmd::FsyncDevice: {
                    worker_wrote_any = true;
                    uint32_t id = 0;
                    if (!readU32(req, pos, id)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    auto it = open_fds.find(static_cast<int>(id));
                    if (it != open_fds.end()) {
                        localFsyncDevice(it->second);
                    }
                    break;
                }
                case IpcCmd::SyncSystem:
                    ::sync();
                    break;
                case IpcCmd::UnsuppressAutoMount: {
                    std::string dev;
                    if (!readString(req, pos, dev)) throw std::runtime_error(I18n::tr("IPCプロトコルのペイロードが不正です。"));
                    localReleaseTemporaryAutoMountGuard(dev);
                    break;
                }
                default:
                    throw std::runtime_error(I18n::tr("未対応のIPCコマンドです。"));
            }
        } catch (const std::exception& ex) {
            if (shouldAbortWorkerDeviceIo()) break;
            status = IPC_STATUS_ERR;
            resp.clear();
            appendString(resp, ex.what());
        }

        if (!sendFrame(client_fd, status, resp, sig_pipe[0])) {
            break;
        }
    }

    // デバイスクローズ・抑止解除完了後に watchdog を停止する順序を厳守
    closeAllOpenFds();
    clearAllSuppressedAutoMountsLinux();
    stopWatchdogCleanly();
    ::close(client_fd);
    ::unlink(sock_path.c_str());
    ::rmdir(dir_path.c_str());
    return 0;
}

namespace {

void appendWorkerSystemRootDisksLinux(std::set<std::string>& out) {
    if (!shouldUseWorkerProxy()) return;
    try {
        auto resp = callWorkerRpc(IpcCmd::GetSystemRootDisks, {});
        size_t pos = 0;
        uint32_t cnt = 0;
        if (readU32(resp, pos, cnt) && cnt <= kMaxDriveReserveCount) {
            for (uint32_t i = 0; i < cnt; ++i) {
                std::string s;
                if (!readString(resp, pos, s)) break;
                out.insert(std::move(s));
            }
        }
    } catch (...) {
    }
}

void ensureNotSystemDiskGuiPrecheckLinux(const std::string& device_path, bool require_whole_disk_for_write = false) {
    const std::string trimmed = trimAscii(device_path);
    if (trimmed.empty()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("対象デバイスパスが空です。"));
    }
    const bool path_ok = require_whole_disk_for_write
        ? isValidLinuxRawWriteDiskPathAtSysfs(trimmed, u8Path("/sys"), true)
        : isValidLinuxRawDevicePath(trimmed);
    if (!path_ok) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    struct stat st{};
    if (::stat(trimmed.c_str(), &st) == 0 && !S_ISBLK(st.st_mode)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
    }
    if (isDeviceInSystemDiskSetLinux(trimmed, DeviceIo::getSystemRootDisks())) {
        throw std::runtime_error(
            require_whole_disk_for_write
                ? Raw2HDManager::I18n::tr("システムディスクへの書き込み・消去操作は安全ガードにより拒否されました。")
                : Raw2HDManager::I18n::tr("システムディスクへのアクセス・操作は安全ガードにより拒否されました。")
        );
    }
}

std::vector<UsbDriveInfo> callWorkerListDrivesFilteredLinux(IpcCmd cmd, const std::set<std::string>& merged_sys_disks) {
    const auto resp = callWorkerRpc(cmd, {});
    size_t pos = 0;
    uint32_t cnt = 0;
    if (!readU32(resp, pos, cnt) || cnt > kMaxDriveReserveCount) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
    }
    std::vector<UsbDriveInfo> out;
    out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        UsbDriveInfo info;
        if (!readString(resp, pos, info.device_id) ||
            !readString(resp, pos, info.display_name) ||
            !readU64(resp, pos, info.size_bytes)) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        if (!isDeviceInSystemDiskSetLinux(info.device_id, merged_sys_disks)) {
            out.push_back(std::move(info));
        }
    }
    return out;
}

int callWorkerOpenDeviceLinux(const std::string& device_path, bool writable) {
    ensureNotSystemDiskGuiPrecheckLinux(device_path, writable);
    std::vector<uint8_t> req;
    appendString(req, device_path);
    const auto resp = callWorkerRpc(writable ? IpcCmd::OpenReadWrite : IpcCmd::OpenReadOnly, req);
    size_t pos = 0;
    uint32_t id = 0;
    if (!readU32(resp, pos, id)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
    }
    return static_cast<int>(id);
}

} // namespace

std::set<std::string> DeviceIo::getSystemRootDisks() {
    if (!isRoot() && !g_isWorkerProcess.load() && !shouldUseWorkerProxy()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
    }
    std::set<std::string> out = localGetSystemRootDisks();
    appendWorkerSystemRootDisksLinux(out);
    return out;
}

std::vector<UsbDriveInfo> DeviceIo::listUsbDrives() {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerListDrivesFilteredLinux(IpcCmd::ListUsbDrives, getSystemRootDisks());
    }
    return localListUsbDrives();
}

std::vector<UsbDriveInfo> DeviceIo::listRealFddDrives() {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerListDrivesFilteredLinux(IpcCmd::ListRealFddDrives, getSystemRootDisks());
    }
    return localListRealFddDrives();
}

uint64_t DeviceIo::getDeviceSize(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxy()) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("管理者I/Oワーカーに接続されていません。"));
        }
        if (!isValidLinuxRawDevicePath(device_path)) {
            return 0;
        }
        std::vector<uint8_t> req;
        appendString(req, device_path);
        auto resp = callWorkerRpc(IpcCmd::GetDeviceSize, req);
        size_t pos = 0;
        uint64_t sz = 0;
        if (!readU64(resp, pos, sz)) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
        }
        return sz;
    }
    return localGetDeviceSize(device_path);
}

void DeviceIo::unmountDeviceOnly(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckLinux(device_path);
        std::vector<uint8_t> req;
        appendString(req, device_path);
        (void)callWorkerRpc(IpcCmd::UnmountDevice, req);
        return;
    }
    localUnmountDeviceOnly(device_path);
}

void DeviceIo::releaseTemporaryAutoMountGuard(const std::string& device_path) {
    const std::string trimmed = trimAscii(device_path);
    if (!isValidLinuxRawDevicePath(trimmed)) {
        return;
    }
    if (shouldUseWorkerProxy()) {
        if (t_inWorkerRpc || g_deferCloseSockOnBusyExit.load()) return;
        try {
            std::vector<uint8_t> req;
            appendString(req, trimmed);
            (void)callWorkerRpc(IpcCmd::UnsuppressAutoMount, req);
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
            throw std::runtime_error(Raw2HDManager::I18n::tr("対象デバイスパスが空です。"));
        }
        if (!isValidLinuxRawDevicePath(trimmed)) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("不正なデバイスパスが指定されました: ") + device_path);
        }
        if (err_out) *err_out = Raw2HDManager::I18n::tr("管理者I/Oワーカーに接続されていません。");
        return false;
    }
    ensureNotSystemDiskGuiPrecheckLinux(device_path);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req;
        appendString(req, device_path);
        try {
            auto resp = callWorkerRpc(IpcCmd::EjectDevice, req);
            size_t pos = 0;
            uint32_t ok_u = 0;
            std::string eerr;
            if (readU32(resp, pos, ok_u)) {
                (void)readString(resp, pos, eerr);
                if (err_out) *err_out = eerr;
                return ok_u != 0;
            }
        } catch (const std::exception& ex) {
            if (err_out) *err_out = ex.what();
            return false;
        }
        return false;
    }
    return localEjectDrive(device_path, err_out);
}

void DeviceIo::syncSystem() {
    if (shouldUseWorkerProxy()) {
        try {
            (void)callWorkerRpc(IpcCmd::SyncSystem, {});
        } catch (...) {
        }
        return;
    }
    ::sync();
}

int DeviceIo::openDeviceReadOnly(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerOpenDeviceLinux(device_path, false);
    }
    return localOpenDeviceReadOnly(device_path);
}

int DeviceIo::openDeviceReadWrite(const std::string& device_path) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        return callWorkerOpenDeviceLinux(device_path, true);
    }
    return localOpenDeviceReadWrite(device_path);
}

void DeviceIo::closeDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        if (!shouldUseWorkerProxy()) return;
        std::vector<uint8_t> req;
        appendU32(req, static_cast<uint32_t>(fd));
        try {
            (void)callWorkerRpc(IpcCmd::CloseDevice, req);
        } catch (...) {
        }
        return;
    }
    localCloseDevice(fd);
}

size_t DeviceIo::readAt(int fd, uint64_t offset, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (dst == nullptr) {
        throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス読み込みエラー: ")) + std::strerror(EINVAL));
    }
    validateLinuxIoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        constexpr size_t kMaxChunk = 4ULL * 1024ULL * 1024ULL;
        size_t total = 0;
        while (total < len) {
            uint32_t req_len = static_cast<uint32_t>(std::min<size_t>(len - total, kMaxChunk));
            std::vector<uint8_t> req;
            appendU32(req, static_cast<uint32_t>(fd));
            appendU64(req, offset + total);
            appendU32(req, req_len);
            auto resp = callWorkerRpc(IpcCmd::ReadAt, req);
            size_t pos = 0;
            uint32_t got = 0;
            if (!readU32(resp, pos, got) || got > resp.size() - pos || got > req_len) {
                throw std::runtime_error(Raw2HDManager::I18n::tr("IPCプロトコルのペイロードが不正です。"));
            }
            if (got == 0) break;
            std::memcpy(dst + total, resp.data() + pos, got);
            total += got;
            if (got < req_len) break;
        }
        return total;
    }
    return localReadAt(fd, offset, dst, len);
}

void DeviceIo::writeAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len) {
    if (len == 0) return;
    if (src == nullptr) {
        throw std::runtime_error(std::string(Raw2HDManager::I18n::tr("デバイス書き込みエラー: ")) + std::strerror(EINVAL));
    }
    validateLinuxIoSpanOrThrow(offset, len);
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        constexpr size_t kMaxChunk = 4ULL * 1024ULL * 1024ULL;
        size_t total = 0;
        while (total < len) {
            size_t chunk_len = std::min<size_t>(len - total, kMaxChunk);
            std::vector<uint8_t> req;
            req.reserve(16 + chunk_len);
            appendU32(req, static_cast<uint32_t>(fd));
            appendU64(req, offset + total);
            appendU32(req, static_cast<uint32_t>(chunk_len));
            req.insert(req.end(), src + total, src + total + chunk_len);
            (void)callWorkerRpc(IpcCmd::WriteAllAt, req);
            total += chunk_len;
        }
        return;
    }
    localWriteAllAt(fd, offset, src, len);
}

void DeviceIo::fsyncDevice(int fd) {
    if (fd < 0) return;
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        std::vector<uint8_t> req;
        appendU32(req, static_cast<uint32_t>(fd));
        (void)callWorkerRpc(IpcCmd::FsyncDevice, req);
        return;
    }
    localFsyncDevice(fd);
}

void DeviceIo::wipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb) {
    if (shouldUseWorkerProxy() || (!isRoot() && !g_isWorkerProcess.load())) {
        ensureNotSystemDiskGuiPrecheckLinux(device_path, true);
        std::vector<uint8_t> req;
        appendString(req, device_path);
        appendU32(req, quick_mode ? 1u : 0u);
        (void)callWorkerRpc(IpcCmd::WipeDedicatedRawUsb, req, progress_cb);
        return;
    }
    localWipeDedicatedRawUsb(device_path, quick_mode, progress_cb);
}

void DeviceIo::setLastCommittedDrive(const std::string& device_path) {
    g_lastCommittedDrive = device_path;
}

void DeviceIo::releaseDriveOnExit() {
    const bool had_committed = !g_lastCommittedDrive.empty();
    g_lastCommittedDrive.clear();

    // Windows 版と対称に、ワーカー接続時は直後の shutdownElevatedWorker() (IpcCmd::Shutdown) が
    // オープン済みFD解放・一時udevルール解除・sync を一括実行するため、ここでの二重同期ソケットRPCは行わず、
    // 自プロセス直接保持リソースのみ確実に解放する
    if (g_isWorkerProcess.load() || isRoot()) {
        closeAllDirectOpenDevicesLinux();
        clearAllSuppressedAutoMountsLinux();
        if (had_committed) {
            ::sync();
        }
    }
}

} // namespace Raw2HDManager
