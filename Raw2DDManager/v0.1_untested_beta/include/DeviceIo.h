#ifndef DEVICE_IO_H
#define DEVICE_IO_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace Raw2DDManager {

using ProgressCallback = std::function<void(int, int, const std::string&)>;

struct UsbDriveInfo {
    std::string device_id;    // 例: "/dev/sdb", "/dev/disk2", "\\.\PhysicalDrive1"
    std::string display_name; // 例: "[ 3.7GB / 最大1000枚 ] /dev/sdb (SanDisk ...)"
    uint64_t size_bytes = 0;
};

class DeviceIo {
public:
    // Windows / macOS / Linux 特権分離（D&D維持）用：起動時1回昇格・常駐I/Oワーカー制御
    static bool initElevatedWorker(std::string* err_out = nullptr, bool* user_canceled_out = nullptr);
    static void shutdownElevatedWorker();
    static void setWorkerLanguage(bool is_english);
    static int runElevatedWorkerServer(const std::string& pipe_name, uint32_t parent_pid);

    static std::set<std::string> getSystemRootDisks();
    static std::vector<UsbDriveInfo> listUsbDrives();
    static std::vector<UsbDriveInfo> listRealFddDrives();
    static uint64_t getDeviceSize(const std::string& device_path);

    static void unmountDeviceOnly(const std::string& device_path);
    static void releaseTemporaryAutoMountGuard(const std::string& device_path);
    static bool ejectDrive(const std::string& device_path, std::string* err_out = nullptr);
    static void syncSystem();

    static void wipeDedicatedRawUsb(const std::string& device_path, bool quick_mode, ProgressCallback progress_cb);

    static void setLastCommittedDrive(const std::string& device_path);
    static void releaseDriveOnExit();

    // 低レベル生デバイスI/O (POSIX pread/pwrite/fsync または Win32 / 常駐ワーカー経由)
    static int openDeviceReadOnly(const std::string& device_path);
    static int openDeviceReadWrite(const std::string& device_path);
    static void closeDevice(int fd);
    static size_t readAt(int fd, uint64_t offset, uint8_t* dst, size_t len);
    static void writeAllAt(int fd, uint64_t offset, const uint8_t* src, size_t len);
    static void fsyncDevice(int fd);

};

} // namespace Raw2DDManager

#endif // DEVICE_IO_H
