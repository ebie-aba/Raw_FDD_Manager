#ifndef FAT12_TREE_WIDGET_H
#define FAT12_TREE_WIDGET_H

#include <QByteArray>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QTreeWidget>

#include <array>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Fat12Engine.h"
#include "Utils.h"

namespace Raw2HDManager {

class MainWindow;

struct SerializedFatNode {
    std::string name;
    std::optional<Raw83Name> raw_name;
    bool is_dir = false;
    uint8_t attr = 0;
    uint16_t wrt_time = 0;
    uint16_t wrt_date = 0;
    std::vector<uint8_t> data;
    std::vector<SerializedFatNode> children;
};

class Fat12TreeWidget : public QTreeWidget {
    Q_OBJECT

public:
    explicit Fat12TreeWidget(MainWindow* parent = nullptr);
    ~Fat12TreeWidget() override = default;

    bool loadFatContentsFromBytes(const std::vector<uint8_t>& slot_bytes);
    void clearFatContents();
    bool isEditableFat() const { return m_isEditableFat; }

    static bool isHostOsMetadataName(const std::string& filename_utf8);
    static bool isHostOsMetadataPath(const std::string& local_path_utf8);
    static bool isArchiveMetadataEntryPath(const std::string& entry_path_utf8);
    static std::vector<std::string> extractValidDropLocalPaths(
        const QMimeData* mime,
        bool allow_directories,
        std::string* first_blocked_path_out = nullptr
    );

    std::tuple<int, std::vector<std::string>, bool> recursiveImportPure(
        const std::string& local_path,
        const std::string& fat_dir,
        PureFat12Image& fat_img,
        std::optional<uint16_t> explicit_dir_cluster = std::nullopt,
        const std::vector<Raw83Name>& parent_raw_chain = {},
        int depth = 0
    );

    void copySelectedItems(const std::vector<QTreeWidgetItem*>& items);
    void pasteClipboardItems(QTreeWidgetItem* target_item);
    void moveSelectedToOtherBlock(const std::vector<QTreeWidgetItem*>& items);
    void createNewFolder(QTreeWidgetItem* target_item);
    void extractSelectedItems(const std::vector<QTreeWidgetItem*>& items);
    void renameItem(QTreeWidgetItem* item);
    void deleteSelectedItems(const std::vector<QTreeWidgetItem*>& items, bool record_undo = true);
    void packSelectedItemsToFront(const std::vector<QTreeWidgetItem*>& ordered_items);
    void moveItemToSpecifiedLba(QTreeWidgetItem* item);

    static QTreeWidgetItem* createFatSortableTreeItem(const QStringList& labels);
    static void applyEntryLbaDisplayToItem(QTreeWidgetItem* item, const DirEntry& ent);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private Q_SLOTS:
    void showContextMenu(const QPoint& pos);

private:
    void populateTreePure(PureFat12Image& fat_img, uint16_t dir_cluster, const std::string& path,
                          const QByteArray& parent_raw_chain_qba, QTreeWidgetItem* parent_item,
                          std::set<uint16_t>& visited_clusters, int depth);
    std::pair<std::string, std::vector<Raw83Name>> resolveTargetDirChainFromItem(
        QTreeWidgetItem* target_item
    ) const;
    std::pair<std::string, Raw83Name> prompt83CollisionChoice(
        const std::string& fat_dir,
        const Raw83Name& desired_raw,
        bool is_dir,
        bool existing_is_dir,
        const std::set<Raw83Name>& existing_norm_raws
    );
    std::vector<SerializedFatNode> serializeSelectedNodes(const std::vector<QTreeWidgetItem*>& items);
    std::tuple<std::vector<uint8_t>, int, bool> pasteNodesIntoBlockBytes(
        const std::vector<uint8_t>& target_block_bytes,
        const std::string& target_dir_disp,
        const std::vector<Raw83Name>& target_dir_raw_chain,
        const std::vector<SerializedFatNode>& nodes,
        std::set<size_t>* skipped_top_indices_out = nullptr
    );
    void recursiveExtractEntryPure(const DirEntry& info, const std::string& local_target,
                                   PureFat12Image& fat_img, std::set<uint16_t>& visited_clusters, int depth);
    void resyncBrowserFromMemorySlot();
    std::string getDesktopDir() const;

    MainWindow* m_mainWindow = nullptr;
    bool m_isEditableFat = false;
};

} // namespace Raw2HDManager

#endif // FAT12_TREE_WIDGET_H
