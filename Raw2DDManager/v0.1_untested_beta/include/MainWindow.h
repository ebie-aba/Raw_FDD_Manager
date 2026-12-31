#ifndef MAIN_WINDOW_H
#define MAIN_WINDOW_H

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QProgressDialog>
#include <QPushButton>
#include <QSpinBox>
#include <QResizeEvent>
#include <QShowEvent>
#include <QScrollArea>
#include <QSplitter>
#include <QTabWidget>
#include <QTreeWidget>
#include <QWidget>

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Constants.h"
#include "Fat12TreeWidget.h"
#include "VfdTreeWidget.h"

namespace Raw2DDManager {

using SlotBlockPtr = std::unique_ptr<std::vector<uint8_t>>;
using SlotSnapshot = std::vector<std::optional<std::vector<uint8_t>>>;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    // 状態データ (VfdTreeWidget / Fat12TreeWidget / Dialogs から参照)
    std::string current_drive;
    std::string connected_drive_path;
    bool is_drive_connected = false;
    std::map<std::string, uint64_t> drive_sizes;
    std::map<std::string, uint64_t> fdd_drive_sizes;
    std::optional<int> current_vfd_index;

    std::vector<SlotBlockPtr> vfd_blocks;
    std::vector<std::optional<std::vector<uint8_t>>> committed_blocks;
    std::vector<SlotSnapshot> undo_stack;
    std::vector<SlotSnapshot> redo_stack;
    std::vector<SerializedFatNode> fat_clipboard;

    std::vector<std::optional<std::vector<uint8_t>>> clone_master_blocks;
    std::string clone_master_source_label;
    std::string clone_target_drive;

    std::map<std::string, bool> suppress_confirm_flags;

    // 公開UI要素 (BatchCloneContinueDialog から参照)
    QComboBox* combo_drives = nullptr;

    // 公開ヘルパー
    static bool isUsableHostDirectory(const QString& raw_dir, bool require_writable = false);
    static QString resolveWritableUserDesktopOrHomeDirectory();
    void updateDriveList(bool show_progress = true);
    void updateFddDriveList(bool show_progress = true);
    void recordState();
    void refreshVfdTreeView(const std::vector<int>& reselect_indices = {});
    void syncActiveVfdToBrowser(int idx);
    const std::vector<uint8_t>* activeSlotBytes() const;
    bool commitActiveSlotBytes(int expected_slot_idx, const std::vector<uint8_t>& raw_bytes, bool record_undo = true);
    void burnImagesBatchFromDrop(const std::vector<std::filesystem::path>& img_files, std::optional<int> target_idx);
    void actionRestoreSlotFiles(std::optional<int> default_start_slot, const std::string& fixed_mode);
    int countFormattedBlocks() const;

public Q_SLOTS:
    void actionConnectAndLoadDrive();
    void actionDisconnectDrive();
    void actionInitDriveWithSlot0();

    void actionAppendBlocks();
    void actionInsertBlocks();
    void actionBurnImageViaDialog();
    void actionUndo();
    void actionRedo();
    void actionCommitToDrive();
    void actionMoveUp();
    void actionMoveDown();
    void actionClearBlocks();
    void actionMakeUnformattedBlocks();
    void actionDeleteBlocks();
    void actionDuplicateAfter();
    void actionDuplicateEnd();

    void openVfdItem(QTreeWidgetItem* item, int column);
    void actionAddFilesViaDialog();

    void actionBackupEditData();
    void actionBackupDriveData();
    void actionBackupSelectedSlots();
    void actionBackupRealFddImage();

    void actionCloneLoadFullBackup();
    void actionCloneReadFromMasterUsb();
    void actionCloneRefreshUsbList();
    void actionCloneConnectDestUsb();
    void actionCloneStartWriteLoop();

    void applyFontStyling(int size);
    void changeFontSize(int size);

protected:
    void closeEvent(QCloseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private Q_SLOTS:
    void onOperationModeChanged(int idx);
    void onLanguageChanged(int idx);
    void actionShowTermsDialog();
    void onMainTabChanged(int new_idx);
    void onDriveComboChanged(int idx);
    void onCloneDestComboChanged(int idx);
    void onBatchCloneModeToggled(bool checked);
    void onCloneFromUsbToggled(bool checked);
    void onBackupRealFddToggled(bool checked);
    void onRestorePreviewSelectionChanged();
    void updateMoveButtons();

private:
    // UI構築
    void initUi();
    void buildInitTab();
    void buildEditTab();
    void buildBackupTab();
    void buildRestoreCloneTab();
    void applyLanguageUi();
    void unifyWindowSizeAcrossLanguages(bool force_resize_to_unified = false);
    void syncTopBarHeight();
    void syncEditHeaderHeights();
    int computeMinTreeColumnWidth() const;
    void enforceNonCollapsibleSplitters();
    void installProtectedTreeHeader(QTreeWidget* tw, const QList<int>& default_widths);
    void resetTreeDefaultColumnWidths(QTreeWidget* tw);
    void updateComboPopupWidths();

    // ヘルパー
    std::unique_ptr<QProgressDialog> createProgressDialog(const QString& title, const QString& label_text, int maximum = 100);
    bool isAccuracyCommitSelected() const;
    void showLimitExceededAbortDialog();
    void trimTrailingUnformatted();
    bool confirmBlockShiftAction(const std::string& action_key, const QString& title, const QString& body_text);

    std::string getSelectedFormatMode() const;
    int getMaxBlocksForSelectedDrive();
    bool validateBlockCapacity(int target_total_slots);
    void setConnectedDriveUiState(const std::string& connected_path);
    void refreshDriveConnectionUi();
    void updateCommitButtonState();
    void setTopDriveControlsEnabled(bool enabled);
    bool hasUnsavedEdits() const;
    bool confirmDiscardUnsavedEdits(const QString& action_label);
    void releaseEditingMemory();
    void updateUndoRedoUi();

    void loadDriveContents(bool auto_connected = false);

    // プレビュー＆複製
    void populateReadonlyFatTree(PureFat12Image& fat_img, uint16_t dir_cluster, const std::string& path,
                                 QTreeWidgetItem* parent_item, std::set<uint16_t>& visited_clusters, int depth = 0);
    void refreshRestorePreviewList(bool preserve_selection = true);
    void syncCloneDriveCombos();
    void releaseCloneMasterMemory();
    bool writeCloneMasterToDrive(const std::string& target_dev, bool* ejected_ok_out = nullptr);

    // .abe バックアップ / .img 個別出力読み書き
    void loadCloneFullBackupFromPath(const std::string& abe_path);
    void writeSingleSlotImg(const std::vector<uint8_t>& slot_bytes, const std::string& save_path);
    std::pair<std::string, std::vector<std::pair<int, std::vector<uint8_t>>>> extractSlotImagesFromAbe(const std::string& abe_path);

    // UIウィジェット群
    QLabel* lbl_conn_status = nullptr;
    QPushButton* btn_connect_drive = nullptr;
    QPushButton* btn_disconnect_drive = nullptr;
    QPushButton* btn_refresh_drives = nullptr;
    QSpinBox* spin_font = nullptr;
    QComboBox* combo_operation_mode = nullptr;
    QComboBox* combo_language = nullptr;
    QPushButton* btn_show_terms = nullptr;

    QScrollArea* top_bar_scroll = nullptr;
    QWidget* top_bar_container = nullptr;
    QTabWidget* tabs = nullptr;
    QScrollArea* scroll_restore_clone = nullptr;
    QWidget* page_init = nullptr;
    QWidget* page_edit = nullptr;
    QWidget* page_backup = nullptr;
    QWidget* page_restore_clone = nullptr;
    QWidget* tab_init = nullptr;
    QWidget* tab_edit = nullptr;
    QWidget* tab_backup = nullptr;
    QWidget* tab_restore_clone = nullptr;

    // 初期化タブ
    QComboBox* combo_init_format = nullptr;
    QLineEdit* edit_init_vol_label = nullptr;
    QPushButton* btn_init_exec = nullptr;

    // 編集タブ
    QComboBox* combo_format = nullptr;
    QLineEdit* edit_vol_label = nullptr;
    QSpinBox* spin_count = nullptr;
    QPushButton* btn_append = nullptr;
    QPushButton* btn_insert = nullptr;
    QPushButton* btn_burn_img = nullptr;
    QPushButton* btn_undo = nullptr;
    QPushButton* btn_redo = nullptr;
    QPushButton* btn_commit = nullptr;
    QSplitter* splitter = nullptr;
    QSplitter* prev_splitter = nullptr;

    QWidget* left_header_widget = nullptr;
    QComboBox* combo_slot_filter = nullptr;
    VfdTreeWidget* tree_vfd = nullptr;
    QPushButton* btn_move_up = nullptr;
    QPushButton* btn_move_down = nullptr;

    QWidget* right_header_widget = nullptr;
    QLabel* lbl_current_vfd = nullptr;
    QPushButton* btn_add_files = nullptr;
    Fat12TreeWidget* tree_fat = nullptr;

    // バックアップタブ
    QPushButton* btn_backup_edit_data = nullptr;
    QPushButton* btn_backup_drive_data = nullptr;
    QCheckBox* chk_backup_real_fdd = nullptr;
    QComboBox* combo_fdd_drives = nullptr;
    QPushButton* btn_refresh_fdd_drives = nullptr;
    QPushButton* btn_backup_real_fdd = nullptr;

    // 復元・複製タブ
    QCheckBox* chk_batch_clone_mode = nullptr;
    QWidget* clone_panel_widget = nullptr;
    QPushButton* btn_clone_load_zip = nullptr;
    QLabel* lbl_clone_source_status = nullptr;
    QCheckBox* chk_clone_from_usb = nullptr;
    QComboBox* combo_clone_src_usb = nullptr;
    QPushButton* btn_clone_read_src_usb = nullptr;
    QComboBox* combo_clone_dest_usb = nullptr;
    QPushButton* btn_clone_refresh_usb = nullptr;
    QPushButton* btn_clone_connect_usb = nullptr;
    QLabel* lbl_clone_dest_status = nullptr;
    QPushButton* btn_clone_write_exec = nullptr;

    QWidget* left_prev_header = nullptr;
    QComboBox* combo_restore_preview_filter = nullptr;
    QLabel* lbl_restore_preview_summary = nullptr;
    QTreeWidget* tree_restore_preview = nullptr;

    QWidget* right_prev_header = nullptr;
    QLabel* lbl_restore_preview_slot_detail = nullptr;
    QTreeWidget* tree_restore_preview_files = nullptr;

    int m_lastTabIndex = 0;
    bool m_ignoreTabChange = false;
    bool m_ignoreSplitterHandleDrag = false;
};

} // namespace Raw2DDManager

#endif // MAIN_WINDOW_H
