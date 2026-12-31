#include "I18nQt.h"
#include "MainWindow.h"
#include "DeviceIo.h"
#include "Dialogs.h"
#include "Fat12Engine.h"
#include "HfeEngine.h"
#include "Utils.h"
#include "ZipArchive.h"

#include <QStringList>
#include <QAbstractButton>
#include <QFont>
#include <QFontMetrics>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEvent>
#include <QMimeData>
#include <QUrl>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QSignalBlocker>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QSettings>
#include <QSizePolicy>
#include <QSplitterHandle>
#include <QGuiApplication>
#include <QScreen>
#include <QScrollBar>
#include <QStatusBar>
#include <QTabBar>
#include <QWindow>
#include <QTimer>
#include <QVBoxLayout>

#include <functional>
#include <memory>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <QLocale>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

namespace Raw2DDManager {

namespace {

const char* privilegeLabelText() {
#if defined(_WIN32)
    if (isRoot()) return "Administrator";
#else
    if (isRoot()) return "root";
#endif
    return Raw2DDManager::I18n::tr("User GUI + Admin IO (D&D対応)");
}

std::vector<uint8_t> readFullSlotDataOrThrow(int fd, int slot_idx) {
    std::vector<uint8_t> buf(SLOT_DATA_MAX_SIZE, 0x00);
    const size_t got = DeviceIo::readAt(
        fd,
        static_cast<uint64_t>(slot_idx) * STRIDE_2DD_SIZE,
        buf.data(),
        buf.size()
    );
    buf.resize(got);
    if (got < SLOT_DATA_MAX_SIZE) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("ディスクの読み取りが途中で終了しました（読取: ") + std::to_string(got) +
            Raw2DDManager::I18n::tr(" / 想定: ") + std::to_string(SLOT_DATA_MAX_SIZE) +
            Raw2DDManager::I18n::tr(" Bytes）。\nメディアの劣化・不良セクタ・ドライブ非対応フォーマットの可能性があります。")
        );
    }
    return buf;
}

SlotSnapshot makeSnapshot(const std::vector<SlotBlockPtr>& blocks) {
    SlotSnapshot snap;
    snap.reserve(blocks.size());
    for (const auto& b : blocks) {
        if (b != nullptr) {
            snap.emplace_back(*b);
        } else {
            snap.emplace_back(std::nullopt);
        }
    }
    return snap;
}

std::vector<SlotBlockPtr> restoreFromSnapshot(const SlotSnapshot& snap) {
    std::vector<SlotBlockPtr> blocks;
    blocks.reserve(snap.size());
    for (const auto& item : snap) {
        if (item.has_value()) {
            blocks.push_back(std::make_unique<std::vector<uint8_t>>(*item));
        } else {
            blocks.push_back(nullptr);
        }
    }
    return blocks;
}

int g_activeModalProgressCount = 0;

class NonDismissibleProgressDialog final : public QProgressDialog {
public:
    NonDismissibleProgressDialog(
        const QString& label_text,
        const QString& cancel_button_text,
        int minimum,
        int maximum,
        QWidget* parent = nullptr
    )
        : QProgressDialog(label_text, cancel_button_text, minimum, maximum, parent),
          m_counted(true) {
        ++g_activeModalProgressCount;
        setCancelButton(nullptr);
        setWindowFlags(
            (windowFlags() | Qt::CustomizeWindowHint | Qt::WindowTitleHint) &
            ~Qt::WindowCloseButtonHint &
            ~Qt::WindowSystemMenuHint
        );
    }

    ~NonDismissibleProgressDialog() override {
        hide();
        if (m_counted && g_activeModalProgressCount > 0) {
            --g_activeModalProgressCount;
            m_counted = false;
        }
    }

    void reject() override {
        // 物理 I/O 中の Esc や reject() による強制中断を遮断する
    }

protected:
    void closeEvent(QCloseEvent* event) override {
        if (m_counted) {
            event->ignore();
            return;
        }
        QProgressDialog::closeEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event && (event->key() == Qt::Key_Escape ||
                      event->matches(QKeySequence::Cancel) ||
                      event->matches(QKeySequence::Close) ||
                      event->matches(QKeySequence::Quit) ||
                      event->matches(QKeySequence::Undo) ||
                      event->matches(QKeySequence::Redo) ||
#ifdef __APPLE__
                      ((event->modifiers() & Qt::ControlModifier) &&
                       event->key() == Qt::Key_Z))) {
#else
                      ((event->modifiers() & Qt::ControlModifier) &&
                       (event->key() == Qt::Key_Z || event->key() == Qt::Key_Y)))) {
#endif
            event->ignore();
            return;
        }
        QProgressDialog::keyPressEvent(event);
    }

private:
    bool m_counted = false;
};

class ModalProgressAppEventFilter final : public QObject {
public:
    explicit ModalProgressAppEventFilter(QObject* parent = nullptr) : QObject(parent) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        (void)watched;
        if (g_activeModalProgressCount <= 0 || !event) {
            return false;
        }
        switch (event->type()) {
            case QEvent::Quit:
            case QEvent::DragEnter:
            case QEvent::DragMove:
            case QEvent::Drop:
            case QEvent::Shortcut:
                event->ignore();
                return true;
            case QEvent::ShortcutOverride:
            case QEvent::KeyPress: {
                auto* ke = static_cast<QKeyEvent*>(event);
                if (ke->key() == Qt::Key_Escape ||
                    ke->matches(QKeySequence::Cancel) ||
                    ke->matches(QKeySequence::Close) ||
                    ke->matches(QKeySequence::Quit) ||
                    ke->matches(QKeySequence::Undo) ||
                    ke->matches(QKeySequence::Redo) ||
#ifdef __APPLE__
                    ((ke->modifiers() & Qt::ControlModifier) &&
                     ke->key() == Qt::Key_Z)) {
#else
                    ((ke->modifiers() & Qt::ControlModifier) &&
                     (ke->key() == Qt::Key_Z || ke->key() == Qt::Key_Y))) {
#endif
                    ke->ignore();
                    return true;
                }
                break;
            }
            default:
                break;
        }
        return false;
    }
};

uint16_t readBe16Header(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

uint32_t readBe32Header(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

bool isKnownHostMbrPartitionType(uint8_t ptype) noexcept {
    switch (ptype) {
        case 0x05:
        case 0x06:
        case 0x07:
        case 0x0B:
        case 0x0C:
        case 0x0E:
        case 0x0F:
        case 0x27:
        case 0x82:
        case 0x83:
        case 0x85:
        case 0x8E:
        case 0xA5:
        case 0xA6:
        case 0xA8:
        case 0xAB:
        case 0xAF:
        case 0xEE:
        case 0xEF:
        case 0xFD:
            return true;
        default:
            return false;
    }
}

bool isHostPartitionedOrNonVfdDiskHeader(const std::vector<uint8_t>& probe) noexcept {
    if (probe.size() < 512) {
        return false;
    }

    // 1. GPT ヘッダ ("EFI PART" at LBA 1 = offset 512)
    if (probe.size() >= 520 && std::memcmp(&probe[512], "EFI PART", 8) == 0) {
        return true;
    }
    // 2. APFS コンテナスーパーブロック ("NXSB" at offset 32)
    if (std::memcmp(&probe[32], "NXSB", 4) == 0) {
        return true;
    }
    // 3. LUKS1 / LUKS2 暗号化ヘッダ ("LUKS\xBA\xBE" / "SKUL\xBA\xBE" at offset 0)
    if (std::memcmp(&probe[0], "LUKS\xBA\xBE", 6) == 0 ||
        std::memcmp(&probe[0], "SKUL\xBA\xBE", 6) == 0) {
        return true;
    }
    // 4. XFS スーパーブロック ("XFSB" at offset 0)
    if (std::memcmp(&probe[0], "XFSB", 4) == 0) {
        return true;
    }
    // 5. Linux Swap ("SWAPSPACE2" / "SWAP-SPACE" at 4KB page end = offset 4086)
    if (probe.size() >= 4096 &&
        (std::memcmp(&probe[4086], "SWAPSPACE2", 10) == 0 ||
         std::memcmp(&probe[4086], "SWAP-SPACE", 10) == 0)) {
        return true;
    }
    // 6. exFAT / 7. NTFS (OEM ID at offset 3)
    if (std::memcmp(&probe[3], "EXFAT   ", 8) == 0 ||
        std::memcmp(&probe[3], "NTFS    ", 8) == 0) {
        return true;
    }
    // 8. FAT32 (Extended BPB FS Type "FAT32   " at offset 82, または FAT32 BPB 構造)
    if (std::memcmp(&probe[82], "FAT32   ", 8) == 0) {
        return true;
    }

    const uint16_t bps = readLe16(&probe[11]);
    const uint8_t spc = probe[13];
    const uint16_t res_sec = readLe16(&probe[14]);
    const uint8_t num_fats = probe[16];
    const uint16_t root_entries = readLe16(&probe[17]);
    const uint16_t tot_sec16 = readLe16(&probe[19]);
    const uint8_t media = probe[21];
    const uint16_t fat_sec16 = readLe16(&probe[22]);
    const uint32_t tot_sec32 = readLe32(&probe[32]);
    const bool valid_bps = (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096);
    const bool valid_spc = (spc != 0 && (spc & (spc - 1)) == 0 && spc <= 128);
    const bool has_boot_sig = (probe[510] == 0x55 && probe[511] == 0xAA);

    if (valid_bps && valid_spc && res_sec >= 1 && (num_fats == 1 || num_fats == 2) &&
        root_entries == 0 && fat_sec16 == 0 && tot_sec16 == 0 &&
        tot_sec32 > 5760 && readLe32(&probe[36]) > 0 && has_boot_sig) {
        return true;
    }

    // 9. 大容量 FAT16 / スーパーフロッピー (> 5,760 セクタ = 2.88MB 超)
    if (std::memcmp(&probe[54], "FAT16   ", 8) == 0) {
        return true;
    }
    if (valid_bps && valid_spc && res_sec >= 1 && res_sec <= 64 &&
        (num_fats == 1 || num_fats == 2) && fat_sec16 > 0 && media >= 0xF0 && has_boot_sig &&
        (probe[38] == 0x29 || probe[38] == 0x28 || std::memcmp(&probe[54], "FAT", 3) == 0)) {
        const uint32_t tot_sec = (tot_sec16 != 0) ? static_cast<uint32_t>(tot_sec16) : tot_sec32;
        if (tot_sec > 5760) {
            return true;
        }
    }

    if (isGenericFat12Block(probe)) {
        return false;
    }

    // 10. ext2 / ext3 / ext4 スーパーブロック (offset 1024, magic 0xEF53 at offset 1080)
    if (probe.size() >= 1120 && readLe16(&probe[1080]) == 0xEF53) {
        const uint32_t inodes_cnt = readLe32(&probe[1024 + 0]);
        const uint32_t blocks_cnt = readLe32(&probe[1024 + 4]);
        const uint32_t first_data_blk = readLe32(&probe[1024 + 20]);
        const uint32_t log_blk_sz = readLe32(&probe[1024 + 24]);
        if (inodes_cnt > 0 && blocks_cnt > 0 && first_data_blk <= 1 && log_blk_sz <= 6) {
            return true;
        }
    }

    // 11. HFS+ / HFSX ボリュームヘッダ (offset 1024, "H+" v4 / "HX" v5)
    if (probe.size() >= 1080) {
        const uint16_t hfs_ver = readBe16Header(&probe[1026]);
        const uint32_t hfs_blk_sz = readBe32Header(&probe[1024 + 40]);
        const bool sig_hfs_plus = (probe[1024] == 'H' && probe[1025] == '+' && hfs_ver == 4);
        const bool sig_hfsx = (probe[1024] == 'H' && probe[1025] == 'X' && hfs_ver == 5);
        if ((sig_hfs_plus || sig_hfsx) &&
            hfs_blk_sz >= 512 && (hfs_blk_sz & (hfs_blk_sz - 1)) == 0) {
            return true;
        }
    }

    // 12. 大容量 MBR / 標準パーティションテーブル付き MBR (offset 446..511)
    if (has_boot_sig) {
        struct PartSpan {
            uint64_t start = 0;
            uint64_t end = 0;
        };
        PartSpan spans[4]{};
        size_t active_parts = 0;
        int bootable_cnt = 0;
        bool table_valid = true;
        bool has_host_ptype = false;
        uint64_t max_end_lba = 0;

        for (int k = 0; k < 4; ++k) {
            const size_t off = 446 + static_cast<size_t>(k) * 16;
            const uint8_t status = probe[off];
            const uint8_t ptype = probe[off + 4];
            if (status != 0x00 && status != 0x80) {
                table_valid = false;
                break;
            }
            if (status == 0x80) {
                ++bootable_cnt;
            }
            if (ptype == 0x00) {
                for (size_t b = 0; b < 16; ++b) {
                    if (probe[off + b] != 0x00) {
                        table_valid = false;
                        break;
                    }
                }
                if (!table_valid) break;
            } else {
                const uint32_t lba_start = readLe32(&probe[off + 8]);
                const uint32_t lba_len = readLe32(&probe[off + 12]);
                if (lba_start == 0 || lba_len == 0) {
                    table_valid = false;
                    break;
                }
                const uint64_t end_lba = static_cast<uint64_t>(lba_start) + static_cast<uint64_t>(lba_len);
                spans[active_parts++] = PartSpan{static_cast<uint64_t>(lba_start), end_lba};
                if (end_lba > max_end_lba) {
                    max_end_lba = end_lba;
                }
                if (isKnownHostMbrPartitionType(ptype)) {
                    has_host_ptype = true;
                }
            }
        }

        if (table_valid && active_parts >= 1 && bootable_cnt <= 1) {
            std::sort(spans, spans + active_parts, [](const PartSpan& a, const PartSpan& b) {
                return a.start < b.start;
            });
            bool non_overlapping = true;
            for (size_t idx = 1; idx < active_parts; ++idx) {
                if (spans[idx - 1].end > spans[idx].start) {
                    non_overlapping = false;
                    break;
                }
            }
            if (non_overlapping && (max_end_lba > 5760 || has_host_ptype)) {
                return true;
            }
        }
    }

    return false;
}

struct FddAutoMountGuard {
    std::string device_path;

    explicit FddAutoMountGuard(std::string path) : device_path(std::move(path)) {}

    ~FddAutoMountGuard() {
        if (!device_path.empty()) {
            try {
                DeviceIo::releaseTemporaryAutoMountGuard(device_path);
            } catch (...) {
            }
        }
    }

    FddAutoMountGuard(const FddAutoMountGuard&) = delete;
    FddAutoMountGuard& operator=(const FddAutoMountGuard&) = delete;
};

QString g_lastFileDialogDirMemoryOnly;

bool isUsableFileDialogBaseDir(const QString& raw_dir, bool require_writable) {
    if (raw_dir.isEmpty()) return false;
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(raw_dir));
    if (clean.isEmpty() || clean == QStringLiteral("/")) {
        return false;
    }
#if defined(__APPLE__)
    if (clean.contains(QStringLiteral("/AppTranslocation/"), Qt::CaseInsensitive) ||
        clean.contains(QStringLiteral(".app/Contents"), Qt::CaseInsensitive)) {
        return false;
    }
    for (const char* sys_pfx : {"/System", "/bin", "/sbin", "/usr", "/etc", "/private/etc", "/var/root", "/private/var/root"}) {
        const QString qp = QString::fromUtf8(sys_pfx);
        if (clean.compare(qp, Qt::CaseInsensitive) == 0 ||
            clean.startsWith(qp + QLatin1Char('/'), Qt::CaseInsensitive)) {
            return false;
        }
    }
#elif defined(_WIN32)
    wchar_t win_dir_buf[MAX_PATH] = {};
    const UINT wlen = ::GetWindowsDirectoryW(win_dir_buf, MAX_PATH);
    if (wlen > 0 && wlen < MAX_PATH) {
        const QString win_dir = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromWCharArray(win_dir_buf, static_cast<int>(wlen))));
        if (!win_dir.isEmpty()) {
            if (clean.compare(win_dir, Qt::CaseInsensitive) == 0 ||
                clean.startsWith(win_dir + QLatin1Char('/'), Qt::CaseInsensitive)) {
                return false;
            }
            if (win_dir.size() >= 2 && win_dir[1] == QLatin1Char(':') &&
                (clean.size() == 2 || (clean.size() == 3 && clean[2] == QLatin1Char('/'))) &&
                clean[1] == QLatin1Char(':') &&
                clean[0].toUpper() == win_dir[0].toUpper()) {
                return false;
            }
        }
    }
#else
    for (const char* sys_pfx : {"/bin", "/sbin", "/usr", "/etc", "/lib", "/lib64", "/boot", "/proc", "/sys", "/root"}) {
        const QString qp = QString::fromUtf8(sys_pfx);
        if (clean == qp || clean.startsWith(qp + QLatin1Char('/'))) {
            return false;
        }
    }
#endif
    bool link_err = false;
    if (isBlockedHostLinkOrReparse(raw_dir.toUtf8().toStdString(), &link_err) || link_err) {
        return false;
    }
    const QFileInfo fi(raw_dir);
    if (!fi.exists() || !fi.isDir()) {
        return false;
    }
    if (require_writable && !I18nQt::isHostDirectoryWritableZeroTrace(raw_dir)) {
        return false;
    }
    return true;
}

#ifndef _WIN32
QString resolveSudoUserCandidateDir(bool check_writable, bool include_downloads_and_documents) {
    if (!isRoot()) return QString();
    const char* sudo_user = std::getenv("SUDO_USER");
    if (!sudo_user || sudo_user[0] == '\0' || std::strcmp(sudo_user, "root") == 0 ||
        std::strcmp(sudo_user, ".") == 0 || std::strcmp(sudo_user, "..") == 0 ||
        std::strchr(sudo_user, '/') != nullptr || std::strchr(sudo_user, '\\') != nullptr) {
        return QString();
    }
    QString sudo_home;
    if (struct passwd* pw = ::getpwnam(sudo_user)) {
        if (pw->pw_dir && pw->pw_dir[0] != '\0') {
            sudo_home = QString::fromUtf8(pw->pw_dir);
        }
    }
    if (sudo_home.isEmpty()) {
#ifdef __APPLE__
        sudo_home = QStringLiteral("/Users/") + QString::fromUtf8(sudo_user);
#else
        sudo_home = QStringLiteral("/home/") + QString::fromUtf8(sudo_user);
#endif
    }
    sudo_home = QString::fromStdString(stripTrailingSlashesKeepRoot(sudo_home.toStdString()));
    for (const char* dname : {"Desktop", "デスクトップ"}) {
        const QString dp = QDir(sudo_home).filePath(QString::fromUtf8(dname));
        if (isUsableFileDialogBaseDir(dp, check_writable)) {
            return dp;
        }
    }
    if (include_downloads_and_documents) {
        for (const char* dname : {"Downloads", "Documents"}) {
            const QString dp = QDir(sudo_home).filePath(QString::fromUtf8(dname));
            if (isUsableFileDialogBaseDir(dp, check_writable)) {
                return dp;
            }
        }
    }
    if (isUsableFileDialogBaseDir(sudo_home, check_writable)) {
        return sudo_home;
    }
    return QString();
}
#endif

QString resolveUserDesktopOrHomeDir(bool require_writable) {
#ifndef _WIN32
    if (const QString sudo_dir = resolveSudoUserCandidateDir(require_writable, true); !sudo_dir.isEmpty()) {
        return sudo_dir;
    }
#endif
    for (const QStandardPaths::StandardLocation loc : {
             QStandardPaths::DesktopLocation,
             QStandardPaths::HomeLocation,
             QStandardPaths::DocumentsLocation,
             QStandardPaths::DownloadLocation
         }) {
        const QString cand = QStandardPaths::writableLocation(loc);
        if (isUsableFileDialogBaseDir(cand, require_writable)) {
            return cand;
        }
    }
    if (require_writable) {
#ifndef _WIN32
        if (const QString sudo_fallback = resolveSudoUserCandidateDir(false, true); !sudo_fallback.isEmpty()) {
            return sudo_fallback;
        }
#endif
        for (const QStandardPaths::StandardLocation loc : {
                 QStandardPaths::DesktopLocation,
                 QStandardPaths::HomeLocation,
                 QStandardPaths::DocumentsLocation,
                 QStandardPaths::DownloadLocation
             }) {
            const QString cand = QStandardPaths::writableLocation(loc);
            if (isUsableFileDialogBaseDir(cand, false)) {
                return cand;
            }
        }
    }
#ifdef _WIN32
    // GUI本体のカレントディレクトリは System32 へ退避済みのため、空パスや相対ファイル名単体による System32 初期表示を防止する
    const QString app_dir = QCoreApplication::applicationDirPath();
    if (isUsableFileDialogBaseDir(app_dir, false)) {
        return app_dir;
    }
    wchar_t win_dir_buf[MAX_PATH] = {};
    const UINT wlen = ::GetWindowsDirectoryW(win_dir_buf, MAX_PATH);
    if (wlen >= 2 && wlen < MAX_PATH && win_dir_buf[1] == L':') {
        const QString users_dir = QString(QChar(win_dir_buf[0])).toUpper() + QStringLiteral(":/Users");
        if (isUsableFileDialogBaseDir(users_dir, false)) {
            return users_dir;
        }
    }
#else
    // GUI本体のカレントディレクトリは "/" へ退避済みのため、空パスや相対ファイル名単体による "/" 初期表示を防止する
    if (!I18nQt::isMacAppTranslocated()) {
        const QString portable_dir = QFileInfo(I18nQt::portableSettingsPath()).absolutePath();
        if (isUsableFileDialogBaseDir(portable_dir, false)) {
            return portable_dir;
        }
    }
#ifdef __APPLE__
    const QString users_root = QStringLiteral("/Users");
#else
    const QString users_root = QStringLiteral("/home");
#endif
    if (isUsableFileDialogBaseDir(users_root, false)) {
        return users_root;
    }
#endif
    return QString();
}

QString resolveDefaultFileDialogDir(bool require_writable = false) {
    if (isUsableFileDialogBaseDir(g_lastFileDialogDirMemoryOnly, require_writable)) {
        return g_lastFileDialogDirMemoryOnly;
    }
    if (!I18nQt::isMacAppTranslocated() && I18nQt::canWritePortableSettings()) {
        const QString portable_dir = QFileInfo(I18nQt::portableSettingsPath()).absolutePath();
        if (isUsableFileDialogBaseDir(portable_dir, true)) {
            return portable_dir;
        }
    }
    return resolveUserDesktopOrHomeDir(require_writable);
}

QString resolveDefaultSaveFilePath(const QString& default_filename) {
    const QString base_dir = resolveDefaultFileDialogDir(true);
    if (base_dir.isEmpty()) {
        return default_filename;
    }
    return QDir(base_dir).filePath(default_filename);
}

void rememberFileDialogSelection(const QString& selected_path, bool is_directory = false) {
    if (selected_path.isEmpty()) return;
    const QString dir = is_directory ? selected_path : QFileInfo(selected_path).absolutePath();
    if (isUsableFileDialogBaseDir(dir, false)) {
        g_lastFileDialogDirMemoryOnly = dir;
    }
}

} // namespace

bool MainWindow::isUsableHostDirectory(const QString& raw_dir, bool require_writable) {
    return isUsableFileDialogBaseDir(raw_dir, require_writable);
}

QString MainWindow::resolveWritableUserDesktopOrHomeDirectory() {
#ifndef _WIN32
    if (const QString sudo_dir = resolveSudoUserCandidateDir(true, false); !sudo_dir.isEmpty()) {
        return QString::fromStdString(stripTrailingSlashesKeepRoot(sudo_dir.toStdString()));
    }
#endif
    for (const QStandardPaths::StandardLocation loc : {
             QStandardPaths::DesktopLocation,
             QStandardPaths::HomeLocation
         }) {
        const QString raw_cand = QStandardPaths::writableLocation(loc);
        if (raw_cand.isEmpty()) continue;
        const QString cleaned = QString::fromStdString(stripTrailingSlashesKeepRoot(raw_cand.toStdString()));
        if (isUsableFileDialogBaseDir(cleaned, true)) {
            return cleaned;
        }
    }
    return QString();
}

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    if (qApp) {
        qApp->installEventFilter(new ModalProgressAppEventFilter(this));
    }
    setWindowTitle(QString::fromUtf8(APP_WINDOW_TITLE));

    suppress_confirm_flags = {
        {"append", false},
        {"insert", false},
        {"duplicate", false},
        {"delete", false},
        {"move", false},
        {"restore_overwrite", false},
        {"restore_insert", false},
    };

    initUi();
    updateDriveList(false);

    bool has_saved_geom = false;
    if (I18nQt::canReadPortableSettings()) {
        QSettings settings(I18nQt::portableSettingsPath(), QSettings::IniFormat);
        has_saved_geom = settings.contains("geometry");
        if (has_saved_geom) {
            restoreGeometry(settings.value("geometry").toByteArray());
        }
        if (settings.contains("windowState")) {
            restoreState(settings.value("windowState").toByteArray());
        }
        if (settings.contains("splitterState") && splitter) {
            splitter->restoreState(settings.value("splitterState").toByteArray());
        }
        if (settings.contains("prevSplitterState") && prev_splitter) {
            prev_splitter->restoreState(settings.value("prevSplitterState").toByteArray());
        }
    }
    // restoreState() で上書きされる折りたたみ許可フラグを再度無効化し、左右いずれかのペイン消失を防止
    enforceNonCollapsibleSplitters();
    // geometry復元後に必ず日英共通サイズを再適用（保存サイズが統一最小サイズ未満なら拡張）
    unifyWindowSizeAcrossLanguages(!has_saved_geom);
}

MainWindow::~MainWindow() = default;

void MainWindow::closeEvent(QCloseEvent* event) {
    if (g_activeModalProgressCount > 0) {
        event->ignore();
        return;
    }
    if (!confirmDiscardUnsavedEdits(Raw2DDManager::I18nQt::trQ("終了"))) {
        event->ignore();
        return;
    }
    if (I18nQt::canWritePortableSettings()) {
        QSettings settings(I18nQt::portableSettingsPath(), QSettings::IniFormat);
        settings.setValue("geometry", saveGeometry());
        settings.setValue("windowState", saveState());
        if (spin_font) {
            settings.setValue("fontSize", spin_font->value());
        }
        if (splitter) {
            settings.setValue("splitterState", splitter->saveState());
        }
        if (prev_splitter) {
            settings.setValue("prevSplitterState", prev_splitter->saveState());
        }
        I18nQt::syncPortableSettings(settings, this);
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    syncTopBarHeight();
    syncEditHeaderHeights();
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    syncTopBarHeight();
    syncEditHeaderHeights();
    QTimer::singleShot(0, this, [this]() {
        syncTopBarHeight();
        syncEditHeaderHeights();
    });
}

std::unique_ptr<QProgressDialog> MainWindow::createProgressDialog(const QString& title, const QString& label_text, int maximum) {
    auto dlg = std::make_unique<NonDismissibleProgressDialog>(label_text, QString(), 0, maximum, this);
    dlg->setWindowTitle(title);
    dlg->setWindowModality(Qt::WindowModal);
    dlg->setMinimumDuration(0);
    dlg->setAutoClose(false);
    dlg->setAutoReset(false);
    dlg->setMinimumWidth(340);
    dlg->setValue(0);
    dlg->show();
    QApplication::processEvents();
    return dlg;
}

bool MainWindow::isAccuracyCommitSelected() const {
    return (combo_operation_mode->currentData().toString().toStdString() == "NORMAL");
}

void MainWindow::onOperationModeChanged(int idx) {
    std::string key = combo_operation_mode->itemData(idx).toString().toStdString();
    if (key == "NORMAL") {
        statusBar()->showMessage(Raw2DDManager::I18n::tr("モード: 正確性優先モード（OS標準の通常フォーマットがベース）"));
    } else {
        statusBar()->showMessage(Raw2DDManager::I18n::tr("モード: 速度優先モード（OS標準のクイックフォーマットがベース）"));
    }
}

void MainWindow::showLimitExceededAbortDialog() {
    QMessageBox msg(this);
    msg.setIcon(QMessageBox::Critical);
    msg.setWindowTitle(Raw2DDManager::I18n::tr("スロット上限超過（強制中止）"));
    msg.setText(
        Raw2DDManager::I18n::tr("復元またはスライド後の合計スロット数が上限の 1,000ブロック を超えるため、処理を強制中止しました。\n※スロット数やスライド移動範囲が増えるほど反映時の処理時間が長くなり、実機やツールでの処理速度も低下します。\n対象ファイル数や配置スロット位置を見直してから再度実行してください。")
    );
    msg.addButton("OK", QMessageBox::AcceptRole);
    msg.exec();
}

void MainWindow::trimTrailingUnformatted() {
    while (!vfd_blocks.empty() && vfd_blocks.back() == nullptr) {
        vfd_blocks.pop_back();
    }
}

int MainWindow::countFormattedBlocks() const {
    int count = 0;
    for (const auto& b : vfd_blocks) {
        if (b != nullptr) ++count;
    }
    return count;
}

bool MainWindow::confirmBlockShiftAction(const std::string& action_key, const QString& title, const QString& body_text) {
    if (suppress_confirm_flags[action_key]) {
        return true;
    }

    QMessageBox msg_box(this);
    msg_box.setIcon(QMessageBox::Question);
    msg_box.setWindowTitle(title);
    msg_box.setText(body_text);
    msg_box.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    msg_box.setDefaultButton(QMessageBox::Yes);

    auto* chk = new QCheckBox(Raw2DDManager::I18n::tr("今後この操作では確認ダイアログを表示しない"), &msg_box);
    msg_box.setCheckBox(chk);

    int ret = msg_box.exec();
    if (ret == QMessageBox::Yes) {
        if (chk->isChecked()) {
            suppress_confirm_flags[action_key] = true;
        }
        return true;
    }
    return false;
}

void MainWindow::initUi() {
    const AppLanguage target_lang = I18n::currentLanguage();
    I18n::setLanguage(AppLanguage::Japanese);
    auto* main_widget = new QWidget(this);
    setCentralWidget(main_widget);
    auto* root_layout = new QVBoxLayout(main_widget);
    root_layout->setContentsMargins(6, 6, 6, 4);
    root_layout->setSpacing(4);

    // 上段：共通トップバー（二段構成・縦固定＋狭幅時のみ独立横スクロール）
    top_bar_scroll = new QScrollArea(main_widget);
    top_bar_scroll->setFrameShape(QFrame::NoFrame);
    top_bar_scroll->setWidgetResizable(true);
    top_bar_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    top_bar_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    top_bar_scroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    top_bar_container = new QWidget(top_bar_scroll);
    auto* top_bar_layout = new QVBoxLayout(top_bar_container);
    top_bar_layout->setContentsMargins(0, 0, 0, 0);
    top_bar_layout->setSpacing(4);
    // 一段目：対象ドライブ (USB) ＋ 更新 ＋ 接続 ＋ 接続状態表示 ／ 右側に離して 取り外し
    auto* top_row1 = new QHBoxLayout();
    top_row1->setSpacing(6);
    top_row1->addWidget(new QLabel(Raw2DDManager::I18n::tr("対象ドライブ (USB/SD):"), this));
    combo_drives = new QComboBox(this);
    combo_drives->setMinimumWidth(140);
    combo_drives->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(combo_drives, qOverload<int>(&QComboBox::currentIndexChanged), this, &MainWindow::onDriveComboChanged);
    top_row1->addWidget(combo_drives, 1);

    btn_refresh_drives = new QPushButton(Raw2DDManager::I18n::tr("🔄 更新"), this);
    top_row1->addWidget(btn_refresh_drives);

    btn_connect_drive = new QPushButton(Raw2DDManager::I18n::tr("🔌 接続"), this);
    btn_connect_drive->setStyleSheet("font-weight: bold; padding: 4px 12px;");
    connect(btn_connect_drive, &QPushButton::clicked, this, &MainWindow::actionConnectAndLoadDrive);
    top_row1->addWidget(btn_connect_drive);

    top_row1->addSpacing(8);
    lbl_conn_status = new QLabel(Raw2DDManager::I18n::tr("未接続"), this);
    lbl_conn_status->setStyleSheet("color: #666666; font-weight: bold;");
    top_row1->addWidget(lbl_conn_status);

    top_row1->addSpacing(6);
    top_row1->addStretch(1);

    btn_disconnect_drive = new QPushButton(Raw2DDManager::I18n::tr("⏏️ 取り外し"), this);
    btn_disconnect_drive->setStyleSheet("font-weight: bold; padding: 4px 12px;");
    btn_disconnect_drive->setEnabled(false);
    connect(btn_disconnect_drive, &QPushButton::clicked, this, &MainWindow::actionDisconnectDrive);
    top_row1->addWidget(btn_disconnect_drive);

    top_bar_layout->addLayout(top_row1);

    // 二段目：文字サイズ ＋ モード選択
    auto* top_row2 = new QHBoxLayout();
    top_row2->setSpacing(6);
    top_row2->addWidget(new QLabel(Raw2DDManager::I18n::tr("文字サイズ:"), this));
    spin_font = new QSpinBox(this);
    spin_font->setRange(8, 24);
    spin_font->setKeyboardTracking(false);
    {
        int saved_pt = 12;
        try {
            if (I18nQt::canReadPortableSettings()) {
                QSettings init_settings(I18nQt::portableSettingsPath(), QSettings::IniFormat);
                bool ok = false;
                const int parsed_pt = init_settings.value("fontSize", 12).toInt(&ok);
                saved_pt = ok ? parsed_pt : 12;
            }
        } catch (...) {
            saved_pt = 12;
        }
        spin_font->setValue(std::clamp(saved_pt, 8, 24));
    }
    connect(spin_font, qOverload<int>(&QSpinBox::valueChanged), this, &MainWindow::changeFontSize);
    top_row2->addWidget(spin_font);

    top_row2->addSpacing(12);
    top_row2->addWidget(new QLabel(Raw2DDManager::I18n::tr("モード:"), this));
    combo_operation_mode = new QComboBox(this);
    for (const auto& item : operationModeChoices()) {
        combo_operation_mode->addItem(QString::fromUtf8(item.label), QString::fromUtf8(item.key));
    }
    combo_operation_mode->setCurrentIndex(0);
    connect(combo_operation_mode, qOverload<int>(&QComboBox::currentIndexChanged), this, &MainWindow::onOperationModeChanged);
    top_row2->addWidget(combo_operation_mode);

    top_row2->addSpacing(12);
    auto* lbl_language = new QLabel("Lang / 言語:", this);
    lbl_language->setProperty("_i18n_skip", true);
    top_row2->addWidget(lbl_language);
    combo_language = new QComboBox(this);
    combo_language->setProperty("_i18n_skip", true);
    combo_language->addItem("日本語", "ja");
    combo_language->addItem("English", "en");
    combo_language->setCurrentIndex(target_lang == AppLanguage::English ? 1 : 0);
    connect(combo_language, qOverload<int>(&QComboBox::currentIndexChanged), this, &MainWindow::onLanguageChanged);
    top_row2->addWidget(combo_language);

    top_row2->addSpacing(6);
    top_row2->addStretch(1);
    btn_show_terms = new QPushButton(Raw2DDManager::I18n::tr("📜 利用規約等"), this);
    btn_show_terms->setStyleSheet("font-weight: bold; padding: 4px 12px;");
    connect(btn_show_terms, &QPushButton::clicked, this, &MainWindow::actionShowTermsDialog);
    top_row2->addWidget(btn_show_terms);
    top_bar_layout->addLayout(top_row2);
    top_bar_scroll->setWidget(top_bar_container);
    root_layout->addWidget(top_bar_scroll);

    // モード切替タブ（初期化 / 仮想FD編集 / バックアップ / 復元・複製）
    tabs = new QTabWidget(this);
    tab_init = new QWidget(this);
    tab_edit = new QWidget(this);
    tab_backup = new QWidget(this);
    tab_restore_clone = new QWidget(this);
    tabs->setUsesScrollButtons(true);
    if (tabs->tabBar()) {
        tabs->tabBar()->setExpanding(false);
        tabs->tabBar()->setElideMode(Qt::ElideNone);
    }
    tabs->setMinimumWidth(160);
    auto makeTabScrollPage = [](QWidget* holder, QScrollArea** out_sa = nullptr) -> QWidget* {
        auto* hl = new QVBoxLayout(holder);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(0);
        auto* sa = new QScrollArea(holder);
        sa->setFrameShape(QFrame::NoFrame);
        sa->setWidgetResizable(true);
        sa->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        sa->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        auto* inner = new QWidget(sa);
        sa->setWidget(inner);
        hl->addWidget(sa);
        if (out_sa) *out_sa = sa;
        return inner;
    };
    page_init = makeTabScrollPage(tab_init);
    page_edit = makeTabScrollPage(tab_edit);
    page_backup = makeTabScrollPage(tab_backup);
    page_restore_clone = makeTabScrollPage(tab_restore_clone, &scroll_restore_clone);
    tabs->addTab(tab_init, Raw2DDManager::I18n::tr("🛠️ 初期化（仮想FD初期セットアップ）モード"));
    tabs->addTab(tab_edit, Raw2DDManager::I18n::tr("📂 仮想FD編集モード"));
    tabs->addTab(tab_backup, Raw2DDManager::I18n::tr("💾 バックアップモード"));
    tabs->addTab(tab_restore_clone, Raw2DDManager::I18n::tr("📥 復元・複製モード"));

    buildInitTab();
    buildEditTab();
    buildBackupTab();
    buildRestoreCloneTab();
    connect(tabs, &QTabWidget::currentChanged, this, &MainWindow::onMainTabChanged);

    root_layout->addWidget(tabs, 1);

    connect(btn_refresh_drives, &QPushButton::clicked, this, [this]() { updateDriveList(true); });
    connect(btn_init_exec, &QPushButton::clicked, this, &MainWindow::actionInitDriveWithSlot0);
    connect(btn_undo, &QPushButton::clicked, this, &MainWindow::actionUndo);
    connect(btn_redo, &QPushButton::clicked, this, &MainWindow::actionRedo);
    connect(btn_commit, &QPushButton::clicked, this, &MainWindow::actionCommitToDrive);

    connect(btn_append, &QPushButton::clicked, this, &MainWindow::actionAppendBlocks);
    connect(btn_insert, &QPushButton::clicked, this, &MainWindow::actionInsertBlocks);
    connect(btn_burn_img, &QPushButton::clicked, this, &MainWindow::actionBurnImageViaDialog);

    connect(tree_vfd, &QTreeWidget::itemDoubleClicked, this, &MainWindow::openVfdItem);

    auto* act_undo = new QAction(this);
    {
        QList<QKeySequence> undo_seqs;
        for (const QKeySequence& seq : {QKeySequence(QKeySequence::Undo), QKeySequence(QStringLiteral("Ctrl+Z"))}) {
            if (!seq.isEmpty() && !undo_seqs.contains(seq)) {
                undo_seqs.push_back(seq);
            }
        }
        act_undo->setShortcuts(undo_seqs);
    }
    connect(act_undo, &QAction::triggered, this, &MainWindow::actionUndo);
    addAction(act_undo);

    auto* act_redo = new QAction(this);
    {
        QList<QKeySequence> redo_seqs;
        for (const QKeySequence& seq : {
                 QKeySequence(QKeySequence::Redo),
#ifdef __APPLE__
                 QKeySequence(QStringLiteral("Ctrl+Shift+Z"))
#else
                 QKeySequence(QStringLiteral("Ctrl+Y"))
#endif
             }) {
            if (!seq.isEmpty() && !redo_seqs.contains(seq)) {
                redo_seqs.push_back(seq);
            }
        }
        act_redo->setShortcuts(redo_seqs);
    }
    connect(act_redo, &QAction::triggered, this, &MainWindow::actionRedo);
    addAction(act_redo);

    // ドライブ一覧コンボボックスはアイテム文字列の日英差で横幅が膨張しないよう調整ポリシーを固定
    for (QComboBox* cb : std::vector<QComboBox*>{
             combo_drives, combo_fdd_drives, combo_clone_src_usb, combo_clone_dest_usb,
             combo_slot_filter, combo_restore_preview_filter}) {
        if (cb) {
            cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            cb->setMinimumContentsLength(cb == combo_restore_preview_filter ? 10 : 14);
            if (cb->view()) {
                cb->view()->setTextElideMode(Qt::ElideNone);
                cb->view()->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
            }
        }
    }
    for (QComboBox* cb_popup : std::vector<QComboBox*>{
             combo_operation_mode, combo_init_format, combo_format}) {
        if (cb_popup && cb_popup->view()) {
            cb_popup->view()->setTextElideMode(Qt::ElideNone);
            cb_popup->view()->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        }
    }

    // 動的テキストを持つウィジェット・ドライブ一覧コンボは静的自動翻訳の対象外にし、applyLanguageUi() で再描画する
    for (QWidget* dyn : std::vector<QWidget*>{
             combo_drives, combo_fdd_drives, combo_clone_src_usb, combo_clone_dest_usb,
             lbl_conn_status, lbl_current_vfd, lbl_clone_source_status, lbl_clone_dest_status,
             lbl_restore_preview_summary, lbl_restore_preview_slot_detail}) {
        if (dyn) dyn->setProperty("_i18n_skip", true);
    }

    I18nQt::captureJapaneseOriginals(this);
    I18n::setLanguage(target_lang);
    applyLanguageUi();

    updateUndoRedoUi();
    applyFontStyling(spin_font->value());
}

void MainWindow::actionShowTermsDialog() {
    TermsOfUseDialog dlg(this, false);
    dlg.exec();
}

void MainWindow::onLanguageChanged(int idx) {
    if (!combo_language) return;
    QString code = combo_language->itemData(idx).toString();
    AppLanguage lang = (code == "en") ? AppLanguage::English : AppLanguage::Japanese;
    if (I18n::currentLanguage() == lang) return;

    const bool was_max = isMaximized() || (windowState() & Qt::WindowMaximized) || isFullScreen();
    const QSize locked_min = minimumSize();
    const QSize locked_size(std::max(width(), locked_min.width()), std::max(height(), locked_min.height()));

    setUpdatesEnabled(false);
    if (!was_max) {
        setFixedSize(locked_size);
    }
    I18n::setLanguage(lang);
    I18nQt::saveToSettings(this);
    DeviceIo::setWorkerLanguage(lang == AppLanguage::English);
    applyLanguageUi();
    syncTopBarHeight();
    syncEditHeaderHeights();
    setUpdatesEnabled(true);

    if (!was_max) {
        QTimer::singleShot(0, this, [this, locked_min, locked_size]() {
            setMinimumSize(locked_min);
            setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
            if (!isMaximized() && !(windowState() & Qt::WindowMaximized) && !isFullScreen()) {
                resize(locked_size);
            }
        });
    }

    const QString ready_msg = statusBar()->currentMessage();
    const QString switched_msg = I18nQt::trQ("言語を切り替えました: %1").arg(combo_language->currentText());
    statusBar()->showMessage(
        ready_msg.isEmpty() ? switched_msg : (switched_msg + QStringLiteral("  |  ") + ready_msg));
}

void MainWindow::applyLanguageUi() {
    I18nQt::retranslateWidgetTree(this);

    // 接続状態ラベル更新
    refreshDriveConnectionUi();

    // 編集タブ：現在選択中の仮想FDラベル・VFDツリー・FATツリー更新（refreshVfdTreeView 内で右ペイン同期も一括実行）
    refreshVfdTreeView();

    // 復元・複製タブの動的ラベル＆プレビュー更新
    if (lbl_clone_source_status) {
        if (clone_master_source_label.empty()) {
            lbl_clone_source_status->setText(I18nQt::trQ("コピー元: 未読み込み"));
        } else {
            lbl_clone_source_status->setText(
                I18nQt::trQ("コピー元保持中: %1").arg(QString::fromStdString(clone_master_source_label)));
        }
        lbl_clone_source_status->setToolTip(lbl_clone_source_status->text());
    }
    if (lbl_clone_dest_status) {
        if (clone_target_drive.empty()) {
            lbl_clone_dest_status->setText(I18nQt::trQ("未接続"));
        } else {
            lbl_clone_dest_status->setText(
                I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(clone_target_drive)));
        }
    }
    refreshRestorePreviewList();

    // ドライブ一覧コンボの表示テキストを再取得（非ブロッキング）
    if (combo_drives && combo_drives->count() > 0) {
        updateDriveList(false);
    }
    if (chk_backup_real_fdd && chk_backup_real_fdd->isChecked()) {
        updateFddDriveList(false);
    }

    // ステータスバー更新
    statusBar()->showMessage(
        I18nQt::trQ("準備完了 [デフォルト: 速度優先モード / Win + PC-98/TOWNS 2DD 2規格 / 起動権限: %1]")
            .arg(privilegeLabelText())
    );
    updateComboPopupWidths();
}

void MainWindow::buildInitTab() {
    auto* layout = new QVBoxLayout(page_init);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);

    auto* grp = new QGroupBox(Raw2DDManager::I18n::tr("USBメモリ 仮想FD初期セットアップ (Win/DOS 2DD + PC-98/TOWNS 2DD)"), tab_init);
    auto* form = new QFormLayout(grp);
    form->setSpacing(8);

    combo_init_format = new QComboBox(grp);
    for (const auto& item : formatChoices()) {
        combo_init_format->addItem(QString::fromUtf8(item.label), QString::fromUtf8(item.key));
    }
    combo_init_format->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    combo_init_format->setSizePolicy(QSizePolicy::Maximum, combo_init_format->sizePolicy().verticalPolicy());
    form->addRow(Raw2DDManager::I18n::tr("先頭ブロック (000) フォーマット規格:"), combo_init_format);

    edit_init_vol_label = new QLineEdit(grp);
    edit_init_vol_label->setPlaceholderText(Raw2DDManager::I18n::tr("空欄可 (英数11文字)"));
    edit_init_vol_label->setMaxLength(11);
    edit_init_vol_label->setMaximumWidth(200);
    form->addRow(Raw2DDManager::I18n::tr("先頭ブロック 初期ラベル:"), edit_init_vol_label);

    layout->addWidget(grp);

    auto* info_lbl = new QLabel(
        Raw2DDManager::I18n::tr("※ 実行すると既存パーティションを消去し、先頭（仮想FD 000）を指定フォーマットで作成して書き込みます。\n※ PCデフォルトのファイルマネージャーでは読み込めなくなります。PC上からの確認や編集では専用ソフトウェアを使用してください。\n※ 速度優先モード（デフォルト）はOS標準のクイックフォーマットがベースです。\n※ 正確性優先モードはOS標準の通常フォーマットがベースです。\n※ Windows や macOS に USB を接続した際、先頭スロット（000）に「SYSTEM~1」や「.Spotlight-V100」「.fseventsd」「._*」等の管理用データが自動生成されることがあります。\n各OS側の管理用データのため削除して問題ありません（OS標準のファイルマネージャーやFDDエミュレーター経由では通常表示されません）。"),
        tab_init
    );
    info_lbl->setWordWrap(true);
    info_lbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    info_lbl->setStyleSheet("color: #444444;");
    layout->addWidget(info_lbl);

    auto* btn_row = new QHBoxLayout();
    btn_init_exec = new QPushButton(Raw2DDManager::I18n::tr("⚠️ 初期化（仮想FD化）実行"), tab_init);
    btn_init_exec->setStyleSheet("color: white; background-color: #cc0000; font-weight: bold; padding: 10px 24px;");
    btn_row->addWidget(btn_init_exec);
    btn_row->addStretch();
    layout->addLayout(btn_row);
    layout->addStretch();
}

void MainWindow::buildEditTab() {
    auto* edit_layout = new QVBoxLayout(page_edit);
    edit_layout->setContentsMargins(6, 6, 6, 6);
    edit_layout->setSpacing(5);

    auto* row1_layout = new QHBoxLayout();
    row1_layout->setSpacing(6);

    combo_format = new QComboBox(tab_edit);
    for (const auto& item : formatChoices()) {
        combo_format->addItem(QString::fromUtf8(item.label), QString::fromUtf8(item.key));
    }

    edit_vol_label = new QLineEdit(tab_edit);
    edit_vol_label->setPlaceholderText(Raw2DDManager::I18n::tr("空欄可 (英数11文字)"));
    edit_vol_label->setMaxLength(11);
    edit_vol_label->setMaximumWidth(135);

    row1_layout->addWidget(new QLabel(Raw2DDManager::I18n::tr("規格:"), tab_edit));
    row1_layout->addWidget(combo_format);
    row1_layout->addSpacing(8);
    row1_layout->addWidget(new QLabel(Raw2DDManager::I18n::tr("初期ラベル:"), tab_edit));
    row1_layout->addWidget(edit_vol_label);
    row1_layout->addSpacing(8);

    row1_layout->addWidget(new QLabel(Raw2DDManager::I18n::tr("作成/挿入数:"), tab_edit));
    spin_count = new QSpinBox(tab_edit);
    spin_count->setRange(1, MAX_CREATE_INSERT_LIMIT);
    spin_count->setValue(1);
    row1_layout->addWidget(spin_count);
    row1_layout->addSpacing(8);

    btn_append = new QPushButton(Raw2DDManager::I18n::tr("➕ 末尾に追加"), tab_edit);
    btn_insert = new QPushButton(Raw2DDManager::I18n::tr("⬇️ 選択位置の前に挿入"), tab_edit);
    btn_burn_img = new QPushButton(Raw2DDManager::I18n::tr("💿 イメージ焼付"), tab_edit);
    btn_burn_img->setToolTip(Raw2DDManager::I18n::tr(".img / .ima / .hdm / .2dd / .bin / .hfe を実機ブート準拠でスロットへ焼き付けます"));

    row1_layout->addWidget(btn_append);
    row1_layout->addWidget(btn_insert);
    row1_layout->addWidget(btn_burn_img);
    row1_layout->addStretch();

    auto* row2_layout = new QHBoxLayout();
    row2_layout->setSpacing(6);
#ifdef __APPLE__
    btn_undo = new QPushButton(Raw2DDManager::I18n::tr("↩️ 元に戻す (⌘Z)"), tab_edit);
    btn_redo = new QPushButton(Raw2DDManager::I18n::tr("↪️ やり直し (⇧⌘Z)"), tab_edit);
#else
    btn_undo = new QPushButton(Raw2DDManager::I18n::tr("↩️ 元に戻す (Ctrl+Z)"), tab_edit);
    btn_redo = new QPushButton(Raw2DDManager::I18n::tr("↪️ やり直し (Ctrl+Y)"), tab_edit);
#endif

    btn_commit = new QPushButton(Raw2DDManager::I18n::tr("💾 全仮想FD設定反映 (上書き)"), tab_edit);
    btn_commit->setStyleSheet("font-weight: bold; background-color: #2b78e4; color: white; padding: 6px 12px;");
    btn_commit->setEnabled(false);

    row2_layout->addWidget(btn_undo);
    row2_layout->addWidget(btn_redo);
    row2_layout->addSpacing(6);
    row2_layout->addStretch(1);
    row2_layout->addWidget(btn_commit);

    splitter = new QSplitter(Qt::Horizontal, tab_edit);

    // 左ペイン（ヘッダバー高さを右ペインと完全一致させる）
    auto* left_outer = new QWidget(splitter);
    auto* left_grid = new QGridLayout(left_outer);
    left_grid->setContentsMargins(0, 0, 0, 0);
    left_grid->setHorizontalSpacing(4);
    left_grid->setVerticalSpacing(6);
    left_grid->setColumnStretch(0, 1);
    left_grid->setColumnStretch(1, 0);
    left_grid->setRowStretch(0, 0);
    left_grid->setRowStretch(1, 1);

    left_header_widget = new QWidget(left_outer);
    left_header_widget->setFixedHeight(32);
    auto* filter_bar = new QHBoxLayout(left_header_widget);
    filter_bar->setContentsMargins(0, 0, 0, 0);
    filter_bar->addWidget(new QLabel(Raw2DDManager::I18n::tr("表示設定:"), left_header_widget));
    combo_slot_filter = new QComboBox(left_header_widget);
    combo_slot_filter->setMinimumWidth(110);
    for (const auto& item : slotFilterChoices()) {
        combo_slot_filter->addItem(QString::fromUtf8(item.label), QString::fromUtf8(item.key));
    }
    connect(combo_slot_filter, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
        refreshVfdTreeView();
    });
    filter_bar->addWidget(combo_slot_filter, 1);
    left_grid->addWidget(left_header_widget, 0, 0);

    tree_vfd = new VfdTreeWidget(this);
    tree_vfd->setColumnCount(3);
    tree_vfd->setHeaderLabels({Raw2DDManager::I18n::tr("仮想FD番号"), Raw2DDManager::I18n::tr("ボリュームラベル"), Raw2DDManager::I18n::tr("形式")});
    installProtectedTreeHeader(tree_vfd, {115, 155, 185});
    tree_vfd->setSelectionMode(QAbstractItemView::ExtendedSelection);
    connect(tree_vfd, &QTreeWidget::itemSelectionChanged, this, &MainWindow::updateMoveButtons);

    auto* move_btn_layout = new QVBoxLayout();
    move_btn_layout->setContentsMargins(2, 0, 2, 0);

    btn_move_up = new QPushButton("⬆️", left_outer);
    btn_move_up->setToolTip(Raw2DDManager::I18n::tr("選択した仮想FDを上へ移動"));
    btn_move_up->setFixedSize(36, 48);
    btn_move_up->setEnabled(false);
    connect(btn_move_up, &QPushButton::clicked, this, &MainWindow::actionMoveUp);

    btn_move_down = new QPushButton("⬇️", left_outer);
    btn_move_down->setToolTip(Raw2DDManager::I18n::tr("選択した仮想FDを下へ移動"));
    btn_move_down->setFixedSize(36, 48);
    btn_move_down->setEnabled(false);
    connect(btn_move_down, &QPushButton::clicked, this, &MainWindow::actionMoveDown);

    move_btn_layout->addStretch();
    move_btn_layout->addWidget(btn_move_up);
    move_btn_layout->addSpacing(10);
    move_btn_layout->addWidget(btn_move_down);
    move_btn_layout->addStretch();

    left_grid->addWidget(tree_vfd, 1, 0);
    left_grid->addLayout(move_btn_layout, 1, 1);

    // 右ペイン
    auto* right_widget = new QWidget(splitter);
    auto* right_layout = new QVBoxLayout(right_widget);
    right_layout->setContentsMargins(0, 0, 0, 0);
    right_layout->setSpacing(6);

    right_header_widget = new QWidget(right_widget);
    right_header_widget->setFixedHeight(32);
    auto* right_header_layout = new QHBoxLayout(right_header_widget);
    right_header_layout->setContentsMargins(0, 0, 0, 0);
    lbl_current_vfd = new QLabel(Raw2DDManager::I18n::tr("選択中の仮想FD: なし (左のリストをダブルクリックで展開)"), right_header_widget);
    lbl_current_vfd->setStyleSheet("font-weight: bold;");

    btn_add_files = new QPushButton(Raw2DDManager::I18n::tr("📥 選択した仮想FDにファイルを追加"), right_header_widget);
    btn_add_files->setEnabled(false);
    connect(btn_add_files, &QPushButton::clicked, this, &MainWindow::actionAddFilesViaDialog);

    lbl_current_vfd->setWordWrap(true);
    lbl_current_vfd->setMinimumWidth(120);
    right_header_layout->addWidget(lbl_current_vfd, 1);
    right_header_layout->addSpacing(6);
    right_header_layout->addWidget(btn_add_files, 0);

    tree_fat = new Fat12TreeWidget(this);
    installProtectedTreeHeader(tree_fat, {170, 68, 108, 145, 104});
    right_layout->addWidget(right_header_widget);
    right_layout->addWidget(tree_fat, 1);

    splitter->addWidget(left_outer);
    splitter->addWidget(right_widget);
    splitter->setHandleWidth(8);
    splitter->setChildrenCollapsible(false);
    splitter->setCollapsible(0, false);
    splitter->setCollapsible(1, false);
    if (QSplitterHandle* h = splitter->handle(1)) {
        h->setToolTip(Raw2DDManager::I18n::tr("ドラッグで幅調整 / ダブルクリックで初期比率に戻す"));
        h->installEventFilter(this);
    }
    splitter->setSizes({450, 550});
    connect(splitter, &QSplitter::splitterMoved, this, [this](int, int) {
        syncEditHeaderHeights();
    });

    edit_layout->addLayout(row1_layout);
    edit_layout->addLayout(row2_layout);
    edit_layout->addWidget(splitter, 1);
}

void MainWindow::buildBackupTab() {
    auto* layout = new QVBoxLayout(page_backup);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);

    auto* grp_save = new QGroupBox(Raw2DDManager::I18n::tr("外部保存（全ブロック一括バックアップ / .abe）"), tab_backup);
    auto* save_layout = new QVBoxLayout(grp_save);
    save_layout->setSpacing(8);

    auto* row_save_edit = new QHBoxLayout();
    btn_backup_edit_data = new QPushButton(Raw2DDManager::I18n::tr("💾 編集中データを外部へ保存"), grp_save);
    btn_backup_edit_data->setStyleSheet("font-weight: bold; padding: 8px 16px;");
    connect(btn_backup_edit_data, &QPushButton::clicked, this, &MainWindow::actionBackupEditData);
    row_save_edit->addWidget(btn_backup_edit_data);

    auto* lbl_edit_note = new QLabel(
        Raw2DDManager::I18n::tr("保存サイズは「ドライブ内データを外部へ保存」と同程度必要です。\n実ファイルを含む現在のスロット構成・配置を .abe（All Block Early / 標準ZIP形式）で一括保存します（アンドゥ・リドゥ履歴は保存しません）。"),
        grp_save
    );
    lbl_edit_note->setWordWrap(true);
    lbl_edit_note->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    lbl_edit_note->setStyleSheet("color: #444444;");
    row_save_edit->addWidget(lbl_edit_note, 1);
    save_layout->addLayout(row_save_edit);

    auto* row_save_drive = new QHBoxLayout();
    btn_backup_drive_data = new QPushButton(Raw2DDManager::I18n::tr("💿 ドライブ内データを外部へ保存"), grp_save);
    btn_backup_drive_data->setStyleSheet("font-weight: bold; padding: 8px 16px;");
    connect(btn_backup_drive_data, &QPushButton::clicked, this, &MainWindow::actionBackupDriveData);
    row_save_drive->addWidget(btn_backup_drive_data);

    auto* lbl_drive_note = new QLabel(
        Raw2DDManager::I18n::tr("USBへ未反映・編集中のものは保存されません。\n物理USBドライブ上の実データをそのまま吸い出して .abe（All Block Early）に全スロット一括保存するため、処理に時間がかかります。"),
        grp_save
    );
    lbl_drive_note->setWordWrap(true);
    lbl_drive_note->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    lbl_drive_note->setStyleSheet("color: #444444;");
    row_save_drive->addWidget(lbl_drive_note, 1);
    save_layout->addLayout(row_save_drive);

    layout->addWidget(grp_save);

    // 実ドライブ（USB-FDD）からの生イメージ吸い出しグループ（復元・複製タブの「USBから複製」とUI統一／読み取り専用）
    auto* grp_real_fdd = new QGroupBox(Raw2DDManager::I18n::tr("実ドライブ（USB-FDD）からのイメージ吸い出し（読み取り専用 / .img 出力）"), tab_backup);
    auto* fdd_layout = new QVBoxLayout(grp_real_fdd);
    fdd_layout->setContentsMargins(8, 8, 8, 8);
    fdd_layout->setSpacing(8);

    auto* row_real_fdd = new QHBoxLayout();
    chk_backup_real_fdd = new QCheckBox(Raw2DDManager::I18n::tr("実機FDDから吸い出し"), grp_real_fdd);
    connect(chk_backup_real_fdd, &QCheckBox::toggled, this, &MainWindow::onBackupRealFddToggled);
    row_real_fdd->addWidget(chk_backup_real_fdd);

    combo_fdd_drives = new QComboBox(grp_real_fdd);
    combo_fdd_drives->setMinimumWidth(140);
    combo_fdd_drives->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    combo_fdd_drives->setEnabled(false);
    row_real_fdd->addWidget(combo_fdd_drives, 1);

    btn_refresh_fdd_drives = new QPushButton(Raw2DDManager::I18n::tr("🔄 FDD検索更新"), grp_real_fdd);
    btn_refresh_fdd_drives->setEnabled(false);
    connect(btn_refresh_fdd_drives, &QPushButton::clicked, this, [this]() {
        updateFddDriveList(true);
    });
    row_real_fdd->addWidget(btn_refresh_fdd_drives);

    btn_backup_real_fdd = new QPushButton(Raw2DDManager::I18n::tr("💾 イメージ吸い出し (.img)"), grp_real_fdd);
    btn_backup_real_fdd->setStyleSheet("font-weight: bold; padding: 6px 12px;");
    btn_backup_real_fdd->setEnabled(false);
    connect(btn_backup_real_fdd, &QPushButton::clicked, this, &MainWindow::actionBackupRealFddImage);
    row_real_fdd->addWidget(btn_backup_real_fdd);
    row_real_fdd->addStretch();
    fdd_layout->addLayout(row_real_fdd);

    auto* lbl_fdd_note = new QLabel(
        Raw2DDManager::I18n::tr("※ チェックを入れると実機USB-FDDを検索して操作可能になります（物理FDへの書き込みは一切行いません）。\n※ OSのファイルマネージャーで開けないディスクも含め、1枚ずつ生セクタを .img として保存します。保存した .img は「📂 仮想FD編集モード」から取り込めます。"),
        grp_real_fdd
    );
    lbl_fdd_note->setWordWrap(true);
    lbl_fdd_note->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    lbl_fdd_note->setStyleSheet("color: #444444;");
    fdd_layout->addWidget(lbl_fdd_note);

    layout->addWidget(grp_real_fdd);

    auto* info_bak = new QLabel(
        Raw2DDManager::I18n::tr("※ 単体・複数スロットの個別保存（.img / 無圧縮生イメージ）は「📂 仮想FD編集モード」の左リスト右クリックメニューから行えます。\n※ .abe フルバックアップからの復元・大量複製は「📥 復元・複製モード」タブ（ドラッグ＆ドロップ対応）から実行してください。"),
        tab_backup
    );
    info_bak->setWordWrap(true);
    info_bak->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    info_bak->setStyleSheet("color: #444444;");
    layout->addWidget(info_bak);
    layout->addStretch();
}

void MainWindow::buildRestoreCloneTab() {
    auto* layout = new QVBoxLayout(page_restore_clone);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);

    auto* grp_clone = new QGroupBox(Raw2DDManager::I18n::tr("復元・複製（フルバックアップ .abe / マスターUSB → 対象USB書き込み）"), tab_restore_clone);
    auto* clone_layout = new QVBoxLayout(grp_clone);
    clone_layout->setContentsMargins(8, 8, 8, 8);
    clone_layout->setSpacing(6);

    auto* row_clone_toggle = new QHBoxLayout();
    chk_batch_clone_mode = new QCheckBox(Raw2DDManager::I18n::tr("連続複製する（1本完了後に次のUSBへ続けて複製）"), grp_clone);
    connect(chk_batch_clone_mode, &QCheckBox::toggled, this, &MainWindow::onBatchCloneModeToggled);
    row_clone_toggle->addWidget(chk_batch_clone_mode);
    row_clone_toggle->addStretch();
    clone_layout->addLayout(row_clone_toggle);

    clone_panel_widget = new QWidget(grp_clone);
    auto* panel_layout = new QVBoxLayout(clone_panel_widget);
    panel_layout->setContentsMargins(0, 0, 0, 0);
    panel_layout->setSpacing(6);

    // コピー元指定行（フルバックアップイメージ読み込み）
    auto* row_src_zip = new QHBoxLayout();
    btn_clone_load_zip = new QPushButton(Raw2DDManager::I18n::tr("📂 専用の .abe 読み込み（フルバックアップのみ）"), clone_panel_widget);
    btn_clone_load_zip->setStyleSheet("font-weight: bold; padding: 6px 12px;");
    connect(btn_clone_load_zip, &QPushButton::clicked, this, &MainWindow::actionCloneLoadFullBackup);
    row_src_zip->addWidget(btn_clone_load_zip);

    lbl_clone_source_status = new QLabel(Raw2DDManager::I18n::tr("コピー元: 未読み込み"), clone_panel_widget);
    lbl_clone_source_status->setWordWrap(true);
    lbl_clone_source_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
    lbl_clone_source_status->setMinimumWidth(80);
    lbl_clone_source_status->setStyleSheet("color: #555555; font-weight: bold;");
    lbl_clone_source_status->setToolTip(lbl_clone_source_status->text());
    row_src_zip->addWidget(lbl_clone_source_status, 1);
    panel_layout->addLayout(row_src_zip);

    // 「USBから複製」チェックボックス行
    auto* row_src_usb = new QHBoxLayout();
    chk_clone_from_usb = new QCheckBox(Raw2DDManager::I18n::tr("USBから複製"), clone_panel_widget);
    connect(chk_clone_from_usb, &QCheckBox::toggled, this, &MainWindow::onCloneFromUsbToggled);
    row_src_usb->addWidget(chk_clone_from_usb);

    combo_clone_src_usb = new QComboBox(clone_panel_widget);
    combo_clone_src_usb->setMinimumWidth(140);
    combo_clone_src_usb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    combo_clone_src_usb->setEnabled(false);
    row_src_usb->addWidget(combo_clone_src_usb, 1);

    btn_clone_read_src_usb = new QPushButton(Raw2DDManager::I18n::tr("💿 マスターUSB取り込み"), clone_panel_widget);
    btn_clone_read_src_usb->setEnabled(false);
    connect(btn_clone_read_src_usb, &QPushButton::clicked, this, &MainWindow::actionCloneReadFromMasterUsb);
    row_src_usb->addWidget(btn_clone_read_src_usb);
    row_src_usb->addStretch();
    panel_layout->addLayout(row_src_usb);

    // 対象USB操作行
    auto* row_dest = new QHBoxLayout();
    row_dest->addWidget(new QLabel(Raw2DDManager::I18n::tr("対象USB:"), clone_panel_widget));
    combo_clone_dest_usb = new QComboBox(clone_panel_widget);
    combo_clone_dest_usb->setMinimumWidth(140);
    combo_clone_dest_usb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(combo_clone_dest_usb, qOverload<int>(&QComboBox::currentIndexChanged), this, &MainWindow::onCloneDestComboChanged);
    row_dest->addWidget(combo_clone_dest_usb, 1);

    btn_clone_refresh_usb = new QPushButton(Raw2DDManager::I18n::tr("🔄 専用のUSB検索更新"), clone_panel_widget);
    connect(btn_clone_refresh_usb, &QPushButton::clicked, this, &MainWindow::actionCloneRefreshUsbList);
    row_dest->addWidget(btn_clone_refresh_usb);

    btn_clone_connect_usb = new QPushButton(Raw2DDManager::I18n::tr("🔌 専用のUSB接続"), clone_panel_widget);
    connect(btn_clone_connect_usb, &QPushButton::clicked, this, &MainWindow::actionCloneConnectDestUsb);
    row_dest->addWidget(btn_clone_connect_usb);

    lbl_clone_dest_status = new QLabel(Raw2DDManager::I18n::tr("未接続"), clone_panel_widget);
    lbl_clone_dest_status->setStyleSheet("color: #666666; font-weight: bold;");
    row_dest->addWidget(lbl_clone_dest_status);
    row_dest->addStretch();
    panel_layout->addLayout(row_dest);

    auto* row_exec = new QHBoxLayout();
    btn_clone_write_exec = new QPushButton(Raw2DDManager::I18n::tr("🔥 専用書き込み実行（丸ごとクリーン書き込み）"), clone_panel_widget);
    btn_clone_write_exec->setStyleSheet("font-weight: bold; background-color: #2b78e4; color: white; padding: 6px 12px;");
    connect(btn_clone_write_exec, &QPushButton::clicked, this, &MainWindow::actionCloneStartWriteLoop);
    row_exec->addWidget(btn_clone_write_exec);
    row_exec->addStretch();
    panel_layout->addLayout(row_exec);

    clone_layout->addWidget(clone_panel_widget);
    layout->addWidget(grp_clone, 0);

    // 確認用簡易UI
    auto* grp_preview = new QGroupBox(Raw2DDManager::I18n::tr("スロット構成 確認用リスト（読み込んだイメージ表示・編集/右クリックなし）"), tab_restore_clone);
    auto* prev_layout = new QVBoxLayout(grp_preview);
    prev_layout->setContentsMargins(8, 8, 8, 8);
    prev_layout->setSpacing(6);

    prev_splitter = new QSplitter(Qt::Horizontal, grp_preview);

    // 左ペイン
    auto* left_prev_widget = new QWidget(prev_splitter);
    auto* left_prev_layout = new QVBoxLayout(left_prev_widget);
    left_prev_layout->setContentsMargins(0, 0, 0, 0);
    left_prev_layout->setSpacing(6);

    left_prev_header = new QWidget(left_prev_widget);
    left_prev_header->setFixedHeight(32);
    auto* prev_filter_row = new QHBoxLayout(left_prev_header);
    prev_filter_row->setContentsMargins(0, 0, 0, 0);
    prev_filter_row->addWidget(new QLabel(Raw2DDManager::I18n::tr("表示フィルタ:"), left_prev_header));
    combo_restore_preview_filter = new QComboBox(left_prev_header);
    for (const auto& item : slotFilterChoices()) {
        combo_restore_preview_filter->addItem(QString::fromUtf8(item.label), QString::fromUtf8(item.key));
    }
    connect(combo_restore_preview_filter, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
        refreshRestorePreviewList();
    });
    prev_filter_row->addWidget(combo_restore_preview_filter);

    lbl_restore_preview_summary = new QLabel(Raw2DDManager::I18n::tr("表示対象: なし"), left_prev_header);
    lbl_restore_preview_summary->setWordWrap(true);
    lbl_restore_preview_summary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    lbl_restore_preview_summary->setMinimumWidth(64);
    lbl_restore_preview_summary->setStyleSheet("color: #444444;");
    lbl_restore_preview_summary->setToolTip(lbl_restore_preview_summary->text());
    prev_filter_row->addWidget(lbl_restore_preview_summary, 1);
    left_prev_layout->addWidget(left_prev_header);

    tree_restore_preview = new QTreeWidget(left_prev_widget);
    tree_restore_preview->setColumnCount(3);
    tree_restore_preview->setHeaderLabels({Raw2DDManager::I18n::tr("仮想FD番号"), Raw2DDManager::I18n::tr("ボリュームラベル"), Raw2DDManager::I18n::tr("形式")});
    installProtectedTreeHeader(tree_restore_preview, {120, 155, 185});
    tree_restore_preview->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_restore_preview->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree_restore_preview->setContextMenuPolicy(Qt::NoContextMenu);
    connect(tree_restore_preview, &QTreeWidget::itemSelectionChanged, this, &MainWindow::onRestorePreviewSelectionChanged);
    left_prev_layout->addWidget(tree_restore_preview, 1);

    // 右ペイン
    auto* right_prev_widget = new QWidget(prev_splitter);
    auto* right_prev_layout = new QVBoxLayout(right_prev_widget);
    right_prev_layout->setContentsMargins(0, 0, 0, 0);
    right_prev_layout->setSpacing(6);

    right_prev_header = new QWidget(right_prev_widget);
    right_prev_header->setFixedHeight(32);
    auto* right_prev_header_row = new QHBoxLayout(right_prev_header);
    right_prev_header_row->setContentsMargins(0, 0, 0, 0);
    lbl_restore_preview_slot_detail = new QLabel(Raw2DDManager::I18n::tr("選択スロット中身: 未選択"), right_prev_header);
    lbl_restore_preview_slot_detail->setWordWrap(true);
    lbl_restore_preview_slot_detail->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    lbl_restore_preview_slot_detail->setMinimumWidth(120);
    lbl_restore_preview_slot_detail->setStyleSheet("font-weight: bold; color: #333333;");
    lbl_restore_preview_slot_detail->setToolTip(lbl_restore_preview_slot_detail->text());
    right_prev_header_row->addWidget(lbl_restore_preview_slot_detail, 1);
    right_prev_layout->addWidget(right_prev_header);

    tree_restore_preview_files = new QTreeWidget(right_prev_widget);
    tree_restore_preview_files->setColumnCount(5);
    tree_restore_preview_files->setHeaderLabels({
        Raw2DDManager::I18n::tr("名前"),
        Raw2DDManager::I18n::tr("拡張子"),
        Raw2DDManager::I18n::tr("サイズ (Bytes)"),
        Raw2DDManager::I18n::tr("配置LBAセクタ"),
        Raw2DDManager::I18n::tr("種類")
    });
    tree_restore_preview_files->setSortingEnabled(false);
    installProtectedTreeHeader(tree_restore_preview_files, {165, 68, 108, 145, 104});
    tree_restore_preview_files->setItemsExpandable(true);
    tree_restore_preview_files->setRootIsDecorated(true);
    tree_restore_preview_files->setSelectionMode(QAbstractItemView::SingleSelection);
    tree_restore_preview_files->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree_restore_preview_files->setContextMenuPolicy(Qt::NoContextMenu);
    right_prev_layout->addWidget(tree_restore_preview_files, 1);

    prev_splitter->addWidget(left_prev_widget);
    prev_splitter->addWidget(right_prev_widget);
    prev_splitter->setHandleWidth(8);
    prev_splitter->setChildrenCollapsible(false);
    prev_splitter->setCollapsible(0, false);
    prev_splitter->setCollapsible(1, false);
    if (QSplitterHandle* h = prev_splitter->handle(1)) {
        h->setToolTip(Raw2DDManager::I18n::tr("ドラッグで幅調整 / ダブルクリックで初期比率に戻す"));
        h->installEventFilter(this);
    }
    prev_splitter->setSizes({420, 480});
    connect(prev_splitter, &QSplitter::splitterMoved, this, [this](int, int) {
        syncEditHeaderHeights();
    });
    prev_splitter->setMinimumHeight(160);
    prev_layout->addWidget(prev_splitter, 1);

    layout->addWidget(grp_preview, 1);

    // 復元・複製タブおよびプレビュー領域で .abe フルバックアップのドラッグ＆ドロップを受付（汎用圧縮拡張子は即拒否）
    for (QWidget* drop_target : std::vector<QWidget*>{
             tab_restore_clone, page_restore_clone, scroll_restore_clone,
        scroll_restore_clone ? scroll_restore_clone->viewport() : nullptr,
        grp_clone, clone_panel_widget, grp_preview,
             tree_restore_preview, tree_restore_preview->viewport(),
             tree_restore_preview_files, tree_restore_preview_files->viewport()}) {
        if (drop_target) {
            drop_target->setAcceptDrops(true);
            drop_target->installEventFilter(this);
        }
    }
}

namespace {

bool checkFullBackupAbeExtensionOrWarn(QWidget* parent, const std::string& path_utf8) {
    const std::string fname = pathToUtf8(u8Path(path_utf8).filename());
    const std::string disp = fname.empty() ? path_utf8 : fname;
    if (isRejectedArchiveExtension(path_utf8)) {
        QMessageBox::critical(
            parent,
            Raw2DDManager::I18n::tr("対象外ファイル（汎用圧縮アーカイブ拒否）"),
            Raw2DDManager::I18nQt::trQ("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: %1\n\nフルバックアップ復元には .abe ファイルのみ指定してください。")
                .arg(QString::fromStdString(disp))
        );
        return false;
    }
    if (isUnsupported2hdAbaExtension(path_utf8)) {
        QMessageBox::warning(
            parent,
            Raw2DDManager::I18n::tr("対象外ファイル（2HD用 .aba 非対応）"),
            Raw2DDManager::I18nQt::trQ("%1 は 2HD 用の全ブロック一括アーカイブ (.aba) のため、2DD 版では使用できません。\n2DD 版のフルバックアップには .abe（All Block Early）ファイルを指定してください。")
                .arg(QString::fromStdString(disp))
        );
        return false;
    }
    if (!isAbeExtension(path_utf8)) {
        QMessageBox::warning(
            parent,
            Raw2DDManager::I18n::tr("対象外ファイル（.abe のみ許可）"),
            Raw2DDManager::I18nQt::trQ("フルバックアップ復元では .abe ファイルのみ受け付けます: %1")
                .arg(QString::fromStdString(disp))
        );
        return false;
    }
    return true;
}

} // namespace

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    if (g_activeModalProgressCount > 0 && event &&
        (event->type() == QEvent::DragEnter ||
         event->type() == QEvent::DragMove ||
         event->type() == QEvent::Drop)) {
        event->ignore();
        return true;
    }
    const bool is_edit_splitter_handle =
        (splitter && splitter->count() >= 2 && watched == splitter->handle(1));
    const bool is_prev_splitter_handle =
        (prev_splitter && prev_splitter->count() >= 2 && watched == prev_splitter->handle(1));
    if ((is_edit_splitter_handle || is_prev_splitter_handle) && event) {
        if (g_activeModalProgressCount <= 0 && event->type() == QEvent::MouseButtonDblClick) {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() == Qt::LeftButton) {
                m_ignoreSplitterHandleDrag = true;
                if (is_edit_splitter_handle) {
                    splitter->setSizes({450, 550});
                } else {
                    prev_splitter->setSizes({420, 480});
                }
                syncEditHeaderHeights();
                return true;
            }
        } else if (m_ignoreSplitterHandleDrag && event->type() == QEvent::MouseMove) {
            auto* me = static_cast<QMouseEvent*>(event);
            if ((me->buttons() & Qt::LeftButton) == 0) {
                m_ignoreSplitterHandleDrag = false;
                return false;
            }
            return true;
        } else if (m_ignoreSplitterHandleDrag && event->type() == QEvent::MouseButtonRelease) {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() == Qt::LeftButton || (me->buttons() & Qt::LeftButton) == 0) {
                m_ignoreSplitterHandleDrag = false;
            }
            return true;
        } else if (event->type() == QEvent::MouseButtonPress) {
            m_ignoreSplitterHandleDrag = false;
        }
    }
    bool is_restore_drop_target =
        (watched == tab_restore_clone) ||
        (watched == clone_panel_widget) ||
        (watched == tree_restore_preview) ||
        (tree_restore_preview && watched == tree_restore_preview->viewport()) ||
        (watched == tree_restore_preview_files) ||
        (tree_restore_preview_files && watched == tree_restore_preview_files->viewport()) ||
        (watched == page_restore_clone) ||
        (scroll_restore_clone && (watched == scroll_restore_clone || watched == scroll_restore_clone->viewport())) ||
        (tab_restore_clone && watched && watched->isWidgetType() &&
         tab_restore_clone->isAncestorOf(static_cast<QWidget*>(watched)));

    if (is_restore_drop_target && event) {
        auto extractRestoreDropFiles = [](const QMimeData* mime, std::string* blocked_out = nullptr) -> std::vector<std::string> {
            return Fat12TreeWidget::extractValidDropLocalPaths(mime, false, blocked_out);
        };

        if (event->type() == QEvent::DragEnter) {
            auto* de = static_cast<QDragEnterEvent*>(event);
            std::string blocked_path;
            const auto files = extractRestoreDropFiles(de->mimeData(), &blocked_path);
            if (!files.empty() || !blocked_path.empty()) {
                de->acceptProposedAction();
                return true;
            }
        } else if (event->type() == QEvent::DragMove) {
            auto* dm = static_cast<QDragMoveEvent*>(event);
            std::string blocked_path;
            const auto files = extractRestoreDropFiles(dm->mimeData(), &blocked_path);
            if (!files.empty() || !blocked_path.empty()) {
                dm->acceptProposedAction();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto* dp = static_cast<QDropEvent*>(event);
            if (dp->mimeData() && dp->mimeData()->hasUrls()) {
                std::string blocked_path;
                std::vector<std::string> files = extractRestoreDropFiles(dp->mimeData(), &blocked_path);
                if (!blocked_path.empty()) {
                    dp->ignore();
                    loadCloneFullBackupFromPath(blocked_path);
                    return true;
                }
                if (files.empty()) {
                    dp->ignore();
                    return true;
                }
                if (files.size() > 1) {
                    for (size_t i = 0; i < files.size(); ++i) {
                        if (!checkFullBackupAbeExtensionOrWarn(this, files[i])) {
                            dp->ignore();
                            return true;
                        }
                    }
                    dp->ignore();
                    QMessageBox::warning(
                        this,
                        Raw2DDManager::I18n::tr("複数ファイル指定不可"),
                        Raw2DDManager::I18n::tr("フルバックアップ復元・複製では 1 つの .abe ファイルのみ指定してください。")
                    );
                    return true;
                }
                const bool is_valid_abe_ext =
                    !isRejectedArchiveExtension(files[0]) &&
                    !isUnsupported2hdAbaExtension(files[0]) &&
                    isAbeExtension(files[0]);
                if (is_valid_abe_ext) {
                    dp->acceptProposedAction();
                } else {
                    dp->ignore();
                }
                loadCloneFullBackupFromPath(files[0]);
                return true;
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::populateReadonlyFatTree(PureFat12Image& fat_img, uint16_t dir_cluster, const std::string& path,
                                         QTreeWidgetItem* parent_item, std::set<uint16_t>& visited_clusters, int depth) {
    if (depth > MAX_FAT_DIR_DEPTH) return;
    if (dir_cluster >= 2) {
        visited_clusters.insert(dir_cluster);
    }
    auto entries = fat_img.listDirEntries(dir_cluster);
    for (const auto& ent : entries) {
        auto [disp_stem, disp_ext] = raw83ToDisplayStemExt(ent.raw_name);
        std::string disp_full = raw83ToDisplayUtf8(ent.raw_name);
        std::string full_path = (path == "/") ? ("/" + disp_full) : (path + "/" + disp_full);
        if (ent.is_dir) {
            auto* item = Fat12TreeWidget::createFatSortableTreeItem({
                QString::fromStdString(disp_full),
                "",
                "",
                QStringLiteral("--"),
                Raw2DDManager::I18n::tr("📁 フォルダ")
            });
            Fat12TreeWidget::applyEntryLbaDisplayToItem(item, ent);
            parent_item->addChild(item);
            if (ent.start_cluster >= 2 && ent.start_cluster <= fat_img.maxCluster() &&
                visited_clusters.insert(ent.start_cluster).second) {
                populateReadonlyFatTree(fat_img, ent.start_cluster, full_path, item, visited_clusters, depth + 1);
            }
        } else {
            auto* item = Fat12TreeWidget::createFatSortableTreeItem({
                QString::fromStdString(disp_stem),
                QString::fromStdString(disp_ext),
                QString::number(ent.size),
                QStringLiteral("--"),
                Raw2DDManager::I18n::tr("📄 ファイル")
            });
            Fat12TreeWidget::applyEntryLbaDisplayToItem(item, ent);
            parent_item->addChild(item);
        }
    }
}

void MainWindow::onRestorePreviewSelectionChanged() {
    if (!tree_restore_preview_files) return;
    struct PreviewDetailSyncGuard {
        MainWindow* self;
        ~PreviewDetailSyncGuard() {
            if (self->lbl_restore_preview_slot_detail) {
                self->lbl_restore_preview_slot_detail->setToolTip(self->lbl_restore_preview_slot_detail->text());
            }
            self->syncEditHeaderHeights();
        }
    } sync_guard{this};

    const QVariant saved_col_v = tree_restore_preview_files->property("_raw2dd_sort_col");
    const int prev_sort_col = saved_col_v.isValid() ? saved_col_v.toInt() : -1;
    const Qt::SortOrder prev_sort_ord =
        static_cast<Qt::SortOrder>(tree_restore_preview_files->property("_raw2dd_sort_order").toInt());
    tree_restore_preview_files->setSortingEnabled(false);
    if (tree_restore_preview_files->header()) {
        tree_restore_preview_files->header()->setSortIndicatorShown(false);
    }
    tree_restore_preview_files->clear();
    auto selected = tree_restore_preview->selectedItems();
    if (selected.isEmpty()) {
        lbl_restore_preview_slot_detail->setText(Raw2DDManager::I18n::tr("選択スロット中身: 未選択"));
        return;
    }

    int slot_idx = selected.first()->data(0, Qt::UserRole).toInt();
    if (slot_idx < 0 || static_cast<size_t>(slot_idx) >= clone_master_blocks.size()) {
        lbl_restore_preview_slot_detail->setText(Raw2DDManager::I18n::tr("選択スロット中身: なし"));
        return;
    }

    const auto& blk_opt = clone_master_blocks[static_cast<size_t>(slot_idx)];
    if (!blk_opt.has_value()) {
        lbl_restore_preview_slot_detail->setText(
            Raw2DDManager::I18nQt::trQ("仮想FD %1: 未フォーマット").arg(slot_idx, 3, 10, QChar('0'))
        );
        return;
    }

    const auto& blk = *blk_opt;
    std::string lbl = getVolumeLabelFromBytes(blk);
    std::string fmt_disp = formatModeToDisplay(detectBlockMode(blk));
    lbl_restore_preview_slot_detail->setText(
        Raw2DDManager::I18nQt::trQ("仮想FD %1 [%2 / ラベル: %3]（参照のみ）")
            .arg(slot_idx, 3, 10, QChar('0'))
            .arg(QString::fromStdString(fmt_disp))
            .arg(QString::fromStdString(lbl))
    );

    if (!isGenericFat12Block(blk)) {
        auto* info_item = Fat12TreeWidget::createFatSortableTreeItem({
            Raw2DDManager::I18n::tr("(非標準 / 独自IPLディスク)"),
            "",
            "",
            QStringLiteral("--"),
            Raw2DDManager::I18n::tr("🔒 参照のみ")
        });
        info_item->setForeground(0, QColor("#666666"));
        info_item->setForeground(4, QColor("#cc6600"));
        tree_restore_preview_files->addTopLevelItem(info_item);
        return;
    }

    try {
        auto fat_img = PureFat12Image::fromBytes(blk);
        std::set<uint16_t> visited_clusters;
        populateReadonlyFatTree(*fat_img, 0, "/", tree_restore_preview_files->invisibleRootItem(), visited_clusters, 0);
        tree_restore_preview_files->expandAll();
        const bool keep_prev_sort =
            (prev_sort_col >= 0 && prev_sort_col < tree_restore_preview_files->columnCount());
        if (tree_restore_preview_files->header()) {
            tree_restore_preview_files->header()->setSortIndicator(
                keep_prev_sort ? prev_sort_col : -1,
                keep_prev_sort ? prev_sort_ord : Qt::AscendingOrder
            );
        }
        tree_restore_preview_files->setSortingEnabled(true);
        if (keep_prev_sort) {
            tree_restore_preview_files->sortItems(prev_sort_col, prev_sort_ord);
        }
    } catch (const std::exception& e) {
        auto* info_item = Fat12TreeWidget::createFatSortableTreeItem({
            Raw2DDManager::I18nQt::trQ("(FAT12解析対象外: %1)").arg(QString::fromUtf8(e.what())),
            "",
            "",
            QStringLiteral("--"),
            Raw2DDManager::I18n::tr("🔒 参照のみ")
        });
        info_item->setForeground(0, QColor("#666666"));
        info_item->setForeground(4, QColor("#cc6600"));
        tree_restore_preview_files->addTopLevelItem(info_item);
    }
}

void MainWindow::refreshRestorePreviewList(bool preserve_selection) {
    if (!tree_restore_preview) return;

    std::optional<int> prev_slot_idx;
    if (preserve_selection && !clone_master_blocks.empty()) {
        const auto prev_sel = tree_restore_preview->selectedItems();
        if (!prev_sel.isEmpty()) {
            bool ok = false;
            const int parsed = prev_sel.first()->data(0, Qt::UserRole).toInt(&ok);
            if (ok && parsed >= 0) {
                prev_slot_idx = parsed;
            }
        }
    }

    auto clearPreviewRightPane = [this]() {
        if (tree_restore_preview_files) {
            tree_restore_preview_files->setSortingEnabled(false);
            if (tree_restore_preview_files->header()) {
                tree_restore_preview_files->header()->setSortIndicatorShown(false);
            }
            tree_restore_preview_files->clear();
        }
        if (lbl_restore_preview_slot_detail) {
            lbl_restore_preview_slot_detail->setText(Raw2DDManager::I18n::tr("選択スロット中身: 未選択"));
            lbl_restore_preview_slot_detail->setToolTip(lbl_restore_preview_slot_detail->text());
        }
    };

    std::string filter_mode = combo_restore_preview_filter
        ? combo_restore_preview_filter->currentData().toString().toStdString()
        : "FORMATTED";
    if (filter_mode.empty()) filter_mode = "FORMATTED";

    if (clone_master_blocks.empty()) {
        {
            const QSignalBlocker blocker(tree_restore_preview);
            tree_restore_preview->clear();
        }
        clearPreviewRightPane();
        if (lbl_restore_preview_summary) {
            lbl_restore_preview_summary->setText(Raw2DDManager::I18n::tr("読込イメージ: 未読み込み"));
            lbl_restore_preview_summary->setToolTip(lbl_restore_preview_summary->text());
        }
        syncEditHeaderHeights();
        return;
    }

    int max_slots = static_cast<int>(clone_master_blocks.size());
    if (filter_mode == "ALL" || filter_mode == "UNFORMATTED") {
        std::string target_dev = combo_clone_dest_usb ? combo_clone_dest_usb->currentData().toString().toStdString() : "";
        if (target_dev.empty()) target_dev = combo_drives->currentData().toString().toStdString();
        int drive_cap = 0;
        if (!target_dev.empty() && drive_sizes.count(target_dev) > 0 && drive_sizes[target_dev] > 0) {
            drive_cap = static_cast<int>(drive_sizes[target_dev] / STRIDE_2DD_SIZE);
        } else {
            drive_cap = getMaxBlocksForSelectedDrive();
        }
        drive_cap = std::min(MAX_BLOCKS_LIMIT, drive_cap);
        if (drive_cap > max_slots) max_slots = drive_cap;
    }

    int shown_count = 0;
    QTreeWidgetItem* item_to_reselect = nullptr;
    {
        const QSignalBlocker blocker(tree_restore_preview);
        tree_restore_preview->clear();
        for (int idx = 0; idx < max_slots; ++idx) {
            const std::vector<uint8_t>* blk_ptr =
                (static_cast<size_t>(idx) < clone_master_blocks.size() && clone_master_blocks[static_cast<size_t>(idx)].has_value())
                    ? &(*clone_master_blocks[static_cast<size_t>(idx)])
                    : nullptr;

            if (!blk_ptr) {
                if (filter_mode == "FORMATTED") continue;
                auto* item = new QTreeWidgetItem({
                    Raw2DDManager::I18nQt::trQ("仮想FD %1").arg(idx, 3, 10, QChar('0')),
                    "----",
                    Raw2DDManager::I18n::tr("未フォーマット")
                });
                item->setData(0, Qt::UserRole, idx);
                for (int col = 0; col < 3; ++col) item->setForeground(col, QColor("#888888"));
                tree_restore_preview->addTopLevelItem(item);
                if (prev_slot_idx.has_value() && *prev_slot_idx == idx) {
                    item_to_reselect = item;
                }
                ++shown_count;
            } else {
                if (filter_mode == "UNFORMATTED") continue;
                std::string lbl = getVolumeLabelFromBytes(*blk_ptr);
                std::string fmt_disp = formatModeToDisplay(detectBlockMode(*blk_ptr));
                auto* item = new QTreeWidgetItem({
                    Raw2DDManager::I18nQt::trQ("仮想FD %1").arg(idx, 3, 10, QChar('0')),
                    QString::fromStdString(lbl),
                    QString::fromStdString(fmt_disp)
                });
                item->setData(0, Qt::UserRole, idx);
                tree_restore_preview->addTopLevelItem(item);
                if (prev_slot_idx.has_value() && *prev_slot_idx == idx) {
                    item_to_reselect = item;
                }
                ++shown_count;
            }
        }
        if (item_to_reselect) {
            tree_restore_preview->setCurrentItem(item_to_reselect);
            item_to_reselect->setSelected(true);
            tree_restore_preview->scrollToItem(item_to_reselect);
        }
    }

    if (lbl_restore_preview_summary) {
        lbl_restore_preview_summary->setText(
            Raw2DDManager::I18nQt::trQ("表示中: %1 件 ［%2］")
                .arg(shown_count)
                .arg(QString::fromStdString(clone_master_source_label))
        );
        lbl_restore_preview_summary->setToolTip(lbl_restore_preview_summary->text());
    }

    if (item_to_reselect) {
        onRestorePreviewSelectionChanged();
    } else {
        clearPreviewRightPane();
        syncEditHeaderHeights();
    }
}

void MainWindow::setTopDriveControlsEnabled(bool enabled) {
    combo_drives->setEnabled(enabled);
    btn_refresh_drives->setEnabled(enabled);
    btn_connect_drive->setEnabled(enabled);
}

bool MainWindow::hasUnsavedEdits() const {
    return !undo_stack.empty();
}

bool MainWindow::confirmDiscardUnsavedEdits(const QString& action_label) {
    if (!hasUnsavedEdits()) {
        return true;
    }
    int ret = QMessageBox::question(
        this,
        Raw2DDManager::I18n::tr("未保存の変更の確認"),
        Raw2DDManager::I18nQt::trQ("USBドライブへ未反映の編集データがあります。\n未保存の変更を破棄して「%1」を実行しますか？")
            .arg(action_label),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No
    );
    return (ret == QMessageBox::Yes);
}

void MainWindow::releaseEditingMemory() {
    vfd_blocks.clear();
    committed_blocks.clear();
    undo_stack.clear();
    redo_stack.clear();
    fat_clipboard.clear();
    current_vfd_index.reset();
    if (tree_fat) {
        tree_fat->clearFatContents();
    }
    updateUndoRedoUi();
    refreshVfdTreeView();
    refreshRestorePreviewList();
}

void MainWindow::onMainTabChanged(int new_idx) {
    if (m_ignoreTabChange) return;

    QWidget* new_widget = tabs->widget(new_idx);
    int prev_idx = m_lastTabIndex;

    if (new_widget == tab_restore_clone) {
        bool has_work_mem = !vfd_blocks.empty() || !committed_blocks.empty() ||
                            !undo_stack.empty() || !redo_stack.empty() || !fat_clipboard.empty();
        QString detail_note = has_work_mem
            ? Raw2DDManager::I18n::tr("現在読み込まれている編集データ・履歴はすべて破棄・解放されます。")
            : Raw2DDManager::I18n::tr("メモリ節約およびイメージ展開のため、作業領域をクリアした状態で開始します。");

        int ret = QMessageBox::question(
            this,
            Raw2DDManager::I18n::tr("復元・複製モードへの切り替え確認"),
            Raw2DDManager::I18nQt::trQ("「📥 復元・複製モード」へ切り替えます。\n%1\n（本モード中は事故防止のため通常側の「接続」「反映」ボタンも一時無効化されます）\n\n切り替えてよろしいですか？")
                .arg(detail_note),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No
        );
        if (ret != QMessageBox::Yes) {
            m_ignoreTabChange = true;
            tabs->setCurrentIndex(prev_idx);
            m_ignoreTabChange = false;
            return;
        }

        if (!connected_drive_path.empty()) {
            DeviceIo::releaseTemporaryAutoMountGuard(connected_drive_path);
        }
        m_lastTabIndex = new_idx;
        releaseEditingMemory();
        setConnectedDriveUiState("");
        setTopDriveControlsEnabled(false);
        updateCommitButtonState();
        syncCloneDriveCombos();
        syncEditHeaderHeights();
        QTimer::singleShot(0, this, [this]() { syncEditHeaderHeights(); });
        statusBar()->showMessage(Raw2DDManager::I18n::tr("復元・複製モードへ切り替えました（作業用メモリを破棄・解放済み）。"));
    } else {
        m_lastTabIndex = new_idx;
        if (tabs->widget(prev_idx) == tab_restore_clone) {
            if (!clone_master_blocks.empty()) {
                releaseCloneMasterMemory();
            }
            setTopDriveControlsEnabled(true);
        }
        refreshDriveConnectionUi();
        syncEditHeaderHeights();
        QTimer::singleShot(0, this, [this]() { syncEditHeaderHeights(); });
    }
}

std::string MainWindow::getSelectedFormatMode() const {
    std::string mode = combo_format->currentData().toString().toStdString();
    return mode.empty() ? "WIN_2DD" : mode;
}

void MainWindow::unifyWindowSizeAcrossLanguages(bool force_resize_to_unified) {
    const AppLanguage saved_lang = I18n::currentLanguage();
    const bool was_updates_enabled = updatesEnabled();
    setUpdatesEnabled(false);

    // 動的ラベルの現在テキストを退避
    const QString saved_conn_lbl = lbl_conn_status ? lbl_conn_status->text() : QString();
    const QString saved_vfd_lbl = lbl_current_vfd ? lbl_current_vfd->text() : QString();
    const QString saved_src_lbl = lbl_clone_source_status ? lbl_clone_source_status->text() : QString();
    const QString saved_dst_lbl = lbl_clone_dest_status ? lbl_clone_dest_status->text() : QString();
    const QString saved_sum_lbl = lbl_restore_preview_summary ? lbl_restore_preview_summary->text() : QString();
    const QString saved_det_lbl = lbl_restore_preview_slot_detail ? lbl_restore_preview_slot_detail->text() : QString();

    // 以前の最小・最大サイズ制約を一旦解除し、全4タブ×日英双方の必要サイズを計測する
    setMinimumSize(0, 0);
    setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);

    auto applyDynamicForMeasure = [this]() {
        if (lbl_conn_status) {
            if (connected_drive_path.empty()) {
                lbl_conn_status->setText(I18nQt::trQ("未接続"));
            } else {
                lbl_conn_status->setText(I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(connected_drive_path)));
            }
        }
        if (lbl_current_vfd && !current_vfd_index.has_value()) {
            lbl_current_vfd->setText(I18nQt::trQ("選択中の仮想FD: なし (左のリストをダブルクリックで展開)"));
        }
        if (lbl_clone_source_status && clone_master_source_label.empty()) {
            lbl_clone_source_status->setText(I18nQt::trQ("コピー元: 未読み込み"));
        }
        if (lbl_clone_dest_status) {
            if (clone_target_drive.empty()) {
                lbl_clone_dest_status->setText(I18nQt::trQ("未接続"));
            } else {
                lbl_clone_dest_status->setText(I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(clone_target_drive)));
            }
        }
        if (lbl_restore_preview_summary && clone_master_blocks.empty()) {
            lbl_restore_preview_summary->setText(I18nQt::trQ("読込イメージ: 未読み込み"));
        }
        if (lbl_restore_preview_slot_detail) {
            lbl_restore_preview_slot_detail->setText(I18nQt::trQ("選択スロット中身: 未選択"));
        }
    };

    int unified_min_w = 0;
    int unified_min_h = 0;
    int unified_w = 0;
    int unified_h = 0;

    auto measureAllTabsForLang = [&](AppLanguage lang) {
        I18n::setLanguage(lang);
        I18nQt::retranslateWidgetTree(this);
        applyDynamicForMeasure();
        if (top_bar_container && top_bar_container->layout()) {
            top_bar_container->layout()->invalidate();
            top_bar_container->layout()->activate();
        }
        const QSize top_sh = top_bar_container ? top_bar_container->sizeHint() : QSize(800, 84);
        const QSize tb_sh = (tabs && tabs->tabBar()) ? tabs->tabBar()->sizeHint() : QSize(600, 36);
        const int sb_h = statusBar() ? std::max(24, statusBar()->sizeHint().height()) : 24;
        const int chrome_h = top_sh.height() + tb_sh.height() + sb_h + 32;

        QWidget* pages[4] = {page_init, page_edit, page_backup, page_restore_clone};
        for (QWidget* pg : pages) {
            if (!pg) continue;
            if (pg->layout()) {
                pg->layout()->invalidate();
                pg->layout()->activate();
            }
            const QSize p_ms = pg->minimumSizeHint();
            const QSize p_sh = pg->sizeHint();
            const int tab_min_w = std::max({top_sh.width() + 32, tb_sh.width() + 32, p_ms.width() + 44});
            const int tab_sh_w  = std::max({tab_min_w, p_sh.width() + 44});
            const int extra_edit_h = (pg == page_edit) ? 120 : 0;
            const int tab_min_h = chrome_h + p_ms.height();
            const int tab_sh_h  = chrome_h + std::max(p_ms.height() + extra_edit_h, p_sh.height());
            unified_min_w = std::max(unified_min_w, tab_min_w);
            unified_min_h = std::max(unified_min_h, tab_min_h);
            unified_w = std::max({unified_w, tab_sh_w, unified_min_w});
            unified_h = std::max({unified_h, tab_sh_h, unified_min_h});
        }
    };

    measureAllTabsForLang(AppLanguage::Japanese);
    measureAllTabsForLang(AppLanguage::English);

    // 元の言語および動的ラベルへ完全復元
    I18n::setLanguage(saved_lang);
    I18nQt::retranslateWidgetTree(this);
    if (lbl_conn_status) lbl_conn_status->setText(saved_conn_lbl);
    if (lbl_current_vfd) lbl_current_vfd->setText(saved_vfd_lbl);
    if (lbl_clone_source_status) lbl_clone_source_status->setText(saved_src_lbl);
    if (lbl_clone_dest_status) lbl_clone_dest_status->setText(saved_dst_lbl);
    if (lbl_restore_preview_summary) lbl_restore_preview_summary->setText(saved_sum_lbl);
    if (lbl_restore_preview_slot_detail) lbl_restore_preview_slot_detail->setText(saved_det_lbl);

    if (QWidget* cw = centralWidget()) {
        if (cw->layout()) {
            cw->layout()->invalidate();
            cw->layout()->activate();
        }
    }
    if (layout()) {
        layout()->invalidate();
        layout()->activate();
    }

    updateComboPopupWidths();
    syncTopBarHeight();
    syncEditHeaderHeights();

    QScreen* scr = this->screen();
    if (!scr && this->windowHandle()) {
        scr = this->windowHandle()->screen();
    }
    if (!scr) {
        scr = QGuiApplication::primaryScreen();
    }
    const QRect avail = (scr && scr->availableGeometry().isValid())
                            ? scr->availableGeometry()
                            : QRect(0, 0, 1920, 1080);
    const QMargins fm_win = this->windowHandle() ? this->windowHandle()->frameMargins() : QMargins(6, 32, 6, 6);
    const int deco_w = std::max(14, fm_win.left() + fm_win.right() + 4);
    const int deco_h = std::max(38, fm_win.top() + fm_win.bottom() + 6);
    const int max_avail_w = std::max(360, avail.width() - deco_w);
    const int max_avail_h = std::max(260, avail.height() - deco_h);

    const int safe_min_cap_w = std::min(640, max_avail_w);
    const int safe_min_cap_h = std::min(380, max_avail_h);
    const int final_min_w = std::min(unified_min_w, safe_min_cap_w);
    const int final_min_h = std::min(unified_min_h, safe_min_cap_h);
    setMinimumSize(final_min_w, final_min_h);

    const bool is_max = isMaximized() || (windowState() & Qt::WindowMaximized) || isFullScreen();
    if (!is_max) {
        const int target_w = std::clamp(unified_w, final_min_w, max_avail_w);
        const int target_h = std::clamp(unified_h, final_min_h, max_avail_h);
        const int req_min_w = std::clamp(unified_min_w, final_min_w, max_avail_w);
        const int req_min_h = std::clamp(unified_min_h, final_min_h, max_avail_h);
        if (force_resize_to_unified) {
            resize(target_w, target_h);
        } else if (width() > max_avail_w || height() > max_avail_h || width() < req_min_w || height() < req_min_h) {
            resize(std::clamp(width(), req_min_w, max_avail_w),
                   std::clamp(height(), req_min_h, max_avail_h));
        }
    }

    syncTopBarHeight();
    syncEditHeaderHeights();
    setUpdatesEnabled(was_updates_enabled);
}

void MainWindow::updateComboPopupWidths() {
    QComboBox* combos[] = {
        combo_drives, combo_operation_mode, combo_init_format, combo_format,
        combo_slot_filter, combo_fdd_drives, combo_clone_src_usb,
        combo_clone_dest_usb, combo_restore_preview_filter
    };
    for (QComboBox* cb : combos) {
        if (!cb || !cb->view()) continue;
        const QFontMetrics fm(cb->font());
        int max_w = 0;
        for (int i = 0; i < cb->count(); ++i) {
            max_w = std::max(max_w, fm.horizontalAdvance(cb->itemText(i)));
        }
        if (max_w > 0) {
            cb->view()->setMinimumWidth(max_w + 44);
        }
    }
}

void MainWindow::syncTopBarHeight() {
    if (!top_bar_scroll || !top_bar_container) return;
    if (top_bar_container->layout()) {
        top_bar_container->layout()->invalidate();
        top_bar_container->layout()->activate();
    }
    const QSize hint = top_bar_container->sizeHint();
    const bool vp_ready = top_bar_scroll->isVisible() && top_bar_scroll->viewport() &&
                          top_bar_scroll->viewport()->isVisible() &&
                          top_bar_scroll->viewport()->width() > 120;
    const int vp_w = vp_ready ? top_bar_scroll->viewport()->width() : std::max(120, width() - 16);
    const bool need_hbar = (vp_w > 0 && hint.width() > vp_w);
    const int hbar_h = (need_hbar && top_bar_scroll->horizontalScrollBar())
                           ? top_bar_scroll->horizontalScrollBar()->sizeHint().height() + 2
                           : 0;
    top_bar_scroll->setFixedHeight(std::max(30, hint.height() + hbar_h));
}

void MainWindow::syncEditHeaderHeights() {
    const int pt = spin_font ? spin_font->value() : 12;
    const QFontMetrics fm(this->font());
    const int base_h = std::max(26, std::max(pt * 2 + 6, fm.height() + 10));

    int edit_h = base_h;
    if (left_header_widget && left_header_widget->layout()) {
        left_header_widget->layout()->invalidate();
        edit_h = std::max(edit_h, left_header_widget->layout()->minimumSize().height() + 2);
    }
    if (right_header_widget && lbl_current_vfd && btn_add_files) {
        const int btn_w = btn_add_files->sizeHint().width();
        const int btn_h = btn_add_files->sizeHint().height();
        int rw = 0;
        if (right_header_widget->isVisible() && right_header_widget->width() > 120) {
            rw = right_header_widget->width();
        } else if (splitter && splitter->isVisible() && splitter->width() > 240) {
            const QList<int> sz = splitter->sizes();
            rw = (sz.size() >= 2 && sz[1] > 120) ? sz[1] : (splitter->width() * 55) / 100;
        } else {
            rw = std::max(380, (width() * 52) / 100);
        }
        const int avail_lbl_w = std::max(90, rw - btn_w - 12);
        const QRect br = lbl_current_vfd->fontMetrics().boundingRect(
            QRect(0, 0, avail_lbl_w, 2000), Qt::TextWordWrap, lbl_current_vfd->text());
        edit_h = std::max({edit_h, br.height() + 4, btn_h + 2});
    }
    if (left_header_widget) left_header_widget->setFixedHeight(edit_h);
    if (right_header_widget) right_header_widget->setFixedHeight(edit_h);

    int prev_h = base_h;
    const int max_prev_h = std::max(base_h, fm.lineSpacing() * 4 + 10);
    int split_lw = -1;
    int split_rw = -1;
    if (prev_splitter && prev_splitter->isVisible() && prev_splitter->width() > 160) {
        const QList<int> sz = prev_splitter->sizes();
        if (sz.size() >= 2 && (sz[0] + sz[1]) > 120) {
            split_lw = sz[0];
            split_rw = sz[1];
        }
    }
    if (left_prev_header && left_prev_header->layout()) {
        QLayout* l = left_prev_header->layout();
        l->invalidate();
        prev_h = std::max(prev_h, l->minimumSize().height() + 2);
        if (lbl_restore_preview_summary && (split_lw < 0 || split_lw > 10)) {
            int fixed_left_w = 0;
            int left_ctrl_h = 0;
            const int sp = std::max(0, l->spacing());
            for (int i = 0; i < l->count(); ++i) {
                QLayoutItem* it = l->itemAt(i);
                if (!it || it->widget() == lbl_restore_preview_summary) continue;
                if (QWidget* w = it->widget()) {
                    const QSize sh = w->sizeHint();
                    fixed_left_w += sh.width() + sp;
                    left_ctrl_h = std::max(left_ctrl_h, sh.height());
                }
            }
            int lw = 0;
            if (split_lw > 10) {
                lw = split_lw;
            } else if (left_prev_header->isVisible() && left_prev_header->width() > 80) {
                lw = left_prev_header->width();
            } else {
                lw = std::max(340, (width() * 44) / 100);
            }
            const int avail_left_w = std::max(64, lw - fixed_left_w - 4);
            const QRect br_l = fm.boundingRect(
                QRect(0, 0, avail_left_w, 2000), Qt::TextWordWrap, lbl_restore_preview_summary->text());
            prev_h = std::max({prev_h, std::min(max_prev_h, br_l.height() + 4), left_ctrl_h + 2});
        }
    }
    if (right_prev_header && right_prev_header->layout()) {
        right_prev_header->layout()->invalidate();
        prev_h = std::max(prev_h, right_prev_header->layout()->minimumSize().height() + 2);
        if (lbl_restore_preview_slot_detail && (split_rw < 0 || split_rw > 10)) {
            int rw = 0;
            if (split_rw > 10) {
                rw = split_rw;
            } else if (right_prev_header->isVisible() && right_prev_header->width() > 80) {
                rw = right_prev_header->width();
            } else {
                rw = std::max(360, (width() * 50) / 100);
            }
            const int avail_right_w = std::max(90, rw - 6);
            QFont bold_f = this->font();
            bold_f.setBold(true);
            const QFontMetrics bold_fm(bold_f);
            const QRect br_r = bold_fm.boundingRect(
                QRect(0, 0, avail_right_w, 2000), Qt::TextWordWrap, lbl_restore_preview_slot_detail->text());
            prev_h = std::max(prev_h, std::min(max_prev_h, br_r.height() + 4));
        }
    }
    if (left_prev_header) left_prev_header->setFixedHeight(prev_h);
    if (right_prev_header) right_prev_header->setFixedHeight(prev_h);
}

int MainWindow::computeMinTreeColumnWidth() const {
    const int pt = spin_font ? std::clamp(spin_font->value(), 8, 24) : 12;
    QFont f = this->font();
    if (f.pointSize() != pt) {
        f.setPointSize(pt);
    }
    const QFontMetrics fm(f);
    return std::clamp(std::max(pt * 4 + 8, fm.height() * 3), 52, 128);
}

void MainWindow::installProtectedTreeHeader(QTreeWidget* tw, const QList<int>& default_widths) {
    if (!tw || !tw->header()) return;
    QHeaderView* hdr = tw->header();
    const int init_min_col = computeMinTreeColumnWidth();
    hdr->setStretchLastSection(true);
    hdr->setSectionsMovable(false);
    hdr->setCascadingSectionResizes(false);
    hdr->setMinimumSectionSize(init_min_col);

    QVariantList def_list;
    def_list.reserve(default_widths.size());
    for (int w : default_widths) {
        def_list.push_back(w);
    }
    tw->setProperty("_raw2dd_default_col_widths", def_list);

    for (int c = 0; c < tw->columnCount(); ++c) {
        hdr->setSectionResizeMode(c, QHeaderView::Interactive);
    }
    resetTreeDefaultColumnWidths(tw);

    const bool is_sortable_file_tree = (tw->columnCount() == 5);
    if (is_sortable_file_tree) {
        tw->setProperty("_raw2dd_sort_col", -1);
        tw->setProperty("_raw2dd_sort_order", static_cast<int>(Qt::AscendingOrder));
        hdr->setSortIndicatorShown(false);
        connect(hdr, &QHeaderView::sortIndicatorChanged, this, [tw](int logicalIndex, Qt::SortOrder order) {
            if (!tw->isSortingEnabled()) {
                return;
            }
            if (logicalIndex >= 0 && logicalIndex < tw->columnCount()) {
                tw->setProperty("_raw2dd_sort_col", logicalIndex);
                tw->setProperty("_raw2dd_sort_order", static_cast<int>(order));
            }
        });
    }

    hdr->setToolTip(
        is_sortable_file_tree
            ? Raw2DDManager::I18n::tr("クリックでソート / ドラッグで列幅調整 / 右クリックで列幅・ソート初期化")
            : Raw2DDManager::I18n::tr("ドラッグで列幅調整 / 右クリックで初期列幅に戻す")
    );

    connect(hdr, &QHeaderView::sectionResized, this, [this, hdr](int logicalIndex, int /*oldSize*/, int newSize) {
        if (hdr->isSectionHidden(logicalIndex)) {
            hdr->setSectionHidden(logicalIndex, false);
        }
        const int min_s = std::max(computeMinTreeColumnWidth(), hdr->minimumSectionSize());
        if (newSize < min_s) {
            hdr->resizeSection(logicalIndex, min_s);
        }
    });

    hdr->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(hdr, &QWidget::customContextMenuRequested, this, [this, tw, hdr](const QPoint& pos) {
        QMenu menu(hdr);
        QAction* act_reset = menu.addAction(Raw2DDManager::I18n::tr("↔️ 列幅を初期値に戻す"));
        connect(act_reset, &QAction::triggered, this, [this, tw]() {
            resetTreeDefaultColumnWidths(tw);
        });
        QAction* act_fit = menu.addAction(Raw2DDManager::I18n::tr("📏 内容に合わせて列幅を自動調整"));
        connect(act_fit, &QAction::triggered, this, [this, tw, hdr]() {
            const int min_s = std::max(computeMinTreeColumnWidth(), hdr->minimumSectionSize());
            for (int c = 0; c < tw->columnCount(); ++c) {
                tw->resizeColumnToContents(c);
                if (tw->columnWidth(c) < min_s) {
                    tw->setColumnWidth(c, min_s);
                }
            }
        });
        if (tw == tree_fat || tw == tree_restore_preview_files) {
            menu.addSeparator();
            QAction* act_clear_sort = menu.addAction(Raw2DDManager::I18n::tr("🔄 ソート解除（ディレクトリ登録順に戻す）"));
            const QVariant saved_col_v = tw->property("_raw2dd_sort_col");
            const int saved_col = saved_col_v.isValid() ? saved_col_v.toInt() : -1;
            act_clear_sort->setEnabled(saved_col >= 0);
            connect(act_clear_sort, &QAction::triggered, this, [this, tw, hdr]() {
                tw->setProperty("_raw2dd_sort_col", -1);
                tw->setProperty("_raw2dd_sort_order", static_cast<int>(Qt::AscendingOrder));
                hdr->setSortIndicator(-1, Qt::AscendingOrder);
                if (!tw->isSortingEnabled()) {
                    hdr->setSortIndicatorShown(false);
                }
                if (tw == tree_fat) {
                    if (current_vfd_index.has_value()) {
                        syncActiveVfdToBrowser(*current_vfd_index);
                    }
                } else if (tw == tree_restore_preview_files) {
                    onRestorePreviewSelectionChanged();
                }
            });
        }
        menu.exec(hdr->mapToGlobal(pos));
    });
}

void MainWindow::resetTreeDefaultColumnWidths(QTreeWidget* tw) {
    if (!tw || !tw->header()) return;
    QHeaderView* hdr = tw->header();
    const int pt = spin_font ? std::clamp(spin_font->value(), 8, 24) : 12;
    const int min_s = std::max(computeMinTreeColumnWidth(), hdr->minimumSectionSize());
    const QVariantList def_list = tw->property("_raw2dd_default_col_widths").toList();
    for (int c = 0; c < tw->columnCount(); ++c) {
        if (hdr->isSectionHidden(c)) {
            hdr->setSectionHidden(c, false);
        }
        const int base_w = (c < def_list.size()) ? def_list[c].toInt() : 100;
        const int scaled_w = (base_w * std::max(12, pt)) / 12;
        tw->setColumnWidth(c, std::max(min_s, scaled_w));
    }
}

void MainWindow::enforceNonCollapsibleSplitters() {
    const int pt = spin_font ? std::clamp(spin_font->value(), 8, 24) : 12;
    const QFontMetrics fm(this->font());
    const int min_pane_w = std::clamp(std::max(pt * 14, fm.height() * 9), 160, 280);
    const int min_col_w = computeMinTreeColumnWidth();

    for (QSplitter* sp : {splitter, prev_splitter}) {
        if (!sp) continue;
        sp->setHandleWidth(8);
        sp->setChildrenCollapsible(false);
        for (int i = 0; i < sp->count(); ++i) {
            sp->setCollapsible(i, false);
        }
    }
    for (QTreeWidget* tw : std::initializer_list<QTreeWidget*>{
             tree_vfd, tree_fat, tree_restore_preview, tree_restore_preview_files}) {
        if (!tw) continue;
        tw->setMinimumWidth(min_pane_w);
        if (QHeaderView* hdr = tw->header()) {
            hdr->setStretchLastSection(true);
            hdr->setSectionsMovable(false);
            hdr->setCascadingSectionResizes(false);
            hdr->setMinimumSectionSize(min_col_w);
            for (int c = 0; c < tw->columnCount(); ++c) {
                if (hdr->isSectionHidden(c)) {
                    hdr->setSectionHidden(c, false);
                }
                if (tw->columnWidth(c) < min_col_w) {
                    tw->setColumnWidth(c, min_col_w);
                }
            }
        }
    }
}

void MainWindow::applyFontStyling(int size) {
    size = std::clamp(size, 8, 24);
    const bool was_updates_enabled = updatesEnabled();
    setUpdatesEnabled(false);

    QFont font = QApplication::font();
    font.setPointSize(size);
    QApplication::setFont(font);
    setFont(font);

    const QFontMetrics fm(font);
    const int gb_margin_top = fm.height() + 4;
    const QString gb_style = QString(
        "QGroupBox { margin-top: %1px; border: 1px solid #c0c0c0; border-radius: 4px; padding-top: 4px; } "
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 8px; padding: 0 4px; }")
        .arg(gb_margin_top);

    const int pad_v = std::clamp(fm.height() / 5, 3, 6);
    const int pad_h = std::clamp((fm.height() * 9) / 20, 8, 14);
    const int pad_v_lg = std::clamp(fm.height() / 3, 5, 9);
    const int pad_h_lg = std::clamp((fm.height() * 7) / 10, 12, 20);

    QFont bold_font = font;
    bold_font.setBold(true);

    for (QWidget* w : findChildren<QWidget*>()) {
        if (qobject_cast<QScrollBar*>(w)) continue;
        if (auto* btn = qobject_cast<QPushButton*>(w)) {
            btn->setFont(bold_font);
        } else if (auto* tw = qobject_cast<QTreeWidget*>(w)) {
            if (tw->font().pointSize() != size) tw->setFont(font);
            if (QHeaderView* hdr = tw->header()) {
                if (hdr->font().pointSize() != size) hdr->setFont(font);
            }
        } else if (auto* gb = qobject_cast<QGroupBox*>(w)) {
            if (gb->font().pointSize() != size) gb->setFont(font);
            gb->setStyleSheet(gb_style);
        } else if (w->font().pointSize() != size) {
            QFont wf = w->font();
            wf.setPointSize(size);
            w->setFont(wf);
        }
    }

    const QString top_btn_ss = QString("font-weight: bold; padding: %1px %2px;").arg(pad_v).arg(pad_h);
    if (btn_connect_drive) btn_connect_drive->setStyleSheet(top_btn_ss);
    if (btn_disconnect_drive) btn_disconnect_drive->setStyleSheet(top_btn_ss);
    if (btn_show_terms) btn_show_terms->setStyleSheet(top_btn_ss);
    if (btn_backup_real_fdd) btn_backup_real_fdd->setStyleSheet(top_btn_ss);
    if (btn_clone_load_zip) btn_clone_load_zip->setStyleSheet(top_btn_ss);

    const QString save_btn_ss = QString("font-weight: bold; padding: %1px %2px;").arg(pad_v + 2).arg(pad_h + 2);
    if (btn_backup_edit_data) btn_backup_edit_data->setStyleSheet(save_btn_ss);
    if (btn_backup_drive_data) btn_backup_drive_data->setStyleSheet(save_btn_ss);

    const QString blue_btn_ss = QString(
        "font-weight: bold; background-color: #2b78e4; color: white; padding: %1px %2px;")
        .arg(pad_v + 1).arg(pad_h);
    if (btn_commit) btn_commit->setStyleSheet(blue_btn_ss);
    if (btn_clone_write_exec) btn_clone_write_exec->setStyleSheet(blue_btn_ss);

    if (btn_init_exec) {
        btn_init_exec->setStyleSheet(QString(
            "color: white; background-color: #cc0000; font-weight: bold; padding: %1px %2px;")
            .arg(pad_v_lg).arg(pad_h_lg));
    }

    const int mv_w = std::clamp(fm.height() + 14, 28, 46);
    const int mv_h = std::clamp((fm.height() * 7) / 4 + 8, 34, 58);
    if (btn_move_up) btn_move_up->setFixedSize(mv_w, mv_h);
    if (btn_move_down) btn_move_down->setFixedSize(mv_w, mv_h);
    if (edit_vol_label) {
        edit_vol_label->setMaximumWidth(std::clamp(fm.averageCharWidth() * 14 + 18, 96, 210));
    }
    if (edit_init_vol_label) {
        edit_init_vol_label->setMaximumWidth(std::clamp(fm.averageCharWidth() * 16 + 24, 130, 260));
    }

    const int header_h = std::max(26, std::max(size * 2 + 6, fm.height() + 10));
    const int edit_filer_min_h = std::max(160, (fm.height() * 13) / 2 + header_h);
    const int prev_filer_min_h = std::max(150, fm.height() * 6 + header_h);
    if (splitter) {
        splitter->setMinimumHeight(edit_filer_min_h);
    }
    if (prev_splitter) {
        prev_splitter->setMinimumHeight(prev_filer_min_h);
    }
    enforceNonCollapsibleSplitters();

    updateComboPopupWidths();
    syncEditHeaderHeights();
    syncTopBarHeight();
    setUpdatesEnabled(was_updates_enabled);
}

void MainWindow::changeFontSize(int size) {
    const bool was_updates_enabled = updatesEnabled();
    setUpdatesEnabled(false);
    applyFontStyling(size);
    unifyWindowSizeAcrossLanguages(true);
    setUpdatesEnabled(was_updates_enabled);
}

static int resolveMaxBlocksForDrivePath(const std::string& drive_path, std::map<std::string, uint64_t>& drive_sizes) {
    if (drive_path.empty()) return MAX_BLOCKS_LIMIT;
    uint64_t size_bytes = 0;
    auto it = drive_sizes.find(drive_path);
    if (it != drive_sizes.end()) size_bytes = it->second;
    if (size_bytes == 0) {
        try {
            size_bytes = DeviceIo::getDeviceSize(drive_path);
        } catch (...) {
            size_bytes = 0;
        }
        if (size_bytes == 0) return MAX_BLOCKS_LIMIT;
        drive_sizes[drive_path] = size_bytes;
    }
    return static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, size_bytes / STRIDE_2DD_SIZE));
}

int MainWindow::getMaxBlocksForSelectedDrive() {
    std::string drive_path = combo_drives->currentData().toString().toStdString();
    return resolveMaxBlocksForDrivePath(drive_path, drive_sizes);
}

bool MainWindow::validateBlockCapacity(int target_total_slots) {
    if (target_total_slots > MAX_BLOCKS_LIMIT) {
        showLimitExceededAbortDialog();
        return false;
    }
    std::string drive_path = !connected_drive_path.empty()
        ? connected_drive_path
        : combo_drives->currentData().toString().toStdString();
    int max_blocks = resolveMaxBlocksForDrivePath(drive_path, drive_sizes);
    if (drive_path.empty()) drive_path = Raw2DDManager::I18n::tr("選択ドライブ");
    if (target_total_slots > max_blocks) {
        int remaining = std::max(0, max_blocks - static_cast<int>(vfd_blocks.size()));
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("容量上限エラー"),
            Raw2DDManager::I18nQt::trQ("対象ドライブ (%1) の総容量上限を超過します。\nこのメディアで作成可能な最大枚数は 合計%2 枚（ブロック）です。\n（指定後の合計: %3 スロット。作成・挿入数値は %4 以下にしてください。）")
                .arg(QString::fromStdString(drive_path))
                .arg(max_blocks)
                .arg(target_total_slots)
                .arg(remaining)
        );
        return false;
    }
    return true;
}

void MainWindow::setConnectedDriveUiState(const std::string& connected_path) {
    connected_drive_path = connected_path;
    is_drive_connected = !connected_drive_path.empty();
    current_drive = connected_drive_path;
    refreshDriveConnectionUi();
}

void MainWindow::refreshDriveConnectionUi() {
    is_drive_connected = !connected_drive_path.empty();
    current_drive = connected_drive_path;
    const std::string selected_path = (combo_drives && combo_drives->currentIndex() >= 0)
        ? combo_drives->currentData().toString().toStdString()
        : std::string();
    const bool selected_matches = is_drive_connected && (selected_path == connected_drive_path);
    const bool in_clone_tab = (tabs != nullptr && tab_restore_clone != nullptr && tabs->currentWidget() == tab_restore_clone);

    if (lbl_conn_status) {
        if (is_drive_connected) {
            lbl_conn_status->setText(
                Raw2DDManager::I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(connected_drive_path))
            );
            lbl_conn_status->setStyleSheet(
                selected_matches
                    ? "color: #0b7a28; font-weight: bold;"
                    : "color: #cc6600; font-weight: bold;"
            );
        } else {
            lbl_conn_status->setText(Raw2DDManager::I18n::tr("未接続"));
            lbl_conn_status->setStyleSheet("color: #666666; font-weight: bold;");
        }
    }
    if (btn_disconnect_drive) {
        btn_disconnect_drive->setEnabled(is_drive_connected && !in_clone_tab);
    }
    updateCommitButtonState();
}

void MainWindow::updateCommitButtonState() {
    if (!btn_commit) return;
    const std::string selected_path = (combo_drives && combo_drives->currentIndex() >= 0)
        ? combo_drives->currentData().toString().toStdString()
        : std::string();
    const bool in_clone_tab = (tabs != nullptr && tab_restore_clone != nullptr && tabs->currentWidget() == tab_restore_clone);
    const bool can_commit = !in_clone_tab &&
                            is_drive_connected &&
                            !connected_drive_path.empty() &&
                            (selected_path == connected_drive_path);
    btn_commit->setEnabled(can_commit);
}

void MainWindow::onDriveComboChanged(int idx) {
    (void)idx;
    refreshDriveConnectionUi();
}

void MainWindow::actionConnectAndLoadDrive() {
    if (!confirmDiscardUnsavedEdits(Raw2DDManager::I18nQt::trQ("ドライブ再読み込み"))) {
        return;
    }
    std::string drive_path = combo_drives->currentData().toString().toStdString();
    if (drive_path.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("先に対象ドライブを選択してください。"));
        return;
    }
    loadDriveContents(true);
}

void MainWindow::actionDisconnectDrive() {
    if (!confirmDiscardUnsavedEdits(Raw2DDManager::I18nQt::trQ("ドライブ取り外し"))) {
        return;
    }
    std::string drive_path = !connected_drive_path.empty()
        ? connected_drive_path
        : (!current_drive.empty() ? current_drive : combo_drives->currentData().toString().toStdString());
    if (drive_path.empty()) {
        QMessageBox::information(this, Raw2DDManager::I18n::tr("ドライブ取り外し"), Raw2DDManager::I18n::tr("取り外し対象のドライブがありません。"));
        return;
    }
    try {
        std::string eject_err;
        bool ejected = DeviceIo::ejectDrive(drive_path, &eject_err);
        releaseEditingMemory();
        setConnectedDriveUiState("");
        updateDriveList(false);
        if (ejected) {
            statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("ドライブ %1 のキャッシュを同期し、安全に取り外し可能にしました。").arg(QString::fromStdString(drive_path))
            );
            QMessageBox::information(
                this,
                Raw2DDManager::I18n::tr("ドライブ取り外し完了"),
                Raw2DDManager::I18nQt::trQ("ドライブ %1 の同期および安全な取り外しが完了しました。\nそのままUSBを抜くことができます。")
                    .arg(QString::fromStdString(drive_path))
            );
        } else {
            if (eject_err.empty()) {
                eject_err = Raw2DDManager::I18n::tr("OS側で使用中のため取り外せませんでした。");
            }
            statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("ドライブ %1 の自動取り外しに失敗しました（OS側で安全に取り外してください）。").arg(QString::fromStdString(drive_path))
            );
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("自動取り外し未完了"),
#if defined(_WIN32)
                Raw2DDManager::I18nQt::trQ("ドライブ %1 のデータ同期は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nエクスプローラー等を閉じてから、OS側の「ハードウェアの安全な取り外し」を行ってUSBを抜いてください。\n\n詳細: %2")
#elif defined(__APPLE__)
                Raw2DDManager::I18nQt::trQ("ドライブ %1 のデータ同期は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nFinder や他アプリを閉じてから、Finder またはディスクユーティリティの「取り出し」を行ってUSBを抜いてください。\n\n詳細: %2")
#else
                Raw2DDManager::I18nQt::trQ("ドライブ %1 のデータ同期は完了しましたが、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nファイルマネージャーや端末等を閉じてから、デスクトップ環境側の「安全に取り外す（アンマウント）」を行ってUSBを抜いてください。\n\n詳細: %2")
#endif
                    .arg(QString::fromStdString(drive_path))
                    .arg(QString::fromStdString(eject_err))
            );
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("取り外しエラー"),
            Raw2DDManager::I18nQt::trQ("ドライブの取り外し処理中にエラーが発生しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
}

void MainWindow::updateDriveList(bool show_progress) {
    std::unique_ptr<QProgressDialog> prog;
    if (show_progress) {
        prog = createProgressDialog(Raw2DDManager::I18n::tr("ドライブ更新中"), Raw2DDManager::I18n::tr("接続されているUSBメモリを検索しています..."), 100);
        prog->setValue(25);
        QApplication::processEvents();
    }

    const std::string prev_connected = connected_drive_path;
    const bool has_synced_drive = !prev_connected.empty();
    const std::string prev_selected = combo_drives->currentData().toString().toStdString();

    combo_drives->blockSignals(true);
    combo_drives->clear();
    drive_sizes.clear();
    int restore_idx = -1;
    int synced_idx = -1;
    bool connected_still_present = false;
    try {
        if (prog) {
            prog->setValue(55);
            QApplication::processEvents();
        }
        auto drives = DeviceIo::listUsbDrives();
        if (prog) {
            prog->setValue(85);
            QApplication::processEvents();
        }
        for (size_t i = 0; i < drives.size(); ++i) {
            const auto& d = drives[i];
            drive_sizes[d.device_id] = d.size_bytes;
            combo_drives->addItem(QString::fromStdString(d.display_name), QString::fromStdString(d.device_id));
            if (has_synced_drive && d.device_id == prev_connected) {
                synced_idx = static_cast<int>(i);
                connected_still_present = true;
            }
            if (!prev_selected.empty() && d.device_id == prev_selected && restore_idx < 0) {
                restore_idx = static_cast<int>(i);
            }
        }
        if (prog) {
            prog->setValue(100);
            QApplication::processEvents();
        }
    } catch (const std::exception& e) {
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("デバイス検出エラー"),
            Raw2DDManager::I18nQt::trQ("ドライブ一覧の取得に失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
    if (restore_idx < 0 && synced_idx >= 0) {
        restore_idx = synced_idx;
    }
    if (restore_idx >= 0 && restore_idx < combo_drives->count()) {
        combo_drives->setCurrentIndex(restore_idx);
    }
    combo_drives->blockSignals(false);
    if (has_synced_drive && connected_still_present) {
        connected_drive_path = prev_connected;
        refreshDriveConnectionUi();
    } else {
        if (has_synced_drive) {
            DeviceIo::releaseTemporaryAutoMountGuard(prev_connected);
        }
        setConnectedDriveUiState("");
    }
    if (prog) prog.reset();
    syncCloneDriveCombos();
    updateComboPopupWidths();
}

void MainWindow::recordState() {
    undo_stack.push_back(makeSnapshot(vfd_blocks));
    redo_stack.clear();
    updateUndoRedoUi();
}

void MainWindow::updateUndoRedoUi() {
    btn_undo->setEnabled(!undo_stack.empty());
    btn_redo->setEnabled(!redo_stack.empty());
    QString tag = !undo_stack.empty() ? Raw2DDManager::I18n::tr(" [未保存の変更あり]") : "";
    setWindowTitle(QString("%1%2").arg(QString::fromUtf8(APP_WINDOW_TITLE), tag));
}

void MainWindow::actionUndo() {
    if (g_activeModalProgressCount > 0 || undo_stack.empty()) return;
    redo_stack.push_back(makeSnapshot(vfd_blocks));
    auto prev = std::move(undo_stack.back());
    undo_stack.pop_back();
    vfd_blocks = restoreFromSnapshot(prev);
    refreshVfdTreeView();
    updateUndoRedoUi();
    statusBar()->showMessage(Raw2DDManager::I18n::tr("操作を元に戻しました (Undo)。"));
}

void MainWindow::actionRedo() {
    if (g_activeModalProgressCount > 0 || redo_stack.empty()) return;
    undo_stack.push_back(makeSnapshot(vfd_blocks));
    auto next = std::move(redo_stack.back());
    redo_stack.pop_back();
    vfd_blocks = restoreFromSnapshot(next);
    refreshVfdTreeView();
    updateUndoRedoUi();
    statusBar()->showMessage(Raw2DDManager::I18n::tr("操作をやり直しました (Redo)。"));
}

void MainWindow::loadDriveContents(bool auto_connected) {
    (void)auto_connected;
    const std::string target_drive = combo_drives->currentData().toString().toStdString();
    if (target_drive.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("先に対象ドライブを選択してください。"));
        return;
    }
    if (!connected_drive_path.empty() && connected_drive_path != target_drive) {
        DeviceIo::releaseTemporaryAutoMountGuard(connected_drive_path);
    }
    setConnectedDriveUiState("");
    int max_slots = getMaxBlocksForSelectedDrive();

    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("ドライブ全スキャン中"),
        Raw2DDManager::I18nQt::trQ("%1 の全スロット (000〜%2) をスキャンしています...")
            .arg(QString::fromStdString(target_drive))
            .arg(std::max(0, max_slots - 1), 3, 10, QChar('0')),
        std::max(1, max_slots)
    );

    int fd = -1;
    try {
        fd = DeviceIo::openDeviceReadOnly(target_drive);
        std::vector<int> valid_indices;
        std::vector<uint8_t> probe(4096);

        for (int i = 0; i < max_slots; ++i) {
            size_t got = 0;
            try {
                got = DeviceIo::readAt(fd, static_cast<uint64_t>(i) * STRIDE_2DD_SIZE, probe.data(), probe.size());
            } catch (...) {
                break;
            }
            if (got < 512) break;
            std::vector<uint8_t> sub(probe.begin(), probe.begin() + got);
            if (i == 0 && isHostPartitionedOrNonVfdDiskHeader(sub)) {
                break;
            }
            if (isNonemptySlotProbe(sub)) {
                valid_indices.push_back(i);
            }
            if ((i + 1) % 25 == 0 || i == max_slots - 1) {
                prog->setValue(i + 1);
                prog->setLabelText(
                    Raw2DDManager::I18nQt::trQ("全スロット構造スキャン中... (%1 / %2 スロット走査 / %3 枚検出)")
                        .arg(i + 1)
                        .arg(max_slots)
                        .arg(valid_indices.size())
                );
                QApplication::processEvents();
            }
        }

        if (valid_indices.empty()) {
            DeviceIo::closeDevice(fd);
            fd = -1;
            DeviceIo::releaseTemporaryAutoMountGuard(target_drive);
            prog->close();
            prog.reset();
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("未初期化・別形式ドライブ"),
                Raw2DDManager::I18n::tr("指定されたドライブ内に有効な仮想FDブロックが見つかりませんでした。\n「🛠️ 初期化（仮想FD初期セットアップ）モード」タブで初期化を実行してください。")
            );
            releaseEditingMemory();
            return;
        }

        int last_valid_slot = valid_indices.back();
        std::vector<SlotBlockPtr> loaded_blocks(static_cast<size_t>(last_valid_slot + 1));

        prog->setMaximum(static_cast<int>(valid_indices.size()));
        prog->setValue(0);
        for (size_t step = 0; step < valid_indices.size(); ++step) {
            int slot_idx = valid_indices[step];
            std::vector<uint8_t> data = readFullSlotDataOrThrow(fd, slot_idx);
            try {
                data = validateAndNormalize2ddSlotBytes(data);
            } catch (const std::exception& ve) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("スロット ") + formatSlotIndex(slot_idx) +
                    Raw2DDManager::I18n::trS(" に 2DD 非対応データが検出されました（2HD用メディアの可能性があります）:\n") +
                    ve.what()
                );
            }
            loaded_blocks[static_cast<size_t>(slot_idx)] = std::make_unique<std::vector<uint8_t>>(std::move(data));

            if ((step + 1) % 5 == 0 || step + 1 == valid_indices.size()) {
                prog->setValue(static_cast<int>(step + 1));
                prog->setLabelText(
                    Raw2DDManager::I18nQt::trQ("有効仮想FDデータを読み込み中... (%1 / %2 枚)")
                        .arg(step + 1)
                        .arg(valid_indices.size())
                );
                QApplication::processEvents();
            }
        }
        DeviceIo::closeDevice(fd);
        fd = -1;

        vfd_blocks = std::move(loaded_blocks);
        committed_blocks = makeSnapshot(vfd_blocks);
        undo_stack.clear();
        redo_stack.clear();
        current_vfd_index = valid_indices.front();
        setConnectedDriveUiState(target_drive);
        updateUndoRedoUi();
        refreshVfdTreeView();

        int unfmt_in_range = (last_valid_slot + 1) - static_cast<int>(valid_indices.size());
        QString gap_note = (unfmt_in_range > 0)
            ? Raw2DDManager::I18nQt::trQ("（間の未フォーマット空きスロット: %1 枠）").arg(unfmt_in_range)
            : "";
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 から %2 個の有効仮想FDを読み込みました%3。")
                .arg(QString::fromStdString(current_drive))
                .arg(valid_indices.size())
                .arg(gap_note)
        );
    } catch (const std::exception& e) {
        if (fd >= 0) {
            DeviceIo::closeDevice(fd);
            fd = -1;
        }
        DeviceIo::releaseTemporaryAutoMountGuard(target_drive);
        if (prog) {
            prog->close();
            prog.reset();
        }
        releaseEditingMemory();
        setConnectedDriveUiState("");
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("読込エラー"), Raw2DDManager::I18nQt::trQ("ドライブの読み込みに失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

void MainWindow::actionInitDriveWithSlot0() {
    const std::string target_drive = combo_drives->currentData().toString().toStdString();
    if (target_drive.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("先に対象ドライブを選択してください。"));
        return;
    }

    int max_slots = getMaxBlocksForSelectedDrive();
    if (max_slots < 1) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("容量不足エラー"),
            Raw2DDManager::I18nQt::trQ("対象ドライブ (%1) は総容量が 1MB 未満のため初期化できません。")
                .arg(QString::fromStdString(target_drive))
        );
        return;
    }

    std::string wipe_mode_key = combo_operation_mode->currentData().toString().toStdString();
    if (wipe_mode_key.empty()) wipe_mode_key = "QUICK";
    QString wipe_mode_label = combo_operation_mode->currentText();
    bool is_quick = (wipe_mode_key == "QUICK");

    std::string fmt_mode = combo_init_format->currentData().toString().toStdString();
    if (fmt_mode.empty()) fmt_mode = "WIN_2DD";
    std::string fmt_disp = formatModeToDisplay(fmt_mode);
    const std::string raw_init_label = edit_init_vol_label->text().toStdString();
    try {
        validateAsciiVolumeLabelInput(raw_init_label);
    } catch (const std::exception& e) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
        return;
    }
    std::string init_label = trimAscii(raw_init_label);

    if (!confirmDiscardUnsavedEdits(Raw2DDManager::I18nQt::trQ("初期化（仮想FD化）実行"))) {
        return;
    }

    int est_sec = estimateWriteSeconds(is_quick ? 1 : max_slots, false);
    std::string est_text = formatDurationText(est_sec);

    QString warn_msg = Raw2DDManager::I18nQt::trQ("【初期化（仮想FD化）実行の確認】\n\n対象ドライブ: %1\n動作モード: %2\n先頭ブロック (000) 規格: %3\n初期ボリュームラベル: %4\n予測所要時間: %5\n\n※既存パーティション・ファイルシステムを消去し、先頭に仮想FD 000 を作成して書き込みます。\n実行してよろしいですか？").arg(QString::fromStdString(target_drive))
     .arg(wipe_mode_label)
     .arg(QString::fromStdString(fmt_disp))
     .arg(init_label.empty() ? Raw2DDManager::I18n::tr("(なし)") : QString::fromStdString(init_label))
     .arg(QString::fromStdString(est_text));

    if (QMessageBox::question(this, Raw2DDManager::I18n::tr("初期化（仮想FD化）実行"), warn_msg, QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    if (!connected_drive_path.empty() && connected_drive_path != target_drive) {
        DeviceIo::releaseTemporaryAutoMountGuard(connected_drive_path);
    }
    setConnectedDriveUiState("");
    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("ドライブ初期化中"),
        Raw2DDManager::I18nQt::trQ("%1 を初期化しています...").arg(QString::fromStdString(target_drive)),
        100
    );

    int wfd = -1;
    try {
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 を %2 で初期化中... しばらくお待ちください。")
                .arg(QString::fromStdString(target_drive))
                .arg(wipe_mode_label)
        );
        prog->setLabelText(Raw2DDManager::I18n::tr("先頭ブロック (仮想FD 000) イメージを生成中..."));
        prog->setValue(5);
        QApplication::processEvents();

        auto slot0_bytes = applySlotPlacementRules(generateBlankFat12Bytes(fmt_mode, init_label), 0);

        DeviceIo::wipeDedicatedRawUsb(target_drive, is_quick, [&](int cur, int tot, const std::string& msg) {
            int scaled = 10 + static_cast<int>((static_cast<double>(cur) / std::max(1, tot)) * 75.0);
            prog->setValue(scaled);
            prog->setLabelText(QString::fromStdString(msg));
            QApplication::processEvents();
        });

        prog->setLabelText(Raw2DDManager::I18n::tr("先頭ブロック (仮想FD 000) を物理書き込み中..."));
        prog->setValue(90);
        QApplication::processEvents();

        wfd = DeviceIo::openDeviceReadWrite(target_drive);
        DeviceIo::writeAllAt(wfd, 0, slot0_bytes.data(), slot0_bytes.size());
        DeviceIo::fsyncDevice(wfd);
        DeviceIo::closeDevice(wfd);
        wfd = -1;

        DeviceIo::syncSystem();

        prog->setValue(100);
        QApplication::processEvents();

        vfd_blocks.clear();
        vfd_blocks.push_back(std::make_unique<std::vector<uint8_t>>(slot0_bytes));
        committed_blocks = makeSnapshot(vfd_blocks);
        current_vfd_index = 0;
        undo_stack.clear();
        redo_stack.clear();
        updateUndoRedoUi();
        refreshVfdTreeView();

        DeviceIo::setLastCommittedDrive(target_drive);
        setConnectedDriveUiState(target_drive);
        tabs->setCurrentWidget(tab_edit);

        prog->close();
        prog.reset();

        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("初期化完了"),
            Raw2DDManager::I18nQt::trQ("%1 の仮想FD初期セットアップが完了しました。\n先頭ブロック（仮想FD 000: %2）を作成・書き込み済みです。")
                .arg(QString::fromStdString(current_drive))
                .arg(QString::fromStdString(fmt_disp))
        );
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 を初期化しました [仮想FD 000: %2]")
                .arg(QString::fromStdString(current_drive))
                .arg(QString::fromStdString(fmt_disp))
        );
    } catch (const std::exception& e) {
        if (wfd >= 0) {
            DeviceIo::closeDevice(wfd);
            wfd = -1;
        }
        DeviceIo::releaseTemporaryAutoMountGuard(target_drive);
        if (prog) {
            prog->close();
            prog.reset();
        }
        releaseEditingMemory();
        setConnectedDriveUiState("");
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18nQt::trQ("初期化処理に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

void MainWindow::burnImagesBatchFromDrop(const std::vector<std::filesystem::path>& img_files, std::optional<int> target_idx) {
    if (g_activeModalProgressCount > 0 || img_files.empty()) return;

    for (const auto& p : img_files) {
        const std::string file_path = pathToUtf8(p);
        const std::string check_fname = pathToUtf8(p.filename());
        if (isRejectedArchiveExtension(file_path)) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（汎用圧縮アーカイブ拒否）"),
                Raw2DDManager::I18nQt::trQ("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(check_fname))
            );
            return;
        }
        if (isUnsupported2hdAbaExtension(file_path)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（2HD用 .aba 非対応）"),
                Raw2DDManager::I18nQt::trQ("%1 は 2HD 用の全ブロック一括アーカイブ (.aba) のため、2DD 版では使用できません。\n2DD 版のフルバックアップには .abe（All Block Early）ファイルを指定してください。")
                    .arg(QString::fromStdString(check_fname))
            );
            return;
        }
        if (isAbeExtension(file_path)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（全ブロックアーカイブ .abe）"),
                Raw2DDManager::I18nQt::trQ("%1 は全ブロック一括アーカイブ (.abe) です。\n全ブロック復元・複製を行う場合は「📥 復元・複製モード」タブから読み込んでください。")
                    .arg(QString::fromStdString(check_fname))
            );
            return;
        }
        if (!hasExtension(file_path, supportedAllImgExts())) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル"),
                Raw2DDManager::I18nQt::trQ("未対応のファイル形式です: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(check_fname))
            );
            return;
        }
        bool link_err = false;
        if (isBlockedHostLinkOrReparse(p, &link_err) || link_err) {
            const std::string detail_msg = std::string(Raw2DDManager::I18n::tr("ファイルを開けません: ")) + file_path;
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("イメージ読込・復号エラー"),
                Raw2DDManager::I18nQt::trQ("%1 の読み込みに失敗しました。\n\n%2")
                    .arg(QString::fromStdString(check_fname))
                    .arg(QString::fromUtf8(detail_msg.c_str()))
            );
            return;
        }
    }

    int start_idx = static_cast<int>(vfd_blocks.size());
    bool is_seq_overwrite = false;
    if (target_idx.has_value()) {
        if (img_files.size() == 1) {
            start_idx = *target_idx;
            is_seq_overwrite = true;
        } else {
            QMessageBox msg(this);
            msg.setIcon(QMessageBox::Question);
            msg.setWindowTitle(Raw2DDManager::I18n::tr("焼き付け先の選択"));
            msg.setText(
                Raw2DDManager::I18nQt::trQ("仮想FD %1 上に %2 枚のディスクイメージが指定されました。\n焼き付け方法を選択してください。")
                    .arg(*target_idx, 3, 10, QChar('0'))
                    .arg(img_files.size())
            );
            QPushButton* btn_seq = msg.addButton(
                Raw2DDManager::I18n::tr("選択スロットから連続で上書き（不足分は末尾追加）"),
                QMessageBox::AcceptRole
            );
            QPushButton* btn_append = msg.addButton(
                Raw2DDManager::I18n::tr("既存スロットを上書きせず末尾へ新規追加"),
                QMessageBox::ActionRole
            );
            QPushButton* btn_cancel = msg.addButton(
                Raw2DDManager::I18n::tr("キャンセル"),
                QMessageBox::RejectRole
            );
            msg.setDefaultButton(btn_cancel);
            msg.exec();

            if (msg.clickedButton() == btn_seq) {
                start_idx = *target_idx;
                is_seq_overwrite = true;
            } else if (msg.clickedButton() == btn_append) {
                start_idx = static_cast<int>(vfd_blocks.size());
                is_seq_overwrite = false;
            } else {
                return;
            }
        }
    }

    if (start_idx < 0) return;
    const int end_idx = start_idx + static_cast<int>(img_files.size());
    if (!validateBlockCapacity(end_idx)) return;

    struct DecodedSlotImage {
        std::string fname;
        std::vector<uint8_t> raw_bytes;
        std::string src_desc;
    };
    std::vector<DecodedSlotImage> decoded_list;
    decoded_list.reserve(img_files.size());

    for (const auto& p : img_files) {
        const std::string fpath = pathToUtf8(p);
        const std::string fname = pathToUtf8(p.filename());
        try {
            auto res = HfeEngine::loadDiskImageFileToSlotBytes(fpath);
            decoded_list.push_back(DecodedSlotImage{fname, std::move(res.first), std::move(res.second)});
        } catch (const std::exception& e) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("イメージ読込・復号エラー"),
                Raw2DDManager::I18nQt::trQ("%1 の読み込みに失敗しました。\n\n%2")
                    .arg(QString::fromStdString(fname))
                    .arg(QString::fromUtf8(e.what()))
            );
            return;
        }
    }

    // バッチ全体の検証・復号がすべて成功した時点で1回だけUndoスナップショットを記録
    recordState();
    if (static_cast<size_t>(end_idx) > vfd_blocks.size()) {
        vfd_blocks.resize(static_cast<size_t>(end_idx));
    }

    std::vector<int> reselect;
    reselect.reserve(decoded_list.size());
    std::string single_mode_disp;
    for (size_t i = 0; i < decoded_list.size(); ++i) {
        const int slot_num = start_idx + static_cast<int>(i);
        auto placed = applySlotPlacementRules(decoded_list[i].raw_bytes, slot_num);
        if (decoded_list.size() == 1) {
            single_mode_disp = formatModeToDisplay(detectBlockMode(placed));
        }
        vfd_blocks[static_cast<size_t>(slot_num)] = std::make_unique<std::vector<uint8_t>>(std::move(placed));
        reselect.push_back(slot_num);
    }

    current_vfd_index = end_idx - 1;
    refreshVfdTreeView(reselect);

    if (decoded_list.size() == 1) {
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("仮想FD %1 に %2 (%3 / %4) を焼き付け設定しました。[保留中]")
                .arg(start_idx, 3, 10, QChar('0'))
                .arg(QString::fromStdString(decoded_list[0].fname))
                .arg(QString::fromStdString(decoded_list[0].src_desc))
                .arg(QString::fromStdString(single_mode_disp))
        );
    } else if (is_seq_overwrite) {
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("仮想FD %1 〜 %2 に %3 枚のディスクイメージを連続焼き付け設定しました。[保留中]")
                .arg(start_idx, 3, 10, QChar('0'))
                .arg(end_idx - 1, 3, 10, QChar('0'))
                .arg(decoded_list.size())
        );
    } else {
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 枚のディスクイメージを末尾スロットへ焼き付け設定しました。[保留中]")
                .arg(decoded_list.size())
        );
    }
}

void MainWindow::actionBurnImageViaDialog() {
    QStringList file_paths = QFileDialog::getOpenFileNames(
        this,
        Raw2DDManager::I18n::tr("焼き付けるディスクイメージを選択 (.img / .ima / .hdm / .2dd / .bin / .hfe)"),
        resolveDefaultFileDialogDir(false),
        "Floppy Disk Images (*.img *.ima *.hdm *.2dd *.bin *.hfe *.IMG *.IMA *.HDM *.2DD *.BIN *.HFE);;All Files (*)"
    );
    if (file_paths.isEmpty()) return;
    rememberFileDialogSelection(file_paths.first(), false);

    std::vector<std::filesystem::path> img_paths;
    img_paths.reserve(static_cast<size_t>(file_paths.size()));
    for (const QString& qp : file_paths) {
        std::string fpath_utf8 = qp.toStdString();
        if (Fat12TreeWidget::isHostOsMetadataPath(fpath_utf8)) continue;
        img_paths.push_back(u8Path(fpath_utf8));
    }
    if (img_paths.empty()) return;

    auto selected = tree_vfd->selectedItems();
    if (img_paths.size() == 1 && selected.size() == 1) {
        int target_idx = selected.first()->data(0, Qt::UserRole).toInt();
        int ret = QMessageBox::question(
            this,
            Raw2DDManager::I18n::tr("焼き付け先の選択"),
            Raw2DDManager::I18nQt::trQ("選択中の仮想FD %1 に上書き焼き付けしますか？\n（「いいえ」を選ぶと末尾の空きスロットに新規追加します）")
                .arg(target_idx, 3, 10, QChar('0')),
            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel
        );
        if (ret == QMessageBox::Cancel) return;
        if (ret == QMessageBox::Yes) {
            burnImagesBatchFromDrop(img_paths, target_idx);
            return;
        }
        burnImagesBatchFromDrop(img_paths, std::nullopt);
        return;
    }

    std::optional<int> target_idx;
    if (img_paths.size() > 1 && selected.size() == 1) {
        target_idx = selected.first()->data(0, Qt::UserRole).toInt();
    }
    burnImagesBatchFromDrop(img_paths, target_idx);
}

void MainWindow::actionAppendBlocks() {
    int count = spin_count->value();
    if (count < 1) return;
    try {
        validateAsciiVolumeLabelInput(edit_vol_label->text().toStdString());
    } catch (const std::exception& e) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
        return;
    }
    int new_total_slots = static_cast<int>(vfd_blocks.size()) + count;
    if (!validateBlockCapacity(new_total_slots)) return;

    bool is_acc = isAccuracyCommitSelected();
    std::string est_text = formatDurationText(estimateWriteSeconds(count, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("末尾に %1 ブロック（合計 %2 スロット）を追加します。\n※新規 %1 ブロック分（1枚1MB）の書き込みが反映時に行われるため、%3 かかります。\n追加を設定してよろしいですか？").arg(count).arg(new_total_slots).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("append", Raw2DDManager::I18n::tr("仮想FDブロック追加の確認"), confirm_msg)) return;

    std::string fmt_mode = getSelectedFormatMode();
    std::string fmt_disp = formatModeToDisplay(fmt_mode);
    std::string base_label = trimAscii(edit_vol_label->text().toStdString());

    std::vector<SlotBlockPtr> new_list;
    int start_idx = static_cast<int>(vfd_blocks.size());
    try {
        new_list.reserve(static_cast<size_t>(count));
        for (int k = 0; k < count; ++k) {
            auto blk = applySlotPlacementRules(generateBlankFat12Bytes(fmt_mode, base_label), start_idx + k);
            new_list.push_back(std::make_unique<std::vector<uint8_t>>(std::move(blk)));
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("フォーマット生成エラー"), QString::fromUtf8(e.what()));
        return;
    }

    recordState();
    for (auto& b : new_list) vfd_blocks.push_back(std::move(b));
    if (!current_vfd_index.has_value()) current_vfd_index = start_idx;
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("末尾に %1 個の空ブロック (%2) を追加しました。[保留中]")
            .arg(count)
            .arg(QString::fromStdString(fmt_disp))
    );
}

void MainWindow::actionInsertBlocks() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("挿入する基準となる仮想FDを左のリストから選択してください。"));
        return;
    }
    int insert_idx = selected.first()->data(0, Qt::UserRole).toInt();
    int count = spin_count->value();
    if (count < 1) return;
    try {
        validateAsciiVolumeLabelInput(edit_vol_label->text().toStdString());
    } catch (const std::exception& e) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
        return;
    }

    int new_total_slots = std::max(static_cast<int>(vfd_blocks.size()) + count, insert_idx + count);
    if (!validateBlockCapacity(new_total_slots)) return;

    bool is_acc = isAccuracyCommitSelected();
    int trailing_formatted = 0;
    for (size_t i = static_cast<size_t>(insert_idx); i < vfd_blocks.size(); ++i) {
        if (vfd_blocks[i] != nullptr) ++trailing_formatted;
    }
    int affected = trailing_formatted + count;
    std::string est_text = formatDurationText(estimateWriteSeconds(affected, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("選択位置の前に挿入すると、それ以降の実機スロット番号が後ろへ繰り下がります。（維持したい場合は「末尾に追加」を使用）\n※該当 %1 ブロック分（1枚1MB）の移動書き込みが反映時に行われるため、%2 かかります。\n挿入を設定してよろしいですか？").arg(affected).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("insert", Raw2DDManager::I18n::tr("ブロック挿入の確認"), confirm_msg)) return;

    std::string fmt_mode = getSelectedFormatMode();
    std::string fmt_disp = formatModeToDisplay(fmt_mode);
    std::string base_label = trimAscii(edit_vol_label->text().toStdString());

    std::vector<SlotBlockPtr> new_blocks;
    try {
        new_blocks.reserve(static_cast<size_t>(count));
        for (int k = 0; k < count; ++k) {
            auto blk = applySlotPlacementRules(generateBlankFat12Bytes(fmt_mode, base_label), insert_idx + k);
            new_blocks.push_back(std::make_unique<std::vector<uint8_t>>(std::move(blk)));
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("フォーマット生成エラー"), QString::fromUtf8(e.what()));
        return;
    }

    recordState();
    if (static_cast<size_t>(insert_idx) > vfd_blocks.size()) {
        vfd_blocks.resize(static_cast<size_t>(insert_idx));
    }
    vfd_blocks.insert(
        vfd_blocks.begin() + insert_idx,
        std::make_move_iterator(new_blocks.begin()),
        std::make_move_iterator(new_blocks.end())
    );
    for (size_t s_i = static_cast<size_t>(insert_idx); s_i < vfd_blocks.size(); ++s_i) {
        if (vfd_blocks[s_i] != nullptr) {
            *vfd_blocks[s_i] = applySlotPlacementRules(*vfd_blocks[s_i], static_cast<int>(s_i));
        }
    }
    if (current_vfd_index.has_value() && *current_vfd_index >= insert_idx) {
        current_vfd_index = *current_vfd_index + count;
    }
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("仮想FD %1 の直前に %2 個の空ブロック (%3) を挿入しました。[保留中]")
            .arg(insert_idx, 3, 10, QChar('0'))
            .arg(count)
            .arg(QString::fromStdString(fmt_disp))
    );
}

void MainWindow::actionDuplicateAfter() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end(), std::greater<int>());

    std::vector<int> valid_indices;
    for (int i : indices) {
        if (i >= 0 && static_cast<size_t>(i) < vfd_blocks.size() && vfd_blocks[static_cast<size_t>(i)] != nullptr) {
            valid_indices.push_back(i);
        }
    }
    if (valid_indices.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("操作不可"), Raw2DDManager::I18n::tr("未フォーマットの空きスロットは複製できません。"));
        return;
    }

    int count = spin_count->value();
    int added_total = static_cast<int>(valid_indices.size()) * count;
    if (!validateBlockCapacity(static_cast<int>(vfd_blocks.size()) + added_total)) return;

    bool is_acc = isAccuracyCommitSelected();
    int min_idx = *std::min_element(valid_indices.begin(), valid_indices.end());
    int trailing_formatted = 0;
    for (size_t i = static_cast<size_t>(min_idx + 1); i < vfd_blocks.size(); ++i) {
        if (vfd_blocks[i] != nullptr) ++trailing_formatted;
    }
    int affected = trailing_formatted + added_total;
    std::string est_text = formatDurationText(estimateWriteSeconds(affected, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("選択ブロックの直後に複製すると、それ以降の実機スロット番号が後ろへ繰り下がります。（維持したい場合は「最後尾へ複製」を使用）\n※該当 %1 ブロック分（1枚1MB）の移動書き込みが反映時に行われるため、%2 かかります。\n複製を設定してよろしいですか？").arg(affected).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("duplicate", Raw2DDManager::I18n::tr("ブロック複製（直後へ挿入）の確認"), confirm_msg)) return;

    recordState();
    for (int idx : valid_indices) {
        std::vector<uint8_t> orig = *vfd_blocks[static_cast<size_t>(idx)];
        for (int k = 0; k < count; ++k) {
            vfd_blocks.insert(vfd_blocks.begin() + idx + 1, std::make_unique<std::vector<uint8_t>>(orig));
        }
        if (current_vfd_index.has_value() && *current_vfd_index > idx) {
            current_vfd_index = *current_vfd_index + count;
        }
    }
    for (size_t s_i = static_cast<size_t>(min_idx); s_i < vfd_blocks.size(); ++s_i) {
        if (vfd_blocks[s_i] != nullptr) {
            *vfd_blocks[s_i] = applySlotPlacementRules(*vfd_blocks[s_i], static_cast<int>(s_i));
        }
    }
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("選択された %1 個のブロックの直後にそれぞれ %2 個ずつ複製しました。[保留中]")
            .arg(valid_indices.size())
            .arg(count)
    );
}

void MainWindow::actionDuplicateEnd() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end());

    std::vector<int> valid_indices;
    for (int i : indices) {
        if (i >= 0 && static_cast<size_t>(i) < vfd_blocks.size() && vfd_blocks[static_cast<size_t>(i)] != nullptr) {
            valid_indices.push_back(i);
        }
    }
    if (valid_indices.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("操作不可"), Raw2DDManager::I18n::tr("未フォーマットの空きスロットは複製できません。"));
        return;
    }

    int count = spin_count->value();
    int added_total = static_cast<int>(valid_indices.size()) * count;
    if (!validateBlockCapacity(static_cast<int>(vfd_blocks.size()) + added_total)) return;

    bool is_acc = isAccuracyCommitSelected();
    std::string est_text = formatDurationText(estimateWriteSeconds(added_total, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("選択ブロックを最後尾へ複製します（既存のスロット番号は維持されます）。\n※新規 %1 ブロック分（1枚1MB）の書き込みが反映時に行われるため、%2 かかります。\n複製を設定してよろしいですか？").arg(added_total).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("duplicate", Raw2DDManager::I18n::tr("ブロック複製（最後尾へ追加）の確認"), confirm_msg)) return;

    recordState();
    int base_idx = static_cast<int>(vfd_blocks.size());
    std::vector<SlotBlockPtr> new_blocks;
    for (int idx : valid_indices) {
        const auto& orig = *vfd_blocks[static_cast<size_t>(idx)];
        for (int k = 0; k < count; ++k) {
            int dest = base_idx + static_cast<int>(new_blocks.size());
            new_blocks.push_back(std::make_unique<std::vector<uint8_t>>(applySlotPlacementRules(orig, dest)));
        }
    }
    for (auto& b : new_blocks) vfd_blocks.push_back(std::move(b));
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("選択された %1 個のブロックを最後尾に %2 個ずつ複製しました。[保留中]")
            .arg(valid_indices.size())
            .arg(count)
    );
}

void MainWindow::actionDeleteBlocks() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end(), std::greater<int>());

    std::vector<int> in_range;
    for (int i : indices) {
        if (i >= 0 && static_cast<size_t>(i) < vfd_blocks.size()) {
            in_range.push_back(i);
        }
    }
    if (in_range.empty()) return;

    int first_del = *std::min_element(in_range.begin(), in_range.end());
    int trailing_formatted = 0;
    for (size_t i = static_cast<size_t>(first_del); i < vfd_blocks.size(); ++i) {
        if (vfd_blocks[i] != nullptr) ++trailing_formatted;
    }
    int affected = std::max(1, trailing_formatted);
    bool is_acc = isAccuracyCommitSelected();
    std::string est_text = formatDurationText(estimateWriteSeconds(affected, is_acc));

    QString confirm_msg = Raw2DDManager::I18nQt::trQ("削除ブロック以降の実機スロット番号の前詰めが行われます。（維持したい場合は「選択ブロックを初期化」を使用）\n※該当 %1 ブロック分（1枚1MB）の移動書き込みが反映時に行われるため、%2 かかります。\n削除を設定してよろしいですか？").arg(affected).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("delete", Raw2DDManager::I18n::tr("ブロック削除（前詰め）の確認"), confirm_msg)) return;

    recordState();
    for (int idx : in_range) {
        vfd_blocks.erase(vfd_blocks.begin() + idx);
        if (current_vfd_index.has_value()) {
            if (*current_vfd_index == idx) {
                current_vfd_index.reset();
            } else if (*current_vfd_index > idx) {
                current_vfd_index = *current_vfd_index - 1;
            }
        }
    }
    trimTrailingUnformatted();
    for (size_t s_i = static_cast<size_t>(first_del); s_i < vfd_blocks.size(); ++s_i) {
        if (vfd_blocks[s_i] != nullptr) {
            *vfd_blocks[s_i] = applySlotPlacementRules(*vfd_blocks[s_i], static_cast<int>(s_i));
        }
    }
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("%1 個のスロットを削除しました（スライド前詰め）。[保留中]").arg(in_range.size())
    );
}

void MainWindow::actionClearBlocks() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end());

    int max_target_slot = indices.back() + 1;
    if (!validateBlockCapacity(max_target_slot)) return;
    try {
        validateAsciiVolumeLabelInput(edit_vol_label->text().toStdString());
    } catch (const std::exception& e) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
        return;
    }

    std::string fmt_mode = getSelectedFormatMode();
    std::string fmt_disp = formatModeToDisplay(fmt_mode);
    std::string base_label = trimAscii(edit_vol_label->text().toStdString());

    std::vector<std::vector<uint8_t>> blanks;
    try {
        for (int idx : indices) {
            blanks.push_back(applySlotPlacementRules(generateBlankFat12Bytes(fmt_mode, base_label), idx));
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("フォーマット生成エラー"), QString::fromUtf8(e.what()));
        return;
    }

    recordState();
    if (static_cast<size_t>(max_target_slot) > vfd_blocks.size()) {
        vfd_blocks.resize(static_cast<size_t>(max_target_slot));
    }
    for (size_t i = 0; i < indices.size(); ++i) {
        vfd_blocks[static_cast<size_t>(indices[i])] = std::make_unique<std::vector<uint8_t>>(std::move(blanks[i]));
    }
    if (indices.size() == 1) {
        current_vfd_index = indices[0];
    }
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("%1 個の選択スロットを %2 初期状態にフォーマットしました。[保留中]")
            .arg(indices.size())
            .arg(QString::fromStdString(fmt_disp))
    );
}

void MainWindow::actionMakeUnformattedBlocks() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end());

    std::vector<int> in_range;
    for (int i : indices) {
        if (i >= 0 && static_cast<size_t>(i) < vfd_blocks.size() && vfd_blocks[static_cast<size_t>(i)] != nullptr) {
            in_range.push_back(i);
        }
    }
    if (in_range.empty()) return;

    recordState();
    for (int idx : in_range) {
        vfd_blocks[static_cast<size_t>(idx)].reset();
        if (current_vfd_index.has_value() && *current_vfd_index == idx) {
            current_vfd_index.reset();
        }
    }
    trimTrailingUnformatted();
    refreshVfdTreeView();
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("%1 個のスロットを未フォーマット（空き）状態に設定しました。[保留中]").arg(in_range.size())
    );
}

void MainWindow::updateMoveButtons() {
    std::string filter_mode = combo_slot_filter->currentData().toString().toStdString();
    if (filter_mode == "UNFORMATTED") {
        btn_move_up->setEnabled(false);
        btn_move_down->setEnabled(false);
        return;
    }
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) {
        btn_move_up->setEnabled(false);
        btn_move_down->setEnabled(false);
        return;
    }
    int min_idx = MAX_BLOCKS_LIMIT;
    int max_idx = -1;
    for (QTreeWidgetItem* it : selected) {
        int idx = it->data(0, Qt::UserRole).toInt();
        min_idx = std::min(min_idx, idx);
        max_idx = std::max(max_idx, idx);
    }
    const std::string edit_drive = !connected_drive_path.empty()
        ? connected_drive_path
        : combo_drives->currentData().toString().toStdString();
    int max_slot = resolveMaxBlocksForDrivePath(edit_drive, drive_sizes);
    btn_move_up->setEnabled(min_idx > 0);
    btn_move_down->setEnabled(max_idx < max_slot - 1);
}

void MainWindow::actionMoveUp() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end());
    if (indices.front() <= 0) return;

    bool is_acc = isAccuracyCommitSelected();
    int affected = static_cast<int>(indices.size()) + 1;
    std::string est_text = formatDurationText(estimateWriteSeconds(affected, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("ブロックの並び順を変更すると、入れ替わった範囲の実機スロット番号が変更されます。\n※該当 %1 ブロック分（1枚1MB）の移動書き込みが反映時に行われるため、%2 かかります。\n移動を設定してよろしいですか？").arg(affected).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("move", Raw2DDManager::I18n::tr("ブロック順序移動の確認"), confirm_msg)) return;

    recordState();
    size_t max_needed = static_cast<size_t>(indices.back() + 1);
    if (max_needed > vfd_blocks.size()) vfd_blocks.resize(max_needed);

    for (int idx : indices) {
        std::swap(vfd_blocks[static_cast<size_t>(idx - 1)], vfd_blocks[static_cast<size_t>(idx)]);
        if (vfd_blocks[static_cast<size_t>(idx - 1)] != nullptr) {
            *vfd_blocks[static_cast<size_t>(idx - 1)] = applySlotPlacementRules(*vfd_blocks[static_cast<size_t>(idx - 1)], idx - 1);
        }
        if (vfd_blocks[static_cast<size_t>(idx)] != nullptr) {
            *vfd_blocks[static_cast<size_t>(idx)] = applySlotPlacementRules(*vfd_blocks[static_cast<size_t>(idx)], idx);
        }
        if (current_vfd_index.has_value()) {
            if (*current_vfd_index == idx) current_vfd_index = idx - 1;
            else if (*current_vfd_index == idx - 1) current_vfd_index = idx;
        }
    }

    trimTrailingUnformatted();
    std::vector<int> reselect;
    for (int i : indices) reselect.push_back(i - 1);
    refreshVfdTreeView(reselect);
    statusBar()->showMessage(Raw2DDManager::I18n::tr("選択ブロックを上へ移動しました。[保留中]"));
}

void MainWindow::actionMoveDown() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) return;
    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end(), std::greater<int>());
    const std::string edit_drive = !connected_drive_path.empty()
        ? connected_drive_path
        : combo_drives->currentData().toString().toStdString();
    int max_slot = resolveMaxBlocksForDrivePath(edit_drive, drive_sizes);
    if (indices.front() >= max_slot - 1) return;

    bool is_acc = isAccuracyCommitSelected();
    int affected = static_cast<int>(indices.size()) + 1;
    std::string est_text = formatDurationText(estimateWriteSeconds(affected, is_acc));
    QString confirm_msg = Raw2DDManager::I18nQt::trQ("ブロックの並び順を変更すると、入れ替わった範囲の実機スロット番号が変更されます。\n※該当 %1 ブロック分（1枚1MB）の移動書き込みが反映時に行われるため、%2 かかります。\n移動を設定してよろしいですか？").arg(affected).arg(QString::fromStdString(est_text));
    if (!confirmBlockShiftAction("move", Raw2DDManager::I18n::tr("ブロック順序移動の確認"), confirm_msg)) return;

    recordState();
    size_t max_needed = static_cast<size_t>(indices.front() + 2);
    if (max_needed > vfd_blocks.size()) vfd_blocks.resize(max_needed);

    for (int idx : indices) {
        std::swap(vfd_blocks[static_cast<size_t>(idx)], vfd_blocks[static_cast<size_t>(idx + 1)]);
        if (vfd_blocks[static_cast<size_t>(idx)] != nullptr) {
            *vfd_blocks[static_cast<size_t>(idx)] = applySlotPlacementRules(*vfd_blocks[static_cast<size_t>(idx)], idx);
        }
        if (vfd_blocks[static_cast<size_t>(idx + 1)] != nullptr) {
            *vfd_blocks[static_cast<size_t>(idx + 1)] = applySlotPlacementRules(*vfd_blocks[static_cast<size_t>(idx + 1)], idx + 1);
        }
        if (current_vfd_index.has_value()) {
            if (*current_vfd_index == idx) current_vfd_index = idx + 1;
            else if (*current_vfd_index == idx + 1) current_vfd_index = idx;
        }
    }

    trimTrailingUnformatted();
    std::vector<int> reselect;
    for (int i : indices) reselect.push_back(i + 1);
    refreshVfdTreeView(reselect);
    statusBar()->showMessage(Raw2DDManager::I18n::tr("選択ブロックを下へ移動しました。[保留中]"));
}

void MainWindow::actionCommitToDrive() {
    std::string selected_drive = combo_drives->currentData().toString().toStdString();
    if (selected_drive.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("対象ドライブが選択されていません。"));
        return;
    }
    if (!is_drive_connected || current_drive.empty() || connected_drive_path.empty() ||
        current_drive != selected_drive || connected_drive_path != selected_drive) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("エラー"),
            Raw2DDManager::I18n::tr("選択中のドライブにはまだ接続されていません。\n別ドライブへの誤上書きを防ぐため、先に「🔌 接続」または「🧹 専用USB初期化」を実行してください。")
        );
        return;
    }

    trimTrailingUnformatted();
    int formatted_count = countFormattedBlocks();
    int slot_span = static_cast<int>(vfd_blocks.size());
    if (formatted_count == 0) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("エラー"),
            Raw2DDManager::I18n::tr("書き込むフォーマット済み仮想FDがありません。先に「➕ 末尾に追加」「💿 イメージ焼付」または「選択ブロックを初期化」でブロックを作成してください。")
        );
        return;
    }
    if (slot_span > MAX_BLOCKS_LIMIT) {
        showLimitExceededAbortDialog();
        return;
    }
    int max_blocks = getMaxBlocksForSelectedDrive();
    if (slot_span > max_blocks) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("容量上限エラー (書き込み中止)"),
            Raw2DDManager::I18nQt::trQ("対象ドライブ (%1) の総容量上限を超過します。\nこのメディアで使用可能な最大スロット番号は %2（合計%3枠）です。")
                .arg(QString::fromStdString(current_drive))
                .arg(max_blocks - 1, 3, 10, QChar('0'))
                .arg(max_blocks)
        );
        return;
    }

    std::string commit_mode_key = combo_operation_mode->currentData().toString().toStdString();
    QString commit_mode_label = combo_operation_mode->currentText();
    bool is_normal_mode = (commit_mode_key == "NORMAL");

    std::vector<int> changed_write_indices;
    std::vector<int> invalidated_indices;
    size_t max_compare_len = std::max(vfd_blocks.size(), committed_blocks.size());

    for (size_t i = 0; i < max_compare_len; ++i) {
        bool has_curr = (i < vfd_blocks.size() && vfd_blocks[i] != nullptr);
        bool has_prev = (i < committed_blocks.size() && committed_blocks[i].has_value());

        if (has_curr) {
            auto curr_norm = applySlotPlacementRules(*vfd_blocks[i], static_cast<int>(i));
            *vfd_blocks[i] = curr_norm;
            if (!has_prev || curr_norm != *committed_blocks[i]) {
                changed_write_indices.push_back(static_cast<int>(i));
            }
        } else if (has_prev) {
            invalidated_indices.push_back(static_cast<int>(i));
        }
    }

    if (changed_write_indices.empty() && invalidated_indices.empty()) {
        QMessageBox::information(this, Raw2DDManager::I18n::tr("変更なし"), Raw2DDManager::I18n::tr("前回の読み込み・書き込み時点から変更されたブロックはありません。"));
        return;
    }

    int target_write_count = static_cast<int>(changed_write_indices.size() + invalidated_indices.size());
    std::string est_text = formatDurationText(estimateWriteSeconds(target_write_count, is_normal_mode));

    QString detail_line;
    if (is_normal_mode) {
        detail_line = Raw2DDManager::I18nQt::trQ("書き込み対象: 該当 %1 ブロック（正確性優先モード：OS標準の通常フォーマットベース）").arg(changed_write_indices.size());
        if (!invalidated_indices.empty()) {
            detail_line += Raw2DDManager::I18nQt::trQ("（＋空き化した %1 スロットの全体消去）").arg(invalidated_indices.size());
        }
    } else {
        detail_line = Raw2DDManager::I18nQt::trQ("書き込み対象: 変更・移動された %1 ブロック（速度優先モード：OS標準のクイックフォーマットベース）").arg(changed_write_indices.size());
        if (!invalidated_indices.empty()) {
            detail_line += Raw2DDManager::I18nQt::trQ("（＋空き化した %1 スロットの管理領域クリア）").arg(invalidated_indices.size());
        }
    }

    QString warn_msg = Raw2DDManager::I18nQt::trQ("【全仮想FD設定反映 (上書き) の確認】\n\n対象ドライブ: %1\n有効ブロック数: %2 枚（最大スロット: 000 〜 %3）\n書き込みモード: %4\n%5\n予測所要時間: %6\n\n実行してよろしいですか？").arg(QString::fromStdString(current_drive))
     .arg(formatted_count)
     .arg(slot_span - 1, 3, 10, QChar('0'))
     .arg(commit_mode_label)
     .arg(detail_line)
     .arg(QString::fromStdString(est_text));

    if (QMessageBox::question(this, Raw2DDManager::I18n::tr("全仮想FD設定反映 (上書き)"), warn_msg, QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("ドライブ書き込み中"),
        Raw2DDManager::I18nQt::trQ("%1 へ書き込みを開始しています...").arg(QString::fromStdString(current_drive)),
        100
    );

    int wfd = -1;
    try {
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 へ書き込み中 (%2)...").arg(QString::fromStdString(current_drive), commit_mode_label)
        );
        prog->setValue(5);
        prog->setLabelText(Raw2DDManager::I18n::tr("ドライブのアンマウント・同期処理中..."));
        QApplication::processEvents();

        int total_steps = std::max(1, target_write_count);
        int done_steps = 0;
        std::vector<uint8_t> zero_stride(STRIDE_2DD_SIZE, 0x00);

        wfd = DeviceIo::openDeviceReadWrite(current_drive);
        for (int idx : changed_write_indices) {
            uint64_t off = static_cast<uint64_t>(idx) * STRIDE_2DD_SIZE;
            if (is_normal_mode) {
                // 正確性優先モード：1MBストライド全域を先行ゼロクリアしてからスロット本体 (720KB) を書き込む（後半パディングの二重ゼロ書き込みは行わない）
                DeviceIo::writeAllAt(wfd, off, zero_stride.data(), zero_stride.size());
            }
            const auto& blk = *vfd_blocks[static_cast<size_t>(idx)];
            DeviceIo::writeAllAt(wfd, off, blk.data(), blk.size());
            ++done_steps;
            int pct = 10 + static_cast<int>((static_cast<double>(done_steps) / total_steps) * 85.0);
            prog->setValue(pct);
            prog->setLabelText(
                Raw2DDManager::I18nQt::trQ("対象ブロック書き込み中... (%1 / %2 スロット / スロット %3)")
                    .arg(done_steps)
                    .arg(total_steps)
                    .arg(idx, 3, 10, QChar('0'))
            );
            QApplication::processEvents();
        }

        if (!invalidated_indices.empty()) {
            std::vector<uint8_t> mgmt_zero(QUICK_MGMT_CLEAR_SIZE, 0x00);
            for (int del_idx : invalidated_indices) {
                uint64_t off = static_cast<uint64_t>(del_idx) * STRIDE_2DD_SIZE;
                if (is_normal_mode) {
                    DeviceIo::writeAllAt(wfd, off, zero_stride.data(), zero_stride.size());
                } else {
                    DeviceIo::writeAllAt(wfd, off, mgmt_zero.data(), mgmt_zero.size());
                }
                ++done_steps;
                int pct = 10 + static_cast<int>((static_cast<double>(done_steps) / total_steps) * 85.0);
                prog->setValue(pct);
                prog->setLabelText(
                    Raw2DDManager::I18nQt::trQ("空きスロット領域クリア中... (スロット %1)").arg(del_idx, 3, 10, QChar('0'))
                );
                QApplication::processEvents();
            }
        }

        prog->setValue(98);
        prog->setLabelText(Raw2DDManager::I18n::tr("フラッシュキャッシュを同期中 (fsync)..."));
        QApplication::processEvents();
        DeviceIo::fsyncDevice(wfd);
        DeviceIo::closeDevice(wfd);
        wfd = -1;

        DeviceIo::syncSystem();

        prog->setValue(100);
        QApplication::processEvents();

        committed_blocks = makeSnapshot(vfd_blocks);
        undo_stack.clear();
        redo_stack.clear();
        updateUndoRedoUi();
        refreshVfdTreeView();

        DeviceIo::setLastCommittedDrive(current_drive);
        prog->close();
        prog.reset();

        QString done_msg = Raw2DDManager::I18nQt::trQ("対象 %1 ブロックの書き込みが完了しました（有効数: %2 仮想FD）。")
            .arg(changed_write_indices.size())
            .arg(formatted_count);
        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("完了"),
            done_msg + Raw2DDManager::I18n::tr("\n※書き込みデータの同期は完了しています。USBを取り外す場合は、右上の「⏏️ 取り外し」ボタンを押してから抜いてください。")
        );
        statusBar()->showMessage(Raw2DDManager::I18n::tr("反映完了: ") + done_msg);
    } catch (const std::exception& e) {
        if (wfd >= 0) DeviceIo::closeDevice(wfd);
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("書き込みエラー"), Raw2DDManager::I18nQt::trQ("エラーが発生しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

// ============================================================================
// 大量複製モード（メモリ保持・クリーン連続書き込み）
// ============================================================================
void MainWindow::syncCloneDriveCombos() {
    if (!combo_clone_src_usb || !combo_clone_dest_usb) return;
    QVariant prev_src = combo_clone_src_usb->currentData();
    QVariant prev_dest = combo_clone_dest_usb->currentData();

    combo_clone_src_usb->clear();
    combo_clone_dest_usb->clear();
    for (int i = 0; i < combo_drives->count(); ++i) {
        combo_clone_src_usb->addItem(combo_drives->itemText(i), combo_drives->itemData(i));
        combo_clone_dest_usb->addItem(combo_drives->itemText(i), combo_drives->itemData(i));
    }

    if (prev_src.isValid()) {
        int idx_s = combo_clone_src_usb->findData(prev_src);
        if (idx_s >= 0) combo_clone_src_usb->setCurrentIndex(idx_s);
    }
    if (prev_dest.isValid()) {
        int idx_d = combo_clone_dest_usb->findData(prev_dest);
        if (idx_d >= 0) combo_clone_dest_usb->setCurrentIndex(idx_d);
    }
    updateComboPopupWidths();
}

void MainWindow::releaseCloneMasterMemory() {
    clone_master_blocks.clear();
    clone_master_source_label.clear();
    clone_target_drive.clear();
    if (lbl_clone_source_status) {
        lbl_clone_source_status->setText(Raw2DDManager::I18n::tr("コピー元: 未読み込み"));
        lbl_clone_source_status->setStyleSheet("color: #555555; font-weight: bold;");
        lbl_clone_source_status->setToolTip(lbl_clone_source_status->text());
    }
    if (lbl_clone_dest_status) {
        lbl_clone_dest_status->setText(Raw2DDManager::I18n::tr("未接続"));
        lbl_clone_dest_status->setStyleSheet("color: #666666; font-weight: bold;");
    }
    refreshRestorePreviewList(false);
}

void MainWindow::onBatchCloneModeToggled(bool checked) {
    if (checked) {
        statusBar()->showMessage(Raw2DDManager::I18n::tr("連続複製: ON（1本完了後に次のUSBへ続けて複製できます）"));
    } else {
        statusBar()->showMessage(Raw2DDManager::I18n::tr("連続複製: OFF（1本の書き込み完了で終了します）"));
    }
}

void MainWindow::onCloneFromUsbToggled(bool checked) {
    combo_clone_src_usb->setEnabled(checked);
    btn_clone_read_src_usb->setEnabled(checked);
}

void MainWindow::onCloneDestComboChanged(int idx) {
    std::string sel = combo_clone_dest_usb->itemData(idx).toString().toStdString();
    if (!clone_target_drive.empty() && sel != clone_target_drive) {
        clone_target_drive.clear();
        lbl_clone_dest_status->setText(Raw2DDManager::I18n::tr("未接続"));
        lbl_clone_dest_status->setStyleSheet("color: #666666; font-weight: bold;");
    }
}

void MainWindow::actionCloneRefreshUsbList() {
    updateDriveList(true);
    statusBar()->showMessage(Raw2DDManager::I18n::tr("大量複製用USBドライブ一覧を更新しました。"));
}

void MainWindow::actionCloneConnectDestUsb() {
    std::string dest_dev = combo_clone_dest_usb->currentData().toString().toStdString();
    if (dest_dev.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("コピー先のUSBドライブを選択してください。"));
        return;
    }
    if (chk_clone_from_usb->isChecked()) {
        std::string src_dev = combo_clone_src_usb->currentData().toString().toStdString();
        if (!src_dev.empty() && src_dev == dest_dev) {
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("指定エラー"), Raw2DDManager::I18n::tr("マスター元USBとコピー先USBに同じドライブは指定できません。"));
            return;
        }
    }
    clone_target_drive = dest_dev;
    lbl_clone_dest_status->setText(Raw2DDManager::I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(dest_dev)));
    lbl_clone_dest_status->setStyleSheet("color: #0b7a28; font-weight: bold;");
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("コピー先USB %1 を接続しました（コピー元メモリは保持されています）。").arg(QString::fromStdString(dest_dev))
    );
}

void MainWindow::actionCloneLoadFullBackup() {
    QString abe_path = QFileDialog::getOpenFileName(
        this,
        Raw2DDManager::I18n::tr("複製元のフルバックアップ (.abe) を選択（全スロット一括アーカイブのみ）"),
        resolveDefaultFileDialogDir(false),
        "All Block Early (*.abe *.ABE);;All Files (*)"
    );
    if (abe_path.isEmpty()) return;
    rememberFileDialogSelection(abe_path, false);
    loadCloneFullBackupFromPath(abe_path.toStdString());
}

void MainWindow::loadCloneFullBackupFromPath(const std::string& abe_path) {
    if (g_activeModalProgressCount > 0) return;
    if (!checkFullBackupAbeExtensionOrWarn(this, abe_path)) {
        return;
    }
    std::string fname = pathToUtf8(u8Path(abe_path).filename());

    try {
        auto [btype, slot_pairs] = extractSlotImagesFromAbe(abe_path);
        if (btype != "EDIT_DATA" && btype != "DRIVE_DATA") {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル"),
                Raw2DDManager::I18n::tr("大量複製では「編集中データを外部へ保存」または「ドライブ内データを外部へ保存」で作成した\nフルバックアップアーカイブ (.abe) のみ読み込めます。")
            );
            return;
        }
        if (slot_pairs.empty()) {
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("データなし"), Raw2DDManager::I18n::tr("バックアップ内に有効なスロットデータがありません。"));
            return;
        }

        int max_idx = 0;
        for (const auto& [idx, _] : slot_pairs) {
            (void)_;
            if (idx < 0 || idx >= MAX_BLOCKS_LIMIT) {
                showLimitExceededAbortDialog();
                return;
            }
            max_idx = std::max(max_idx, idx);
        }

        std::vector<std::optional<std::vector<uint8_t>>> master_list(static_cast<size_t>(max_idx + 1));
        for (const auto& [idx, raw] : slot_pairs) {
            master_list[static_cast<size_t>(idx)] = applySlotPlacementRules(raw, idx);
        }

        clone_master_blocks = std::move(master_list);
        clone_master_source_label = "ABE: " + fname + " (" + std::to_string(slot_pairs.size()) +
                                    Raw2DDManager::I18n::tr("枚 / 000〜") + formatSlotIndex(max_idx) + ")";
        refreshRestorePreviewList(false);
        lbl_clone_source_status->setText(Raw2DDManager::I18nQt::trQ("コピー元保持中: %1").arg(QString::fromStdString(clone_master_source_label)));
        lbl_clone_source_status->setStyleSheet("color: #0b7a28; font-weight: bold;");
        lbl_clone_source_status->setToolTip(lbl_clone_source_status->text());
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("フルバックアップを複製用メモリへ保持しました: %1").arg(QString::fromStdString(clone_master_source_label))
        );
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("読込エラー"), Raw2DDManager::I18nQt::trQ("フルバックアップの読み込みに失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
}

void MainWindow::actionCloneReadFromMasterUsb() {
    std::string src_dev = combo_clone_src_usb->currentData().toString().toStdString();
    if (src_dev.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("マスター元USBドライブを選択してください。"));
        return;
    }
    if (!clone_target_drive.empty() && src_dev == clone_target_drive) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("指定エラー"), Raw2DDManager::I18n::tr("マスター元USBとコピー先USBに同じドライブは指定できません。"));
        return;
    }

    uint64_t size_bytes = drive_sizes.count(src_dev) ? drive_sizes[src_dev] : 0;
    if (size_bytes == 0) {
        try {
            size_bytes = DeviceIo::getDeviceSize(src_dev);
        } catch (...) {
            size_bytes = 0;
        }
        if (size_bytes > 0) drive_sizes[src_dev] = size_bytes;
        else size_bytes = static_cast<uint64_t>(MAX_BLOCKS_LIMIT) * STRIDE_2DD_SIZE;
    }
    int max_slots = static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, size_bytes / STRIDE_2DD_SIZE));

    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("マスターUSB取り込み中"),
        Raw2DDManager::I18nQt::trQ("%1 からスロット構成と実データを読み込んでいます...").arg(QString::fromStdString(src_dev)),
        std::max(1, max_slots)
    );

    int rfd = -1;
    try {
        rfd = DeviceIo::openDeviceReadOnly(src_dev);
        std::vector<int> valid_indices;
        std::vector<uint8_t> probe(4096);
        for (int i = 0; i < max_slots; ++i) {
            size_t got = 0;
            try {
                got = DeviceIo::readAt(rfd, static_cast<uint64_t>(i) * STRIDE_2DD_SIZE, probe.data(), probe.size());
            } catch (...) {
                break;
            }
            if (got < 512) break;
            std::vector<uint8_t> sub(probe.begin(), probe.begin() + got);
            if (i == 0 && isHostPartitionedOrNonVfdDiskHeader(sub)) {
                break;
            }
            if (isNonemptySlotProbe(sub)) valid_indices.push_back(i);
            if ((i + 1) % 25 == 0 || i == max_slots - 1) {
                prog->setValue(i + 1);
                prog->setLabelText(
                    Raw2DDManager::I18nQt::trQ("マスターUSB走査中... (%1 / %2 スロット / %3 枚検出)")
                        .arg(i + 1).arg(max_slots).arg(valid_indices.size())
                );
                QApplication::processEvents();
            }
        }

        if (valid_indices.empty()) {
            DeviceIo::closeDevice(rfd);
            rfd = -1;
            if (!(is_drive_connected && connected_drive_path == src_dev)) {
                DeviceIo::releaseTemporaryAutoMountGuard(src_dev);
            }
            prog->close();
            prog.reset();
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("データなし"), Raw2DDManager::I18n::tr("マスター元USBに有効な仮想FDブロックが見つかりませんでした。"));
            return;
        }

        int last_slot = valid_indices.back();
        std::vector<std::optional<std::vector<uint8_t>>> master_list(static_cast<size_t>(last_slot + 1));
        prog->setMaximum(static_cast<int>(valid_indices.size()));
        prog->setValue(0);
        for (size_t step = 0; step < valid_indices.size(); ++step) {
            int s_idx = valid_indices[step];
            std::vector<uint8_t> raw = readFullSlotDataOrThrow(rfd, s_idx);
            try {
                raw = validateAndNormalize2ddSlotBytes(raw);
            } catch (const std::exception& ve) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("スロット ") + formatSlotIndex(s_idx) +
                    Raw2DDManager::I18n::trS(" に 2DD 非対応データが検出されました（2HD用メディアの可能性があります）:\n") +
                    ve.what()
                );
            }
            master_list[static_cast<size_t>(s_idx)] = applySlotPlacementRules(raw, s_idx);
            if ((step + 1) % 5 == 0 || step + 1 == valid_indices.size()) {
                prog->setValue(static_cast<int>(step + 1));
                prog->setLabelText(
                    Raw2DDManager::I18nQt::trQ("マスターUSBデータ取り込み中... (%1 / %2 枚)").arg(step + 1).arg(valid_indices.size())
                );
                QApplication::processEvents();
            }
        }
        DeviceIo::closeDevice(rfd);
        rfd = -1;
        if (!(is_drive_connected && connected_drive_path == src_dev)) {
            DeviceIo::releaseTemporaryAutoMountGuard(src_dev);
        }

        clone_master_blocks = std::move(master_list);
        clone_master_source_label = "USB: " + src_dev + " (" + std::to_string(valid_indices.size()) +
                                    Raw2DDManager::I18n::tr("枚 / 000〜") + formatSlotIndex(last_slot) + ")";
        refreshRestorePreviewList(false);
        lbl_clone_source_status->setText(Raw2DDManager::I18nQt::trQ("コピー元保持中: %1").arg(QString::fromStdString(clone_master_source_label)));
        lbl_clone_source_status->setStyleSheet("color: #0b7a28; font-weight: bold;");
        lbl_clone_source_status->setToolTip(lbl_clone_source_status->text());

        prog->close();
        prog.reset();
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("マスターUSBを複製用メモリへ保持しました: %1").arg(QString::fromStdString(clone_master_source_label))
        );
        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("マスターUSB取り込み完了"),
            Raw2DDManager::I18nQt::trQ("%1 を複製用メモリへ保持しました。\nコピー先USBを接続して「🔥 専用書き込み実行」を押してください。")
                .arg(QString::fromStdString(clone_master_source_label))
        );
    } catch (const std::exception& e) {
        if (rfd >= 0) {
            DeviceIo::closeDevice(rfd);
            rfd = -1;
        }
        if (!(is_drive_connected && connected_drive_path == src_dev)) {
            DeviceIo::releaseTemporaryAutoMountGuard(src_dev);
        }
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("取り込みエラー"), Raw2DDManager::I18nQt::trQ("マスターUSBの取り込みに失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

bool MainWindow::writeCloneMasterToDrive(const std::string& target_dev, bool* ejected_ok_out) {
    if (clone_master_blocks.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("コピー元なし"), Raw2DDManager::I18n::tr("先にフルバックアップイメージまたはマスターUSBからコピー元を読み込んでください。"));
        return false;
    }

    int slot_span = static_cast<int>(clone_master_blocks.size());
    int formatted_cnt = 0;
    for (const auto& b : clone_master_blocks) {
        if (b.has_value()) ++formatted_cnt;
    }
    if (formatted_cnt == 0) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("データなし"), Raw2DDManager::I18n::tr("書き込む有効ブロックがありません。"));
        return false;
    }

    uint64_t size_bytes = drive_sizes.count(target_dev) ? drive_sizes[target_dev] : 0;
    if (size_bytes == 0) {
        try {
            size_bytes = DeviceIo::getDeviceSize(target_dev);
        } catch (...) {
            size_bytes = 0;
        }
        if (size_bytes > 0) drive_sizes[target_dev] = size_bytes;
    }
    int max_dest_slots = (size_bytes > 0)
        ? static_cast<int>(std::min<uint64_t>(MAX_BLOCKS_LIMIT, size_bytes / STRIDE_2DD_SIZE))
        : MAX_BLOCKS_LIMIT;
    if (slot_span > max_dest_slots) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("容量不足エラー"),
            Raw2DDManager::I18nQt::trQ("コピー先USB (%1) の容量が不足しています。\n必要スロット枠: %2 枠 ／ コピー先上限: %3 枠")
                .arg(QString::fromStdString(target_dev))
                .arg(slot_span)
                .arg(max_dest_slots)
        );
        return false;
    }

    std::string mode_key = combo_operation_mode->currentData().toString().toStdString();
    QString mode_label = combo_operation_mode->currentText();
    bool is_quick = (mode_key != "NORMAL");
    const int est_write_blocks = is_quick ? formatted_cnt : (max_dest_slots + formatted_cnt);
    std::string est_text = formatDurationText(estimateWriteSeconds(est_write_blocks, false));

    int confirm = QMessageBox::question(
        this,
        Raw2DDManager::I18n::tr("大量複製書き込みの確認"),
        Raw2DDManager::I18nQt::trQ("【大量複製（クリーン書き込み）の実行確認】\n\nコピー元: %1\nコピー先USB: %2\n有効枚数: %3 枚（スロット 000 〜 %4）\n書き込みモード: %5\n予測所要時間: %6\n\n※コピー先USBの既存データを消去し、コピー元構成を丸ごと書き込みます。\n実行してよろしいですか？")
            .arg(QString::fromStdString(clone_master_source_label))
            .arg(QString::fromStdString(target_dev))
            .arg(formatted_cnt)
            .arg(slot_span - 1, 3, 10, QChar('0'))
            .arg(mode_label)
            .arg(QString::fromStdString(est_text)),
        QMessageBox::Yes | QMessageBox::No
    );
    if (confirm != QMessageBox::Yes) return false;

    if (!connected_drive_path.empty() && connected_drive_path == target_dev) {
        DeviceIo::releaseTemporaryAutoMountGuard(connected_drive_path);
        releaseEditingMemory();
        setConnectedDriveUiState("");
    }

    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("大量複製書き込み中"),
        Raw2DDManager::I18nQt::trQ("%1 をクリーン初期化・書き込みしています...").arg(QString::fromStdString(target_dev)),
        100
    );

    int wfd = -1;
    try {
        DeviceIo::wipeDedicatedRawUsb(target_dev, is_quick, [&](int cur, int tot, const std::string& msg) {
            prog->setValue(static_cast<int>((static_cast<double>(cur) / std::max(1, tot)) * 35.0));
            prog->setLabelText(QString("[1/2] %1").arg(QString::fromStdString(msg)));
            QApplication::processEvents();
        });

        // 正確性優先モード (!is_quick) では直前の wipeDedicatedRawUsb が対象全領域をゼロクリア済みのため、重複ゼロ書き込みを行わず有効スロット本体のみ書き込む
        wfd = DeviceIo::openDeviceReadWrite(target_dev);
        int done = 0;
        for (size_t idx = 0; idx < clone_master_blocks.size(); ++idx) {
            if (!clone_master_blocks[idx].has_value()) continue;
            uint64_t off = static_cast<uint64_t>(idx) * STRIDE_2DD_SIZE;
            const auto& blk = *clone_master_blocks[idx];
            DeviceIo::writeAllAt(wfd, off, blk.data(), blk.size());
            ++done;
            int pct = 35 + static_cast<int>((static_cast<double>(done) / std::max(1, formatted_cnt)) * 60.0);
            prog->setValue(pct);
            prog->setLabelText(
                Raw2DDManager::I18nQt::trQ("[2/2] スロットデータ複製書き込み中... (%1 / %2 枚 / スロット %3)")
                    .arg(done).arg(formatted_cnt).arg(static_cast<int>(idx), 3, 10, QChar('0'))
            );
            QApplication::processEvents();
        }

        prog->setValue(97);
        prog->setLabelText(Raw2DDManager::I18n::tr("フラッシュキャッシュ同期・安全取り外し準備中..."));
        QApplication::processEvents();
        DeviceIo::fsyncDevice(wfd);
        DeviceIo::closeDevice(wfd);
        wfd = -1;

        std::string eject_err;
        bool ejected = false;
        try {
            ejected = DeviceIo::ejectDrive(target_dev, &eject_err);
        } catch (const std::exception& ej_ex) {
            ejected = false;
            eject_err = ej_ex.what();
        }
        if (ejected_ok_out) *ejected_ok_out = ejected;
        prog->setValue(100);
        QApplication::processEvents();

        DeviceIo::setLastCommittedDrive(target_dev);
        clone_target_drive.clear();
        if (ejected) {
            lbl_clone_dest_status->setText(Raw2DDManager::I18n::tr("書き込み完了（取り外し可能）"));
            lbl_clone_dest_status->setStyleSheet("color: #0b7a28; font-weight: bold;");
        } else {
            lbl_clone_dest_status->setText(Raw2DDManager::I18n::tr("書き込み完了（OS側で安全に取り外してください）"));
            lbl_clone_dest_status->setStyleSheet("color: #cc6600; font-weight: bold;");
        }
        prog->close();
        prog.reset();
        return true;
    } catch (const std::exception& e) {
        if (wfd >= 0) {
            DeviceIo::closeDevice(wfd);
            wfd = -1;
        }
        if (!(is_drive_connected && connected_drive_path == target_dev)) {
            DeviceIo::releaseTemporaryAutoMountGuard(target_dev);
        }
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("複製書き込みエラー"), Raw2DDManager::I18nQt::trQ("複製書き込み中にエラーが発生しました。\n%1").arg(QString::fromUtf8(e.what())));
        return false;
    }
}

void MainWindow::actionCloneStartWriteLoop() {
    if (clone_master_blocks.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("コピー元なし"), Raw2DDManager::I18n::tr("先にフルバックアップイメージまたはマスターUSBからコピー元を読み込んでください。"));
        return;
    }
    if (clone_target_drive.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("未接続"), Raw2DDManager::I18n::tr("先に「🔌 専用のUSB接続」を押して対象USBを接続確定してください。"));
        return;
    }

    std::string current_dest = clone_target_drive;
    int completed = 0;
    bool continuous = chk_batch_clone_mode->isChecked();

    while (true) {
        bool ejected_ok = false;
        if (!writeCloneMasterToDrive(current_dest, &ejected_ok)) break;
        ++completed;
        if (!continuous) {
            updateDriveList(false);
            statusBar()->showMessage(Raw2DDManager::I18nQt::trQ("書き込みが完了しました（%1 本）。").arg(completed));
            if (ejected_ok) {
                QMessageBox::information(
                    this,
                    Raw2DDManager::I18n::tr("書き込み完了"),
                    Raw2DDManager::I18nQt::trQ("対象USBへの書き込みと安全な取り外しが完了しました（%1 本）。\nそのままUSBを抜くことができます。").arg(completed)
                );
            } else {
                QMessageBox::warning(
                    this,
                    Raw2DDManager::I18n::tr("書き込み完了"),
#if defined(_WIN32)
                    Raw2DDManager::I18nQt::trQ("対象USBへの書き込み（データ同期）は完了しましたが（%1 本）、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nエクスプローラー等を閉じてから、OS側の「ハードウェアの安全な取り外し」を行ってUSBを抜いてください。")
#elif defined(__APPLE__)
                    Raw2DDManager::I18nQt::trQ("対象USBへの書き込み（データ同期）は完了しましたが（%1 本）、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nFinder や他アプリを閉じてから、Finder またはディスクユーティリティの「取り出し」を行ってUSBを抜いてください。")
#else
                    Raw2DDManager::I18nQt::trQ("対象USBへの書き込み（データ同期）は完了しましたが（%1 本）、OSまたは他アプリが使用中のため自動取り外しできませんでした。\nファイルマネージャーや端末等を閉じてから、デスクトップ環境側の「安全に取り外す（アンマウント）」を行ってUSBを抜いてください。")
#endif
                        .arg(completed)
                );
            }
            break;
        }

        statusBar()->showMessage(Raw2DDManager::I18nQt::trQ("連続複製: %1 本目の書き込みが完了しました（コピー元メモリ保持中）。").arg(completed));
        BatchCloneContinueDialog cont_dlg(this, completed, ejected_ok);
        if (cont_dlg.exec() == QDialog::Accepted && cont_dlg.actionResult() == "NEXT") {
            std::string next_dev = cont_dlg.selectedTargetDrive();
            if (chk_clone_from_usb->isChecked() && next_dev == combo_clone_src_usb->currentData().toString().toStdString()) {
                QMessageBox::warning(this, Raw2DDManager::I18n::tr("指定エラー"), Raw2DDManager::I18n::tr("マスター元USBと同じドライブには書き込めません。連続複製を終了します。"));
                releaseCloneMasterMemory();
                break;
            }
            current_dest = next_dev;
            clone_target_drive = next_dev;
            lbl_clone_dest_status->setText(Raw2DDManager::I18nQt::trQ("● 接続中: %1").arg(QString::fromStdString(next_dev)));
            lbl_clone_dest_status->setStyleSheet("color: #0b7a28; font-weight: bold;");
        } else {
            releaseCloneMasterMemory();
            statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("連続複製を終了し、コピー元メモリを解放しました（合計作成数: %1 本）。").arg(completed)
            );
            break;
        }
    }
}

// ============================================================================
// バックアップ機能（全ブロック: .abe / 単体・複数ブロック: .img）
// ============================================================================
void MainWindow::actionBackupEditData() {
    trimTrailingUnformatted();
    if (vfd_blocks.empty() || countFormattedBlocks() == 0) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("保存対象なし"), Raw2DDManager::I18n::tr("編集中データに保存可能なフォーマット済みスロットがありません。"));
        return;
    }

    QString default_name = QString("vfd_2dd_edit_backup_%1.abe").arg(QString::fromStdString(currentFileTimestamp()));
    QString save_path = QFileDialog::getSaveFileName(
        this,
        Raw2DDManager::I18n::tr("編集中データを外部へ保存（.abe / 実ファイルを含む）"),
        resolveDefaultSaveFilePath(default_name),
        "All Block Early (*.abe *.ABE)"
    );
    if (save_path.isEmpty()) return;
    try {
        save_path = QString::fromStdString(normalizeAndValidateSavePath(save_path.toStdString(), ".abe"));
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), QString::fromUtf8(e.what()));
        return;
    }
    rememberFileDialogSelection(save_path, false);

    auto prog = createProgressDialog(Raw2DDManager::I18n::tr("編集中データ保存中"), Raw2DDManager::I18n::tr("編集中データを .abe アーカイブへ書き出しています..."), static_cast<int>(vfd_blocks.size()));
    try {
        QJsonObject manifest;
        manifest["backup_type"] = "EDIT_DATA";
        manifest["target_density"] = "2DD";
        manifest["version"] = APP_VERSION;
        manifest["created_at"] = QString::fromStdString(currentIsoTimestamp());
        manifest["total_span"] = static_cast<int>(vfd_blocks.size());
        QJsonArray slot_arr;

        ZipWriter zw(save_path.toStdString());
        for (size_t idx = 0; idx < vfd_blocks.size(); ++idx) {
            if (vfd_blocks[idx] != nullptr) {
                std::string entry_name = "slots/slot_" + formatSlotIndex(static_cast<int>(idx)) + ".img";
                zw.writeEntry(entry_name, *vfd_blocks[idx], 6);

                QJsonObject s_obj;
                s_obj["index"] = static_cast<int>(idx);
                s_obj["file"] = QString::fromStdString(entry_name);
                s_obj["label"] = QString::fromStdString(getVolumeLabelFromBytes(*vfd_blocks[idx]));
                s_obj["mode"] = QString::fromStdString(detectBlockMode(*vfd_blocks[idx]));
                slot_arr.append(s_obj);
            }
            prog->setValue(static_cast<int>(idx + 1));
            QApplication::processEvents();
        }
        manifest["slots"] = slot_arr;
        QByteArray json_bytes = QJsonDocument(manifest).toJson(QJsonDocument::Indented);
        zw.writeText("manifest.json", json_bytes.toStdString(), 6);
        zw.close();
        chownPathToSudoUser(save_path.toStdString());

        prog->close();
        prog.reset();
        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("保存完了"),
            Raw2DDManager::I18nQt::trQ("編集中データを外部へ保存しました。\n保存先: %1\n\n※保存サイズは「ドライブ内データを外部へ保存」と同程度必要です。")
                .arg(save_path)
        );
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("編集中データを保存しました: %1")
                .arg(QString::fromStdString(pathToUtf8(u8Path(save_path.toStdString()).filename())))
        );
    } catch (const std::exception& e) {
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), Raw2DDManager::I18nQt::trQ("編集中データの保存に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

void MainWindow::actionBackupDriveData() {
    std::string drive_path = combo_drives->currentData().toString().toStdString();
    if (drive_path.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18n::tr("先に対象ドライブを選択してください。"));
        return;
    }

    int max_slots = getMaxBlocksForSelectedDrive();
    QString default_name = QString("vfd_2dd_drive_backup_%1.abe").arg(QString::fromStdString(currentFileTimestamp()));
    QString save_path = QFileDialog::getSaveFileName(
        this,
        Raw2DDManager::I18n::tr("ドライブ内データを外部へ保存 (.abe)"),
        resolveDefaultSaveFilePath(default_name),
        "All Block Early (*.abe *.ABE)"
    );
    if (save_path.isEmpty()) return;
    try {
        save_path = QString::fromStdString(normalizeAndValidateSavePath(save_path.toStdString(), ".abe"));
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), QString::fromUtf8(e.what()));
        return;
    }
    rememberFileDialogSelection(save_path, false);

    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("ドライブ内データ吸い出し中"),
        Raw2DDManager::I18nQt::trQ("%1 から実データを吸い出しています...").arg(QString::fromStdString(drive_path)),
        std::max(1, max_slots)
    );

    int rfd = -1;
    try {
        rfd = DeviceIo::openDeviceReadOnly(drive_path);
        std::vector<int> valid_indices;
        std::vector<uint8_t> probe(4096);

        for (int i = 0; i < max_slots; ++i) {
            size_t got = 0;
            try {
                got = DeviceIo::readAt(rfd, static_cast<uint64_t>(i) * STRIDE_2DD_SIZE, probe.data(), probe.size());
            } catch (...) {
                break;
            }
            if (got < 512) break;
            std::vector<uint8_t> sub(probe.begin(), probe.begin() + got);
            if (i == 0 && isHostPartitionedOrNonVfdDiskHeader(sub)) {
                break;
            }
            if (isNonemptySlotProbe(sub)) valid_indices.push_back(i);
            if ((i + 1) % 25 == 0 || i == max_slots - 1) {
                prog->setValue(i + 1);
                prog->setLabelText(Raw2DDManager::I18nQt::trQ("物理ドライブ走査中... (%1 / %2 スロット)").arg(i + 1).arg(max_slots));
                QApplication::processEvents();
            }
        }

        if (valid_indices.empty()) {
            DeviceIo::closeDevice(rfd);
            rfd = -1;
            if (!(is_drive_connected && connected_drive_path == drive_path)) {
                DeviceIo::releaseTemporaryAutoMountGuard(drive_path);
            }
            prog->close();
            prog.reset();
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("データなし"), Raw2DDManager::I18n::tr("対象ドライブ内に保存可能な有効スロットが見つかりませんでした。"));
            return;
        }

        QJsonObject manifest;
        manifest["backup_type"] = "DRIVE_DATA";
        manifest["target_density"] = "2DD";
        manifest["version"] = APP_VERSION;
        manifest["source_drive"] = QString::fromStdString(drive_path);
        manifest["created_at"] = QString::fromStdString(currentIsoTimestamp());
        manifest["total_span"] = valid_indices.back() + 1;
        QJsonArray slot_arr;

        prog->setMaximum(static_cast<int>(valid_indices.size()));
        prog->setValue(0);

        ZipWriter zw(save_path.toStdString());
        for (size_t step = 0; step < valid_indices.size(); ++step) {
            int slot_idx = valid_indices[step];
            std::vector<uint8_t> raw_data = readFullSlotDataOrThrow(rfd, slot_idx);
            try {
                raw_data = validateAndNormalize2ddSlotBytes(raw_data);
            } catch (const std::exception& ve) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::trS("スロット ") + formatSlotIndex(slot_idx) +
                    Raw2DDManager::I18n::trS(" に 2DD 非対応データが検出されたためバックアップを中止しました:\n") +
                    ve.what()
                );
            }

            std::string entry_name = "slots/slot_" + formatSlotIndex(slot_idx) + ".img";
            zw.writeEntry(entry_name, raw_data, 6);

            QJsonObject s_obj;
            s_obj["index"] = slot_idx;
            s_obj["file"] = QString::fromStdString(entry_name);
            s_obj["label"] = QString::fromStdString(getVolumeLabelFromBytes(raw_data));
            s_obj["mode"] = QString::fromStdString(detectBlockMode(raw_data));
            slot_arr.append(s_obj);

            prog->setValue(static_cast<int>(step + 1));
            prog->setLabelText(
                Raw2DDManager::I18nQt::trQ("ドライブ実データを .abe 保存中... (%1 / %2 枚 / スロット %3)")
                    .arg(step + 1).arg(valid_indices.size()).arg(slot_idx, 3, 10, QChar('0'))
            );
            QApplication::processEvents();
        }
        DeviceIo::closeDevice(rfd);
        rfd = -1;
        if (!(is_drive_connected && connected_drive_path == drive_path)) {
            DeviceIo::releaseTemporaryAutoMountGuard(drive_path);
        }

        manifest["slots"] = slot_arr;
        QByteArray json_bytes = QJsonDocument(manifest).toJson(QJsonDocument::Indented);
        zw.writeText("manifest.json", json_bytes.toStdString(), 6);
        zw.close();
        chownPathToSudoUser(save_path.toStdString());

        prog->close();
        prog.reset();
        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("ドライブデータ保存完了"),
            Raw2DDManager::I18nQt::trQ("ドライブ内の実データ（%1 枚）を外部へ保存しました。\n保存先: %2")
                .arg(valid_indices.size())
                .arg(save_path)
        );
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("ドライブ内データを保存しました: %1")
                .arg(QString::fromStdString(pathToUtf8(u8Path(save_path.toStdString()).filename())))
        );
    } catch (const std::exception& e) {
        if (rfd >= 0) {
            DeviceIo::closeDevice(rfd);
            rfd = -1;
        }
        if (!(is_drive_connected && connected_drive_path == drive_path)) {
            DeviceIo::releaseTemporaryAutoMountGuard(drive_path);
        }
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), Raw2DDManager::I18nQt::trQ("ドライブ内データの保存に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
    if (prog) prog.reset();
}

void MainWindow::writeSingleSlotImg(const std::vector<uint8_t>& slot_bytes, const std::string& save_path) {
    const auto dst_disp_p = u8Path(stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(save_path)));
    const auto dst_p = toHostStreamOpenPath(dst_disp_p);
    const auto dst_parent_disp = dst_disp_p.parent_path();
    bool link_err = false;
    bool parent_link_err = false;
    if (isBlockedHostLinkOrReparse(dst_disp_p, &link_err) || link_err ||
        (!dst_parent_disp.empty() &&
         (isBlockedHostLinkOrReparse(dst_parent_disp, &parent_link_err) || parent_link_err))) {
        throw std::runtime_error(Raw2DDManager::I18n::trS("保存先ファイルを作成できません: ") + save_path);
    }
    std::ofstream ofs(dst_p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open() || !ofs) {
        throw std::runtime_error(Raw2DDManager::I18n::trS("保存先ファイルを作成できません: ") + save_path);
    }
    if (!slot_bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(slot_bytes.data()), static_cast<std::streamsize>(slot_bytes.size()));
    }
    ofs.flush();
    const bool stream_ok = static_cast<bool>(ofs);
    ofs.close();
    if (!stream_ok || ofs.fail()) {
        std::error_code ec_rm;
        std::filesystem::remove(dst_p, ec_rm);
        throw std::runtime_error(Raw2DDManager::I18n::trS("イメージファイルの書き込みに失敗しました: ") + save_path);
    }
    chownPathToSudoUser(save_path);
}

void MainWindow::actionBackupSelectedSlots() {
    auto selected = tree_vfd->selectedItems();
    if (selected.isEmpty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("未選択"), Raw2DDManager::I18n::tr("「📂 仮想FD編集モード」タブでバックアップ対象のスロットを選択してください。"));
        return;
    }

    std::vector<int> indices;
    for (QTreeWidgetItem* it : selected) indices.push_back(it->data(0, Qt::UserRole).toInt());
    std::sort(indices.begin(), indices.end());

    std::vector<int> valid_indices;
    for (int i : indices) {
        if (i >= 0 && static_cast<size_t>(i) < vfd_blocks.size() && vfd_blocks[static_cast<size_t>(i)] != nullptr) {
            valid_indices.push_back(i);
        }
    }
    if (valid_indices.empty()) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("対象なし"), Raw2DDManager::I18n::tr("未フォーマットの空きスロットは個別バックアップできません。"));
        return;
    }

    try {
        if (valid_indices.size() == 1) {
            int idx = valid_indices[0];
            QString default_name = QString("slot_%1.img").arg(idx, 3, 10, QChar('0'));
            QString save_path = QFileDialog::getSaveFileName(
                this,
                Raw2DDManager::I18nQt::trQ("スロット %1 の個別保存 (.img)").arg(idx, 3, 10, QChar('0')),
                resolveDefaultSaveFilePath(default_name),
                "Floppy Disk Image (*.img *.IMG)"
            );
            if (save_path.isEmpty()) return;
            try {
                save_path = QString::fromStdString(normalizeAndValidateSavePath(save_path.toStdString(), ".img"));
            } catch (const std::exception& e) {
                QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), QString::fromUtf8(e.what()));
                return;
            }
            rememberFileDialogSelection(save_path, false);
            writeSingleSlotImg(*vfd_blocks[static_cast<size_t>(idx)], save_path.toStdString());
            statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("スロット %1 を %2 に保存しました。")
                    .arg(idx, 3, 10, QChar('0'))
                    .arg(QString::fromStdString(pathToUtf8(u8Path(save_path.toStdString()).filename())))
            );
            QMessageBox::information(
                this,
                Raw2DDManager::I18n::tr("保存完了"),
                Raw2DDManager::I18nQt::trQ("スロット %1 を保存しました。\n%2").arg(idx, 3, 10, QChar('0')).arg(save_path)
            );
        } else {
            QString out_dir = QFileDialog::getExistingDirectory(
                this,
                Raw2DDManager::I18nQt::trQ("選択した %1 スロットの保存先フォルダを選択").arg(valid_indices.size()),
                resolveDefaultFileDialogDir(true)
            );
            if (out_dir.isEmpty()) return;
            {
                const std::string out_dir_utf8 = out_dir.toStdString();
                const auto out_dir_open = toHostStreamOpenPath(out_dir_utf8);
                bool dir_link_err = false;
                std::error_code ec_dir;
                if (isBlockedHostLinkOrReparse(out_dir_utf8, &dir_link_err) || dir_link_err ||
                    !std::filesystem::is_directory(out_dir_open, ec_dir) || ec_dir) {
                    throw std::runtime_error(Raw2DDManager::I18n::trS("保存先ファイルを作成できません: ") + out_dir_utf8);
                }
            }
            rememberFileDialogSelection(out_dir, true);

            auto prog = createProgressDialog(
                Raw2DDManager::I18n::tr("個別スロット連続保存 (.img)"),
                Raw2DDManager::I18n::tr("選択スロットを個別に .img 出力しています..."),
                static_cast<int>(valid_indices.size())
            );
            for (size_t step = 0; step < valid_indices.size(); ++step) {
                int idx = valid_indices[step];
                std::string out_path = pathToUtf8(u8Path(out_dir.toStdString()) /
                                        ("slot_" + formatSlotIndex(idx) + ".img"));
                writeSingleSlotImg(*vfd_blocks[static_cast<size_t>(idx)], out_path);
                prog->setValue(static_cast<int>(step + 1));
                QApplication::processEvents();
            }
            prog->close();
            prog.reset();
            statusBar()->showMessage(Raw2DDManager::I18nQt::trQ("%1 個のスロットを個別 .img として連続保存しました。").arg(valid_indices.size()));
            QMessageBox::information(
                this,
                Raw2DDManager::I18n::tr("連続保存完了"),
                Raw2DDManager::I18nQt::trQ("%1 個のスロットを 1スロット＝1ファイル（slot_XXX.img / 無圧縮生イメージ）形式で保存しました。\n保存先: %2")
                    .arg(valid_indices.size())
                    .arg(out_dir)
            );
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), Raw2DDManager::I18nQt::trQ("個別スロットの保存に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
}

void MainWindow::onBackupRealFddToggled(bool checked) {
    if (combo_fdd_drives) combo_fdd_drives->setEnabled(checked);
    if (btn_refresh_fdd_drives) btn_refresh_fdd_drives->setEnabled(checked);
    if (btn_backup_real_fdd) btn_backup_real_fdd->setEnabled(checked);
    if (checked) {
        updateFddDriveList(false);
        statusBar()->showMessage(Raw2DDManager::I18n::tr("実機FDDからの吸い出し: 有効（読み取り専用）"));
    } else {
        statusBar()->showMessage(Raw2DDManager::I18n::tr("実機FDDからの吸い出し: 無効"));
    }
}

void MainWindow::updateFddDriveList(bool show_progress) {
    if (!combo_fdd_drives) return;

    std::unique_ptr<QProgressDialog> prog;
    if (show_progress) {
        prog = createProgressDialog(Raw2DDManager::I18n::tr("実機FDD検索中"), Raw2DDManager::I18n::tr("接続されているUSB-FDDドライブを検索しています..."), 100);
        prog->setValue(25);
        QApplication::processEvents();
    }

    combo_fdd_drives->clear();
    fdd_drive_sizes.clear();
    try {
        if (prog) {
            prog->setValue(55);
            QApplication::processEvents();
        }
        auto drives = DeviceIo::listRealFddDrives();
        if (prog) {
            prog->setValue(85);
            QApplication::processEvents();
        }
        for (const auto& d : drives) {
            fdd_drive_sizes[d.device_id] = d.size_bytes;
            combo_fdd_drives->addItem(QString::fromStdString(d.display_name), QString::fromStdString(d.device_id));
        }
        if (prog) {
            prog->setValue(100);
            QApplication::processEvents();
        }
    } catch (const std::exception& e) {
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("FDD検出エラー"),
            Raw2DDManager::I18nQt::trQ("実機FDD一覧の取得に失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
    if (prog) prog.reset();
    updateComboPopupWidths();
}

void MainWindow::actionBackupRealFddImage() {
    std::string fdd_path = combo_fdd_drives ? combo_fdd_drives->currentData().toString().toStdString() : "";
    if (fdd_path.empty()) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("実機FDD未選択"),
            Raw2DDManager::I18n::tr("吸い出し対象の実機USB-FDDドライブが選択されていません。\nUSB-FDDを接続した状態で「🔄 FDD検索更新」を押してください。")
        );
        return;
    }

    std::set<std::string> sys_disks;
    try {
        sys_disks = DeviceIo::getSystemRootDisks();
    } catch (const std::exception& e) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("吸い出しエラー"),
            Raw2DDManager::I18nQt::trQ("実機FDDからのイメージ吸い出しに失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
        return;
    }

    bool is_sys_disk = false;
#if defined(_WIN32)
    auto normalizeWinDevToken = [](std::string s) -> std::string {
        s = trimAscii(s);
        while (s.size() > 1 && (s.back() == '\\' || s.back() == '/')) {
            s.pop_back();
        }
        return s;
    };
    const std::string fdd_norm = normalizeWinDevToken(fdd_path);
    const std::string fdd_norm_up = toUpperAscii(fdd_norm);
    const std::string dev_name = pathToUtf8(u8Path(fdd_norm).filename());
    const std::string dev_name_up = toUpperAscii(dev_name);
    is_sys_disk = (sys_disks.count(dev_name) > 0 ||
                   sys_disks.count(fdd_norm) > 0 ||
                   sys_disks.count(fdd_norm_up) > 0 ||
                   sys_disks.count(fdd_path) > 0);
    std::set<std::string> sys_disks_up;
    for (const auto& sd : sys_disks) {
        const std::string sd_norm = normalizeWinDevToken(sd);
        if (sd_norm.empty()) continue;
        const std::string sd_up = toUpperAscii(sd_norm);
        sys_disks_up.insert(sd_up);
        if (sd_up == fdd_norm_up ||
            (!dev_name_up.empty() && sd_up == dev_name_up) ||
            (fdd_norm_up.size() == 2 && fdd_norm_up[1] == ':' && sd_up == "\\\\.\\" + fdd_norm_up)) {
            is_sys_disk = true;
        }
    }
    if (!is_sys_disk) {
        auto isProtectedDiskNum = [&](DWORD dn) -> bool {
            const std::string num = std::to_string(dn);
            return sys_disks_up.count("\\\\.\\PHYSICALDRIVE" + num) > 0 ||
                   sys_disks_up.count("PHYSICALDRIVE" + num) > 0;
        };

        // フロッピー番号名前空間 (\Device\Floppy0 等) と PhysicalDrive0 を混同しないよう先に判定
        char drv_letter = '\0';
        if (fdd_norm_up.size() == 2 && std::isalpha(static_cast<unsigned char>(fdd_norm_up[0])) && fdd_norm_up[1] == ':') {
            drv_letter = fdd_norm_up[0];
        } else if (fdd_norm_up.size() == 6 &&
                   (fdd_norm_up.rfind("\\\\.\\", 0) == 0 || fdd_norm_up.rfind("\\\\?\\", 0) == 0) &&
                   std::isalpha(static_cast<unsigned char>(fdd_norm_up[4])) && fdd_norm_up[5] == ':') {
            drv_letter = fdd_norm_up[4];
        }

        bool is_floppy_dos_ns = false;
        if (drv_letter != '\0') {
            const wchar_t dos_name[3] = {static_cast<wchar_t>(drv_letter), L':', L'\0'};
            std::wstring qbuf(2048, L'\0');
            const DWORD qlen = ::QueryDosDeviceW(dos_name, qbuf.data(), static_cast<DWORD>(qbuf.size()));
            if (qlen > 0 && qlen < qbuf.size()) {
                for (const wchar_t* p = qbuf.c_str(); p < qbuf.c_str() + qlen && *p != L'\0'; p += std::wcslen(p) + 1) {
                    const std::string t_low = toLowerAscii(QString::fromWCharArray(p).toUtf8().toStdString());
                    if (t_low.rfind("\\device\\floppy", 0) == 0) {
                        is_floppy_dos_ns = true;
                        break;
                    }
                }
            }
        }

        if (!is_floppy_dos_ns) {
            std::string open_u8 = fdd_norm;
            if (drv_letter != '\0' && fdd_norm.size() == 2) {
                open_u8 = std::string("\\\\.\\") + drv_letter + ":";
            }
            const std::wstring wopen = QString::fromUtf8(open_u8.c_str()).toStdWString();
            HANDLE hProbe = ::CreateFileW(
                wopen.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, 0, nullptr
            );
            if (hProbe == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_INVALID_PARAMETER) {
                hProbe = ::CreateFileW(
                    wopen.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, 0, nullptr
                );
            }
            if (hProbe != INVALID_HANDLE_VALUE) {
                std::vector<uint8_t> ext_buf(sizeof(VOLUME_DISK_EXTENTS) + sizeof(DISK_EXTENT) * 8, 0);
                DWORD bytes_ret = 0;
                BOOL got_ext = ::DeviceIoControl(
                    hProbe, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                    ext_buf.data(), static_cast<DWORD>(ext_buf.size()), &bytes_ret, nullptr
                );
                if (!got_ext && ::GetLastError() == ERROR_MORE_DATA && bytes_ret >= sizeof(VOLUME_DISK_EXTENTS)) {
                    const auto* hdr = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(ext_buf.data());
                    if (hdr->NumberOfDiskExtents > 0 && hdr->NumberOfDiskExtents <= 256) {
                        ext_buf.assign(sizeof(VOLUME_DISK_EXTENTS) + sizeof(DISK_EXTENT) * hdr->NumberOfDiskExtents, 0);
                        got_ext = ::DeviceIoControl(
                            hProbe, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                            ext_buf.data(), static_cast<DWORD>(ext_buf.size()), &bytes_ret, nullptr
                        );
                    }
                }
                if (got_ext && bytes_ret >= sizeof(VOLUME_DISK_EXTENTS)) {
                    const auto* vde = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(ext_buf.data());
                    const size_t max_fit = 1 + (ext_buf.size() - sizeof(VOLUME_DISK_EXTENTS)) / sizeof(DISK_EXTENT);
                    const size_t cnt = std::min<size_t>(vde->NumberOfDiskExtents, max_fit);
                    for (size_t idx = 0; idx < cnt; ++idx) {
                        if (isProtectedDiskNum(vde->Extents[idx].DiskNumber)) {
                            is_sys_disk = true;
                            break;
                        }
                    }
                } else {
                    const std::string fdd_low = toLowerAscii(fdd_norm);
                    const bool is_disk_if =
                        (fdd_low.size() > 44 &&
                         fdd_low.compare(fdd_low.size() - 39, 39, "#{53f56307-b6bf-11d0-94f2-00a0c91efb8b}") == 0);
                    if (is_disk_if) {
                        STORAGE_DEVICE_NUMBER sdn{};
                        bytes_ret = 0;
                        if (::DeviceIoControl(hProbe, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                                              &sdn, sizeof(sdn), &bytes_ret, nullptr) &&
                            bytes_ret >= sizeof(STORAGE_DEVICE_NUMBER) &&
                            sdn.DeviceType == FILE_DEVICE_DISK &&
                            (sdn.PartitionNumber == 0U || sdn.PartitionNumber == 0xFFFFFFFFU) &&
                            isProtectedDiskNum(sdn.DeviceNumber)) {
                            is_sys_disk = true;
                        }
                    }
                }
                ::CloseHandle(hProbe);
            }
        }
    }
#elif defined(__APPLE__)
    auto normalizeMacDevToken = [](std::string s) -> std::string {
        s = trimAscii(s);
        while (s.size() > 1 && s.back() == '/') {
            s.pop_back();
        }
        return s;
    };
    auto extractMacWholeDiskKey = [](const std::string& tok) -> std::string {
        std::string s = toLowerAscii(tok);
        if (s.rfind("/dev/", 0) == 0) s = s.substr(5);
        if (s.rfind("rdisk", 0) == 0) s = "disk" + s.substr(5);
        if (s.rfind("disk", 0) != 0 || s.size() <= 4) return {};
        size_t pos = 4;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos == 4) return {};
        const std::string whole = s.substr(0, pos);
        while (pos < s.size()) {
            if (s[pos] != 's' || pos + 1 >= s.size() ||
                !std::isdigit(static_cast<unsigned char>(s[pos + 1]))) {
                return {};
            }
            ++pos;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        return whole;
    };
    std::set<std::string> mac_keys;
    auto registerMacCand = [&](const std::string& tok) {
        if (tok.empty()) return;
        mac_keys.insert(tok);
        const std::string leaf = pathToUtf8(u8Path(tok).filename());
        if (!leaf.empty()) {
            mac_keys.insert(leaf);
            mac_keys.insert("/dev/" + leaf);
        }
        const std::string whole = extractMacWholeDiskKey(tok);
        if (!whole.empty()) {
            mac_keys.insert(whole);
            mac_keys.insert("/dev/" + whole);
            mac_keys.insert("/dev/r" + whole);
        }
    };
    const std::string fdd_norm = normalizeMacDevToken(fdd_path);
    registerMacCand(fdd_norm);
    if (!fdd_norm.empty() && fdd_norm[0] == '/') {
        std::error_code ec_canon;
        const auto canon_p = std::filesystem::canonical(u8Path(fdd_norm), ec_canon);
        if (!ec_canon) {
            registerMacCand(normalizeMacDevToken(pathToUtf8(canon_p)));
        }
    }
    for (const auto& k : mac_keys) {
        if (sys_disks.count(k) > 0) {
            is_sys_disk = true;
            break;
        }
    }
    if (!is_sys_disk) {
        for (const auto& sd : sys_disks) {
            const std::string sd_norm = normalizeMacDevToken(sd);
            if (sd_norm.empty()) continue;
            const std::string sd_whole = extractMacWholeDiskKey(sd_norm);
            if (mac_keys.count(sd_norm) > 0 ||
                (!sd_whole.empty() && mac_keys.count(sd_whole) > 0)) {
                is_sys_disk = true;
                break;
            }
        }
    }
#else
    auto normalizeLinuxDevToken = [](std::string s) -> std::string {
        s = trimAscii(s);
        while (s.size() > 1 && s.back() == '/') {
            s.pop_back();
        }
        return s;
    };
    auto extractLinuxWholeDiskKey = [](const std::string& leaf) -> std::string {
        if (leaf.empty() || leaf.rfind("fd", 0) == 0 || leaf.rfind("sr", 0) == 0) {
            return {};
        }
        auto stripTrailingDigits = [](const std::string& str, size_t& out_cut) -> bool {
            size_t i = str.size();
            while (i > 0 && std::isdigit(static_cast<unsigned char>(str[i - 1]))) --i;
            if (i == str.size() || i == 0) return false;
            out_cut = i;
            return true;
        };
        size_t cut = 0;
        if ((leaf.rfind("nvme", 0) == 0 || leaf.rfind("mmcblk", 0) == 0 ||
             leaf.rfind("loop", 0) == 0 || leaf.rfind("md", 0) == 0) &&
            stripTrailingDigits(leaf, cut) && cut > 1 && leaf[cut - 1] == 'p' &&
            std::isdigit(static_cast<unsigned char>(leaf[cut - 2]))) {
            return leaf.substr(0, cut - 1);
        }
        for (const char* pfx : {"sd", "hd", "vd", "xvd", "ubd"}) {
            const size_t plen = std::strlen(pfx);
            if (leaf.rfind(pfx, 0) == 0 && stripTrailingDigits(leaf, cut) && cut > plen) {
                bool all_alpha = true;
                for (size_t k = plen; k < cut; ++k) {
                    if (!std::islower(static_cast<unsigned char>(leaf[k]))) {
                        all_alpha = false;
                        break;
                    }
                }
                if (all_alpha) return leaf.substr(0, cut);
            }
        }
        return {};
    };
    std::set<std::string> lin_keys;
    auto registerLinuxCand = [&](const std::string& tok) {
        if (tok.empty()) return;
        lin_keys.insert(tok);
        const std::string leaf = pathToUtf8(u8Path(tok).filename());
        if (!leaf.empty()) {
            lin_keys.insert(leaf);
            lin_keys.insert("/dev/" + leaf);
            const std::string whole = extractLinuxWholeDiskKey(leaf);
            if (!whole.empty()) {
                lin_keys.insert(whole);
                lin_keys.insert("/dev/" + whole);
            }
        }
    };
    const std::string fdd_norm = normalizeLinuxDevToken(fdd_path);
    registerLinuxCand(fdd_norm);
    if (!fdd_norm.empty() && fdd_norm[0] == '/') {
        std::error_code ec_canon;
        const auto canon_p = std::filesystem::canonical(u8Path(fdd_norm), ec_canon);
        if (!ec_canon) {
            registerLinuxCand(normalizeLinuxDevToken(pathToUtf8(canon_p)));
        }
    }
    for (const auto& k : lin_keys) {
        if (sys_disks.count(k) > 0) {
            is_sys_disk = true;
            break;
        }
    }
    if (!is_sys_disk) {
        for (const auto& sd : sys_disks) {
            const std::string sd_norm = normalizeLinuxDevToken(sd);
            if (sd_norm.empty()) continue;
            const std::string sd_leaf = pathToUtf8(u8Path(sd_norm).filename());
            const std::string sd_whole = extractLinuxWholeDiskKey(sd_leaf);
            if (lin_keys.count(sd_norm) > 0 ||
                (!sd_leaf.empty() && lin_keys.count(sd_leaf) > 0) ||
                (!sd_whole.empty() && lin_keys.count(sd_whole) > 0)) {
                is_sys_disk = true;
                break;
            }
        }
    }
#endif
    if (is_sys_disk) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("安全ガード"),
            Raw2DDManager::I18nQt::trQ("システムディスク (%1) にはアクセスできません。").arg(QString::fromStdString(fdd_path))
        );
        return;
    }

    FddAutoMountGuard fdd_guard(fdd_path);

    uint64_t size_bytes = 0;
    auto unmountAndValidateFddMediaSize = [&]() -> bool {
        try {
            // OSが自動マウントしていた場合のみ安全にアンマウント（書き込みは一切行わない）
            DeviceIo::unmountDeviceOnly(fdd_path);
            size_bytes = DeviceIo::getDeviceSize(fdd_path);
        } catch (const std::exception& e) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("吸い出しエラー"),
                Raw2DDManager::I18nQt::trQ("実機FDDからのイメージ吸い出しに失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
            );
            return false;
        }
        if (size_bytes == 0) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("メディア未検出"),
                Raw2DDManager::I18nQt::trQ("実機FDD (%1) にフロッピーディスクが挿入されていないか、メディアを認識できません。\nディスクを挿入してから再度実行してください。")
                    .arg(QString::fromStdString(fdd_path))
            );
            return false;
        }
        if (size_bytes > MIN_USB_STORAGE_BYTES) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("安全ガード（対象外デバイス）"),
                Raw2DDManager::I18nQt::trQ("指定ドライブ (%1) の容量 (%2 Bytes) が 3MB を超えているため、\n実機FDDではないと判断して吸い出しを中止しました。")
                    .arg(QString::fromStdString(fdd_path))
                    .arg(QLocale().toString(static_cast<qulonglong>(size_bytes)))
            );
            return false;
        }
        return true;
    };

    if (!unmountAndValidateFddMediaSize()) {
        return;
    }

    QString default_name = QString("fdd_image_%1.img").arg(QString::fromStdString(currentFileTimestamp()));
    QString save_path = QFileDialog::getSaveFileName(
        this,
        Raw2DDManager::I18n::tr("実ドライブから生イメージを保存 (.img)"),
        resolveDefaultSaveFilePath(default_name),
        "Floppy Disk Image (*.img *.IMG);;All Files (*)"
    );
    if (save_path.isEmpty()) return;
    try {
        save_path = QString::fromStdString(normalizeAndValidateSavePath(save_path.toStdString(), ".img"));
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("保存エラー"), QString::fromUtf8(e.what()));
        return;
    }
    rememberFileDialogSelection(save_path, false);

    // 保存ダイアログ操作中のエクスプローラー再マウント解除、およびディスク抜去・別容量FDへの差し替えに伴う切り詰め防止のため最新容量を再検証
    if (!unmountAndValidateFddMediaSize()) {
        return;
    }

    const size_t chunk_size = 8192; // 512B / 1024B セクタ両対応（2HD/2DD/PC-98 全規格で割り切れる単位）
    auto prog = createProgressDialog(
        Raw2DDManager::I18n::tr("実機FDDイメージ吸い出し中"),
        Raw2DDManager::I18nQt::trQ("%1 (%2KB) から生セクタを読み取っています...")
            .arg(QString::fromStdString(fdd_path))
            .arg(static_cast<qulonglong>(size_bytes / 1024)),
        100
    );

    int rfd = -1;
    try {
        rfd = DeviceIo::openDeviceReadOnly(fdd_path);
        std::vector<uint8_t> raw_buf;
        raw_buf.reserve(static_cast<size_t>(size_bytes));
        std::vector<uint8_t> tmp(chunk_size);

        while (raw_buf.size() < size_bytes) {
            size_t remain = static_cast<size_t>(size_bytes) - raw_buf.size();
            size_t req = std::min(chunk_size, remain);
            size_t got = DeviceIo::readAt(rfd, static_cast<uint64_t>(raw_buf.size()), tmp.data(), req);
            if (got == 0) break;
            raw_buf.insert(raw_buf.end(), tmp.begin(), tmp.begin() + got);

            int pct = std::min(99, static_cast<int>((static_cast<double>(raw_buf.size()) / static_cast<double>(std::max<uint64_t>(1, size_bytes))) * 100.0));
            prog->setValue(pct);
            prog->setLabelText(
                Raw2DDManager::I18nQt::trQ("実機FDD生セクタ読み込み中... (%1 / %2 KB)")
                    .arg(static_cast<qulonglong>(raw_buf.size() / 1024))
                    .arg(static_cast<qulonglong>(size_bytes / 1024))
            );
            QApplication::processEvents();
        }
        DeviceIo::closeDevice(rfd);
        rfd = -1;

        if (raw_buf.empty()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("ディスクからデータを1バイトも読み取れませんでした。"));
        }
        if (raw_buf.size() < size_bytes) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ディスクの読み取りが途中で終了しました（読取: ") + std::to_string(raw_buf.size()) +
                Raw2DDManager::I18n::tr(" / 想定: ") + std::to_string(size_bytes) + Raw2DDManager::I18n::tr(" Bytes）。\nメディアの劣化・不良セクタ・ドライブ非対応フォーマットの可能性があります。")
            );
        }

        std::string save_std = save_path.toStdString();
        {
            const auto out_disp_p = u8Path(stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(save_std)));
            const auto out_p = toHostStreamOpenPath(out_disp_p);
            const auto out_parent_disp = out_disp_p.parent_path();
            bool link_err = false;
            bool parent_link_err = false;
            if (isBlockedHostLinkOrReparse(out_disp_p, &link_err) || link_err ||
                (!out_parent_disp.empty() &&
                 (isBlockedHostLinkOrReparse(out_parent_disp, &parent_link_err) || parent_link_err))) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("保存先ファイルを作成できません: ") + save_std);
            }
            std::ofstream out_f(out_p, std::ios::binary | std::ios::trunc);
            if (!out_f.is_open() || !out_f) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("保存先ファイルを作成できません: ") + save_std);
            }
            out_f.write(reinterpret_cast<const char*>(raw_buf.data()), static_cast<std::streamsize>(raw_buf.size()));
            out_f.flush();
            const bool stream_ok = static_cast<bool>(out_f);
            out_f.close();
            if (!stream_ok || out_f.fail()) {
                std::error_code ec_rm;
                std::filesystem::remove(out_p, ec_rm);
                throw std::runtime_error(Raw2DDManager::I18n::tr("イメージファイルの書き込みに失敗しました: ") + save_std);
            }
        }

        chownPathToSudoUser(save_std);

        prog->setValue(100);
        QApplication::processEvents();
        prog->close();
        prog.reset();

        const std::string dumped_mode = detectBlockMode(raw_buf);
        std::string mode_disp = formatModeToDisplay(dumped_mode);
        std::string vol_lbl = getVolumeLabelFromBytes(raw_buf);
        qulonglong size_kb = static_cast<qulonglong>(raw_buf.size() / 1024);
        QString over_note;
        if (raw_buf.size() <= SLOT_DATA_MAX_SIZE) {
            over_note = Raw2DDManager::I18n::tr("\n※「📂 仮想FD編集モード」の「💿 イメージ焼付」またはドラッグ＆ドロップでそのまま取り込めます。");
        } else if (raw_buf.size() <= MAX_CONVERTIBLE_2HD_IMAGE_BYTES && is2hdBlockMode(dumped_mode)) {
            over_note = Raw2DDManager::I18n::tr("\n※720KB 超のイメージですが、使用容量および使用セクタ位置が 2DD 領域未満で特殊後半IPLを持たない標準FAT12であれば「💿 イメージ焼付」、ドラッグ＆ドロップ、または「復元（上書き／挿入）」での個別イメージ取り込み時に 2DD へ自動変換できます。");
        } else {
            over_note = Raw2DDManager::I18n::tr("\n※2DD スロット上限（720KB）を超え、2HD 自動変換の対象外（1,440KB 超または対象外規格）のため、2DD 仮想FDスロットへは取り込めません（外部保存のみ完了）。");
        }

        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("実機FDDイメージ吸い出し完了"),
            Raw2DDManager::I18nQt::trQ("実機FDD (%1) から生イメージを保存しました。\n\n保存先: %2\nサイズ: %3 KB (%4 Bytes)\n判定形式: %5\nボリュームラベル: %6%7")
                .arg(QString::fromStdString(fdd_path))
                .arg(save_path)
                .arg(size_kb)
                .arg(QLocale().toString(static_cast<qulonglong>(raw_buf.size())))
                .arg(QString::fromStdString(mode_disp))
                .arg(QString::fromStdString(vol_lbl))
                .arg(over_note)
        );
        statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("実機FDD (%1) から %2 (%3KB / %4) を吸い出しました。")
                .arg(QString::fromStdString(fdd_path))
                .arg(QString::fromStdString(pathToUtf8(u8Path(save_std).filename())))
                .arg(size_kb)
                .arg(QString::fromStdString(mode_disp))
        );
    } catch (const std::exception& e) {
        if (rfd >= 0) DeviceIo::closeDevice(rfd);
        if (prog) {
            prog->close();
            prog.reset();
        }
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("吸い出しエラー"),
            Raw2DDManager::I18nQt::trQ("実機FDDからのイメージ吸い出しに失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
    if (prog) prog.reset();
}

// ============================================================================
// 復元機能（.abe アーカイブ展開 / .img・FDイメージ個別・複数ファイル復元）
// ============================================================================
std::pair<std::string, std::vector<std::pair<int, std::vector<uint8_t>>>>
MainWindow::extractSlotImagesFromAbe(const std::string& abe_path) {
    const std::string abe_fname = pathToUtf8(u8Path(abe_path).filename());
    if (isRejectedArchiveExtension(abe_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: ") +
            abe_fname
        );
    }
    if (isUnsupported2hdAbaExtension(abe_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("2HD 用の全ブロック一括アーカイブ (.aba) は 2DD 版では使用できません（.abe を指定してください）: ") +
            abe_fname
        );
    }
    if (!isAbeExtension(abe_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("フルバックアップ復元では .abe ファイルのみ受け付けます: ") +
            abe_fname
        );
    }

    ZipReader zr(abe_path);
    auto padTrim = [](std::vector<uint8_t> raw) {
        return validateAndNormalize2ddSlotBytes(raw);
    };
    auto parseManifestSlotIndex = [](const QJsonValue& val) -> int {
        if (!val.isDouble()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json 内のスロット番号が不正または範囲外です（0〜999 以外、または破損アーカイブ）。"));
        }
        const double d = val.toDouble(-1.0);
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 || d >= static_cast<double>(MAX_BLOCKS_LIMIT)) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json 内のスロット番号が不正または範囲外です（0〜999 以外、または破損アーカイブ）。"));
        }
        return static_cast<int>(d);
    };

    std::string manifest_entry_name;
    if (zr.contains("manifest.json")) {
        manifest_entry_name = "manifest.json";
    } else {
        for (const auto& entry_name : zr.namelist()) {
            if (toLowerAscii(entry_name) == "manifest.json") {
                manifest_entry_name = entry_name;
                break;
            }
        }
    }

    if (manifest_entry_name.empty()) {
        throw std::runtime_error(
            abe_fname + Raw2DDManager::I18n::tr(" 内に manifest.json が存在しません（有効な 2DD 用 .abe バックアップではありません）。")
        );
    }

    auto mf_bytes = zr.read(manifest_entry_name);
    QByteArray qb(reinterpret_cast<const char*>(mf_bytes.data()), static_cast<int>(mf_bytes.size()));
    QJsonParseError parse_err{};
    QJsonDocument doc = QJsonDocument::fromJson(qb, &parse_err);
    if (parse_err.error != QJsonParseError::NoError || !doc.isObject()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
    }
    QJsonObject obj = doc.object();
    if (!obj.contains("target_density")) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("manifest.json に 2DD 識別情報 (target_density: '2DD') がありません（2HD用 .aba アーカイブの可能性があります）。")
        );
    }
    if (!obj.value("target_density").isString()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
    }
    const std::string td = obj.value("target_density").toString().toStdString();
    if (td == "2HD") {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("2HD 用の全ブロックバックアップ（target_density: '2HD'）は 2DD 版では使用できません。")
        );
    }
    if (td != "2DD") {
        throw std::runtime_error(Raw2DDManager::I18n::tr("未対応または破損した manifest.json のバックアップ種別です: ") + td);
    }

    if (!obj.value("backup_type").isString()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
    }
    auto readVerifiedManifestSlotEntry = [&](const std::string& entry_name) -> std::vector<uint8_t> {
        if (entry_name.empty() || entry_name.back() == '/' || entry_name.back() == '\\' ||
            !zr.contains(entry_name)) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("バックアップの manifest.json が参照するスロットイメージが見つかりません: ") + entry_name
            );
        }
        if (Fat12TreeWidget::isArchiveMetadataEntryPath(entry_name)) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("バックアップの manifest.json がOSメタデータファイルを参照しているため読み込めません: ") + entry_name
            );
        }
        auto raw_s = zr.read(entry_name);
        if (raw_s.size() >= 4 &&
            raw_s[0] == 0x00u && raw_s[1] == 0x05u && raw_s[2] == 0x16u && raw_s[3] == 0x07u) {
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("macOS AppleDouble メタデータファイル (._* / リソースフォーク) はディスクイメージとして読み込めません: ") +
                entry_name
            );
        }
        if (hasExtension(entry_name, supportedHfeExts())) {
            raw_s = HfeEngine::decodeHfeToRawBytes(raw_s);
        }
        return padTrim(std::move(raw_s));
    };

    std::string btype = obj.value("backup_type").toString().toStdString();
    if (btype == "SINGLE_SLOT") {
        if (!obj.value("file").isString()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
        }
        std::string img_name = obj.value("file").toString().toStdString();
        int orig_idx = obj.contains("original_index")
            ? parseManifestSlotIndex(obj.value("original_index"))
            : 0;
        return {btype, {{orig_idx, readVerifiedManifestSlotEntry(img_name)}}};
    }
    if (btype == "EDIT_DATA" || btype == "DRIVE_DATA") {
        if (!obj.value("slots").isArray()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
        }
        std::vector<std::pair<int, std::vector<uint8_t>>> out_list;
        std::set<int> seen_indices;
        for (const QJsonValue& v : obj.value("slots").toArray()) {
            if (!v.isObject()) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
            }
            QJsonObject s_obj = v.toObject();
            const int slot_idx = parseManifestSlotIndex(s_obj.value("index"));
            if (!seen_indices.insert(slot_idx).second) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json 内に重複したスロット番号が含まれています。"));
            }
            if (!s_obj.value("file").isString()) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("バックアップの manifest.json が破損しています。"));
            }
            std::string f_name = s_obj.value("file").toString().toStdString();
            out_list.emplace_back(slot_idx, readVerifiedManifestSlotEntry(f_name));
        }
        if (out_list.empty()) {
            throw std::runtime_error(abe_fname + Raw2DDManager::I18n::tr(" 内に有効なディスクイメージが含まれていません。"));
        }
        std::sort(out_list.begin(), out_list.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        return {btype, std::move(out_list)};
    }
    throw std::runtime_error(Raw2DDManager::I18n::tr("未対応または破損した manifest.json のバックアップ種別です: ") + btype);
}

void MainWindow::actionRestoreSlotFiles(std::optional<int> default_start_slot, const std::string& fixed_mode) {
    QString mode_label = (fixed_mode == "OVERWRITE") ? Raw2DDManager::I18n::tr("上書き") : Raw2DDManager::I18n::tr("挿入");
    QStringList file_paths = QFileDialog::getOpenFileNames(
        this,
        Raw2DDManager::I18nQt::trQ("復元（%1）するファイルを選択 (.abe / .img / .ima / .hdm / .2dd / .bin / .hfe)").arg(mode_label),
        resolveDefaultFileDialogDir(false),
        "Backup & Disk Images (*.abe *.img *.ima *.hdm *.2dd *.bin *.hfe *.ABE *.IMG *.IMA *.HDM *.2DD *.BIN *.HFE);;All Files (*)"
    );
    if (file_paths.isEmpty()) return;
    rememberFileDialogSelection(file_paths.first(), false);

    {
        QStringList filtered_paths;
        for (const QString& qp : file_paths) {
            const std::string fpath_utf8 = qp.toStdString();
            if (Fat12TreeWidget::isHostOsMetadataPath(fpath_utf8)) continue;
            filtered_paths.push_back(qp);
        }
        file_paths = std::move(filtered_paths);
    }
    if (file_paths.isEmpty()) return;

    // 最優先：拒否対象拡張子および未対応拡張子の検査
    for (const QString& qp : file_paths) {
        std::string fpath = qp.toStdString();
        std::string fname = pathToUtf8(u8Path(fpath).filename());
        if (isRejectedArchiveExtension(fpath)) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（汎用圧縮アーカイブ拒否）"),
                Raw2DDManager::I18nQt::trQ("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: %1\n\n復元には .abe または対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
        if (isUnsupported2hdAbaExtension(fpath)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（2HD用 .aba 非対応）"),
                Raw2DDManager::I18nQt::trQ("%1 は 2HD 用の全ブロック一括アーカイブ (.aba) のため、2DD 版では使用できません。\n2DD 版のフルバックアップには .abe（All Block Early）ファイルを指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
        if (!isAbeExtension(fpath) && !hasExtension(fpath, supportedAllImgExts())) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル"),
                Raw2DDManager::I18nQt::trQ("未対応のファイル形式です: %1\n\n復元には .abe または対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
    }

    std::vector<std::vector<uint8_t>> incoming_images;
    try {
        for (const QString& qp : file_paths) {
            std::string fpath = qp.toStdString();
            if (isAbeExtension(fpath)) {
                auto [_, pairs] = extractSlotImagesFromAbe(fpath);
                (void)_;
                for (auto& [idx_unused, raw] : pairs) {
                    (void)idx_unused;
                    incoming_images.push_back(std::move(raw));
                }
            } else {
                auto [padded, _] = HfeEngine::loadDiskImageFileToSlotBytes(fpath);
                (void)_;
                incoming_images.push_back(std::move(padded));
            }
        }
    } catch (const std::exception& e) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("ファイル読込エラー"),
            Raw2DDManager::I18nQt::trQ("復元対象ファイルの読み込みに失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
        return;
    }

    if (incoming_images.empty()) return;

    int default_slot = 0;
    if (default_start_slot.has_value()) {
        default_slot = *default_start_slot;
    } else {
        auto selected = tree_vfd->selectedItems();
        default_slot = !selected.isEmpty()
            ? selected.first()->data(0, Qt::UserRole).toInt()
            : static_cast<int>(vfd_blocks.size());
    }
    const std::string edit_drive = !connected_drive_path.empty()
        ? connected_drive_path
        : combo_drives->currentData().toString().toStdString();
    int max_drive_slots = resolveMaxBlocksForDrivePath(edit_drive, drive_sizes);

    SlotRestoreOptionDialog opt_dlg(
        this,
        static_cast<int>(incoming_images.size()),
        default_slot,
        max_drive_slots,
        fixed_mode
    );
    if (opt_dlg.exec() != QDialog::Accepted) return;

    auto [start_slot, place_mode] = opt_dlg.getValues();
    int num_files = static_cast<int>(incoming_images.size());
    bool is_acc = isAccuracyCommitSelected();

    if (place_mode == "OVERWRITE") {
        int final_total = std::max(static_cast<int>(vfd_blocks.size()), start_slot + num_files);
        if (!validateBlockCapacity(final_total)) {
            return;
        }

        bool has_existing = false;
        for (int k = 0; k < num_files; ++k) {
            size_t idx = static_cast<size_t>(start_slot + k);
            if (idx < vfd_blocks.size() && vfd_blocks[idx] != nullptr) {
                has_existing = true;
                break;
            }
        }
        if (has_existing && !suppress_confirm_flags["restore_overwrite"]) {
            std::string est_text = formatDurationText(estimateWriteSeconds(num_files, is_acc));
            QMessageBox msg(this);
            msg.setIcon(QMessageBox::Question);
            msg.setWindowTitle(Raw2DDManager::I18n::tr("既存スロットの上書き確認"));
            msg.setText(QString(
                Raw2DDManager::I18n::tr("指定した配置先スロット（000〜999）に既存データがあります。\n上書きすると元のデータは消去されます。\n※対象 %1 ブロック分の書き込みが反映時に行われるため処理時間がかかり、対象数が多い場合は動作速度も低下します（反映目安: %2）。\n実行しますか？")
            ).arg(num_files).arg(QString::fromStdString(est_text)));
            auto* chk = new QCheckBox(Raw2DDManager::I18n::tr("今後この操作では確認ダイアログを表示しない"), &msg);
            msg.setCheckBox(chk);
            QPushButton* btn_exec = msg.addButton(Raw2DDManager::I18n::tr("実行"), QMessageBox::AcceptRole);
            QPushButton* btn_cancel = msg.addButton(Raw2DDManager::I18n::tr("中止"), QMessageBox::RejectRole);
            msg.setDefaultButton(btn_cancel);
            msg.exec();
            if (msg.clickedButton() != btn_exec) return;
            if (chk->isChecked()) suppress_confirm_flags["restore_overwrite"] = true;
        }

        recordState();
        if (static_cast<size_t>(final_total) > vfd_blocks.size()) {
            vfd_blocks.resize(static_cast<size_t>(final_total));
        }
        for (int k = 0; k < num_files; ++k) {
            int dest_idx = start_slot + k;
            vfd_blocks[static_cast<size_t>(dest_idx)] = std::make_unique<std::vector<uint8_t>>(
                applySlotPlacementRules(incoming_images[static_cast<size_t>(k)], dest_idx)
            );
        }
    } else {
        bool has_trailing_existing = false;
        int trailing_cnt = 0;
        for (size_t i = static_cast<size_t>(start_slot); i < vfd_blocks.size(); ++i) {
            if (vfd_blocks[i] != nullptr) {
                has_trailing_existing = true;
                ++trailing_cnt;
            }
        }

        std::string chosen_insert_action = "SLIDE";
        if (has_trailing_existing && !suppress_confirm_flags["restore_insert"]) {
            std::string slide_est = formatDurationText(estimateWriteSeconds(trailing_cnt + num_files, is_acc));
            QMessageBox msg(this);
            msg.setIcon(QMessageBox::Question);
            msg.setWindowTitle(Raw2DDManager::I18n::tr("既存データの扱いを選択"));
            msg.setText(QString(
                Raw2DDManager::I18n::tr("挿入位置以降に既存データがあります。どのように処理しますか？\n・後方へスライド：後続スロットを後ろへずらして空きを作ります（移動・反映書き込みの対象が増えるため処理時間がかかり、データ量に応じて速度が低下します／反映目安: %1）。\n・上書き：指定位置から順に既存スロットを上書きします。\n・中止：処理をキャンセルします。")
            ).arg(QString::fromStdString(slide_est)));
            auto* chk = new QCheckBox(Raw2DDManager::I18n::tr("今後この操作では確認ダイアログを表示しない"), &msg);
            msg.setCheckBox(chk);
            QPushButton* btn_slide = msg.addButton(Raw2DDManager::I18n::tr("後方へスライド"), QMessageBox::AcceptRole);
            QPushButton* btn_overwrite = msg.addButton(Raw2DDManager::I18n::tr("上書き"), QMessageBox::ActionRole);
            QPushButton* btn_cancel = msg.addButton(Raw2DDManager::I18n::tr("中止"), QMessageBox::RejectRole);
            msg.setDefaultButton(btn_cancel);
            msg.exec();
            QAbstractButton* clicked = msg.clickedButton();
            if (clicked == btn_slide) chosen_insert_action = "SLIDE";
            else if (clicked == btn_overwrite) chosen_insert_action = "OVERWRITE";
            else return;
            if (chk->isChecked()) suppress_confirm_flags["restore_insert"] = true;
        }

        if (chosen_insert_action == "SLIDE") {
            int final_total = std::max(static_cast<int>(vfd_blocks.size()) + num_files, start_slot + num_files);
            if (!validateBlockCapacity(final_total)) {
                return;
            }
            recordState();
            if (static_cast<size_t>(start_slot) > vfd_blocks.size()) {
                vfd_blocks.resize(static_cast<size_t>(start_slot));
            }
            std::vector<SlotBlockPtr> inserted_blocks;
            inserted_blocks.reserve(static_cast<size_t>(num_files));
            for (int k = 0; k < num_files; ++k) {
                inserted_blocks.push_back(std::make_unique<std::vector<uint8_t>>(
                    applySlotPlacementRules(incoming_images[static_cast<size_t>(k)], start_slot + k)
                ));
            }
            vfd_blocks.insert(
                vfd_blocks.begin() + start_slot,
                std::make_move_iterator(inserted_blocks.begin()),
                std::make_move_iterator(inserted_blocks.end())
            );
            for (size_t s_i = static_cast<size_t>(start_slot); s_i < vfd_blocks.size(); ++s_i) {
                if (vfd_blocks[s_i] != nullptr) {
                    *vfd_blocks[s_i] = applySlotPlacementRules(*vfd_blocks[s_i], static_cast<int>(s_i));
                }
            }
        } else {
            int final_total = std::max(static_cast<int>(vfd_blocks.size()), start_slot + num_files);
            if (!validateBlockCapacity(final_total)) {
                return;
            }
            recordState();
            if (static_cast<size_t>(final_total) > vfd_blocks.size()) {
                vfd_blocks.resize(static_cast<size_t>(final_total));
            }
            for (int k = 0; k < num_files; ++k) {
                int dest_idx = start_slot + k;
                vfd_blocks[static_cast<size_t>(dest_idx)] = std::make_unique<std::vector<uint8_t>>(
                    applySlotPlacementRules(incoming_images[static_cast<size_t>(k)], dest_idx)
                );
            }
        }
    }

    current_vfd_index = start_slot;
    std::vector<int> reselect;
    for (int k = 0; k < num_files; ++k) reselect.push_back(start_slot + k);
    refreshVfdTreeView(reselect);
    refreshRestorePreviewList();
    tabs->setCurrentWidget(tab_edit);
    statusBar()->showMessage(
        Raw2DDManager::I18nQt::trQ("スロット %1〜%2 に %3 件の復元（%4）を配置しました。[保留中]")
            .arg(start_slot, 3, 10, QChar('0'))
            .arg(start_slot + num_files - 1, 3, 10, QChar('0'))
            .arg(num_files)
            .arg(mode_label)
    );
}

// ============================================================================
// 左・右ツリー同期およびファイル追加
// ============================================================================
void MainWindow::refreshVfdTreeView(const std::vector<int>& reselect_indices) {
    tree_vfd->clear();
    std::string filter_mode = combo_slot_filter->currentData().toString().toStdString();
    if (filter_mode.empty()) filter_mode = "FORMATTED";

    const std::string edit_drive = !connected_drive_path.empty()
        ? connected_drive_path
        : combo_drives->currentData().toString().toStdString();
    int max_slots = resolveMaxBlocksForDrivePath(edit_drive, drive_sizes);
    if (max_slots <= 0) max_slots = static_cast<int>(vfd_blocks.size());

    std::set<int> reselect_set(reselect_indices.begin(), reselect_indices.end());
    std::vector<QTreeWidgetItem*> items_to_select;

    if (filter_mode == "FORMATTED") {
        for (size_t idx = 0; idx < vfd_blocks.size(); ++idx) {
            if (vfd_blocks[idx] == nullptr) continue;
            std::string label = getVolumeLabelFromBytes(*vfd_blocks[idx]);
            std::string fmt_disp = formatModeToDisplay(detectBlockMode(*vfd_blocks[idx]));
            auto* item = new QTreeWidgetItem({
                Raw2DDManager::I18nQt::trQ("仮想FD %1").arg(static_cast<int>(idx), 3, 10, QChar('0')),
                QString::fromStdString(label),
                QString::fromStdString(fmt_disp)
            });
            item->setData(0, Qt::UserRole, static_cast<int>(idx));
            tree_vfd->addTopLevelItem(item);
            if (reselect_set.count(static_cast<int>(idx)) > 0) {
                items_to_select.push_back(item);
            }
        }
    } else {
        for (int idx = 0; idx < max_slots; ++idx) {
            const std::vector<uint8_t>* blk =
                (static_cast<size_t>(idx) < vfd_blocks.size() && vfd_blocks[static_cast<size_t>(idx)] != nullptr)
                    ? vfd_blocks[static_cast<size_t>(idx)].get()
                    : nullptr;
            if (!blk) {
                auto* item = new QTreeWidgetItem({
                    Raw2DDManager::I18nQt::trQ("仮想FD %1").arg(idx, 3, 10, QChar('0')),
                    "----",
                    Raw2DDManager::I18n::tr("未フォーマット")
                });
                item->setData(0, Qt::UserRole, idx);
                for (int col = 0; col < 3; ++col) item->setForeground(col, QColor("#888888"));
                tree_vfd->addTopLevelItem(item);
                if (reselect_set.count(idx) > 0) items_to_select.push_back(item);
            } else if (filter_mode == "ALL") {
                std::string label = getVolumeLabelFromBytes(*blk);
                std::string fmt_disp = formatModeToDisplay(detectBlockMode(*blk));
                auto* item = new QTreeWidgetItem({
                    Raw2DDManager::I18nQt::trQ("仮想FD %1").arg(idx, 3, 10, QChar('0')),
                    QString::fromStdString(label),
                    QString::fromStdString(fmt_disp)
                });
                item->setData(0, Qt::UserRole, idx);
                tree_vfd->addTopLevelItem(item);
                if (reselect_set.count(idx) > 0) items_to_select.push_back(item);
            }
        }
    }

    if (!items_to_select.empty()) {
        for (QTreeWidgetItem* item : items_to_select) item->setSelected(true);
        tree_vfd->scrollToItem(items_to_select.front());
    }

    if (current_vfd_index.has_value() &&
        *current_vfd_index >= 0 &&
        static_cast<size_t>(*current_vfd_index) < vfd_blocks.size() &&
        vfd_blocks[static_cast<size_t>(*current_vfd_index)] != nullptr) {
        syncActiveVfdToBrowser(*current_vfd_index);
    } else {
        if (tree_fat) {
            tree_fat->clearFatContents();
        }
        if (lbl_current_vfd) {
            lbl_current_vfd->setText(Raw2DDManager::I18n::tr("選択中の仮想FD: なし (左のリストをダブルクリックで展開)"));
        }
        syncEditHeaderHeights();
        if (btn_add_files) {
            btn_add_files->setEnabled(false);
        }
        current_vfd_index.reset();
    }

    updateMoveButtons();
}

void MainWindow::syncActiveVfdToBrowser(int idx) {
    auto resetBrowserToUnavailable = [&]() {
        if (tree_fat) {
            tree_fat->clearFatContents();
        }
        if (btn_add_files) {
            btn_add_files->setEnabled(false);
        }
        syncEditHeaderHeights();
    };

    if (idx < 0 || static_cast<size_t>(idx) >= vfd_blocks.size() || vfd_blocks[static_cast<size_t>(idx)] == nullptr) {
        current_vfd_index.reset();
        if (lbl_current_vfd) {
            lbl_current_vfd->setText(Raw2DDManager::I18n::tr("選択中の仮想FD: なし (左のリストをダブルクリックで展開)"));
        }
        resetBrowserToUnavailable();
        return;
    }

    current_vfd_index = idx;
    const auto& block_bytes = *vfd_blocks[static_cast<size_t>(idx)];

    std::string label = getVolumeLabelFromBytes(block_bytes);
    std::string fmt_disp = formatModeToDisplay(detectBlockMode(block_bytes));
    if (lbl_current_vfd) {
        lbl_current_vfd->setText(
            Raw2DDManager::I18nQt::trQ("展開中: 仮想FD %1 [%2 / ラベル: %3]")
                .arg(idx, 3, 10, QChar('0'))
                .arg(QString::fromStdString(fmt_disp))
                .arg(QString::fromStdString(label))
        );
    }

    if (block_bytes.size() < 512) {
        resetBrowserToUnavailable();
        return;
    }

    const bool is_editable = tree_fat ? tree_fat->loadFatContentsFromBytes(block_bytes) : false;
    if (btn_add_files) {
        btn_add_files->setEnabled(is_editable);
    }
    syncEditHeaderHeights();
}

void MainWindow::openVfdItem(QTreeWidgetItem* item, int column) {
    (void)column;
    if (!item) return;
    int idx = item->data(0, Qt::UserRole).toInt();
    bool is_formatted = (idx >= 0 && static_cast<size_t>(idx) < vfd_blocks.size() &&
                         vfd_blocks[static_cast<size_t>(idx)] != nullptr);
    if (!is_formatted) {
        try {
            validateAsciiVolumeLabelInput(edit_vol_label->text().toStdString());
        } catch (const std::exception& e) {
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
            return;
        }
        std::string fmt_disp = formatModeToDisplay(getSelectedFormatMode());
        int ret = QMessageBox::question(
            this,
            Raw2DDManager::I18n::tr("未フォーマットスロットの初期化"),
            Raw2DDManager::I18nQt::trQ("仮想FD %1 は未フォーマットの空きスロットです。\n現在選択中の規格（%2）で初期化して展開しますか？")
                .arg(idx, 3, 10, QChar('0'))
                .arg(QString::fromStdString(fmt_disp)),
            QMessageBox::Yes | QMessageBox::No
        );
        if (ret == QMessageBox::Yes) {
            actionClearBlocks();
        }
        return;
    }
    syncActiveVfdToBrowser(idx);
}

const std::vector<uint8_t>* MainWindow::activeSlotBytes() const {
    if (!current_vfd_index.has_value()) {
        return nullptr;
    }
    const int idx = *current_vfd_index;
    if (idx < 0 || static_cast<size_t>(idx) >= vfd_blocks.size() ||
        vfd_blocks[static_cast<size_t>(idx)] == nullptr) {
        return nullptr;
    }
    return vfd_blocks[static_cast<size_t>(idx)].get();
}

bool MainWindow::commitActiveSlotBytes(int expected_slot_idx, const std::vector<uint8_t>& raw_bytes, bool record_undo) {
    if (!current_vfd_index.has_value() ||
        *current_vfd_index != expected_slot_idx ||
        expected_slot_idx < 0 ||
        static_cast<size_t>(expected_slot_idx) >= vfd_blocks.size() ||
        vfd_blocks[static_cast<size_t>(expected_slot_idx)] == nullptr) {
        return false;
    }
    if (raw_bytes.size() < 512 || raw_bytes.size() > SLOT_DATA_MAX_SIZE || !isGenericFat12Block(raw_bytes)) {
        return false;
    }

    std::vector<uint8_t> normalized;
    try {
        auto fat_chk = PureFat12Image::fromBytes(raw_bytes, SLOT_DATA_MAX_SIZE);
        (void)fat_chk->listDirEntries(0);
        normalized = validateAndNormalize2ddSlotBytes(raw_bytes);
    } catch (...) {
        return false;
    }

    std::vector<uint8_t> placed = applySlotPlacementRules(normalized, expected_slot_idx);
    if (record_undo) {
        recordState();
    }
    vfd_blocks[static_cast<size_t>(expected_slot_idx)] =
        std::make_unique<std::vector<uint8_t>>(std::move(placed));

    if (tree_vfd) {
        QTreeWidgetItem* root = tree_vfd->invisibleRootItem();
        for (int i = 0; i < root->childCount(); ++i) {
            QTreeWidgetItem* it = root->child(i);
            if (it->data(0, Qt::UserRole).toInt() == expected_slot_idx) {
                it->setText(1, QString::fromStdString(getVolumeLabelFromBytes(*vfd_blocks[static_cast<size_t>(expected_slot_idx)])));
                it->setText(2, QString::fromStdString(formatModeToDisplay(detectBlockMode(*vfd_blocks[static_cast<size_t>(expected_slot_idx)]))));
                break;
            }
        }
    }
    syncActiveVfdToBrowser(expected_slot_idx);
    return true;
}

void MainWindow::actionAddFilesViaDialog() {
    if (!current_vfd_index.has_value() || !activeSlotBytes() || !tree_fat || !tree_fat->isEditableFat()) return;
    const int active_idx = *current_vfd_index;

    QStringList file_paths = QFileDialog::getOpenFileNames(
        this,
        Raw2DDManager::I18n::tr("追加するファイルを選択"),
        resolveDefaultFileDialogDir(false),
        "All Files (*)"
    );
    if (file_paths.isEmpty()) return;
    rememberFileDialogSelection(file_paths.first(), false);

    const auto* slot_bytes = activeSlotBytes();
    if (!current_vfd_index.has_value() || *current_vfd_index != active_idx ||
        !slot_bytes || !tree_fat || !tree_fat->isEditableFat()) {
        return;
    }

    std::vector<std::string> skipped_paths;
    int added_count = 0;
    bool cancelled = false;

    try {
        auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        for (const QString& qp : file_paths) {
            const std::string fpath_utf8 = qp.toStdString();
            const std::string clean_str = stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(fpath_utf8));
            const std::string basename = pathToUtf8(u8Path(clean_str).filename());
            if (basename.empty() ||
                Fat12TreeWidget::isHostOsMetadataName(basename) ||
                Fat12TreeWidget::isHostOsMetadataPath(clean_str)) {
                continue;
            }
            bool link_err = false;
            if (isBlockedHostLinkOrReparse(u8Path(clean_str), &link_err) || link_err) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + fpath_utf8);
            }
            auto [c, s, abort] = tree_fat->recursiveImportPure(fpath_utf8, "/", *fat_img);
            added_count += c;
            skipped_paths.insert(skipped_paths.end(), s.begin(), s.end());
            if (abort) {
                cancelled = true;
                break;
            }
        }
        if (added_count > 0) {
            if (!commitActiveSlotBytes(active_idx, fat_img->buffer(), true)) {
                syncActiveVfdToBrowser(active_idx);
                return;
            }
        } else {
            syncActiveVfdToBrowser(active_idx);
        }

        if (!skipped_paths.empty()) {
            QString list_txt;
            for (size_t i = 0; i < std::min<size_t>(skipped_paths.size(), 10); ++i) {
                if (i > 0) list_txt += "\n";
                list_txt += QString::fromStdString(skipped_paths[i]);
            }
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("MS-DOS パス長制限によるスキップ"),
                Raw2DDManager::I18nQt::trQ("MS-DOSのパス最大長を超過したため一部スキップしました:\n%1").arg(list_txt)
            );
        }

        if (cancelled && added_count == 0) {
            statusBar()->showMessage(Raw2DDManager::I18n::tr("同名ファイルの衝突により追加を中止しました。"));
        } else if (cancelled) {
            statusBar()->showMessage(Raw2DDManager::I18nQt::trQ("%1 個のアイテムを追加後、途中で中止しました。[保留中]").arg(added_count));
        } else if (added_count > 0) {
            statusBar()->showMessage(Raw2DDManager::I18nQt::trQ("%1 個のアイテムを仮想FD内に追加しました。[保留中]").arg(added_count));
        }
    } catch (const std::exception& e) {
        if (current_vfd_index.has_value() &&
            *current_vfd_index >= 0 &&
            static_cast<size_t>(*current_vfd_index) < vfd_blocks.size() &&
            vfd_blocks[static_cast<size_t>(*current_vfd_index)] != nullptr) {
            syncActiveVfdToBrowser(*current_vfd_index);
        } else {
            if (tree_fat) tree_fat->clearFatContents();
            if (btn_add_files) btn_add_files->setEnabled(false);
        }
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("ファイル追加エラー"), QString::fromUtf8(e.what()));
    }
}

} // namespace Raw2DDManager
