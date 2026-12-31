#include <QColor>
#include <QFile>
#include <QFont>
#include <QPalette>
#include <QSettings>
#include <algorithm>
#include "DeviceIo.h"
#include "Dialogs.h"
#include "I18n.h"
#include "I18nQt.h"
#include "MainWindow.h"
#include "Utils.h"

#include <QApplication>
#include <QMessageBox>
#include <cstdlib>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <unistd.h>
#endif

int main(int argc, char* argv[]) {
#if defined(_WIN32)
    (void)::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // バックグラウンド管理者I/Oワーカーモード（3 OS共通：GUI・コンソールを生成せずIPC待機、引数不正時は即時終了しGUIへフォールスルーしない）
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--io-worker") {
            if (i + 2 >= argc) {
                return 1;
            }
            std::string endpoint = argv[i + 1];
            uint32_t parent_pid = 0;
            try {
                parent_pid = static_cast<uint32_t>(std::stoul(argv[i + 2]));
            } catch (...) {
                return 1;
            }
            if (endpoint.empty() || parent_pid == 0) {
                return 1;
            }
            return Raw2DDManager::DeviceIo::runElevatedWorkerServer(endpoint, parent_pid);
        }
    }

#if defined(_WIN32)
    ::_putenv_s("QT_LOGGING_RULES", "qt.qpa.theme*=false");
    ::_putenv_s("QT_DISABLE_SHADER_DISK_CACHE", "1");
    // 他ソフト由来の環境変数による別バージョン Qt プラグインや除外済みプラグインの越境ロードをプロセス内メモリのみで遮断
    ::_putenv_s("QT_PLUGIN_PATH", "");
    ::_putenv_s("QT_QPA_PLATFORM_PLUGIN_PATH", "");
    // 暗黙の QSettings デフォルト生成によるレジストリ (HKCU\Software\...) 等への痕跡生成を抑止
    // （OS標準ネイティブダイアログおよびファイルパス明示指定のポータブル Raw2DDManager.ini には影響しない）
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, QStringLiteral("\\\\.\\NUL"));
    QSettings::setPath(QSettings::NativeFormat, QSettings::SystemScope, QStringLiteral("\\\\.\\NUL"));
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("\\\\.\\NUL"));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, QStringLiteral("\\\\.\\NUL"));
#else
    ::setenv("QT_LOGGING_RULES", "qt.qpa.theme*=false", 1);
    ::setenv("QT_DISABLE_SHADER_DISK_CACHE", "1", 1);
    // Windows 版と同様に、ホスト側の外部環境変数による別系統 Qt プラグインや除外済みプラグインの越境ロードをプロセス内メモリのみで遮断
    ::unsetenv("QT_QPA_PLATFORM_PLUGIN_PATH");
#if defined(__APPLE__)
    ::unsetenv("QT_PLUGIN_PATH");
#else
    if (const char* bundled_plug = std::getenv("RAW2DD_BUNDLED_PLUGIN_DIR");
        bundled_plug && bundled_plug[0] != '\0') {
        ::setenv("QT_PLUGIN_PATH", bundled_plug, 1);
    } else {
        ::unsetenv("QT_PLUGIN_PATH");
    }
#endif
    // Linux ポータブル版等の非ネイティブ QFileDialog による ~/.config/QtProject.conf 自動生成を抑止
    // （OS標準ネイティブダイアログおよびファイルパス明示指定のポータブル Raw2DDManager.ini には影響しない）
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, QStringLiteral("/dev/null"));
    QSettings::setPath(QSettings::NativeFormat, QSettings::SystemScope, QStringLiteral("/dev/null"));
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("/dev/null"));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, QStringLiteral("/dev/null"));
#endif

    struct WorkerCleanupGuard {
        ~WorkerCleanupGuard() {
            Raw2DDManager::DeviceIo::releaseDriveOnExit();
            Raw2DDManager::DeviceIo::shutdownElevatedWorker();
        }
    } cleanup_guard;

    QApplication app(argc, argv);
#if defined(_WIN32)
    {
        // 特権ワーカーと同様にGUI本体もカレントディレクトリを System32 へ退避し、
        // 起動元カレントフォルダが対象USBドライブ上だった場合のボリュームロック・イジェクト競合を防止する
        wchar_t sys_dir[MAX_PATH] = {};
        const UINT slen = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
        if (slen > 0 && slen < MAX_PATH) {
            (void)::SetCurrentDirectoryW(sys_dir);
        }
    }
#else
    {
        // Windows 版と同様に、実行ファイル配置先キャッシュを確定した直後にGUI本体のカレントディレクトリを "/" へ退避し、
        // /media や /Volumes 配下からの起動によるアンマウント・イジェクト自己競合を防止する
        (void)QApplication::applicationDirPath();
        (void)::chdir("/");
    }
#endif
    QApplication::setStyle("Fusion");
    {
        QPalette light_pal(QColor(240, 240, 240), QColor(240, 240, 240));
        light_pal.setColor(QPalette::WindowText, QColor(20, 20, 20));
        light_pal.setColor(QPalette::Base, QColor(255, 255, 255));
        light_pal.setColor(QPalette::AlternateBase, QColor(246, 246, 246));
        light_pal.setColor(QPalette::ToolTipBase, QColor(255, 255, 220));
        light_pal.setColor(QPalette::ToolTipText, QColor(20, 20, 20));
        light_pal.setColor(QPalette::PlaceholderText, QColor(128, 128, 128));
        light_pal.setColor(QPalette::Text, QColor(20, 20, 20));
        light_pal.setColor(QPalette::Button, QColor(240, 240, 240));
        light_pal.setColor(QPalette::ButtonText, QColor(20, 20, 20));
        light_pal.setColor(QPalette::BrightText, QColor(255, 255, 255));
        light_pal.setColor(QPalette::Highlight, QColor(43, 120, 228));
        light_pal.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
        light_pal.setColor(QPalette::Link, QColor(0, 102, 204));
        light_pal.setColor(QPalette::LinkVisited, QColor(102, 0, 153));
        light_pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(140, 140, 140));
        light_pal.setColor(QPalette::Disabled, QPalette::Text, QColor(140, 140, 140));
        light_pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(140, 140, 140));
        light_pal.setColor(QPalette::Disabled, QPalette::Base, QColor(240, 240, 240));
        light_pal.setColor(QPalette::Disabled, QPalette::Highlight, QColor(190, 190, 190));
        light_pal.setColor(QPalette::Disabled, QPalette::HighlightedText, QColor(255, 255, 255));
        QApplication::setPalette(light_pal);
    }
    {
        int init_pt = 12;
        try {
            const QString ini_path = Raw2DDManager::I18nQt::portableSettingsPath();
            if (Raw2DDManager::I18nQt::canReadPortableSettings()) {
                QSettings init_s(ini_path, QSettings::IniFormat);
                bool ok = false;
                const int parsed_pt = init_s.value("fontSize", 12).toInt(&ok);
                init_pt = std::clamp(ok ? parsed_pt : 12, 8, 24);
            }
        } catch (...) {
            init_pt = 12;
        }
        QFont f = QApplication::font();
        f.setPointSize(init_pt);
        QApplication::setFont(f);
    }
    Raw2DDManager::I18nQt::initFromSettings();

    if (!Raw2DDManager::TermsOfUseDialog::ensureAcceptedOnStartup(nullptr)) {
        return 0;
    }

    // GUI本体は全OSで通常ユーザー権限のまま（エクスプローラー / Finder / Wayland・X11 からのD&Dとユーザー所有権を維持）にし、
    // 起動直後に裏側の管理者I/Oワーカーを1回だけ認証して常駐させる（認証キャンセルまたは起動失敗時は未昇格起動せず即終了）
    if (!Raw2DDManager::isRoot()) {
        std::string worker_err;
        bool user_canceled = false;
        if (!Raw2DDManager::DeviceIo::initElevatedWorker(&worker_err, &user_canceled)) {
            if (!user_canceled) {
                QMessageBox::critical(
                    nullptr,
                    Raw2DDManager::I18n::tr("管理者I/Oワーカー未起動"),
                    Raw2DDManager::I18nQt::trQ("物理ドライブ操作用の管理者ワーカーを起動できませんでした。\n%1")
                        .arg(QString::fromStdString(worker_err))
                );
            }
            return user_canceled ? 0 : 1;
        }
        Raw2DDManager::DeviceIo::setWorkerLanguage(Raw2DDManager::I18n::isEnglish());
    }

    Raw2DDManager::MainWindow window;
    window.show();
    return app.exec();
}
