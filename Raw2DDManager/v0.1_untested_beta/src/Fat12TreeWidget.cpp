#include "I18nQt.h"
#include "Fat12TreeWidget.h"
#include "Constants.h"
#include "MainWindow.h"
#include "Utils.h"

#include <QAbstractButton>
#include <QLineEdit>
#include <stdexcept>
#include <QAbstractItemView>
#include <QAction>
#include <QColor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QSpinBox>
#include <QStatusBar>
#include <QUrl>
#include <QVBoxLayout>

#include <functional>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace Raw2DDManager {

namespace {

constexpr int kColName = 0;
constexpr int kColExt  = 1;
constexpr int kColSize = 2;
constexpr int kColLba  = 3;
constexpr int kColKind = 4;
constexpr int kNumericSortRole = Qt::UserRole + 10;

class FatSortableTreeWidgetItem : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;

    bool operator<(const QTreeWidgetItem& other) const override {
        const QTreeWidget* tw = treeWidget();
        const int col = tw ? tw->sortColumn() : 0;
        auto tieBreakByNameExt = [&]() -> bool {
            const int cmp_name = text(kColName).compare(other.text(kColName), Qt::CaseInsensitive);
            if (cmp_name != 0) {
                return cmp_name < 0;
            }
            return text(kColExt).compare(other.text(kColExt), Qt::CaseInsensitive) < 0;
        };

        if (col == kColSize || col == kColLba) {
            const QVariant va = data(col, kNumericSortRole);
            const QVariant vb = other.data(col, kNumericSortRole);
            if (va.isValid() && vb.isValid()) {
                const qulonglong na = va.toULongLong();
                const qulonglong nb = vb.toULongLong();
                if (na != nb) {
                    return na < nb;
                }
                return tieBreakByNameExt();
            }
            if (va.isValid() != vb.isValid()) {
                return va.isValid();
            }
            return tieBreakByNameExt();
        }
        if (col == kColName) {
            return tieBreakByNameExt();
        }
        if (col == kColExt || col == kColKind) {
            const int cmp_col = text(col).compare(other.text(col), Qt::CaseInsensitive);
            if (cmp_col != 0) {
                return cmp_col < 0;
            }
            return tieBreakByNameExt();
        }
        return QTreeWidgetItem::operator<(other);
    }
};

bool isHostOsMetadataDirComponentLower(const std::string& low) {
    if (low.empty()) return false;
    if (low == "__macosx" ||
        low == ".spotlight-v100" ||
        low == ".fseventsd" ||
        low == ".trash" ||
        low == ".trashes" ||
        low.rfind(".trash-", 0) == 0 ||
        low == ".temporaryitems" ||
        low == ".documentrevisions-v100" ||
        low == ".appledouble" ||
        low == ".appledb" ||
        low == ".appledesktop" ||
        low == ".pkinstallsandboxmanager" ||
        low == ".pkinstallsandboxmanager-systemsoftware" ||
        low == "$recycle.bin" ||
        low == "system volume information") {
        return true;
    }
    return false;
}

std::string joinFatPath(const std::string& dir_path, const std::string& name) {
    std::string base = dir_path;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) return "/" + name;
    return base + "/" + name;
}

std::vector<std::array<uint8_t, 11>> extractItemRawChain(const QTreeWidgetItem* item) {
    std::vector<std::array<uint8_t, 11>> chain;
    if (!item) return chain;
    const QByteArray qba = item->data(0, Qt::UserRole + 2).toByteArray();
    if (qba.isEmpty() || (qba.size() % 11) != 0) return chain;
    const int depth = qba.size() / 11;
    chain.reserve(static_cast<size_t>(depth));
    for (int i = 0; i < depth; ++i) {
        std::array<uint8_t, 11> seg{};
        std::memcpy(seg.data(), qba.constData() + i * 11, 11);
        chain.push_back(seg);
    }
    return chain;
}

bool isRawChainProperPrefix(
    const std::vector<std::array<uint8_t, 11>>& prefix,
    const std::vector<std::array<uint8_t, 11>>& full
) {
    if (prefix.empty() || prefix.size() >= full.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (prefix[i] != full[i]) return false;
    }
    return true;
}

std::filesystem::path chooseUniqueHostExtractPath(
    const std::filesystem::path& parent_dir,
    const std::string& desired_host_name,
    bool is_dir,
    std::set<std::string>& reserved_lower_in_dir
) {
    namespace fs = std::filesystem;
    auto isAvailable = [&](const std::string& cand_name) -> bool {
        const std::string low = toLowerAscii(cand_name);
        if (reserved_lower_in_dir.find(low) != reserved_lower_in_dir.end()) {
            return false;
        }
        const fs::path cand_disp = parent_dir / u8Path(cand_name);
        const fs::path cand_p = toHostStreamOpenPath(cand_disp);
        bool link_err = false;
        if (isBlockedHostLinkOrReparse(cand_disp, &link_err) || link_err) {
            return false;
        }
        std::error_code ec_sym;
        const fs::file_status sym_st = fs::symlink_status(cand_p, ec_sym);
        return !fs::is_symlink(sym_st) && (sym_st.type() == fs::file_type::not_found);
    };

    if (isAvailable(desired_host_name)) {
        reserved_lower_in_dir.insert(toLowerAscii(desired_host_name));
        return parent_dir / u8Path(desired_host_name);
    }

    std::string stem = desired_host_name;
    std::string ext;
    size_t dot = desired_host_name.rfind('.');
    if (!is_dir && dot != std::string::npos && dot > 0) {
        stem = desired_host_name.substr(0, dot);
        ext = desired_host_name.substr(dot);
    }
    for (int n = 1; n < 100000; ++n) {
        std::string cand = stem + "_" + std::to_string(n) + ext;
        if (isAvailable(cand)) {
            reserved_lower_in_dir.insert(toLowerAscii(cand));
            return parent_dir / u8Path(cand);
        }
    }
    throw std::runtime_error(
        Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + pathToUtf8(parent_dir / u8Path(desired_host_name))
    );
}

struct SelectedItemRef {
    std::string path;
    bool is_dir = false;
    std::vector<std::array<uint8_t, 11>> raw_chain;
    std::vector<std::array<uint8_t, 11>> norm_chain;
};

struct SelectedItemsPlan {
    std::vector<SelectedItemRef> all_refs;
    std::vector<SelectedItemRef> top_refs;
};

SelectedItemsPlan collectSelectedItemRefs(const std::vector<QTreeWidgetItem*>& items) {
    SelectedItemsPlan plan;
    std::vector<std::vector<std::array<uint8_t, 11>>> selected_dir_norm_chains;
    std::set<std::pair<std::vector<std::array<uint8_t, 11>>, std::string>> seen_keys;

    for (QTreeWidgetItem* it : items) {
        if (!it) continue;
        std::string p = it->data(0, Qt::UserRole).toString().toStdString();
        bool is_d = it->data(0, Qt::UserRole + 1).toBool();
        auto rc = extractItemRawChain(it);
        if (p.empty() || rc.empty()) continue;
        auto nc = normalizeRawChainForCompare(rc);
        if (!seen_keys.insert({nc, p}).second) continue;
        if (is_d) {
            selected_dir_norm_chains.push_back(nc);
        }
        plan.all_refs.push_back(SelectedItemRef{std::move(p), is_d, std::move(rc), std::move(nc)});
    }

    for (const auto& ref : plan.all_refs) {
        bool has_anc = false;
        for (const auto& anc_nc : selected_dir_norm_chains) {
            if (isRawChainProperPrefix(anc_nc, ref.norm_chain)) {
                has_anc = true;
                break;
            }
        }
        if (!has_anc) {
            plan.top_refs.push_back(ref);
        }
    }
    return plan;
}

std::vector<SerializedFatNode> serializeTopRefsFromFatImage(
    PureFat12Image& fat_img,
    const std::vector<SelectedItemRef>& top_refs
) {
    std::set<uint16_t> visited_clusters;
    std::function<SerializedFatNode(const DirEntry&, int)> readFromEntry =
        [&](const DirEntry& info, int depth) -> SerializedFatNode {
            SerializedFatNode node;
            node.name = info.name;
            node.raw_name = info.raw_name;
            node.is_dir = info.is_dir;
            node.attr = info.attr;
            node.wrt_time = info.wrt_time;
            node.wrt_date = info.wrt_date;
            if (info.is_dir) {
                if (depth < MAX_FAT_DIR_DEPTH && info.start_cluster >= 2 && info.start_cluster <= fat_img.maxCluster() &&
                    visited_clusters.insert(info.start_cluster).second) {
                    for (const auto& ch : fat_img.listDirEntries(info.start_cluster)) {
                        node.children.push_back(readFromEntry(ch, depth + 1));
                    }
                }
            } else {
                node.data = fat_img.readFileFromEntry(info);
            }
            return node;
        };

    std::vector<SerializedFatNode> out;
    out.reserve(top_refs.size());
    for (const auto& ref : top_refs) {
        auto [_, info] = fat_img.resolveRawChain(ref.raw_chain);
        (void)_;
        out.push_back(readFromEntry(info, 0));
    }
    return out;
}

} // namespace

bool Fat12TreeWidget::isHostOsMetadataName(const std::string& filename_utf8) {
    if (filename_utf8.empty()) return false;
    // macOS AppleDouble リソースフォーク (._*)
    if (filename_utf8.size() >= 2 && filename_utf8[0] == '.' && filename_utf8[1] == '_') {
        return true;
    }
    const std::string low = toLowerAscii(filename_utf8);
    // macOS (Ventura以前等) の iCloud Drive 未実体プレースホルダー (.<name>.icloud)
    if (low.size() > 8 && low[0] == '.' && low.compare(low.size() - 7, 7, ".icloud") == 0) {
        return true;
    }
    if (low == ".ds_store" ||
        low == ".volumeicon.icns" ||
        low == ".apdisk" ||
        low == "thumbs.db" ||
        low == "ehthumbs.db" ||
        low == "ehthumbs_vista.db" ||
        low == "desktop.ini") {
        return true;
    }
    return isHostOsMetadataDirComponentLower(low);
}

namespace {

bool isMetadataTokenizedPathImpl(const std::string& raw_path, bool treat_backslash_as_sep) {
    if (raw_path.empty()) return false;
    auto isSep = [treat_backslash_as_sep](char ch) noexcept -> bool {
        return ch == '/' || (treat_backslash_as_sep && ch == '\\');
    };
    std::string clean = raw_path;
    while (clean.size() > 1 && isSep(clean.back())) {
        if (treat_backslash_as_sep && clean.size() == 3 &&
            std::isalpha(static_cast<unsigned char>(clean[0])) && clean[1] == ':') {
            break;
        }
        clean.pop_back();
    }

    std::string last_comp;
    size_t pos = 0;
    bool first_token = true;
    while (pos < clean.size()) {
        while (pos < clean.size() && isSep(clean[pos])) {
            ++pos;
        }
        if (pos >= clean.size()) {
            break;
        }
        const size_t next_sep = treat_backslash_as_sep
            ? clean.find_first_of("/\\", pos)
            : clean.find('/', pos);
        std::string comp = (next_sep == std::string::npos)
            ? clean.substr(pos)
            : clean.substr(pos, next_sep - pos);
        if (treat_backslash_as_sep && first_token && pos == 0 && comp.size() > 2 &&
            std::isalpha(static_cast<unsigned char>(comp[0])) && comp[1] == ':') {
            comp = comp.substr(2);
        }
        first_token = false;
        last_comp = comp;
        if (isHostOsMetadataDirComponentLower(toLowerAscii(comp))) {
            return true;
        }
        if (next_sep == std::string::npos) {
            break;
        }
        pos = next_sep + 1;
    }
    if (!last_comp.empty() && Fat12TreeWidget::isHostOsMetadataName(last_comp)) {
        return true;
    }
    return false;
}

} // namespace

bool Fat12TreeWidget::isHostOsMetadataPath(const std::string& local_path_utf8) {
#ifdef _WIN32
    return isMetadataTokenizedPathImpl(local_path_utf8, true);
#else
    return isMetadataTokenizedPathImpl(local_path_utf8, false);
#endif
}

bool Fat12TreeWidget::isArchiveMetadataEntryPath(const std::string& entry_path_utf8) {
    // ZIP/アーカイブコンテナ内のエントリ名は作成元OSを問わず '/' と '\\' の双方が区切りになり得る
    return isMetadataTokenizedPathImpl(entry_path_utf8, true);
}

std::vector<std::string> Fat12TreeWidget::extractValidDropLocalPaths(
    const QMimeData* mime,
    bool allow_directories,
    std::string* first_blocked_path_out
) {
    if (first_blocked_path_out) {
        first_blocked_path_out->clear();
    }
    std::vector<std::string> out;
    if (!mime || !mime->hasUrls()) return out;
    std::set<std::string> seen;
    namespace fs = std::filesystem;
    for (const QUrl& url : mime->urls()) {
        if (!url.isLocalFile()) continue;
        const QString local = url.toLocalFile();
        if (local.isEmpty()) continue;
        const std::string raw_clean = stripTrailingSlashesKeepRoot(
            stripHostExtendedPathPrefix(local.toStdString())
        );
        if (raw_clean.empty()) continue;
        if (isHostOsMetadataPath(raw_clean)) continue;
        // lexically_normal() で ".." が畳み込まれる前の生パスに対してトップダウン検査を実施
        bool link_err = false;
        if (isBlockedHostLinkOrReparse(raw_clean, &link_err) || link_err) {
            if (first_blocked_path_out && first_blocked_path_out->empty()) {
                *first_blocked_path_out = raw_clean;
            }
            continue;
        }
        const std::string norm = stripTrailingSlashesKeepRoot(
            pathToUtf8(u8Path(raw_clean).lexically_normal())
        );
        if (norm.empty() || seen.count(norm) > 0) continue;
        if (isHostOsMetadataPath(norm)) continue;
        link_err = false;
        if (isBlockedHostLinkOrReparse(norm, &link_err) || link_err) {
            if (first_blocked_path_out && first_blocked_path_out->empty()) {
                *first_blocked_path_out = raw_clean;
            }
            continue;
        }
        const fs::path p_obj = toHostStreamOpenPath(norm);
        std::error_code ec;
        const bool is_reg = fs::is_regular_file(p_obj, ec);
        const bool is_dir = !is_reg && !ec && fs::is_directory(p_obj, ec);
        if ((is_reg || (allow_directories && is_dir)) && !ec) {
            seen.insert(norm);
            out.push_back(norm);
        } else if (first_blocked_path_out && first_blocked_path_out->empty()) {
            *first_blocked_path_out = raw_clean;
        }
    }
    return out;
}

QTreeWidgetItem* Fat12TreeWidget::createFatSortableTreeItem(const QStringList& labels) {
    return new FatSortableTreeWidgetItem(labels);
}

void Fat12TreeWidget::applyEntryLbaDisplayToItem(QTreeWidgetItem* item, const DirEntry& ent) {
    if (!item) return;
    if (!ent.is_dir) {
        item->setData(kColSize, kNumericSortRole, static_cast<qulonglong>(ent.size));
    }
    if (ent.cluster_count == 0 || ent.lba_spans.empty()) {
        item->setText(kColLba, QStringLiteral("--"));
        item->setData(kColLba, kNumericSortRole, QVariant());
        item->setToolTip(kColLba, Raw2DDManager::I18nQt::trQ("セクタ未割当（0 Bytes）"));
        return;
    }

    item->setData(kColLba, kNumericSortRole, static_cast<qulonglong>(ent.start_lba));

    QStringList span_parts;
    span_parts.reserve(static_cast<int>(ent.lba_spans.size()));
    for (const auto& sp : ent.lba_spans) {
        if (sp.start_lba == sp.end_lba) {
            span_parts.push_back(QString::number(sp.start_lba));
        } else {
            span_parts.push_back(QStringLiteral("%1-%2").arg(sp.start_lba).arg(sp.end_lba));
        }
    }
    const QString spans_joined = QStringLiteral("LBA ") + span_parts.join(QStringLiteral(", "));

    if (ent.is_contiguous) {
        if (ent.start_lba == ent.end_lba) {
            item->setText(kColLba, QStringLiteral("LBA %1").arg(ent.start_lba));
        } else {
            item->setText(kColLba, QStringLiteral("LBA %1 - %2").arg(ent.start_lba).arg(ent.end_lba));
        }
        item->setToolTip(
            kColLba,
            Raw2DDManager::I18nQt::trQ("連続配置 (%1 クラスタ): %2")
                .arg(ent.cluster_count)
                .arg(spans_joined)
        );
    } else {
        item->setText(
            kColLba,
            Raw2DDManager::I18nQt::trQ("LBA %1 -> %2 (断片:%3)")
                .arg(ent.start_lba)
                .arg(ent.end_lba)
                .arg(ent.fragment_count)
        );
        item->setForeground(kColLba, QColor("#b45309"));
        item->setToolTip(
            kColLba,
            Raw2DDManager::I18nQt::trQ("断片化 (%1 区間 / 計 %2 クラスタ): %3")
                .arg(ent.fragment_count)
                .arg(ent.cluster_count)
                .arg(spans_joined)
        );
    }
}

Fat12TreeWidget::Fat12TreeWidget(MainWindow* parent)
    : QTreeWidget(parent), m_mainWindow(parent) {
    setColumnCount(5);
    setHeaderLabels({
        Raw2DDManager::I18n::tr("名前"),
        Raw2DDManager::I18n::tr("拡張子"),
        Raw2DDManager::I18n::tr("サイズ (Bytes)"),
        Raw2DDManager::I18n::tr("配置LBAセクタ"),
        Raw2DDManager::I18n::tr("種類")
    });
    setSortingEnabled(false);

    setItemsExpandable(true);
    setRootIsDecorated(true);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setSelectionMode(QAbstractItemView::ExtendedSelection);

    setAcceptDrops(true);
    viewport()->setAcceptDrops(true);
    setDragEnabled(false);
    setDropIndicatorShown(true);

    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, &Fat12TreeWidget::showContextMenu);
}

void Fat12TreeWidget::clearFatContents() {
    setSortingEnabled(false);
    if (header()) {
        header()->setSortIndicatorShown(false);
    }
    clear();
    m_isEditableFat = false;
}

bool Fat12TreeWidget::loadFatContentsFromBytes(const std::vector<uint8_t>& slot_bytes) {
    const QVariant saved_col_v = property("_raw2dd_sort_col");
    const int prev_sort_col = saved_col_v.isValid() ? saved_col_v.toInt() : -1;
    const Qt::SortOrder prev_sort_ord =
        static_cast<Qt::SortOrder>(property("_raw2dd_sort_order").toInt());

    clearFatContents();
    if (slot_bytes.size() < 512) {
        return false;
    }

    if (!isGenericFat12Block(slot_bytes)) {
        auto* info_item = createFatSortableTreeItem({
            Raw2DDManager::I18n::tr("(非標準 / 独自IPLディスク)"),
            "",
            "",
            QStringLiteral("--"),
            Raw2DDManager::I18n::tr("🔒 保護中")
        });
        info_item->setForeground(kColName, QColor("#666666"));
        info_item->setForeground(kColKind, QColor("#cc6600"));
        addTopLevelItem(info_item);
        return false;
    }

    try {
        auto fat_img = PureFat12Image::fromBytes(slot_bytes, SLOT_DATA_MAX_SIZE);
        std::set<uint16_t> visited_clusters;
        populateTreePure(*fat_img, 0, "/", QByteArray(), invisibleRootItem(), visited_clusters, 0);
        expandAll();
        const bool keep_active_sort = (prev_sort_col >= 0 && prev_sort_col < columnCount());
        if (header()) {
            header()->setSortIndicator(keep_active_sort ? prev_sort_col : -1,
                                       keep_active_sort ? prev_sort_ord : Qt::AscendingOrder);
        }
        setSortingEnabled(true);
        if (keep_active_sort) {
            sortItems(prev_sort_col, prev_sort_ord);
        }
        m_isEditableFat = true;
        return true;
    } catch (const std::exception& e) {
        auto* info_item = createFatSortableTreeItem({
            Raw2DDManager::I18nQt::trQ("(FAT12解析対象外: %1)").arg(QString::fromUtf8(e.what())),
            "",
            "",
            QStringLiteral("--"),
            Raw2DDManager::I18n::tr("🔒 保護中")
        });
        info_item->setForeground(kColName, QColor("#666666"));
        info_item->setForeground(kColKind, QColor("#cc6600"));
        addTopLevelItem(info_item);
        return false;
    }
}

void Fat12TreeWidget::resyncBrowserFromMemorySlot() {
    if (m_mainWindow && m_mainWindow->current_vfd_index.has_value()) {
        const int idx = *m_mainWindow->current_vfd_index;
        if (idx >= 0 && static_cast<size_t>(idx) < m_mainWindow->vfd_blocks.size() &&
            m_mainWindow->vfd_blocks[static_cast<size_t>(idx)] != nullptr) {
            m_mainWindow->syncActiveVfdToBrowser(idx);
            return;
        }
    }
    clearFatContents();
}

void Fat12TreeWidget::populateTreePure(PureFat12Image& fat_img, uint16_t dir_cluster, const std::string& path,
                                       const QByteArray& parent_raw_chain_qba, QTreeWidgetItem* parent_item,
                                       std::set<uint16_t>& visited_clusters, int depth) {
    if (depth > MAX_FAT_DIR_DEPTH) return;
    auto entries = fat_img.listDirEntries(dir_cluster);
    for (const auto& ent : entries) {
        auto [disp_stem, disp_ext] = raw83ToDisplayStemExt(ent.raw_name);
        std::string disp_full = raw83ToDisplayUtf8(ent.raw_name);
        std::string full_path = joinFatPath(path, disp_full);
        QByteArray chain_qba = parent_raw_chain_qba;
        chain_qba.append(reinterpret_cast<const char*>(ent.raw_name.data()), 11);
        if (ent.is_dir) {
            auto* item = createFatSortableTreeItem({
                QString::fromStdString(disp_full),
                "",
                "",
                QStringLiteral("--"),
                Raw2DDManager::I18n::tr("📁 フォルダ")
            });
            applyEntryLbaDisplayToItem(item, ent);
            item->setData(0, Qt::UserRole, QString::fromStdString(full_path));
            item->setData(0, Qt::UserRole + 1, true);
            item->setData(0, Qt::UserRole + 2, chain_qba);
            parent_item->addChild(item);
            if (ent.start_cluster >= 2 && ent.start_cluster <= fat_img.maxCluster() &&
                visited_clusters.insert(ent.start_cluster).second) {
                populateTreePure(fat_img, ent.start_cluster, full_path, chain_qba, item, visited_clusters, depth + 1);
            }
        } else {
            auto* item = createFatSortableTreeItem({
                QString::fromStdString(disp_stem),
                QString::fromStdString(disp_ext),
                QString::number(ent.size),
                QStringLiteral("--"),
                Raw2DDManager::I18n::tr("📄 ファイル")
            });
            applyEntryLbaDisplayToItem(item, ent);
            item->setData(0, Qt::UserRole, QString::fromStdString(full_path));
            item->setData(0, Qt::UserRole + 1, false);
            item->setData(0, Qt::UserRole + 2, chain_qba);
            parent_item->addChild(item);
        }
    }
}

void Fat12TreeWidget::dragEnterEvent(QDragEnterEvent* event) {
    std::string blocked_path;
    const auto valid = extractValidDropLocalPaths(event->mimeData(), true, &blocked_path);
    if (m_isEditableFat && (!valid.empty() || !blocked_path.empty())) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->ignore();
    }
}

void Fat12TreeWidget::dragMoveEvent(QDragMoveEvent* event) {
    std::string blocked_path;
    const auto valid = extractValidDropLocalPaths(event->mimeData(), true, &blocked_path);
    if (m_isEditableFat && (!valid.empty() || !blocked_path.empty())) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->ignore();
    }
}

void Fat12TreeWidget::dropEvent(QDropEvent* event) {
    if (!m_mainWindow || !m_isEditableFat) {
        event->ignore();
        return;
    }
    std::string blocked_path;
    auto valid_paths = extractValidDropLocalPaths(event->mimeData(), true, &blocked_path);
    if (!blocked_path.empty()) {
        event->ignore();
        const std::string err_msg = std::string(Raw2DDManager::I18n::tr("ファイルを開けません: ")) + blocked_path;
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("ファイル追加エラー"), QString::fromUtf8(err_msg.c_str()));
        return;
    }
    if (valid_paths.empty()) {
        event->ignore();
        return;
    }
    const auto* slot_bytes = m_mainWindow->activeSlotBytes();
    if (!m_mainWindow->current_vfd_index.has_value() || !slot_bytes) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("未選択エラー"), Raw2DDManager::I18n::tr("先に左側のリストをダブルクリックして、追加先の仮想FDを展開してください。"));
        event->ignore();
        return;
    }
    const int active_idx = *m_mainWindow->current_vfd_index;

    QTreeWidgetItem* target_item = itemAt(event->position().toPoint());
    auto [target_dir, target_raw_chain] = resolveTargetDirChainFromItem(target_item);

    std::vector<std::string> skipped_paths;
    int added_count = 0;
    bool cancelled = false;

    try {
        auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        auto [_, target_dir_info] = fat_img->resolveRawChain(target_raw_chain);
        (void)_;
        uint16_t target_cluster = target_dir_info.start_cluster;

        const int start_depth = static_cast<int>(target_raw_chain.size());
        for (const auto& local_path : valid_paths) {
            auto [c, s, abort] = recursiveImportPure(local_path, target_dir, *fat_img, target_cluster, target_raw_chain, start_depth);
            added_count += c;
            skipped_paths.insert(skipped_paths.end(), s.begin(), s.end());
            if (abort) {
                cancelled = true;
                break;
            }
        }
        if (added_count > 0) {
            if (!m_mainWindow->commitActiveSlotBytes(active_idx, fat_img->buffer(), true)) {
                resyncBrowserFromMemorySlot();
                event->ignore();
                return;
            }
        } else {
            resyncBrowserFromMemorySlot();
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
                Raw2DDManager::I18nQt::trQ("MS-DOSのパス最大長（%1文字）を超過したためスキップしました:\n\n%2")
                    .arg(static_cast<int>(MAX_DOS_PATH_LEN))
                    .arg(list_txt)
            );
        }

        if (cancelled && added_count == 0) {
            m_mainWindow->statusBar()->showMessage(Raw2DDManager::I18n::tr("同名ファイルの衝突により追加を中止しました。"));
            event->ignore();
        } else {
            if (cancelled) {
                m_mainWindow->statusBar()->showMessage(
                    Raw2DDManager::I18nQt::trQ("%1 個のアイテムを追加後、途中で中止しました。[保留中]").arg(added_count)
                );
            } else {
                m_mainWindow->statusBar()->showMessage(
                    Raw2DDManager::I18nQt::trQ("%1 個のアイテムを仮想FD内に追加しました。[保留中]").arg(added_count)
                );
            }
            event->setDropAction(Qt::CopyAction);
            event->accept();
        }
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("ファイル追加エラー"), QString::fromUtf8(e.what()));
        event->ignore();
    }
}

std::pair<std::string, Raw83Name> Fat12TreeWidget::prompt83CollisionChoice(
    const std::string& fat_dir,
    const Raw83Name& desired_raw,
    bool is_dir,
    bool existing_is_dir,
    const std::set<Raw83Name>& existing_norm_raws
) {
    const Raw83Name renumbered_raw = generateUniqueRaw83Name(desired_raw, is_dir, existing_norm_raws);
    const std::string desired_disp = raw83ToDisplayUtf8(desired_raw);
    const std::string renumbered_disp = raw83ToDisplayUtf8(renumbered_raw);

    QMessageBox msg(this);
    msg.setIcon(QMessageBox::Warning);
    msg.setWindowTitle(Raw2DDManager::I18n::tr("同名アイテムの重複確認 (8.3形式)"));

    QString kind_label = is_dir ? Raw2DDManager::I18n::tr("フォルダ") : Raw2DDManager::I18n::tr("ファイル");
    std::string dos_subpath = unescapePuaForDisplay(fat_dir);
    std::replace(dos_subpath.begin(), dos_subpath.end(), '/', '\\');
    QString loc_label = (fat_dir == "/") ? Raw2DDManager::I18n::tr("ルート (A:\\)") : QString("A:%1").arg(QString::fromStdString(dos_subpath));

    msg.setText(
        Raw2DDManager::I18nQt::trQ("同一領域内に同名の8.3%1が既に存在します。\n\n場所: %2\n対象名: %3\n連番候補: %4\n\n処理を選択してください。")
            .arg(kind_label)
            .arg(loc_label)
            .arg(QString::fromStdString(desired_disp))
            .arg(QString::fromStdString(renumbered_disp))
    );

    QString overwrite_label = (is_dir && existing_is_dir) ? Raw2DDManager::I18n::tr("上書き (フォルダ統合)") : Raw2DDManager::I18n::tr("上書き");
    QPushButton* btn_overwrite = msg.addButton(overwrite_label, QMessageBox::AcceptRole);
    QPushButton* btn_renumber = msg.addButton(
        Raw2DDManager::I18nQt::trQ("連番 (%1)").arg(QString::fromStdString(renumbered_disp)),
        QMessageBox::ActionRole
    );
    QPushButton* btn_skip = msg.addButton(Raw2DDManager::I18n::tr("スキップ"), QMessageBox::ActionRole);
    QPushButton* btn_cancel = msg.addButton(Raw2DDManager::I18n::tr("中止"), QMessageBox::RejectRole);
    msg.setDefaultButton(btn_cancel);

    if (is_dir != existing_is_dir) {
        btn_overwrite->setEnabled(false);
    }

    msg.exec();
    QAbstractButton* clicked = msg.clickedButton();
    if (clicked == btn_overwrite) {
        return {"OVERWRITE", desired_raw};
    }
    if (clicked == btn_renumber) {
        return {"RENUMBER", renumbered_raw};
    }
    if (clicked == btn_skip) {
        return {"SKIP", desired_raw};
    }
    return {"CANCEL", desired_raw};
}

std::tuple<int, std::vector<std::string>, bool> Fat12TreeWidget::recursiveImportPure(
    const std::string& local_path,
    const std::string& fat_dir,
    PureFat12Image& fat_img,
    std::optional<uint16_t> explicit_dir_cluster,
    const std::vector<Raw83Name>& parent_raw_chain,
    int depth
) {
    namespace fs = std::filesystem;
    int added = 0;
    std::vector<std::string> skipped;

    const std::string clean_str = stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(local_path));
    const std::string basename = pathToUtf8(u8Path(clean_str).filename());
    if (basename.empty() || isHostOsMetadataName(basename) || isHostOsMetadataPath(clean_str)) {
        return {0, {}, false};
    }

    const fs::path lp = toHostStreamOpenPath(clean_str);
    bool link_err = false;
    if (isBlockedHostLinkOrReparse(clean_str, &link_err) || link_err) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + clean_str);
    }
    std::error_code ec;
    if (depth > MAX_FAT_DIR_DEPTH) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。")
        );
    }

    const bool is_dir = fs::is_directory(lp, ec);
    const bool is_reg = !is_dir && fs::is_regular_file(lp, ec);
    if (!is_dir && !is_reg) {
        return {0, {}, false};
    }

    const uint64_t max_vol_data_bytes = (fat_img.maxCluster() >= 2)
        ? (static_cast<uint64_t>(fat_img.maxCluster() - 1) * static_cast<uint64_t>(fat_img.clusterSize()))
        : 0ULL;
    std::error_code sz_ec;
    uintmax_t reg_fsize_hint = 0;
    if (is_reg) {
        reg_fsize_hint = fs::file_size(lp, sz_ec);
        if (!sz_ec && reg_fsize_hint > max_vol_data_bytes) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("ファイルサイズが仮想FDの最大データ容量を超えています (ファイル: ") +
                std::to_string(reg_fsize_hint) + " Bytes / " +
                Raw2DDManager::I18n::tr("上限: ") + std::to_string(max_vol_data_bytes) + " Bytes): " + basename
            );
        }
    }

    Raw83Name target_raw = makeRaw83FromHostName(basename, is_dir);

    uint16_t dir_cluster = 0;
    if (explicit_dir_cluster.has_value()) {
        dir_cluster = *explicit_dir_cluster;
    } else if (!parent_raw_chain.empty()) {
        auto [_, dir_info] = fat_img.resolveRawChain(parent_raw_chain);
        (void)_;
        dir_cluster = dir_info.start_cluster;
    } else {
        auto [_, dir_info] = fat_img.resolvePath(fat_dir);
        (void)_;
        dir_cluster = dir_info.start_cluster;
    }

    auto dir_entries = fat_img.listDirEntries(dir_cluster);
    std::map<Raw83Name, DirEntry> existing_raw_map;
    std::set<Raw83Name> existing_norm_raws;
    for (const auto& e : dir_entries) {
        const auto norm = normalizeRaw83ForCompare(e.raw_name);
        existing_raw_map[norm] = e;
        existing_norm_raws.insert(norm);
    }

    const auto desired_raw_key = normalizeRaw83ForCompare(target_raw);
    if (existing_raw_map.count(desired_raw_key) > 0) {
        const DirEntry& existing_ent = existing_raw_map[desired_raw_key];
        existing_norm_raws.insert(desired_raw_key);
        auto [action, resolved_raw] = prompt83CollisionChoice(
            fat_dir, target_raw, is_dir, existing_ent.is_dir, existing_norm_raws
        );
        if (action == "CANCEL") {
            return {added, skipped, true};
        }
        if (action == "SKIP") {
            return {added, skipped, false};
        }
        target_raw = resolved_raw;
    }

    const std::string disp_name = raw83ToDisplayUtf8(target_raw);
    const std::string target_path = joinFatPath(fat_dir, disp_name);
    if (!checkDosPathLimitRawChain(parent_raw_chain, target_raw)) {
        skipped.push_back(target_path);
        return {added, skipped, false};
    }

    if (is_reg) {
        std::ifstream ifs(lp, std::ios::binary);
        if (!ifs) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + local_path);
        }
        std::vector<uint8_t> data;
        if (!sz_ec && reg_fsize_hint > 0 && reg_fsize_hint <= max_vol_data_bytes) {
            data.reserve(static_cast<size_t>(reg_fsize_hint));
        }
        char chunk[16384];
        while (ifs) {
            ifs.read(chunk, sizeof(chunk));
            const std::streamsize got = ifs.gcount();
            if (got <= 0) break;
            if (data.size() + static_cast<size_t>(got) > static_cast<size_t>(max_vol_data_bytes)) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::tr("ファイルサイズが仮想FDの最大データ容量を超えています (ファイル: ") +
                    std::to_string(data.size() + static_cast<size_t>(got)) + " Bytes / " +
                    Raw2DDManager::I18n::tr("上限: ") + std::to_string(max_vol_data_bytes) + " Bytes): " + basename
                );
            }
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(chunk), reinterpret_cast<const uint8_t*>(chunk) + got);
        }
        if (!ifs.eof() && ifs.fail()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + local_path);
        }
        fat_img.writeFileInCluster(dir_cluster, disp_name, data, std::nullopt, std::nullopt, target_raw);
        ++added;
    } else if (is_dir) {
        uint16_t sub_cluster = fat_img.makeDirInCluster(dir_cluster, disp_name, std::nullopt, std::nullopt, target_raw);
        ++added;
        std::vector<Raw83Name> next_chain = parent_raw_chain;
        next_chain.push_back(target_raw);

        std::error_code iter_ec;
        fs::directory_iterator it(lp, fs::directory_options::skip_permission_denied, iter_ec);
        fs::directory_iterator end_it;
        while (!iter_ec && it != end_it) {
            const fs::path child_p = it->path();
            const std::string child_name = pathToUtf8(child_p.filename());
            if (!isHostOsMetadataName(child_name)) {
                const std::string child_clean =
                    stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(pathToUtf8(child_p)));
                if (!isHostOsMetadataPath(child_clean)) {
                    bool child_link_err = false;
                    if (isBlockedHostLinkOrReparse(child_clean, &child_link_err) || child_link_err) {
                        throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + child_clean);
                    }
                    auto [c_add, c_skip, abort] = recursiveImportPure(
                        child_clean,
                        target_path, fat_img, sub_cluster, next_chain, depth + 1
                    );
                    added += c_add;
                    skipped.insert(skipped.end(), c_skip.begin(), c_skip.end());
                    if (abort) {
                        return {added, skipped, true};
                    }
                }
            }
            it.increment(iter_ec);
        }
        if (iter_ec) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + clean_str);
        }
    }
    return {added, skipped, false};
}

std::pair<std::string, std::vector<std::array<uint8_t, 11>>>
Fat12TreeWidget::resolveTargetDirChainFromItem(QTreeWidgetItem* target_item) const {
    if (target_item) {
        std::string item_path = target_item->data(0, Qt::UserRole).toString().toStdString();
        bool is_dir = target_item->data(0, Qt::UserRole + 1).toBool();
        auto chain = extractItemRawChain(target_item);
        if (!item_path.empty()) {
            if (is_dir) {
                return {item_path, std::move(chain)};
            }
            if (!chain.empty()) {
                chain.pop_back();
            }
            size_t pos = item_path.rfind('/');
            if (pos != std::string::npos && pos > 0) {
                return {item_path.substr(0, pos), std::move(chain)};
            }
            return {"/", {}};
        }
    }
    return {"/", {}};
}

std::vector<SerializedFatNode> Fat12TreeWidget::serializeSelectedNodes(const std::vector<QTreeWidgetItem*>& items) {
    const auto plan = collectSelectedItemRefs(items);
    const auto* slot_bytes = m_mainWindow ? m_mainWindow->activeSlotBytes() : nullptr;
    if (plan.top_refs.empty() || !slot_bytes) {
        return {};
    }
    auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
    return serializeTopRefsFromFatImage(*fat_img, plan.top_refs);
}

std::tuple<std::vector<uint8_t>, int, bool> Fat12TreeWidget::pasteNodesIntoBlockBytes(
    const std::vector<uint8_t>& target_block_bytes,
    const std::string& target_dir_disp,
    const std::vector<Raw83Name>& target_dir_raw_chain,
    const std::vector<SerializedFatNode>& nodes,
    std::set<size_t>* skipped_top_indices_out
) {
    auto fat_img = PureFat12Image::fromBytes(target_block_bytes);
    auto [_, start_dir_info] = fat_img->resolveRawChain(target_dir_raw_chain);
    (void)_;
    const uint16_t root_target_cluster = start_dir_info.start_cluster;

    int written_count = 0;
    bool current_top_had_skip = false;

    std::function<bool(const SerializedFatNode&, uint16_t, const std::string&, const std::vector<Raw83Name>&, int)> writeNode =
        [&](const SerializedFatNode& node, uint16_t parent_cluster, const std::string& parent_dir,
            const std::vector<Raw83Name>& parent_chain, int depth) -> bool {
            if (depth > MAX_FAT_DIR_DEPTH) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。")
                );
            }
            auto dir_entries = fat_img->listDirEntries(parent_cluster);
            std::map<Raw83Name, DirEntry> existing_raw_map;
            std::set<Raw83Name> existing_norm_raws;
            for (const auto& e : dir_entries) {
                const auto norm = normalizeRaw83ForCompare(e.raw_name);
                existing_raw_map[norm] = e;
                existing_norm_raws.insert(norm);
            }

            Raw83Name target_raw = node.raw_name.has_value()
                ? *node.raw_name
                : makeRaw83FromHostName(node.name, node.is_dir);
            const auto desired_raw_key = normalizeRaw83ForCompare(target_raw);

            if (existing_raw_map.count(desired_raw_key) > 0) {
                const DirEntry& existing_ent = existing_raw_map[desired_raw_key];
                existing_norm_raws.insert(desired_raw_key);
                auto [action, resolved_raw] = prompt83CollisionChoice(
                    parent_dir, target_raw, node.is_dir, existing_ent.is_dir, existing_norm_raws
                );
                if (action == "CANCEL") {
                    return true;
                }
                if (action == "SKIP") {
                    current_top_had_skip = true;
                    return false;
                }
                target_raw = resolved_raw;
            }

            const std::string disp_name = raw83ToDisplayUtf8(target_raw);
            const std::string dest_path = joinFatPath(parent_dir, disp_name);
            if (!checkDosPathLimitRawChain(parent_chain, target_raw)) {
                throw std::runtime_error(Raw2DDManager::I18n::tr("MS-DOSパス最大長(") + std::to_string(MAX_DOS_PATH_LEN) +
                                         Raw2DDManager::I18n::tr("文字)を超過します: ") + dest_path);
            }

            const std::optional<uint8_t> pres_attr = (node.attr != 0) ? std::optional<uint8_t>(node.attr) : std::nullopt;
            const std::optional<std::pair<uint16_t, uint16_t>> pres_dt =
                (node.wrt_date != 0 || node.wrt_time != 0)
                    ? std::optional<std::pair<uint16_t, uint16_t>>(std::make_pair(node.wrt_time, node.wrt_date))
                    : std::nullopt;

            if (node.is_dir) {
                uint16_t sub_cluster = fat_img->makeDirInCluster(parent_cluster, disp_name, pres_attr, pres_dt, target_raw);
                ++written_count;
                std::vector<Raw83Name> next_chain = parent_chain;
                next_chain.push_back(target_raw);
                for (const auto& ch : node.children) {
                    if (writeNode(ch, sub_cluster, dest_path, next_chain, depth + 1)) return true;
                }
            } else {
                fat_img->writeFileInCluster(parent_cluster, disp_name, node.data, pres_attr, pres_dt, target_raw);
                ++written_count;
            }
            return false;
        };

    const int base_depth = static_cast<int>(target_dir_raw_chain.size());
    for (size_t idx = 0; idx < nodes.size(); ++idx) {
        const auto& nd = nodes[idx];
        current_top_had_skip = false;
        if (writeNode(nd, root_target_cluster, target_dir_disp, target_dir_raw_chain, base_depth)) {
            return {fat_img->buffer(), written_count, true};
        }
        if (current_top_had_skip && skipped_top_indices_out) {
            skipped_top_indices_out->insert(idx);
        }
    }
    return {fat_img->buffer(), written_count, false};
}

void Fat12TreeWidget::copySelectedItems(const std::vector<QTreeWidgetItem*>& items) {
    if (items.empty() || !m_isEditableFat) return;
    try {
        m_mainWindow->fat_clipboard = serializeSelectedNodes(items);
        m_mainWindow->statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 件のアイテムをクリップボードにコピーしました。").arg(m_mainWindow->fat_clipboard.size())
        );
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("コピーエラー"), Raw2DDManager::I18nQt::trQ("コピーに失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
}

void Fat12TreeWidget::pasteClipboardItems(QTreeWidgetItem* target_item) {
    if (!m_mainWindow || m_mainWindow->fat_clipboard.empty() || !m_isEditableFat) return;
    if (!m_mainWindow->current_vfd_index.has_value()) return;
    int src_idx = *m_mainWindow->current_vfd_index;
    if (src_idx < 0 || static_cast<size_t>(src_idx) >= m_mainWindow->vfd_blocks.size() ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr) {
        return;
    }

    auto [target_dir, target_raw_chain] = resolveTargetDirChainFromItem(target_item);
    if (src_idx < 0 || static_cast<size_t>(src_idx) >= m_mainWindow->vfd_blocks.size() ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr) {
        return;
    }
    try {
        auto [updated_buf, written_count, cancelled] = pasteNodesIntoBlockBytes(
            *m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)],
            target_dir,
            target_raw_chain,
            m_mainWindow->fat_clipboard
        );
        if (!m_mainWindow->current_vfd_index.has_value() ||
            *m_mainWindow->current_vfd_index != src_idx ||
            src_idx < 0 ||
            static_cast<size_t>(src_idx) >= m_mainWindow->vfd_blocks.size() ||
            m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr) {
            return;
        }
        if (written_count > 0) {
            std::vector<uint8_t> final_buf = applySlotPlacementRules(updated_buf, src_idx);
            m_mainWindow->recordState();
            m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] =
                std::make_unique<std::vector<uint8_t>>(std::move(final_buf));
            m_mainWindow->syncActiveVfdToBrowser(src_idx);
        }
        if (cancelled && written_count == 0) {
            m_mainWindow->statusBar()->showMessage(Raw2DDManager::I18n::tr("同名ファイルの衝突によりペーストを中止しました。"));
        } else if (cancelled) {
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("仮想FD %1 (%2) へ %3 件ペースト後、途中で中止しました。[保留中]")
                    .arg(src_idx, 3, 10, QChar('0'))
                    .arg(QString::fromStdString(target_dir))
                    .arg(written_count)
            );
        } else {
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("仮想FD %1 (%2) へ %3 件ペーストしました。[保留中]")
                    .arg(src_idx, 3, 10, QChar('0'))
                    .arg(QString::fromStdString(target_dir))
                    .arg(written_count)
            );
        }
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("ペーストエラー"),
            Raw2DDManager::I18nQt::trQ("貼り付けに失敗しました（空き容量不足・エントリ上限など）。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
}

void Fat12TreeWidget::moveSelectedToOtherBlock(const std::vector<QTreeWidgetItem*>& items) {
    if (!m_mainWindow || items.empty() || !m_isEditableFat) return;
    if (!m_mainWindow->current_vfd_index.has_value() || m_mainWindow->countFormattedBlocks() <= 1) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("移動不可"), Raw2DDManager::I18n::tr("移動先となる他のフォーマット済み仮想FDブロックが存在しません。"));
        return;
    }
    const int src_idx = *m_mainWindow->current_vfd_index;
    const int total_slots = static_cast<int>(m_mainWindow->vfd_blocks.size());
    if (src_idx < 0 || src_idx >= total_slots ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr ||
        !isGenericFat12Block(*m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)])) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("移動不可"), Raw2DDManager::I18n::tr("移動先となる他のフォーマット済み仮想FDブロックが存在しません。"));
        return;
    }

    // モーダルダイアログ表示前に選択アイテム情報を値オブジェクトへ確定退避する
    const auto sel_plan = collectSelectedItemRefs(items);
    if (sel_plan.top_refs.empty()) return;

    bool ok = false;
    const int dest_idx = QInputDialog::getInt(
        this,
        Raw2DDManager::I18n::tr("別ブロックへ移動"),
        Raw2DDManager::I18nQt::trQ("移動先の仮想FD番号を入力してください (0 〜 %1):").arg(total_slots - 1),
        (src_idx != 0) ? 0 : 1,
        0,
        total_slots - 1,
        1,
        &ok
    );
    if (!ok) return;

    // ダイアログ復帰後の移動元・移動先スロット番号の境界および非 null 検査
    const int cur_total_slots = static_cast<int>(m_mainWindow->vfd_blocks.size());
    if (!m_mainWindow->current_vfd_index.has_value() ||
        *m_mainWindow->current_vfd_index != src_idx ||
        src_idx < 0 || src_idx >= cur_total_slots ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr) {
        return;
    }
    if (dest_idx == src_idx) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("指定エラー"), Raw2DDManager::I18n::tr("現在開いているブロックと同じ番号は指定できません。"));
        return;
    }
    if (dest_idx < 0 || dest_idx >= cur_total_slots) {
        QMessageBox::warning(this, Raw2DDManager::I18n::tr("移動不可"), Raw2DDManager::I18n::tr("移動先となる他のフォーマット済み仮想FDブロックが存在しません。"));
        return;
    }
    if (m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)] == nullptr) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("未フォーマットエラー"),
            Raw2DDManager::I18nQt::trQ("仮想FD %1 は未フォーマットです。先に初期化してください。").arg(dest_idx, 3, 10, QChar('0'))
        );
        return;
    }
    if (!isGenericFat12Block(*m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)]) ||
        !isGenericFat12Block(*m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)])) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("移動不可"),
            Raw2DDManager::I18nQt::trQ("仮想FD %1 は非標準/IPL保護ディスクのためファイルを書き込めません。").arg(dest_idx, 3, 10, QChar('0'))
        );
        return;
    }

    if (src_idx < 0 || dest_idx < 0 ||
        static_cast<size_t>(src_idx) >= m_mainWindow->vfd_blocks.size() ||
        static_cast<size_t>(dest_idx) >= m_mainWindow->vfd_blocks.size() ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr ||
        m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)] == nullptr) {
        return;
    }

    try {
        // 1. 移動元のメモリ上スロットバッファから選択ノードをシリアライズ
        auto src_read_fat = PureFat12Image::fromBytes(*m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)]);
        const auto nodes = serializeTopRefsFromFatImage(*src_read_fat, sel_plan.top_refs);

        // 2. 移動先への追加をメモリ上の作業バッファで事前実行
        std::set<size_t> skipped_top_indices;
        auto [raw_dest_buf, written_count, cancelled] = pasteNodesIntoBlockBytes(
            *m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)],
            "/",
            {},
            nodes,
            &skipped_top_indices
        );

        // 衝突確認モーダル通過後の再境界・非 null 検査
        if (!m_mainWindow->current_vfd_index.has_value() ||
            *m_mainWindow->current_vfd_index != src_idx ||
            src_idx < 0 || dest_idx < 0 ||
            static_cast<size_t>(src_idx) >= m_mainWindow->vfd_blocks.size() ||
            static_cast<size_t>(dest_idx) >= m_mainWindow->vfd_blocks.size() ||
            m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] == nullptr ||
            m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)] == nullptr) {
            return;
        }

        if (cancelled) {
            if (written_count > 0) {
                std::vector<uint8_t> partial_dest_buf = applySlotPlacementRules(raw_dest_buf, dest_idx);
                m_mainWindow->recordState();
                m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)] =
                    std::make_unique<std::vector<uint8_t>>(std::move(partial_dest_buf));
                m_mainWindow->syncActiveVfdToBrowser(src_idx);
                m_mainWindow->statusBar()->showMessage(
                    Raw2DDManager::I18nQt::trQ("仮想FD %1 へ %2 件コピー後に中止しました（元ファイルは保持）。[保留中]")
                        .arg(dest_idx, 3, 10, QChar('0'))
                        .arg(written_count)
                );
            } else {
                m_mainWindow->statusBar()->showMessage(Raw2DDManager::I18n::tr("同名ファイルの衝突により別ブロックへの移動を中止しました。"));
            }
            return;
        }
        if (written_count == 0) {
            m_mainWindow->statusBar()->showMessage(Raw2DDManager::I18n::tr("同名ファイルの衝突により別ブロックへの移動を中止しました。"));
            return;
        }

        // 3. 移動元からの削除もメモリ上の作業バッファで事前実行（スキップ配下は除外し深い階層から削除）
        std::vector<SelectedItemRef> refs_to_delete;
        if (skipped_top_indices.empty()) {
            refs_to_delete = sel_plan.all_refs;
        } else {
            std::vector<std::vector<std::array<uint8_t, 11>>> skipped_chains;
            skipped_chains.reserve(skipped_top_indices.size());
            for (size_t sk_idx : skipped_top_indices) {
                if (sk_idx < sel_plan.top_refs.size()) {
                    skipped_chains.push_back(sel_plan.top_refs[sk_idx].norm_chain);
                }
            }
            for (const auto& ref : sel_plan.all_refs) {
                bool under_skipped = false;
                for (const auto& sk_chain : skipped_chains) {
                    if (ref.norm_chain == sk_chain || isRawChainProperPrefix(sk_chain, ref.norm_chain)) {
                        under_skipped = true;
                        break;
                    }
                }
                if (!under_skipped) {
                    refs_to_delete.push_back(ref);
                }
            }
        }

        std::sort(refs_to_delete.begin(), refs_to_delete.end(), [](const SelectedItemRef& a, const SelectedItemRef& b) {
            if (a.raw_chain.size() != b.raw_chain.size()) {
                return a.raw_chain.size() > b.raw_chain.size();
            }
            return a.path.size() > b.path.size();
        });

        auto src_work_fat = PureFat12Image::fromBytes(*m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)]);
        for (const auto& del_ref : refs_to_delete) {
            if (!del_ref.raw_chain.empty()) {
                src_work_fat->deleteRawChainRecursive(del_ref.raw_chain);
            } else {
                src_work_fat->deletePathRecursive(del_ref.path);
            }
        }

        std::vector<uint8_t> final_dest_buf = applySlotPlacementRules(raw_dest_buf, dest_idx);
        std::vector<uint8_t> final_src_buf = applySlotPlacementRules(src_work_fat->buffer(), src_idx);

        // 4. 移動先への追加と移動元からの削除が双方ともメモリ上で成功した後にのみ、
        //    1 回の Undo 記録・両スロット同時更新・右ペイン同期を行う
        m_mainWindow->recordState();
        m_mainWindow->vfd_blocks[static_cast<size_t>(dest_idx)] =
            std::make_unique<std::vector<uint8_t>>(std::move(final_dest_buf));
        m_mainWindow->vfd_blocks[static_cast<size_t>(src_idx)] =
            std::make_unique<std::vector<uint8_t>>(std::move(final_src_buf));
        m_mainWindow->syncActiveVfdToBrowser(src_idx);
        m_mainWindow->statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("選択アイテムを仮想FD %1 へ移動しました。[保留中]").arg(dest_idx, 3, 10, QChar('0'))
        );
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("別ブロック移動エラー"),
            Raw2DDManager::I18nQt::trQ("移動に失敗しました（移動先の容量不足など）。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
}

namespace {

std::vector<QTreeWidgetItem*> collectSelectedItemsInVisualOrder(QTreeWidget* tree) {
    std::vector<QTreeWidgetItem*> ordered;
    if (!tree) return ordered;
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* parent) {
        if (!parent) return;
        const int cnt = parent->childCount();
        for (int i = 0; i < cnt; ++i) {
            QTreeWidgetItem* ch = parent->child(i);
            if (!ch) continue;
            if (ch->isSelected() && !ch->data(0, Qt::UserRole).toString().isEmpty()) {
                ordered.push_back(ch);
            }
            walk(ch);
        }
    };
    walk(tree->invisibleRootItem());
    return ordered;
}

} // namespace

void Fat12TreeWidget::showContextMenu(const QPoint& pos) {
    if (!m_mainWindow || !m_mainWindow->activeSlotBytes() || !m_isEditableFat) {
        return;
    }
    QTreeWidgetItem* item = itemAt(pos);
    std::vector<QTreeWidgetItem*> selected_items = collectSelectedItemsInVisualOrder(this);

    QMenu menu(this);
    if (!selected_items.empty()) {
        QAction* act_copy = menu.addAction(Raw2DDManager::I18n::tr("📋 コピー"));
        connect(act_copy, &QAction::triggered, this, [this, selected_items]() {
            copySelectedItems(selected_items);
        });
    }
    if (!m_mainWindow->fat_clipboard.empty()) {
        QAction* act_paste = menu.addAction(
            Raw2DDManager::I18nQt::trQ("📄 ペースト (%1件)").arg(m_mainWindow->fat_clipboard.size())
        );
        connect(act_paste, &QAction::triggered, this, [this, item]() {
            pasteClipboardItems(item);
        });
    }
    if (!selected_items.empty()) {
        QAction* act_move = menu.addAction(Raw2DDManager::I18n::tr("🚚 別ブロックへ移動..."));
        connect(act_move, &QAction::triggered, this, [this, selected_items]() {
            moveSelectedToOtherBlock(selected_items);
        });
    }
    if (!selected_items.empty() || !m_mainWindow->fat_clipboard.empty()) {
        menu.addSeparator();
    }

    QAction* act_new_dir = menu.addAction(Raw2DDManager::I18n::tr("📁 新規フォルダ作成"));
    connect(act_new_dir, &QAction::triggered, this, [this, item]() {
        createNewFolder(item);
    });

    if (!selected_items.empty()) {
        menu.addSeparator();
        if (selected_items.size() == 1) {
            QTreeWidgetItem* single_sec = selected_items[0];
            QAction* act_pack_one = menu.addAction(Raw2DDManager::I18n::tr("⏪ 前詰め配置"));
            connect(act_pack_one, &QAction::triggered, this, [this, selected_items]() {
                packSelectedItemsToFront(selected_items);
            });
            QAction* act_move_lba = menu.addAction(Raw2DDManager::I18n::tr("🎯 指定LBAセクタへ移動..."));
            connect(act_move_lba, &QAction::triggered, this, [this, single_sec]() {
                moveItemToSpecifiedLba(single_sec);
            });
        } else {
            QAction* act_pack_multi = menu.addAction(
                Raw2DDManager::I18nQt::trQ("⏪ 前詰め配置（選択 %1 件・現在の表示順）")
                    .arg(selected_items.size())
            );
            connect(act_pack_multi, &QAction::triggered, this, [this, selected_items]() {
                packSelectedItemsToFront(selected_items);
            });
        }
        menu.addSeparator();
        QAction* act_extract = menu.addAction(Raw2DDManager::I18n::tr("⬇️ デスクトップへ抽出"));
        connect(act_extract, &QAction::triggered, this, [this, selected_items]() {
            extractSelectedItems(selected_items);
        });

        if (selected_items.size() == 1) {
            QTreeWidgetItem* single = selected_items[0];
            QAction* act_rename = menu.addAction(Raw2DDManager::I18n::tr("✏️ 名前変更"));
            connect(act_rename, &QAction::triggered, this, [this, single]() {
                renameItem(single);
            });
        }

        QAction* act_del = menu.addAction(Raw2DDManager::I18n::tr("🗑️ 削除"));
        connect(act_del, &QAction::triggered, this, [this, selected_items]() {
            deleteSelectedItems(selected_items, true);
        });
    }

    menu.exec(viewport()->mapToGlobal(pos));
}

void Fat12TreeWidget::createNewFolder(QTreeWidgetItem* target_item) {
    if (!m_mainWindow || !m_isEditableFat || !m_mainWindow->current_vfd_index.has_value() || !m_mainWindow->activeSlotBytes()) return;
    const int active_idx = *m_mainWindow->current_vfd_index;
    auto [parent_path, parent_raw_chain] = resolveTargetDirChainFromItem(target_item);

    bool ok = false;
    QString new_name = QInputDialog::getText(
        this,
        Raw2DDManager::I18n::tr("新規フォルダ作成"),
        Raw2DDManager::I18nQt::trQ("作成先: %1\nフォルダ名 (英数最大8文字):").arg(QString::fromStdString(unescapePuaForDisplay(parent_path))),
        QLineEdit::Normal,
        "",
        &ok
    );
    if (ok && !new_name.isEmpty()) {
        const auto* slot_bytes = m_mainWindow->activeSlotBytes();
        if (!m_isEditableFat || !m_mainWindow->current_vfd_index.has_value() ||
            *m_mainWindow->current_vfd_index != active_idx || !slot_bytes) {
            return;
        }
        if (static_cast<int>(parent_raw_chain.size()) + 1 > MAX_FAT_DIR_DEPTH) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("エラー"),
                Raw2DDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。")
            );
            return;
        }
        const Raw83Name new_raw = makeRaw83FromHostName(new_name.toStdString(), true);
        const std::string safe_name = raw83ToDisplayUtf8(new_raw);
        if (!checkDosPathLimitRawChain(parent_raw_chain, new_raw)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("パス長エラー"),
                Raw2DDManager::I18nQt::trQ("MS-DOSの最大パス長（%1文字）を超えるため作成できません。").arg(static_cast<int>(MAX_DOS_PATH_LEN))
            );
            return;
        }
        try {
            auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
            auto [_, parent_info] = fat_img->resolveRawChain(parent_raw_chain);
            (void)_;
            for (const auto& e : fat_img->listDirEntries(parent_info.start_cluster)) {
                if (normalizeRaw83ForCompare(e.raw_name) == normalizeRaw83ForCompare(new_raw)) {
                    throw std::runtime_error(Raw2DDManager::I18n::tr("同名のアイテムが既に存在します: ") + safe_name);
                }
            }
            (void)fat_img->makeDirInCluster(parent_info.start_cluster, safe_name, std::nullopt, std::nullopt, new_raw);
            if (!m_mainWindow->commitActiveSlotBytes(active_idx, fat_img->buffer(), true)) {
                resyncBrowserFromMemorySlot();
                return;
            }
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("フォルダ %1 を作成しました。[保留中]").arg(QString::fromStdString(safe_name))
            );
        } catch (const std::exception& e) {
            resyncBrowserFromMemorySlot();
            QMessageBox::critical(this, Raw2DDManager::I18n::tr("エラー"), Raw2DDManager::I18nQt::trQ("フォルダ作成に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
        }
    }
}

std::string Fat12TreeWidget::getDesktopDir() const {
    return MainWindow::resolveWritableUserDesktopOrHomeDirectory().toStdString();
}

void Fat12TreeWidget::extractSelectedItems(const std::vector<QTreeWidgetItem*>& items) {
    const auto* slot_bytes = m_mainWindow ? m_mainWindow->activeSlotBytes() : nullptr;
    if (!m_mainWindow || !m_isEditableFat || items.empty() || !slot_bytes) return;
    namespace fs = std::filesystem;
    std::string desktop_dir = getDesktopDir();
    try {
        if (desktop_dir.empty()) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + std::string("Desktop"));
        }
        struct ExtractRef {
            QTreeWidgetItem* item = nullptr;
            std::vector<Raw83Name> raw_chain;
            std::vector<Raw83Name> norm_chain;
        };
        std::vector<ExtractRef> all_refs;
        std::vector<std::vector<Raw83Name>> selected_dir_norm_chains;
        for (QTreeWidgetItem* item : items) {
            if (!item) continue;
            auto rc = extractItemRawChain(item);
            auto nc = normalizeRawChainForCompare(rc);
            if (item->data(0, Qt::UserRole + 1).toBool() && !nc.empty()) {
                selected_dir_norm_chains.push_back(nc);
            }
            all_refs.push_back(ExtractRef{item, std::move(rc), std::move(nc)});
        }

        std::vector<ExtractRef> top_chains;
        std::set<std::vector<Raw83Name>> seen_norm_chains;
        for (const auto& ref : all_refs) {
            if (!ref.norm_chain.empty()) {
                bool has_anc = false;
                for (const auto& anc_nc : selected_dir_norm_chains) {
                    if (isRawChainProperPrefix(anc_nc, ref.norm_chain)) {
                        has_anc = true;
                        break;
                    }
                }
                if (has_anc) continue;
                if (!seen_norm_chains.insert(ref.norm_chain).second) continue;
            }
            top_chains.push_back(ref);
        }

        auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        std::vector<fs::path> extracted_paths;
        std::set<std::string> used_top_host_names;
        const fs::path desktop_path = u8Path(desktop_dir);
        for (const auto& ref : top_chains) {
            DirEntry info;
            if (!ref.raw_chain.empty()) {
                info = fat_img->resolveRawChain(ref.raw_chain).second;
            } else {
                std::string fat_path = ref.item->data(0, Qt::UserRole).toString().toStdString();
                info = fat_img->resolvePath(fat_path).second;
            }
            fs::path local_target = chooseUniqueHostExtractPath(
                desktop_path, sanitizeHostExtractName(info.name), info.is_dir, used_top_host_names
            );
            std::set<uint16_t> visited_clusters;
            recursiveExtractEntryPure(info, pathToUtf8(local_target), *fat_img, visited_clusters, 0);
            extracted_paths.push_back(local_target);
        }

#ifndef _WIN32
        if (isRoot()) {
            for (const auto& target : extracted_paths) {
                std::error_code ec;
                if (isBlockedHostLinkOrReparse(target) || !fs::exists(target, ec)) continue;
                chownPathToSudoUser(pathToUtf8(target));
                if (!isBlockedHostLinkOrReparse(target) && fs::is_directory(target, ec)) {
                    for (const auto& entry : fs::recursive_directory_iterator(target, fs::directory_options::skip_permission_denied, ec)) {
                        if (!isBlockedHostLinkOrReparse(entry.path())) {
                            chownPathToSudoUser(pathToUtf8(entry.path()));
                        }
                    }
                }
            }
        }
#endif

        m_mainWindow->statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 件のアイテムを %2 へ抽出しました。")
                .arg(extracted_paths.size())
                .arg(QString::fromStdString(desktop_dir))
        );
    } catch (const std::exception& e) {
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("抽出エラー"), Raw2DDManager::I18nQt::trQ("抽出に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
    }
}

void Fat12TreeWidget::recursiveExtractEntryPure(const DirEntry& info, const std::string& local_target,
                                                PureFat12Image& fat_img, std::set<uint16_t>& visited_clusters, int depth) {
    if (depth > MAX_FAT_DIR_DEPTH) return;
    namespace fs = std::filesystem;
    const fs::path target_disp_p = u8Path(stripTrailingSlashesKeepRoot(local_target));
    const fs::path target_open_p = toHostStreamOpenPath(target_disp_p);
    std::error_code ec_sym;
    bool target_link_err = false;
    if (isBlockedHostLinkOrReparse(target_disp_p, &target_link_err) || target_link_err) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
    }

    const fs::path parent_disp = target_disp_p.parent_path();
    if (!parent_disp.empty()) {
        const fs::path parent_open = toHostStreamOpenPath(parent_disp);
        bool parent_link_err = false;
        if (isBlockedHostLinkOrReparse(parent_disp, &parent_link_err) || parent_link_err) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
        }
        if (!info.is_dir) {
            fs::create_directories(parent_open);
        }
    }

    if (info.is_dir) {
        fs::create_directories(target_open_p);
        target_link_err = false;
        if (isBlockedHostLinkOrReparse(target_disp_p, &target_link_err) || target_link_err || !fs::is_directory(target_open_p, ec_sym)) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
        }
        if (info.start_cluster >= 2 && info.start_cluster <= fat_img.maxCluster() &&
            visited_clusters.insert(info.start_cluster).second) {
            std::set<std::string> used_child_host_names;
            for (const auto& child : fat_img.listDirEntries(info.start_cluster)) {
                fs::path child_local = chooseUniqueHostExtractPath(
                    target_disp_p, sanitizeHostExtractName(child.name), child.is_dir, used_child_host_names
                );
                recursiveExtractEntryPure(child, pathToUtf8(child_local), fat_img, visited_clusters, depth + 1);
            }
        }
    } else {
        target_link_err = false;
        if (isBlockedHostLinkOrReparse(target_disp_p, &target_link_err) || target_link_err) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
        }
        auto file_bytes = fat_img.readFileFromEntry(info);
        std::ofstream ofs(target_open_p, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open() || !ofs) {
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
        }
        if (!file_bytes.empty()) {
            ofs.write(reinterpret_cast<const char*>(file_bytes.data()), static_cast<std::streamsize>(file_bytes.size()));
        }
        ofs.flush();
        const bool stream_ok = static_cast<bool>(ofs);
        ofs.close();
        if (!stream_ok || ofs.fail()) {
            std::error_code ec_rm;
            fs::remove(target_open_p, ec_rm);
            throw std::runtime_error(Raw2DDManager::I18n::tr("抽出先ファイルを作成できません: ") + local_target);
        }
    }
}

void Fat12TreeWidget::renameItem(QTreeWidgetItem* item) {
    if (!m_mainWindow || !m_isEditableFat || !item || !m_mainWindow->current_vfd_index.has_value() || !m_mainWindow->activeSlotBytes()) return;
    const int active_idx = *m_mainWindow->current_vfd_index;
    std::string fat_path = item->data(0, Qt::UserRole).toString().toStdString();
    bool is_dir = item->data(0, Qt::UserRole + 1).toBool();
    auto raw_chain = extractItemRawChain(item);
    std::string clean = fat_path;
    while (!clean.empty() && clean.back() == '/') clean.pop_back();
    size_t slash = clean.rfind('/');
    std::string fallback_old = (slash == std::string::npos) ? clean : clean.substr(slash + 1);
    std::string old_disp = !raw_chain.empty() ? raw83ToDisplayUtf8(raw_chain.back()) : unescapePuaForDisplay(fallback_old);

    bool ok = false;
    QString new_name = QInputDialog::getText(
        this,
        Raw2DDManager::I18n::tr("名前変更"),
        Raw2DDManager::I18n::tr("新しい名前 (8.3形式):"),
        QLineEdit::Normal,
        QString::fromStdString(old_disp),
        &ok
    );
    if (ok && !new_name.isEmpty()) {
        const auto* slot_bytes = m_mainWindow->activeSlotBytes();
        if (!m_isEditableFat || !m_mainWindow->current_vfd_index.has_value() ||
            *m_mainWindow->current_vfd_index != active_idx || !slot_bytes) {
            return;
        }
        const Raw83Name new_raw = makeRaw83FromHostName(new_name.toStdString(), is_dir);
        if (!raw_chain.empty() && normalizeRaw83ForCompare(new_raw) == normalizeRaw83ForCompare(raw_chain.back())) {
            return;
        }
        const std::string safe_name = raw83ToDisplayUtf8(new_raw);
        std::vector<Raw83Name> parent_chain = raw_chain;
        if (!parent_chain.empty()) {
            parent_chain.pop_back();
        }
        if (!checkDosPathLimitRawChain(parent_chain, new_raw)) {
            QMessageBox::warning(
                this,
                Raw2DDManager::I18n::tr("パス長エラー"),
                Raw2DDManager::I18nQt::trQ("MS-DOSの最大パス長（%1文字）を超えるため変更できません。").arg(static_cast<int>(MAX_DOS_PATH_LEN))
            );
            return;
        }
        try {
            auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
            if (!raw_chain.empty()) {
                fat_img->renameEntryByRawChain(raw_chain, new_raw);
            } else {
                fat_img->renameEntry(fat_path, safe_name);
            }
            if (!m_mainWindow->commitActiveSlotBytes(active_idx, fat_img->buffer(), true)) {
                resyncBrowserFromMemorySlot();
                return;
            }
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("%1 を %2 に変更しました。[保留中]")
                    .arg(QString::fromStdString(old_disp))
                    .arg(QString::fromStdString(safe_name))
            );
        } catch (const std::exception& e) {
            resyncBrowserFromMemorySlot();
            QMessageBox::critical(this, Raw2DDManager::I18n::tr("名前変更エラー"), Raw2DDManager::I18nQt::trQ("名前変更に失敗しました。\n%1").arg(QString::fromUtf8(e.what())));
        }
    }
}

void Fat12TreeWidget::deleteSelectedItems(const std::vector<QTreeWidgetItem*>& items, bool record_undo) {
    const auto* slot_bytes = m_mainWindow ? m_mainWindow->activeSlotBytes() : nullptr;
    if (!m_mainWindow || !m_isEditableFat || items.empty() || !m_mainWindow->current_vfd_index.has_value() || !slot_bytes) return;
    const int active_idx = *m_mainWindow->current_vfd_index;
    struct DelTarget {
        std::string path;
        std::vector<std::array<uint8_t, 11>> raw_chain;
        std::vector<std::array<uint8_t, 11>> norm_chain;
    };
    std::vector<DelTarget> sorted_items;
    std::set<std::pair<std::vector<std::array<uint8_t, 11>>, std::string>> seen_keys;
    for (QTreeWidgetItem* it : items) {
        if (!it) continue;
        std::string p = it->data(0, Qt::UserRole).toString().toStdString();
        auto rc = extractItemRawChain(it);
        if (p.empty() && rc.empty()) continue;
        auto nc = normalizeRawChainForCompare(rc);
        if (!seen_keys.insert({nc, p}).second) continue;
        sorted_items.push_back(DelTarget{std::move(p), std::move(rc), std::move(nc)});
    }
    if (sorted_items.empty()) return;

    std::sort(sorted_items.begin(), sorted_items.end(), [](const auto& a, const auto& b) {
        if (a.raw_chain.size() != b.raw_chain.size()) {
            return a.raw_chain.size() > b.raw_chain.size();
        }
        return a.path.size() > b.path.size();
    });

    try {
        auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        for (const auto& t : sorted_items) {
            if (!t.raw_chain.empty()) {
                fat_img->deleteRawChainRecursive(t.raw_chain);
            } else {
                fat_img->deletePathRecursive(t.path);
            }
        }
        if (!m_mainWindow->commitActiveSlotBytes(active_idx, fat_img->buffer(), record_undo)) {
            resyncBrowserFromMemorySlot();
            return;
        }
        m_mainWindow->statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 件のアイテムを削除しました。[保留中]").arg(sorted_items.size())
        );
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(this, Raw2DDManager::I18n::tr("削除エラー"), QString::fromUtf8(e.what()));
    }
}

void Fat12TreeWidget::packSelectedItemsToFront(const std::vector<QTreeWidgetItem*>& ordered_items) {
    const auto* slot_bytes = m_mainWindow ? m_mainWindow->activeSlotBytes() : nullptr;
    if (!m_mainWindow || !m_isEditableFat || ordered_items.empty() ||
        !m_mainWindow->current_vfd_index.has_value() || !slot_bytes) {
        return;
    }
    const int active_idx = *m_mainWindow->current_vfd_index;

    std::vector<std::vector<std::array<uint8_t, 11>>> ordered_chains;
    ordered_chains.reserve(ordered_items.size());
    for (QTreeWidgetItem* it : ordered_items) {
        if (!it) continue;
        auto rc = extractItemRawChain(it);
        if (!rc.empty()) {
            ordered_chains.push_back(std::move(rc));
        }
    }
    if (ordered_chains.empty()) {
        return;
    }

    try {
        auto fat_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        const auto [changed, moved_cnt] = fat_img->packEntriesContiguousToFront(ordered_chains);
        if (!changed || moved_cnt == 0) {
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18n::tr("選択されたアイテムは既に前詰め配置されています（移動対象なし）。")
            );
            return;
        }
        if (!m_mainWindow->commitActiveSlotBytes(active_idx, fat_img->buffer(), true)) {
            resyncBrowserFromMemorySlot();
            return;
        }
        if (ordered_chains.size() == 1) {
            const std::string leaf_disp = raw83ToDisplayUtf8(ordered_chains.front().back());
            const auto [_, moved_ent] = fat_img->resolveRawChain(ordered_chains.front());
            (void)_;
            const QString range_q = (moved_ent.start_lba == moved_ent.end_lba)
                ? QStringLiteral("LBA %1").arg(moved_ent.start_lba)
                : QStringLiteral("LBA %1 - %2").arg(moved_ent.start_lba).arg(moved_ent.end_lba);
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("%1 を %2 へ前詰め配置しました。[保留中]")
                    .arg(QString::fromStdString(leaf_disp))
                    .arg(range_q)
            );
        } else {
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("選択アイテム（%1 件中 %2 件移動）を現在の表示順で前詰め配置しました。[保留中]")
                    .arg(ordered_chains.size())
                    .arg(moved_cnt)
            );
        }
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("前詰め配置エラー"),
            Raw2DDManager::I18nQt::trQ("前詰め配置に失敗しました。\n%1").arg(QString::fromUtf8(e.what()))
        );
    }
}

void Fat12TreeWidget::moveItemToSpecifiedLba(QTreeWidgetItem* item) {
    const auto* slot_bytes = m_mainWindow ? m_mainWindow->activeSlotBytes() : nullptr;
    if (!m_mainWindow || !m_isEditableFat || !item ||
        !m_mainWindow->current_vfd_index.has_value() || !slot_bytes) {
        return;
    }
    const int active_idx = *m_mainWindow->current_vfd_index;
    const auto raw_chain = extractItemRawChain(item);
    if (raw_chain.empty()) {
        return;
    }

    std::unique_ptr<PureFat12Image> preview_img;
    EntryLbaMoveContext ctx;
    try {
        preview_img = PureFat12Image::fromBytes(*slot_bytes, SLOT_DATA_MAX_SIZE);
        ctx = preview_img->inspectEntryLbaMoveContext(raw_chain);
    } catch (const std::exception& e) {
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("セクタ移動エラー"),
            QString::fromUtf8(e.what())
        );
        return;
    }

    if (ctx.cluster_count == 0 || ctx.sector_count == 0) {
        QMessageBox::information(
            this,
            Raw2DDManager::I18n::tr("移動対象外（0 Bytes）"),
            Raw2DDManager::I18n::tr("0 Bytes の空ファイルは占有セクタを持たないため、LBA位置を移動できません。")
        );
        return;
    }

    if (ctx.fitting_free_spans.empty()) {
        QMessageBox::warning(
            this,
            Raw2DDManager::I18n::tr("連続空き領域不足"),
            Raw2DDManager::I18nQt::trQ("この仮想FD内には %1 セクタ（%2 クラスタ）分の連続した空き領域が存在しないため移動できません。")
                .arg(ctx.sector_count)
                .arg(ctx.cluster_count)
        );
        return;
    }

    QDialog dlg(this);
    dlg.setWindowTitle(Raw2DDManager::I18n::tr("指定LBAセクタへ移動"));
    dlg.setFont(this->font());
    dlg.setMinimumWidth(480);

    auto* vbox = new QVBoxLayout(&dlg);
    vbox->setSpacing(8);

    QString cur_lba_q;
    if (ctx.is_contiguous) {
        cur_lba_q = (ctx.current_start_lba == ctx.current_end_lba)
            ? QStringLiteral("LBA %1").arg(ctx.current_start_lba)
            : QStringLiteral("LBA %1 - %2").arg(ctx.current_start_lba).arg(ctx.current_end_lba);
    } else {
        cur_lba_q = Raw2DDManager::I18nQt::trQ("LBA %1 -> %2 (断片:%3)")
                        .arg(ctx.current_start_lba)
                        .arg(ctx.current_end_lba)
                        .arg(ctx.fragment_count);
    }

    const QString step_note = (ctx.sectors_per_cluster <= 1)
        ? Raw2DDManager::I18nQt::trQ("LBA %1 〜 %2（1セクタ単位）")
              .arg(ctx.min_valid_start_lba)
              .arg(ctx.max_valid_start_lba)
        : Raw2DDManager::I18nQt::trQ("LBA %1 〜 %2（1クラスタ = %3 セクタ単位・%3 刻み）")
              .arg(ctx.min_valid_start_lba)
              .arg(ctx.max_valid_start_lba)
              .arg(ctx.sectors_per_cluster);

    auto* lbl_info = new QLabel(
        Raw2DDManager::I18nQt::trQ("対象: %1（占有: %2 セクタ / %3 クラスタ）\n現在の配置: %4\n指定可能な開始LBA範囲: %5")
            .arg(QString::fromStdString(ctx.leaf_display_name))
            .arg(ctx.sector_count)
            .arg(ctx.cluster_count)
            .arg(cur_lba_q)
            .arg(step_note),
        &dlg
    );
    lbl_info->setWordWrap(true);
    vbox->addWidget(lbl_info);

    auto* lbl_list_caption = new QLabel(
        Raw2DDManager::I18n::tr("配置可能な連続空き領域（クリックで開始LBAを入力欄へセット）:"),
        &dlg
    );
    vbox->addWidget(lbl_list_caption);

    auto* list_spans = new QListWidget(&dlg);
    list_spans->setMaximumHeight(130);
    for (const auto& sp : ctx.fitting_free_spans) {
        const uint32_t span_secs = sp.end_lba - sp.start_lba + 1u;
        const uint32_t max_start = sp.end_lba - ctx.sector_count + 1u;
        const QString line_q = (sp.start_lba == max_start)
            ? Raw2DDManager::I18nQt::trQ("LBA %1 - %2（空き %3 セクタ / 開始LBA: %4）")
                  .arg(sp.start_lba)
                  .arg(sp.end_lba)
                  .arg(span_secs)
                  .arg(sp.start_lba)
            : Raw2DDManager::I18nQt::trQ("LBA %1 - %2（空き %3 セクタ / 開始LBA指定可: %4 〜 %5）")
                  .arg(sp.start_lba)
                  .arg(sp.end_lba)
                  .arg(span_secs)
                  .arg(sp.start_lba)
                  .arg(max_start);
        auto* li = new QListWidgetItem(line_q, list_spans);
        li->setData(Qt::UserRole, static_cast<uint>(sp.start_lba));
    }
    vbox->addWidget(list_spans);

    auto* input_row = new QHBoxLayout();
    auto* lbl_spin = new QLabel(Raw2DDManager::I18n::tr("移動先の開始LBA (絶対セクタ番号):"), &dlg);
    auto* spin_lba = new QSpinBox(&dlg);
    spin_lba->setRange(0, static_cast<int>(ctx.data_end_lba));
    spin_lba->setSingleStep(static_cast<int>(ctx.sectors_per_cluster));
    spin_lba->setPrefix(QStringLiteral("LBA "));
    const uint32_t init_lba = std::clamp(ctx.current_start_lba, ctx.min_valid_start_lba, ctx.max_valid_start_lba);
    spin_lba->setValue(static_cast<int>(init_lba));
    input_row->addWidget(lbl_spin);
    input_row->addWidget(spin_lba, 1);
    vbox->addLayout(input_row);

    auto* lbl_status = new QLabel(&dlg);
    lbl_status->setWordWrap(true);
    vbox->addWidget(lbl_status);

    auto updateLiveStatus = [&](int val) {
        const uint32_t cand_start = static_cast<uint32_t>(std::max(0, val));
        const uint32_t cand_end = cand_start + ctx.sector_count - 1u;
        const QString dest_range_q = (cand_start == cand_end)
            ? QStringLiteral("LBA %1").arg(cand_start)
            : QStringLiteral("LBA %1 - %2").arg(cand_start).arg(cand_end);
        const std::string err = preview_img->checkTargetStartLbaConflict(ctx, cand_start);
        if (err.empty()) {
            if (ctx.is_contiguous && cand_start == ctx.current_start_lba && cand_end == ctx.current_end_lba) {
                lbl_status->setStyleSheet("color: #555555; font-weight: bold;");
                lbl_status->setText(
                    Raw2DDManager::I18nQt::trQ("移動後の占有範囲: %1（現在と同じ位置です）").arg(dest_range_q)
                );
            } else {
                lbl_status->setStyleSheet("color: #15803d; font-weight: bold;");
                lbl_status->setText(
                    Raw2DDManager::I18nQt::trQ("✅ 移動後の占有範囲: %1（配置可能・他ファイルとの重複なし）").arg(dest_range_q)
                );
            }
        } else {
            lbl_status->setStyleSheet("color: #b91c1c; font-weight: bold;");
            lbl_status->setText(QStringLiteral("⚠️ ") + QString::fromUtf8(err.c_str()));
        }
    };

    connect(spin_lba, qOverload<int>(&QSpinBox::valueChanged), &dlg, updateLiveStatus);
    connect(list_spans, &QListWidget::itemClicked, &dlg, [spin_lba](QListWidgetItem* li) {
        if (li) {
            spin_lba->setValue(static_cast<int>(li->data(Qt::UserRole).toUInt()));
        }
    });
    updateLiveStatus(spin_lba->value());

    auto* btn_box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    if (QPushButton* ok_btn = btn_box->button(QDialogButtonBox::Ok)) {
        ok_btn->setText(Raw2DDManager::I18n::tr("移動実行"));
    }
    if (QPushButton* cancel_btn = btn_box->button(QDialogButtonBox::Cancel)) {
        cancel_btn->setText(Raw2DDManager::I18n::tr("キャンセル"));
    }
    connect(btn_box, &QDialogButtonBox::accepted, &dlg, [&]() {
        const uint32_t cand_start = static_cast<uint32_t>(std::max(0, spin_lba->value()));
        const std::string err = preview_img->checkTargetStartLbaConflict(ctx, cand_start);
        if (!err.empty()) {
            QMessageBox::warning(
                &dlg,
                Raw2DDManager::I18n::tr("指定LBA移動不可"),
                QString::fromUtf8(err.c_str())
            );
            return;
        }
        dlg.accept();
    });
    connect(btn_box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    vbox->addWidget(btn_box);

    spin_lba->setFocus();
    spin_lba->selectAll();

    if (dlg.exec() != QDialog::Accepted) {
        return;
    }

    const uint32_t chosen_start_lba = static_cast<uint32_t>(std::max(0, spin_lba->value()));
    const auto* latest_bytes = m_mainWindow->activeSlotBytes();
    if (!m_isEditableFat || !m_mainWindow->current_vfd_index.has_value() ||
        *m_mainWindow->current_vfd_index != active_idx || !latest_bytes) {
        return;
    }

    try {
        auto exec_img = PureFat12Image::fromBytes(*latest_bytes, SLOT_DATA_MAX_SIZE);
        const bool changed = exec_img->relocateEntryToStartLba(raw_chain, chosen_start_lba);
        if (!changed) {
            m_mainWindow->statusBar()->showMessage(
                Raw2DDManager::I18nQt::trQ("%1 は既に指定された LBA %2 に連続配置されています。")
                    .arg(QString::fromStdString(ctx.leaf_display_name))
                    .arg(chosen_start_lba)
            );
            return;
        }
        if (!m_mainWindow->commitActiveSlotBytes(active_idx, exec_img->buffer(), true)) {
            resyncBrowserFromMemorySlot();
            return;
        }
        const uint32_t end_lba = chosen_start_lba + ctx.sector_count - 1u;
        const QString range_q = (chosen_start_lba == end_lba)
            ? QStringLiteral("LBA %1").arg(chosen_start_lba)
            : QStringLiteral("LBA %1 - %2").arg(chosen_start_lba).arg(end_lba);
        m_mainWindow->statusBar()->showMessage(
            Raw2DDManager::I18nQt::trQ("%1 を %2 へ移動しました。[保留中]")
                .arg(QString::fromStdString(ctx.leaf_display_name))
                .arg(range_q)
        );
    } catch (const std::exception& e) {
        resyncBrowserFromMemorySlot();
        QMessageBox::critical(
            this,
            Raw2DDManager::I18n::tr("セクタ移動エラー"),
            QString::fromUtf8(e.what())
        );
    }
}

} // namespace Raw2DDManager
