#include "I18nQt.h"
#include "Utils.h"

#include <QAbstractButton>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QSettings>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTreeWidget>
#include <QVariant>

#include <atomic>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#endif

#ifdef __APPLE__
#include <sys/param.h>
#include <sys/mount.h>
#elif !defined(_WIN32)
#include <sys/statvfs.h>
#endif

namespace Raw2HDManager {

namespace {
std::atomic<bool> g_notifiedReadOnly{false};
std::atomic<bool> g_sessionTermsAccepted{false};

#ifdef _WIN32
#ifndef FILE_ADD_FILE
#define FILE_ADD_FILE 0x0002
#endif
#ifndef FILE_WRITE_DATA
#define FILE_WRITE_DATA 0x0002
#endif
#ifndef FILE_READ_ATTRIBUTES
#define FILE_READ_ATTRIBUTES 0x0080
#endif
#ifndef FILE_READ_ONLY_VOLUME
#define FILE_READ_ONLY_VOLUME 0x00080000
#endif

bool sameWinFileHandleIdentity(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) noexcept {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh &&
           a.nFileIndexLow == b.nFileIndexLow;
}

bool verifyWinPortableIniAccessZeroTrace(const std::wstring& ini_w, DWORD desired_access, uint32_t forbidden_attrs) noexcept {
    HANDLE hDirect = ::CreateFileW(
        ini_w.c_str(),
        desired_access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (hDirect != INVALID_HANDLE_VALUE) {
        const bool ok = isAllowedWinOpenHandleZeroTrace(hDirect, forbidden_attrs, false);
        ::CloseHandle(hDirect);
        return ok;
    }

    // クラウド同期済みローカル実体ファイルや WOF 透過圧縮ファイル等で FILE_FLAG_OPEN_REPARSE_POINT 付きの
    // データアクセス権オープンがフィルタ側に拒否された場合のみ、先にリパース非追従ハンドルでタグ・実体・FileID を検証する
    HANDLE hInspect = ::CreateFileW(
        ini_w.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (hInspect == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION bhfi_inspect{};
    const bool inspect_ok =
        isAllowedWinOpenHandleZeroTrace(hInspect, forbidden_attrs, false) &&
        (::GetFileInformationByHandle(hInspect, &bhfi_inspect) != 0) &&
        ((bhfi_inspect.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
    ::CloseHandle(hInspect);
    if (!inspect_ok) {
        return false;
    }

    HANDLE hFiltered = ::CreateFileW(
        ini_w.c_str(),
        desired_access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr
    );
    if (hFiltered == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION bhfi_filtered{};
    const bool filtered_ok =
        (::GetFileType(hFiltered) == FILE_TYPE_DISK) &&
        (::GetFileInformationByHandle(hFiltered, &bhfi_filtered) != 0) &&
        sameWinFileHandleIdentity(bhfi_inspect, bhfi_filtered) &&
        ((bhfi_filtered.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | forbidden_attrs)) == 0) &&
        !hasWinUnhydratedOrRecallAttributes(static_cast<uint32_t>(bhfi_filtered.dwFileAttributes), 0);
    ::CloseHandle(hFiltered);
    return filtered_ok;
}

bool tryOpenWinDirectoryWriteAccessZeroTrace(
    const std::wstring& dir_w,
    DWORD desired_access,
    DWORD& out_last_err
) noexcept {
    out_last_err = ERROR_SUCCESS;
    constexpr DWORD kDirOpenFlags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE hDirect = ::CreateFileW(
        dir_w.c_str(),
        desired_access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        kDirOpenFlags,
        nullptr
    );
    if (hDirect != INVALID_HANDLE_VALUE) {
        const bool ok = isAllowedWinOpenHandleZeroTrace(hDirect, 0, true);
        ::CloseHandle(hDirect);
        if (!ok) {
            out_last_err = ERROR_ACCESS_DENIED;
        }
        return ok;
    }
    out_last_err = ::GetLastError();

    // クラウド同期済みローカルフォルダ (IO_REPARSE_TAG_CLOUD) 等で FILE_FLAG_OPEN_REPARSE_POINT 付きの
    // 書き込み権限オープンがフィルタ側に拒否された場合のみ、verifyWinPortableIniAccessZeroTrace と対称な2段階検証を行う
    HANDLE hInspect = ::CreateFileW(
        dir_w.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        kDirOpenFlags,
        nullptr
    );
    if (hInspect == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION bhfi_inspect{};
    const bool inspect_ok =
        isAllowedWinOpenHandleZeroTrace(hInspect, 0, true) &&
        (::GetFileInformationByHandle(hInspect, &bhfi_inspect) != 0) &&
        ((bhfi_inspect.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
    ::CloseHandle(hInspect);
    if (!inspect_ok) {
        return false;
    }

    HANDLE hFiltered = ::CreateFileW(
        dir_w.c_str(),
        desired_access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr
    );
    if (hFiltered == INVALID_HANDLE_VALUE) {
        out_last_err = ::GetLastError();
        return false;
    }
    BY_HANDLE_FILE_INFORMATION bhfi_filtered{};
    const bool filtered_ok =
        (::GetFileInformationByHandle(hFiltered, &bhfi_filtered) != 0) &&
        sameWinFileHandleIdentity(bhfi_inspect, bhfi_filtered) &&
        ((bhfi_filtered.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) &&
        !hasWinUnhydratedOrRecallAttributes(static_cast<uint32_t>(bhfi_filtered.dwFileAttributes), 0);
    ::CloseHandle(hFiltered);
    if (!filtered_ok) {
        out_last_err = ERROR_ACCESS_DENIED;
    }
    return filtered_ok;
}

bool canAddFileToWinDirectoryZeroTrace(const QString& dir_qpath, const std::wstring& dir_w, DWORD dir_attrs) {
    (void)dir_attrs;
    DWORD err = ERROR_SUCCESS;
    if (tryOpenWinDirectoryWriteAccessZeroTrace(dir_w, FILE_ADD_FILE | FILE_READ_ATTRIBUTES, err)) {
        return true;
    }
    if (err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED) {
        // VMware 共有フォルダ (HGFS) 等でディレクトリへの FILE_ADD_FILE 指定が非対応の場合の無痕跡フォールバック
        if (tryOpenWinDirectoryWriteAccessZeroTrace(dir_w, GENERIC_WRITE | FILE_READ_ATTRIBUTES, err)) {
            return true;
        }
        if (err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED) {
            // Windows のディレクトリ FILE_ATTRIBUTE_READONLY は書き込み禁止ではなく Explorer カスタマイズ (desktop.ini) マーカーのため除外せず、
            // ボリューム自体の読み取り専用フラグを無痕跡で検査する
            HANDLE hAttr = ::CreateFileW(
                dir_w.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr
            );
            if (hAttr != INVALID_HANDLE_VALUE) {
                const bool dir_ok = isAllowedWinOpenHandleZeroTrace(hAttr, 0, true);
                DWORD vol_flags = 0;
                const BOOL vol_ok = dir_ok
                    ? ::GetVolumeInformationByHandleW(hAttr, nullptr, 0, nullptr, nullptr, &vol_flags, nullptr, 0)
                    : FALSE;
                ::CloseHandle(hAttr);
                if (!dir_ok) {
                    return false;
                }
                if (vol_ok) {
                    return (vol_flags & FILE_READ_ONLY_VOLUME) == 0;
                }
            }
            return QFileInfo(dir_qpath).isWritable();
        }
    }
    return false;
}
#endif

#ifdef __APPLE__
bool queryMacStatfsForPath(const QString& qpath, struct statfs& out_sfs) {
    if (qpath.isEmpty()) return false;
    const QByteArray u8 = qpath.toUtf8();
    if (::statfs(u8.constData(), &out_sfs) == 0) {
        return true;
    }
    const QFileInfo fi(qpath);
    const QByteArray parent_u8 = fi.absolutePath().toUtf8();
    return !parent_u8.isEmpty() && (::statfs(parent_u8.constData(), &out_sfs) == 0);
}

bool hasMacImmutableFlag(const struct stat& st) noexcept {
    uint32_t mask = 0;
#ifdef UF_IMMUTABLE
    mask |= static_cast<uint32_t>(UF_IMMUTABLE);
#endif
#ifdef SF_IMMUTABLE
    mask |= static_cast<uint32_t>(SF_IMMUTABLE);
#endif
    return (mask != 0) && ((static_cast<uint32_t>(st.st_flags) & mask) != 0);
}

bool hasMacDatalessFlag(const struct stat& st) noexcept {
    return isMacDatalessStatFlags(static_cast<uint32_t>(st.st_flags));
}
#elif !defined(_WIN32)
bool queryLinuxStatvfsForPath(const QString& qpath, struct statvfs& out_svfs) {
    if (qpath.isEmpty()) return false;
    const QByteArray u8 = qpath.toUtf8();
    if (::statvfs(u8.constData(), &out_svfs) == 0) {
        return true;
    }
    const QFileInfo fi(qpath);
    const QByteArray parent_u8 = fi.absolutePath().toUtf8();
    return !parent_u8.isEmpty() && (::statvfs(parent_u8.constData(), &out_svfs) == 0);
}
#endif
} // namespace

bool I18nQt::isMacAppTranslocated() {
#ifdef __APPLE__
    const QString app_dir = QCoreApplication::applicationDirPath();
    if (app_dir.contains(QStringLiteral("/AppTranslocation/"), Qt::CaseInsensitive)) {
        return true;
    }
    struct statfs sfs{};
    if (queryMacStatfsForPath(app_dir, sfs)) {
        const std::string fstype = toLowerAscii(trimAscii(sfs.f_fstypename));
        const std::string mntfrom = toLowerAscii(trimAscii(sfs.f_mntfromname));
        const std::string mnton = toLowerAscii(trimAscii(sfs.f_mntonname));
        if (fstype == "nullfs" ||
            mntfrom.rfind("nullfs:", 0) == 0 ||
            mnton.find("/apptranslocation/") != std::string::npos) {
            return true;
        }
    }
    return false;
#else
    return false;
#endif
}

QString I18nQt::portableSettingsPath() {
    QDir dir(QCoreApplication::applicationDirPath());
#ifdef __APPLE__
    if (dir.absolutePath().endsWith(QStringLiteral(".app/Contents/MacOS"), Qt::CaseInsensitive)) {
        dir.cdUp();
        dir.cdUp();
        dir.cdUp();
    }
#endif
    return dir.filePath(QStringLiteral("Raw2HDManager.ini"));
}

bool I18nQt::canReadPortableSettings() {
    if (isMacAppTranslocated()) {
        return false;
    }
    const QString ini_path = portableSettingsPath();
    if (ini_path.isEmpty()) {
        return false;
    }
#ifdef _WIN32
    const QFileInfo ini_info(ini_path);
    const QString dir_qpath = ini_info.absolutePath();
    if (dir_qpath.isEmpty()) {
        return false;
    }
    const std::string dir_utf8 = dir_qpath.toUtf8().toStdString();
    const std::string ini_utf8 = ini_path.toUtf8().toStdString();
    bool dir_link_err = false;
    bool ini_link_err = false;
    if (isBlockedHostLinkOrReparse(dir_utf8, &dir_link_err) || dir_link_err ||
        isBlockedHostLinkOrReparse(ini_utf8, &ini_link_err) || ini_link_err) {
        return false;
    }
    const std::wstring dir_w = pathToWinLongWString(dir_utf8);
    const std::wstring ini_w = pathToWinLongWString(ini_utf8);
    if (dir_w.empty() || ini_w.empty()) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA dir_fad{};
    if (!::GetFileAttributesExW(dir_w.c_str(), GetFileExInfoStandard, &dir_fad) ||
        (dir_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(ini_w.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    return verifyWinPortableIniAccessZeroTrace(ini_w, GENERIC_READ | FILE_READ_ATTRIBUTES, 0);
#else
    const QFileInfo ini_info(ini_path);
    const QByteArray dir_u8 = ini_info.absolutePath().toUtf8();
    const QByteArray ini_u8 = ini_path.toUtf8();
    if (dir_u8.isEmpty() || ini_u8.isEmpty()) {
        return false;
    }
    bool dir_link_err = false;
    bool ini_link_err = false;
    if (isBlockedHostLinkOrReparse(dir_u8.constData(), &dir_link_err) || dir_link_err ||
        isBlockedHostLinkOrReparse(ini_u8.constData(), &ini_link_err) || ini_link_err) {
        return false;
    }
    struct stat dir_lst{};
    if (::lstat(dir_u8.constData(), &dir_lst) != 0 || !S_ISDIR(dir_lst.st_mode)) {
        return false;
    }
    struct stat lst{};
    if (::lstat(ini_u8.constData(), &lst) != 0 || !S_ISREG(lst.st_mode)) {
        return false;
    }
#ifdef __APPLE__
    if (hasMacDatalessFlag(dir_lst) || hasMacDatalessFlag(lst)) {
        return false;
    }
#endif
    const int fd = ::open(ini_u8.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat fst{};
    bool ok = (::fstat(fd, &fst) == 0) &&
              S_ISREG(fst.st_mode) &&
              (fst.st_dev == lst.st_dev) &&
              (fst.st_ino == lst.st_ino);
#ifdef __APPLE__
    if (ok && hasMacDatalessFlag(fst)) {
        ok = false;
    }
#endif
    ::close(fd);
    return ok;
#endif
}

bool I18nQt::isHostDirectoryWritableZeroTrace(const QString& dir_qpath) {
    if (dir_qpath.isEmpty()) {
        return false;
    }
#ifdef _WIN32
    const std::string dir_utf8 = dir_qpath.toUtf8().toStdString();
    bool dir_link_err = false;
    if (isBlockedHostLinkOrReparse(dir_utf8, &dir_link_err) || dir_link_err) {
        return false;
    }
    const std::wstring dir_w = pathToWinLongWString(dir_utf8);
    if (dir_w.empty()) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA dir_fad{};
    if (!::GetFileAttributesExW(dir_w.c_str(), GetFileExInfoStandard, &dir_fad)) {
        return false;
    }
    if ((dir_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    return canAddFileToWinDirectoryZeroTrace(dir_qpath, dir_w, dir_fad.dwFileAttributes);
#else
    const QByteArray dir_u8 = dir_qpath.toUtf8();
    if (dir_u8.isEmpty()) {
        return false;
    }
    bool dir_link_err = false;
    if (isBlockedHostLinkOrReparse(dir_u8.constData(), &dir_link_err) || dir_link_err) {
        return false;
    }
    struct stat dir_st{};
    if (::lstat(dir_u8.constData(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
        return false;
    }
#ifdef __APPLE__
    {
        if (hasMacDatalessFlag(dir_st)) {
            return false;
        }
        struct statfs sfs{};
        if (queryMacStatfsForPath(dir_qpath, sfs) && ((sfs.f_flags & MNT_RDONLY) != 0)) {
            return false;
        }
        if (hasMacImmutableFlag(dir_st)) {
            return false;
        }
    }
#else
    {
        struct statvfs svfs{};
        if (queryLinuxStatvfsForPath(dir_qpath, svfs) && ((svfs.f_flag & ST_RDONLY) != 0)) {
            return false;
        }
    }
#endif
    return ::access(dir_u8.constData(), W_OK | X_OK) == 0;
#endif
}

bool I18nQt::canWritePortableSettings() {
    if (isMacAppTranslocated()) {
        return false;
    }
    const QString ini_path = portableSettingsPath();
    if (ini_path.isEmpty()) {
        return false;
    }
    const QFileInfo ini_info(ini_path);
    const QString dir_qpath = ini_info.absolutePath();
    if (!isHostDirectoryWritableZeroTrace(dir_qpath)) {
        return false;
    }

#ifdef _WIN32
    const std::string ini_utf8 = ini_path.toUtf8().toStdString();
    bool ini_link_err = false;
    if (isBlockedHostLinkOrReparse(ini_utf8, &ini_link_err) || ini_link_err) {
        return false;
    }
    const std::wstring ini_w = pathToWinLongWString(ini_utf8);
    if (ini_w.empty()) {
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA ini_fad{};
    if (::GetFileAttributesExW(ini_w.c_str(), GetFileExInfoStandard, &ini_fad)) {
        if ((ini_fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) != 0) {
            return false;
        }
        return verifyWinPortableIniAccessZeroTrace(
            ini_w, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_READONLY
        );
    }
    const DWORD attr_err = ::GetLastError();
    return (attr_err == ERROR_FILE_NOT_FOUND);
#else
    const QByteArray ini_u8 = ini_path.toUtf8();
    if (ini_u8.isEmpty()) {
        return false;
    }
    // Windows 版および canReadPortableSettings() と同じ順序で、lstat による中間シンボリックリンク追従より先にトップダウン検査を実施
    bool ini_link_err = false;
    if (isBlockedHostLinkOrReparse(ini_u8.constData(), &ini_link_err) || ini_link_err) {
        return false;
    }

    struct stat ini_lst{};
    if (::lstat(ini_u8.constData(), &ini_lst) == 0) {
        // シンボリックリンク（ダングリングリンク含む）・ディレクトリ・FIFO 等をすべて遮断
        if (!S_ISREG(ini_lst.st_mode)) {
            return false;
        }
#ifdef __APPLE__
        if (hasMacDatalessFlag(ini_lst)) {
            return false;
        }
        struct statfs ini_sfs{};
        if (queryMacStatfsForPath(ini_path, ini_sfs) && ((ini_sfs.f_flags & MNT_RDONLY) != 0)) {
            return false;
        }
        if (hasMacImmutableFlag(ini_lst)) {
            return false;
        }
#else
        struct statvfs ini_svfs{};
        if (queryLinuxStatvfsForPath(ini_path, ini_svfs) && ((ini_svfs.f_flag & ST_RDONLY) != 0)) {
            return false;
        }
#endif
        const int fd = ::open(ini_u8.constData(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        struct stat fst{};
        bool ok = (::fstat(fd, &fst) == 0) &&
                  S_ISREG(fst.st_mode) &&
                  (fst.st_dev == ini_lst.st_dev) &&
                  (fst.st_ino == ini_lst.st_ino);
#ifdef __APPLE__
        if (ok && (hasMacImmutableFlag(fst) || hasMacDatalessFlag(fst))) {
            ok = false;
        }
#endif
        ::close(fd);
        return ok;
    }
    return (errno == ENOENT);
#endif
}

void I18nQt::notifyReadOnlyPortableOnce(QWidget* parent) {
    bool expected = false;
    if (!g_notifiedReadOnly.compare_exchange_strong(expected, true)) {
        return;
    }
#ifdef __APPLE__
    if (isMacAppTranslocated()) {
        QMessageBox::information(
            parent,
            trQ("設定ファイルの保存スキップ（隔離実行中）"),
            trQ("macOS の Gatekeeper 隔離機能（App Translocation）により読み取り専用の一時領域から起動されているため、設定ファイル（.ini）は書き出さず、今回の起動中はメモリ上のみで設定・同意状態を保持します。\n\nまた、隔離実行中は macOS の「フルディスクアクセス」権限が適用されないため、物理ドライブの初期化・書き込みを行う場合や設定を保存する場合は、一度アプリを終了して展開先フォルダで「xattr -cr ./Raw2HDManager.app」を実行し、フルディスクアクセスを許可してから起動してください（詳細は MANUAL.md を参照）。")
        );
        return;
    }
#endif
    QMessageBox::information(
        parent,
        trQ("設定ファイルの保存スキップ（読み取り専用フォルダ）"),
        trQ("アプリの配置先フォルダに書き込み権限がないため、設定ファイル（.ini）は作成せず、今回の起動中はメモリ上のみで設定・同意状態を保持します。\n\n設定を保存する場合は、書き込み可能なフォルダへアプリ一式を移動して起動してください。")
    );
}

bool I18nQt::sessionTermsAccepted() {
    return g_sessionTermsAccepted.load();
}

void I18nQt::setSessionTermsAccepted(bool accepted) {
    g_sessionTermsAccepted.store(accepted);
}

void I18nQt::syncPortableSettings(QSettings& settings, QWidget* notify_parent) {
    if (!canWritePortableSettings() || !settings.isWritable()) {
        notifyReadOnlyPortableOnce(notify_parent);
        return;
    }
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        notifyReadOnlyPortableOnce(notify_parent);
        return;
    }
    chownPathToSudoUser(settings.fileName().toUtf8().toStdString());
}

void I18nQt::initFromSettings() {
    if (canReadPortableSettings()) {
        QSettings settings(portableSettingsPath(), QSettings::IniFormat);
        QString saved = settings.value("ui/language", "").toString().trimmed().toLower();
        if (saved == "en") {
            I18n::setLanguage(AppLanguage::English);
            return;
        }
        if (saved == "ja") {
            I18n::setLanguage(AppLanguage::Japanese);
            return;
        }
    }
    if (QLocale::system().language() == QLocale::Japanese) {
        I18n::setLanguage(AppLanguage::Japanese);
    } else {
        I18n::setLanguage(AppLanguage::English);
    }
}

void I18nQt::saveToSettings(QWidget* notify_parent) {
    if (!canWritePortableSettings()) {
        notifyReadOnlyPortableOnce(notify_parent);
        return;
    }
    QSettings settings(portableSettingsPath(), QSettings::IniFormat);
    settings.setValue("ui/language", I18n::isEnglish() ? "en" : "ja");
    syncPortableSettings(settings, notify_parent);
}

QString I18nQt::trQ(const char* jp_text) {
    return QString::fromUtf8(I18n::tr(jp_text));
}

QString I18nQt::translateQ(const QString& jp_text) {
    if (!I18n::isEnglish()) return jp_text;
    std::string utf8 = jp_text.toUtf8().toStdString();
    return QString::fromUtf8(I18n::translateStd(utf8).c_str());
}

namespace {

void processWidgetCapture(QWidget* w) {
    if (!w || w->property("_i18n_skip").toBool()) return;

    if (!w->toolTip().isEmpty() && !w->property("_i18n_jp_tooltip").isValid()) {
        w->setProperty("_i18n_jp_tooltip", w->toolTip());
    }
    if (auto* lbl = qobject_cast<QLabel*>(w)) {
        if (!lbl->property("_i18n_jp_text").isValid()) {
            lbl->setProperty("_i18n_jp_text", lbl->text());
        }
    } else if (auto* btn = qobject_cast<QAbstractButton*>(w)) {
        if (!btn->property("_i18n_jp_text").isValid()) {
            btn->setProperty("_i18n_jp_text", btn->text());
        }
    } else if (auto* grp = qobject_cast<QGroupBox*>(w)) {
        if (!grp->property("_i18n_jp_text").isValid()) {
            grp->setProperty("_i18n_jp_text", grp->title());
        }
    } else if (auto* edit = qobject_cast<QLineEdit*>(w)) {
        if (!edit->placeholderText().isEmpty() && !edit->property("_i18n_jp_placeholder").isValid()) {
            edit->setProperty("_i18n_jp_placeholder", edit->placeholderText());
        }
    } else if (auto* tab = qobject_cast<QTabWidget*>(w)) {
        if (!tab->property("_i18n_jp_tabs").isValid()) {
            QStringList names;
            for (int i = 0; i < tab->count(); ++i) names.push_back(tab->tabText(i));
            tab->setProperty("_i18n_jp_tabs", names);
        }
    } else if (auto* combo = qobject_cast<QComboBox*>(w)) {
        if (!combo->property("_i18n_jp_items").isValid()) {
            QStringList items;
            for (int i = 0; i < combo->count(); ++i) items.push_back(combo->itemText(i));
            combo->setProperty("_i18n_jp_items", items);
        }
    } else if (auto* tbl = qobject_cast<QTableWidget*>(w)) {
        if (!tbl->property("_i18n_jp_headers").isValid()) {
            QStringList headers;
            for (int c = 0; c < tbl->columnCount(); ++c) {
                auto* it = tbl->horizontalHeaderItem(c);
                headers.push_back(it ? it->text() : QString());
            }
            tbl->setProperty("_i18n_jp_headers", headers);
        }
    } else if (auto* spin = qobject_cast<QSpinBox*>(w)) {
        if (!spin->suffix().isEmpty() && !spin->property("_i18n_jp_suffix").isValid()) {
            spin->setProperty("_i18n_jp_suffix", spin->suffix());
        }
        if (!spin->prefix().isEmpty() && !spin->property("_i18n_jp_prefix").isValid()) {
            spin->setProperty("_i18n_jp_prefix", spin->prefix());
        }
    } else if (auto* tree = qobject_cast<QTreeWidget*>(w)) {
        if (!tree->property("_i18n_jp_headers").isValid()) {
            QStringList headers;
            if (auto* hdr = tree->headerItem()) {
                for (int c = 0; c < tree->columnCount(); ++c) {
                    headers.push_back(hdr->text(c));
                }
            }
            tree->setProperty("_i18n_jp_headers", headers);
        }
    }
}

void processWidgetRetranslate(QWidget* w) {
    if (!w || w->property("_i18n_skip").toBool()) return;

    if (w->property("_i18n_jp_tooltip").isValid()) {
        w->setToolTip(I18nQt::translateQ(w->property("_i18n_jp_tooltip").toString()));
    }
    if (auto* lbl = qobject_cast<QLabel*>(w)) {
        if (lbl->property("_i18n_jp_text").isValid()) {
            lbl->setText(I18nQt::translateQ(lbl->property("_i18n_jp_text").toString()));
        }
    } else if (auto* btn = qobject_cast<QAbstractButton*>(w)) {
        if (btn->property("_i18n_jp_text").isValid()) {
            btn->setText(I18nQt::translateQ(btn->property("_i18n_jp_text").toString()));
        }
    } else if (auto* grp = qobject_cast<QGroupBox*>(w)) {
        if (grp->property("_i18n_jp_text").isValid()) {
            grp->setTitle(I18nQt::translateQ(grp->property("_i18n_jp_text").toString()));
        }
    } else if (auto* edit = qobject_cast<QLineEdit*>(w)) {
        if (edit->property("_i18n_jp_placeholder").isValid()) {
            edit->setPlaceholderText(I18nQt::translateQ(edit->property("_i18n_jp_placeholder").toString()));
        }
    } else if (auto* tab = qobject_cast<QTabWidget*>(w)) {
        if (tab->property("_i18n_jp_tabs").isValid()) {
            QStringList names = tab->property("_i18n_jp_tabs").toStringList();
            for (int i = 0; i < names.size() && i < tab->count(); ++i) {
                tab->setTabText(i, I18nQt::translateQ(names[i]));
            }
        }
    } else if (auto* combo = qobject_cast<QComboBox*>(w)) {
        if (combo->property("_i18n_jp_items").isValid()) {
            QStringList items = combo->property("_i18n_jp_items").toStringList();
            if (items.size() == combo->count()) {
                for (int i = 0; i < items.size(); ++i) {
                    combo->setItemText(i, I18nQt::translateQ(items[i]));
                }
            }
        }
    } else if (auto* tbl = qobject_cast<QTableWidget*>(w)) {
        if (tbl->property("_i18n_jp_headers").isValid()) {
            QStringList headers = tbl->property("_i18n_jp_headers").toStringList();
            QStringList translated;
            for (const QString& h : headers) translated.push_back(I18nQt::translateQ(h));
            if (translated.size() == tbl->columnCount()) tbl->setHorizontalHeaderLabels(translated);
        }
    } else if (auto* spin = qobject_cast<QSpinBox*>(w)) {
        if (spin->property("_i18n_jp_suffix").isValid()) {
            spin->setSuffix(I18nQt::translateQ(spin->property("_i18n_jp_suffix").toString()));
        }
        if (spin->property("_i18n_jp_prefix").isValid()) {
            spin->setPrefix(I18nQt::translateQ(spin->property("_i18n_jp_prefix").toString()));
        }
    } else if (auto* tree = qobject_cast<QTreeWidget*>(w)) {
        if (tree->property("_i18n_jp_headers").isValid()) {
            QStringList headers = tree->property("_i18n_jp_headers").toStringList();
            QStringList translated;
            translated.reserve(headers.size());
            for (const QString& h : headers) {
                translated.push_back(I18nQt::translateQ(h));
            }
            tree->setHeaderLabels(translated);
        }
    }
}

} // namespace

void I18nQt::captureJapaneseOriginals(QWidget* root) {
    if (!root) return;
    processWidgetCapture(root);
    for (QWidget* child : root->findChildren<QWidget*>()) {
        processWidgetCapture(child);
    }
}

void I18nQt::retranslateWidgetTree(QWidget* root) {
    if (!root) return;
    processWidgetRetranslate(root);
    for (QWidget* child : root->findChildren<QWidget*>()) {
        processWidgetRetranslate(child);
    }
}

} // namespace Raw2HDManager
