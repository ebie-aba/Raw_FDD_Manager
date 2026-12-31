#include "I18nQt.h"
#include "VfdTreeWidget.h"
#include "Constants.h"
#include "MainWindow.h"
#include "Utils.h"

#include <QLineEdit>
#include <QAction>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QStatusBar>
#include <QUrl>

#include <cctype>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>

namespace Raw2DDManager {

VfdTreeWidget::VfdTreeWidget(MainWindow* parent)
    : QTreeWidget(parent), m_mainWindow(parent) {
    setAcceptDrops(true);
    viewport()->setAcceptDrops(true);
    setDragEnabled(false);
    setDropIndicatorShown(true);
    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, &VfdTreeWidget::showContextMenu);
}

void VfdTreeWidget::dragEnterEvent(QDragEnterEvent* event) {
    std::string blocked_path;
    auto paths = Fat12TreeWidget::extractValidDropLocalPaths(event->mimeData(), false, &blocked_path);
    if (!paths.empty() || !blocked_path.empty()) {
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void VfdTreeWidget::dragMoveEvent(QDragMoveEvent* event) {
    std::string blocked_path;
    auto paths = Fat12TreeWidget::extractValidDropLocalPaths(event->mimeData(), false, &blocked_path);
    if (!paths.empty() || !blocked_path.empty()) {
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void VfdTreeWidget::dropEvent(QDropEvent* event) {
    std::string blocked_path;
    auto valid_paths = Fat12TreeWidget::extractValidDropLocalPaths(event->mimeData(), false, &blocked_path);
    if (!blocked_path.empty()) {
        event->ignore();
        const std::string fname = pathToUtf8(u8Path(blocked_path).filename());
        const std::string disp_fname = fname.empty() ? blocked_path : fname;
        if (isRejectedArchiveExtension(blocked_path)) {
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（汎用圧縮アーカイブ拒否）"),
                Raw2DDManager::I18nQt::trQ("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(disp_fname))
            );
            return;
        }
        if (isUnsupported2hdAbaExtension(blocked_path)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（2HD用 .aba 非対応）"),
                Raw2DDManager::I18nQt::trQ("%1 は 2HD 用の全ブロック一括アーカイブ (.aba) のため、2DD 版では使用できません。\n2DD 版のフルバックアップには .abe（All Block Early）ファイルを指定してください。")
                    .arg(QString::fromStdString(disp_fname))
            );
            return;
        }
        if (isAbeExtension(blocked_path)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（全ブロックアーカイブ .abe）"),
                Raw2DDManager::I18nQt::trQ("%1 は全ブロック一括アーカイブ (.abe) です。\n全ブロック復元・複製を行う場合は「📥 復元・複製モード」タブから読み込んでください。")
                    .arg(QString::fromStdString(disp_fname))
            );
            return;
        }
        if (!hasExtension(blocked_path, supportedAllImgExts())) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル"),
                Raw2DDManager::I18nQt::trQ("未対応のファイル形式です: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(disp_fname))
            );
            return;
        }
        const std::string detail_msg = std::string(Raw2DDManager::I18n::tr("ファイルを開けません: ")) + blocked_path;
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("イメージ読込・復号エラー"),
            Raw2DDManager::I18nQt::trQ("%1 の読み込みに失敗しました。\n\n%2")
                .arg(QString::fromStdString(disp_fname))
                .arg(QString::fromUtf8(detail_msg.c_str()))
        );
        return;
    }
    if (valid_paths.empty()) {
        event->ignore();
        return;
    }

    namespace fs = std::filesystem;

    // 1. 最優先：拒否対象拡張子 (.zip / .7z / .rar / .tar / .gz / .xz / .bz2) を即時検査・遮断
    for (const auto& p : valid_paths) {
        std::string fname = pathToUtf8(u8Path(p).filename());
        if (isRejectedArchiveExtension(p)) {
            event->ignore();
            QMessageBox::critical(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（汎用圧縮アーカイブ拒否）"),
                Raw2DDManager::I18nQt::trQ("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）は受け付けません: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
    }

    // 2. 2HD用 .aba の明示拒否、および .abe（全ブロックアーカイブ）がドロップされた場合は復元・複製モードを案内して中断
    for (const auto& p : valid_paths) {
        std::string fname = pathToUtf8(u8Path(p).filename());
        if (isUnsupported2hdAbaExtension(p)) {
            event->ignore();
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（2HD用 .aba 非対応）"),
                Raw2DDManager::I18nQt::trQ("%1 は 2HD 用の全ブロック一括アーカイブ (.aba) のため、2DD 版では使用できません。\n2DD 版のフルバックアップには .abe（All Block Early）ファイルを指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
        if (isAbeExtension(p)) {
            event->ignore();
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル（全ブロックアーカイブ .abe）"),
                Raw2DDManager::I18nQt::trQ("%1 は全ブロック一括アーカイブ (.abe) です。\n全ブロック復元・複製を行う場合は「📥 復元・複製モード」タブから読み込んでください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
    }

    // 3. 対応 FD イメージのみ許可（それ以外はエラー通知して中断）
    std::vector<std::string> img_files;
    for (const auto& p : valid_paths) {
        if (hasExtension(p, supportedAllImgExts())) {
            img_files.push_back(p);
        } else {
            std::string fname = pathToUtf8(u8Path(p).filename());
            event->ignore();
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("対象外ファイル"),
                Raw2DDManager::I18nQt::trQ("未対応のファイル形式です: %1\n\n単体ブロックには対応FDイメージ（.img / .ima / .hdm / .2dd / .bin / .hfe）を指定してください。")
                    .arg(QString::fromStdString(fname))
            );
            return;
        }
    }

    if (img_files.empty()) {
        event->ignore();
        return;
    }

    QPoint pos = event->position().toPoint();
    QTreeWidgetItem* target_item = itemAt(pos);
    std::optional<int> target_idx;
    if (target_item) {
        target_idx = target_item->data(0, Qt::UserRole).toInt();
    }

    std::vector<fs::path> img_paths;
    img_paths.reserve(img_files.size());
    for (const auto& fpath : img_files) {
        img_paths.push_back(u8Path(fpath));
    }
    m_mainWindow->burnImagesBatchFromDrop(img_paths, target_idx);
    event->acceptProposedAction();
}

void VfdTreeWidget::showContextMenu(const QPoint& pos) {
    auto selected = selectedItems();
    QMenu menu(this);

    if (selected.size() == 1) {
        int idx = selected[0]->data(0, Qt::UserRole).toInt();
        bool is_fmt = (idx >= 0 && static_cast<size_t>(idx) < m_mainWindow->vfd_blocks.size() &&
                       m_mainWindow->vfd_blocks[static_cast<size_t>(idx)] != nullptr);

        if (is_fmt) {
            QAction* act_open = menu.addAction(Raw2DDManager::I18n::tr("📂 展開（右ペインへ内容表示）"));
            connect(act_open, &QAction::triggered, this, [this, idx]() {
                m_mainWindow->syncActiveVfdToBrowser(idx);
            });

            if (detectBlockMode(*m_mainWindow->vfd_blocks[static_cast<size_t>(idx)]) != "UNKNOWN_IPL") {
                QAction* act_rename = menu.addAction(Raw2DDManager::I18n::tr("✏️ ボリュームラベル変更"));
                connect(act_rename, &QAction::triggered, this, [this, idx]() {
                    renameLabelDialog(idx);
                });
            }
            menu.addSeparator();
        }

        if (is_fmt) {
            QAction* act_restore_ow = menu.addAction(
                Raw2DDManager::I18nQt::trQ("🧩 復元（上書き） [基準: %1]...").arg(idx, 3, 10, QChar('0'))
            );
            connect(act_restore_ow, &QAction::triggered, this, [this, idx]() {
                m_mainWindow->actionRestoreSlotFiles(idx, "OVERWRITE");
            });
        }

        QAction* act_restore_ins = menu.addAction(
            Raw2DDManager::I18nQt::trQ("🧩 復元（挿入） [基準: %1]...").arg(idx, 3, 10, QChar('0'))
        );
        connect(act_restore_ins, &QAction::triggered, this, [this, idx]() {
            m_mainWindow->actionRestoreSlotFiles(idx, "INSERT");
        });
        menu.addSeparator();
    }

    if (!selected.isEmpty()) {
        bool has_formatted = false;
        for (QTreeWidgetItem* it : selected) {
            int idx = it->data(0, Qt::UserRole).toInt();
            if (idx >= 0 && static_cast<size_t>(idx) < m_mainWindow->vfd_blocks.size() &&
                m_mainWindow->vfd_blocks[static_cast<size_t>(idx)] != nullptr) {
                has_formatted = true;
                break;
            }
        }

        if (has_formatted) {
            QAction* act_bak_slots = menu.addAction(Raw2DDManager::I18n::tr("🗂️ 選択スロットを個別保存 (.img)..."));
            connect(act_bak_slots, &QAction::triggered, m_mainWindow, &MainWindow::actionBackupSelectedSlots);
            menu.addSeparator();

            QAction* act_dup_after = menu.addAction(Raw2DDManager::I18n::tr("📑 選択ブロックを複製 (元ブロックの直後へ)"));
            QAction* act_dup_end = menu.addAction(Raw2DDManager::I18n::tr("📑 選択ブロックを複製 (最後尾へ)"));
            connect(act_dup_after, &QAction::triggered, m_mainWindow, &MainWindow::actionDuplicateAfter);
            connect(act_dup_end, &QAction::triggered, m_mainWindow, &MainWindow::actionDuplicateEnd);
            menu.addSeparator();
        }

        QAction* act_insert = menu.addAction(Raw2DDManager::I18n::tr("⬇️ 選択位置の前に空ブロックを挿入"));
        QAction* act_clear = menu.addAction(Raw2DDManager::I18n::tr("🧹 選択ブロックを初期化 (選択中の規格でフォーマット)"));
        connect(act_insert, &QAction::triggered, m_mainWindow, &MainWindow::actionInsertBlocks);
        connect(act_clear, &QAction::triggered, m_mainWindow, &MainWindow::actionClearBlocks);

        if (has_formatted) {
            QAction* act_unfmt = menu.addAction(Raw2DDManager::I18n::tr("⬜ 選択ブロックを未フォーマット（空き）に戻す"));
            connect(act_unfmt, &QAction::triggered, m_mainWindow, &MainWindow::actionMakeUnformattedBlocks);
        }

        QAction* act_del = menu.addAction(Raw2DDManager::I18n::tr("🗑️ 選択ブロックを削除 (スライド前詰め)"));
        connect(act_del, &QAction::triggered, m_mainWindow, &MainWindow::actionDeleteBlocks);
        menu.addSeparator();
    }

    QAction* act_append = menu.addAction(Raw2DDManager::I18n::tr("➕ 末尾に空ブロックを追加"));
    connect(act_append, &QAction::triggered, m_mainWindow, &MainWindow::actionAppendBlocks);

    if (selected.isEmpty()) {
        if (m_mainWindow->countFormattedBlocks() > 0) {
            QAction* act_restore_ow_end = menu.addAction(Raw2DDManager::I18n::tr("🧩 復元（上書き）..."));
            connect(act_restore_ow_end, &QAction::triggered, this, [this]() {
                m_mainWindow->actionRestoreSlotFiles(std::nullopt, "OVERWRITE");
            });
        }

        QAction* act_restore_ins_end = menu.addAction(Raw2DDManager::I18n::tr("🧩 復元（挿入）..."));
        connect(act_restore_ins_end, &QAction::triggered, this, [this]() {
            m_mainWindow->actionRestoreSlotFiles(std::nullopt, "INSERT");
        });
    }

    menu.exec(viewport()->mapToGlobal(pos));
}

void VfdTreeWidget::renameLabelDialog(int idx) {
    if (idx < 0 || static_cast<size_t>(idx) >= m_mainWindow->vfd_blocks.size() ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(idx)] == nullptr) {
        return;
    }
    const auto& blk_bytes = *m_mainWindow->vfd_blocks[static_cast<size_t>(idx)];
    QString init_text = hasVolumeLabelEntryInBytes(blk_bytes)
        ? QString::fromStdString(decodeRootVolumeLabelInBytes(blk_bytes))
        : QString();

    bool ok = false;
    QString new_label = QInputDialog::getText(
        this,
        Raw2DDManager::I18n::tr("ラベル変更"),
        Raw2DDManager::I18n::tr("新しいボリュームラベル (英数11文字 / 空欄で削除):"),
        QLineEdit::Normal,
        init_text,
        &ok
    );
    if (ok) {
        if (new_label == init_text) {
            return;
        }
        try {
            std::vector<uint8_t> updated = *m_mainWindow->vfd_blocks[static_cast<size_t>(idx)];
            setVolumeLabelInBytes(updated, new_label.toStdString());
            m_mainWindow->recordState();
            *m_mainWindow->vfd_blocks[static_cast<size_t>(idx)] = std::move(updated);
            m_mainWindow->refreshVfdTreeView();
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("仮想FD %1 のラベルを変更しました。[保留中]").arg(idx, 3, 10, QChar('0'))
            );
        } catch (const std::exception& e) {
            QMessageBox::warning(this, Raw2DDManager::I18n::tr("ラベル変更不可"), QString::fromUtf8(e.what()));
        }
    }
}

} // namespace Raw2DDManager
