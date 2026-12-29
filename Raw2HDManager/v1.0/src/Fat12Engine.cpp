#include "I18n.h"
#include "Fat12Engine.h"
#include "Constants.h"
#include "Utils.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace Raw2HDManager {

std::unique_ptr<PureFat12Image> PureFat12Image::fromBytes(
    const std::vector<uint8_t>& raw_bytes,
    size_t max_allowed_bytes
) {
    std::unique_ptr<PureFat12Image> obj(new PureFat12Image());
    obj->m_buf = raw_bytes;
    obj->initFromBuf(max_allowed_bytes);
    return obj;
}

void PureFat12Image::initFromBuf(size_t max_allowed_bytes) {
    if (m_buf.size() < 512) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 イメージサイズが不正です。"));
    }

    m_bps = readLe16(&m_buf[11]);
    m_spc = m_buf[13];
    m_resSec = readLe16(&m_buf[14]);
    m_numFats = m_buf[16];
    m_rootEntries = readLe16(&m_buf[17]);
    uint16_t tot_sec16 = readLe16(&m_buf[19]);
    uint32_t tot_sec32 = hasExtendedBpb29(m_buf) ? readLe32(&m_buf[32]) : 0u;
    m_totSec = (tot_sec16 != 0) ? tot_sec16 : tot_sec32;
    m_media = m_buf[21];
    m_fatSec = readLe16(&m_buf[22]);

    const bool valid_spc = (m_spc == 1 || m_spc == 2 || m_spc == 4 || m_spc == 8);
    if ((m_bps != 512 && m_bps != 1024) || !valid_spc || m_resSec == 0 ||
        (m_numFats != 1 && m_numFats != 2) || m_rootEntries == 0 || m_fatSec == 0 || m_totSec == 0 ||
        m_media < 0xF0u) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("標準 FAT12 BPB パラメータではありません（非標準・独自IPLディスクの可能性があります）。"));
    }

    const uint64_t logical_bytes = static_cast<uint64_t>(m_totSec) * static_cast<uint64_t>(m_bps);
    if (logical_bytes > m_buf.size() || logical_bytes > max_allowed_bytes) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("BPBの論理ボリュームサイズがスロットバッファ上限を超えています（規格不一致または破損イメージ）。"));
    }

    const uint64_t root_sec64 = (static_cast<uint64_t>(m_rootEntries) * 32ULL + m_bps - 1ULL) / m_bps;
    const uint64_t data_start_sec64 = static_cast<uint64_t>(m_resSec) +
                                      static_cast<uint64_t>(m_numFats) * static_cast<uint64_t>(m_fatSec) +
                                      root_sec64;
    const uint64_t data_offset64 = data_start_sec64 * static_cast<uint64_t>(m_bps);

    if (static_cast<uint64_t>(m_totSec) <= data_start_sec64 || data_offset64 >= logical_bytes) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 管理領域オフセットが不正です。"));
    }

    m_clusterSize = static_cast<uint32_t>(m_bps) * m_spc;
    m_fat1Offset = static_cast<uint32_t>(m_resSec) * m_bps;
    m_fatBytes = static_cast<uint32_t>(m_fatSec) * m_bps;
    m_rootOffset = static_cast<uint32_t>(m_resSec + static_cast<uint32_t>(m_numFats) * m_fatSec) * m_bps;
    m_dataStartSec = static_cast<uint32_t>(data_start_sec64);
    m_dataOffset = static_cast<uint32_t>(data_offset64);

    uint32_t data_sectors = m_totSec - m_dataStartSec;
    uint32_t total_clusters = data_sectors / m_spc;
    if (total_clusters == 0 || total_clusters > 4084) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 クラスタ数が有効範囲外です。"));
    }
    const uint64_t required_fat_bytes = ((static_cast<uint64_t>(total_clusters) + 2ULL) * 3ULL + 1ULL) / 2ULL;
    if (static_cast<uint64_t>(m_fatBytes) < required_fat_bytes) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 テーブルサイズが不足しています。"));
    }
    m_maxCluster = static_cast<uint16_t>(total_clusters + 1);
}

uint16_t PureFat12Image::getFatEntry(uint16_t cluster) const {
    size_t offset = m_fat1Offset + (static_cast<size_t>(cluster) * 3) / 2;
    if (offset + 1 >= m_fat1Offset + m_fatBytes || offset + 1 >= m_buf.size()) {
        return 0xFFF;
    }
    uint16_t val = static_cast<uint16_t>(m_buf[offset]) | (static_cast<uint16_t>(m_buf[offset + 1]) << 8);
    if (cluster & 1u) {
        return (val >> 4) & 0x0FFFu;
    }
    return val & 0x0FFFu;
}

void PureFat12Image::setFatEntry(uint16_t cluster, uint16_t value) {
    value &= 0x0FFFu;
    size_t rel_off = (static_cast<size_t>(cluster) * 3) / 2;
    if (rel_off + 1 >= m_fatBytes) return;

    for (uint8_t f_idx = 0; f_idx < m_numFats; ++f_idx) {
        size_t off = m_fat1Offset + static_cast<size_t>(f_idx) * m_fatBytes + rel_off;
        if (off + 1 >= m_buf.size()) continue;
        if (cluster & 1u) {
            m_buf[off] = static_cast<uint8_t>((m_buf[off] & 0x0Fu) | ((value << 4) & 0xF0u));
            m_buf[off + 1] = static_cast<uint8_t>((value >> 4) & 0xFFu);
        } else {
            m_buf[off] = static_cast<uint8_t>(value & 0xFFu);
            m_buf[off + 1] = static_cast<uint8_t>((m_buf[off + 1] & 0xF0u) | ((value >> 8) & 0x0Fu));
        }
    }
}

size_t PureFat12Image::clusterToOffset(uint16_t cluster) const {
    if (cluster < 2 || cluster > m_maxCluster) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なFAT12クラスタ番号が参照されました。"));
    }
    size_t off = static_cast<size_t>(m_dataOffset) + static_cast<size_t>(cluster - 2) * m_clusterSize;
    if (off + m_clusterSize > m_buf.size()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12クラスタオフセットがバッファ範囲外です。"));
    }
    return off;
}

std::vector<uint16_t> PureFat12Image::getClusterChain(uint16_t start_cluster) const {
    if (start_cluster < 2) {
        return {};
    }
    if (start_cluster > m_maxCluster) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なFAT12クラスタ番号が参照されました。"));
    }
    std::vector<uint16_t> chain;
    std::set<uint16_t> visited;
    uint16_t curr = start_cluster;
    while (curr >= 2 && curr <= m_maxCluster) {
        if (visited.count(curr)) break;
        visited.insert(curr);
        chain.push_back(curr);
        uint16_t nxt = getFatEntry(curr);
        if (nxt >= 0xFF8) break;
        if (nxt == 0xFF7 || nxt < 2 || nxt > m_maxCluster) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("不正なFAT12クラスタ番号が参照されました。"));
        }
        curr = nxt;
    }
    return chain;
}

namespace {

bool isClusterOffsetValidInBuffer64(
    uint16_t cluster,
    uint16_t max_cluster,
    uint32_t data_offset,
    uint32_t cluster_size,
    size_t buf_size
) noexcept {
    if (cluster < 2 || cluster > max_cluster || cluster_size == 0) {
        return false;
    }
    const uint64_t off64 = static_cast<uint64_t>(data_offset) +
                           static_cast<uint64_t>(cluster - 2) * static_cast<uint64_t>(cluster_size);
    return off64 + static_cast<uint64_t>(cluster_size) <= static_cast<uint64_t>(buf_size);
}

bool isBlankOrDotRaw83Entry(const std::array<uint8_t, 11>& raw) noexcept {
    if (raw[0] == 0x00u) {
        return true;
    }
    static constexpr std::array<uint8_t, 11> kSpaces = {
        ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '
    };
    static constexpr std::array<uint8_t, 11> kDot = {
        '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '
    };
    static constexpr std::array<uint8_t, 11> kDotDot = {
        '.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '
    };
    return raw == kSpaces || raw == kDot || raw == kDotDot;
}

} // namespace

std::vector<uint16_t> PureFat12Image::allocClusters(uint16_t count) {
    if (count == 0) return {};
    std::vector<uint16_t> free_list;
    free_list.reserve(count);
    for (uint16_t c = 2; c <= m_maxCluster; ++c) {
        if (getFatEntry(c) == 0x000 &&
            isClusterOffsetValidInBuffer64(c, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
            free_list.push_back(c);
            if (free_list.size() == count) break;
        }
    }
    if (free_list.size() < count) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ディスク空き容量が不足しています (必要クラスタ数: ") + std::to_string(count) +
            Raw2HDManager::I18n::tr(", 空き: ") + std::to_string(free_list.size()) + Raw2HDManager::I18n::tr(")。")
        );
    }
    for (size_t i = 0; i < free_list.size(); ++i) {
        uint16_t nxt = (i + 1 < free_list.size()) ? free_list[i + 1] : 0x0FFFu;
        setFatEntry(free_list[i], nxt);
    }
    return free_list;
}

void PureFat12Image::freeClusterChain(uint16_t start_cluster) {
    for (uint16_t c : getClusterChain(start_cluster)) {
        setFatEntry(c, 0x000);
    }
}

std::vector<uint8_t> PureFat12Image::format83Bytes(const std::string& name_83) const {
    std::string trimmed = trimAscii(name_83);
    if (trimmed == ".")  return {'.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    if (trimmed == "..") return {'.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};

    std::string base, ext;
    size_t dot_pos = trimmed.rfind('.');
    if (dot_pos != std::string::npos) {
        base = trimmed.substr(0, dot_pos);
        ext = trimmed.substr(dot_pos + 1);
    } else {
        base = trimmed;
    }

    const auto base_cp = truncateCp932Bytes(utf8ComponentToCp932(base), 8);
    const auto ext_cp = truncateCp932Bytes(utf8ComponentToCp932(ext), 3);

    std::vector<uint8_t> out(11, static_cast<uint8_t>(' '));
    for (size_t i = 0; i < 8 && i < base_cp.size(); ++i) {
        out[i] = base_cp[i];
    }
    for (size_t i = 0; i < 3 && i < ext_cp.size(); ++i) {
        out[8 + i] = ext_cp[i];
    }
    if (out[0] == 0xE5u) {
        out[0] = 0x05u;
    }
    return out;
}

std::string PureFat12Image::parse83Name(const uint8_t* entry_bytes) const {
    uint8_t raw[11];
    std::memcpy(raw, entry_bytes, 11);
    if (raw[0] == 0x05u) {
        raw[0] = 0xE5u;
    }

    size_t base_len = 8;
    while (base_len > 0 && raw[base_len - 1] == ' ') {
        --base_len;
    }
    size_t ext_len = 3;
    while (ext_len > 0 && raw[8 + ext_len - 1] == ' ') {
        --ext_len;
    }

    if (base_len == 1 && raw[0] == '.' && ext_len == 0) return ".";
    if (base_len == 2 && raw[0] == '.' && raw[1] == '.' && ext_len == 0) return "..";

    std::string base = cp932ComponentToUtf8(raw, base_len);
    std::string ext = cp932ComponentToUtf8(raw + 8, ext_len);
    if (base.empty() && ext.empty()) {
        return {};
    }
    return ext.empty() ? base : (base + "." + ext);
}

std::vector<size_t> PureFat12Image::iterDirSlots(uint16_t dir_cluster) const {
    std::vector<size_t> slot_offsets;
    if (dir_cluster == 0) {
        slot_offsets.reserve(m_rootEntries);
        for (uint16_t i = 0; i < m_rootEntries; ++i) {
            size_t off = m_rootOffset + static_cast<size_t>(i) * 32;
            if (off + 32 <= m_buf.size()) {
                slot_offsets.push_back(off);
            }
        }
    } else {
        auto chain = getClusterChain(dir_cluster);
        size_t slots_per_cluster = m_clusterSize / 32;
        for (uint16_t c : chain) {
            size_t c_off = clusterToOffset(c);
            for (size_t i = 0; i < slots_per_cluster; ++i) {
                size_t off = c_off + i * 32;
                if (off + 32 <= m_buf.size()) {
                    slot_offsets.push_back(off);
                }
            }
        }
    }
    return slot_offsets;
}

std::vector<DirEntry> PureFat12Image::listDirEntries(uint16_t dir_cluster) const {
    std::vector<DirEntry> entries;
    for (size_t off : iterDirSlots(dir_cluster)) {
        uint8_t first = m_buf[off];
        if (first == 0x00) break;
        if (first == 0xE5) continue;
        uint8_t attr = m_buf[off + 11];
        if ((attr & 0x08) || (attr == 0x0F)) continue;
        std::string name = parse83Name(&m_buf[off]);
        if (name.empty() || name == "." || name == "..") continue;

        DirEntry ent;
        ent.name = std::move(name);
        std::memcpy(ent.raw_name.data(), &m_buf[off], 11);
        ent.is_dir = (attr & 0x10) != 0;
        ent.attr = attr;
        ent.wrt_time = readLe16(&m_buf[off + 22]);
        ent.wrt_date = readLe16(&m_buf[off + 24]);
        ent.start_cluster = readLe16(&m_buf[off + 26]);
        ent.size = readLe32(&m_buf[off + 28]);
        ent.entry_offset = static_cast<int64_t>(off);
        entries.push_back(std::move(ent));
    }
    return entries;
}

std::pair<uint16_t, DirEntry> PureFat12Image::resolvePath(
    const std::string& fat_path,
    std::optional<std::array<uint8_t, 11>> exact_leaf_raw
) const {
    std::string clean = fat_path;
    while (!clean.empty() && clean.front() == '/') clean.erase(0, 1);
    while (!clean.empty() && clean.back() == '/') clean.pop_back();

    if (clean.empty()) {
        DirEntry root;
        root.name = "";
        root.is_dir = true;
        root.start_cluster = 0;
        root.size = 0;
        root.entry_offset = -1;
        return {0, root};
    }

    std::vector<std::string> parts;
    std::stringstream ss(clean);
    std::string token;
    while (std::getline(ss, token, '/')) {
        if (!token.empty()) parts.push_back(toUpperAscii(token));
    }

    uint16_t curr_cluster = 0;
    std::set<uint16_t> visited;
    for (size_t idx = 0; idx < parts.size(); ++idx) {
        auto entries = listDirEntries(curr_cluster);
        const bool is_leaf = (idx + 1 == parts.size());
        auto it = entries.end();
        if (is_leaf && exact_leaf_raw.has_value()) {
            const auto leaf_norm = normalizeRaw83ForCompare(*exact_leaf_raw);
            it = std::find_if(entries.begin(), entries.end(), [&](const DirEntry& e) {
                return normalizeRaw83ForCompare(e.raw_name) == leaf_norm;
            });
        }
        if (it == entries.end()) {
            it = std::find_if(entries.begin(), entries.end(), [&](const DirEntry& e) {
                return toUpperAscii(e.name) == parts[idx];
            });
        }
        if (it == entries.end()) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("パスが見つかりません: ") + fat_path);
        }
        if (is_leaf) {
            return {curr_cluster, *it};
        }
        if (!it->is_dir) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ディレクトリではありません: ") + parts[idx]);
        }
        if (static_cast<int>(idx + 1) > MAX_FAT_DIR_DEPTH) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。"));
        }
        if (it->start_cluster < 2 || it->start_cluster > m_maxCluster || !visited.insert(it->start_cluster).second) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        curr_cluster = it->start_cluster;
    }
    throw std::runtime_error(Raw2HDManager::I18n::tr("パスが見つかりません: ") + fat_path);
}

std::pair<uint16_t, DirEntry> PureFat12Image::resolveRawChain(
    const std::vector<std::array<uint8_t, 11>>& raw_chain
) const {
    if (raw_chain.empty()) {
        DirEntry root;
        root.name = "";
        root.is_dir = true;
        root.start_cluster = 0;
        root.size = 0;
        root.entry_offset = -1;
        return {0, root};
    }

    uint16_t curr_cluster = 0;
    std::set<uint16_t> visited;
    for (size_t idx = 0; idx < raw_chain.size(); ++idx) {
        auto entries = listDirEntries(curr_cluster);
        const auto target_norm = normalizeRaw83ForCompare(raw_chain[idx]);
        auto it = std::find_if(entries.begin(), entries.end(), [&](const DirEntry& e) {
            return normalizeRaw83ForCompare(e.raw_name) == target_norm;
        });
        if (it == entries.end()) {
            throw std::runtime_error(
                Raw2HDManager::I18n::tr("パスが見つかりません: ") + parse83Name(raw_chain[idx].data())
            );
        }
        if (idx + 1 == raw_chain.size()) {
            return {curr_cluster, *it};
        }
        if (!it->is_dir) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ディレクトリではありません: ") + it->name);
        }
        if (static_cast<int>(idx + 1) > MAX_FAT_DIR_DEPTH) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。"));
        }
        if (it->start_cluster < 2 || it->start_cluster > m_maxCluster || !visited.insert(it->start_cluster).second) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        curr_cluster = it->start_cluster;
    }
    throw std::runtime_error(Raw2HDManager::I18n::trS("パスが見つかりません: ") + "/");
}

bool PureFat12Image::exists(const std::string& fat_path) const {
    try {
        (void)resolvePath(fat_path);
        return true;
    } catch (...) {
        return false;
    }
}

size_t PureFat12Image::allocDirEntrySlot(uint16_t dir_cluster) {
    for (size_t off : iterDirSlots(dir_cluster)) {
        if (m_buf[off] == 0x00 || m_buf[off] == 0xE5) {
            return off;
        }
    }
    if (dir_cluster == 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ルートディレクトリのエントリ上限 (") + std::to_string(m_rootEntries) + Raw2HDManager::I18n::tr("件) に達しました。"));
    }
    if (dir_cluster < 2 || dir_cluster > m_maxCluster) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
    }
    auto chain = getClusterChain(dir_cluster);
    if (chain.empty() || getFatEntry(chain.back()) < 0xFF8) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
    }
    uint16_t new_c = allocClusters(1)[0];
    setFatEntry(chain.back(), new_c);
    size_t c_off = clusterToOffset(new_c);
    std::fill(m_buf.begin() + static_cast<std::ptrdiff_t>(c_off),
              m_buf.begin() + static_cast<std::ptrdiff_t>(c_off + m_clusterSize), 0x00);
    return c_off;
}

uint16_t PureFat12Image::makeDirInCluster(
    uint16_t parent_cluster,
    const std::string& dir_name_raw,
    std::optional<uint8_t> preserve_attr,
    std::optional<std::pair<uint16_t, uint16_t>> preserve_dt,
    std::optional<std::array<uint8_t, 11>> preserve_raw_name
) {
    if (m_clusterSize < 64 || m_maxCluster < 2) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 管理領域オフセットが不正です。"));
    }

    std::vector<uint16_t> parent_chain;
    if (parent_cluster != 0) {
        if (parent_cluster < 2 || parent_cluster > m_maxCluster) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        parent_chain = getClusterChain(parent_cluster);
        if (parent_chain.empty() || getFatEntry(parent_chain.back()) < 0xFF8) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        for (uint16_t pc : parent_chain) {
            if (!isClusterOffsetValidInBuffer64(pc, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
                throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12クラスタオフセットがバッファ範囲外です。"));
            }
        }
    }

    std::string dir_name = toUpperAscii(trimAscii(dir_name_raw));

    std::array<uint8_t, 11> target_raw{};
    if (preserve_raw_name.has_value()) {
        target_raw = *preserve_raw_name;
        if (target_raw[0] == 0xE5u) target_raw[0] = 0x05u;
    } else {
        auto fmt = format83Bytes(dir_name);
        std::copy(fmt.begin(), fmt.end(), target_raw.begin());
    }
    if (isBlankOrDotRaw83Entry(target_raw)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("重複回避用の8.3ファイル名を生成できませんでした: ") + dir_name_raw);
    }
    const auto target_norm = normalizeRaw83ForCompare(target_raw);

    for (const auto& e : listDirEntries(parent_cluster)) {
        if (normalizeRaw83ForCompare(e.raw_name) == target_norm) {
            if (e.is_dir) {
                if (e.start_cluster < 2 || e.start_cluster > m_maxCluster) {
                    throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
                }
                const auto existing_chain = getClusterChain(e.start_cluster);
                if (existing_chain.empty()) {
                    throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
                }
                return e.start_cluster;
            }
            throw std::runtime_error(Raw2HDManager::I18n::tr("同名のファイルが既に存在します: ") + raw83ToDisplayUtf8(target_raw));
        }
    }

    std::optional<size_t> free_dir_slot_off;
    for (size_t off : iterDirSlots(parent_cluster)) {
        if (m_buf[off] == 0x00 || m_buf[off] == 0xE5) {
            free_dir_slot_off = off;
            break;
        }
    }
    if (!free_dir_slot_off.has_value() && parent_cluster == 0) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ルートディレクトリのエントリ上限 (") +
            std::to_string(m_rootEntries) +
            Raw2HDManager::I18n::tr("件) に達しました。")
        );
    }

    const uint64_t dir_expand_clusters64 = free_dir_slot_off.has_value() ? 0ULL : 1ULL;
    const uint64_t total_clusters_needed64 = 1ULL + dir_expand_clusters64;
    uint64_t free_clusters64 = 0;
    for (uint16_t c = 2; c <= m_maxCluster; ++c) {
        if (getFatEntry(c) == 0x000 &&
            isClusterOffsetValidInBuffer64(c, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
            ++free_clusters64;
        }
    }
    if (total_clusters_needed64 > free_clusters64) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ディスク空き容量が不足しています (必要クラスタ数: ") +
            std::to_string(total_clusters_needed64) +
            Raw2HDManager::I18n::tr(", 空き: ") + std::to_string(free_clusters64) + Raw2HDManager::I18n::tr(")。")
        );
    }

    uint16_t new_cluster = allocClusters(1)[0];
    size_t c_off = clusterToOffset(new_cluster);
    std::fill(m_buf.begin() + static_cast<std::ptrdiff_t>(c_off),
              m_buf.begin() + static_cast<std::ptrdiff_t>(c_off + m_clusterSize), 0x00);

    auto [dos_time, dos_date] = preserve_dt.has_value() ? *preserve_dt : encodeCurrentDosDateTime();
    uint8_t dir_attr = 0x10u;
    if (preserve_attr.has_value()) {
        dir_attr = static_cast<uint8_t>(0x10u | (*preserve_attr & 0x27u));
    }

    auto dot = format83Bytes(".");
    std::copy(dot.begin(), dot.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(c_off));
    m_buf[c_off + 11] = 0x10;
    writeLe16(&m_buf[c_off + 22], dos_time);
    writeLe16(&m_buf[c_off + 24], dos_date);
    writeLe16(&m_buf[c_off + 26], new_cluster);

    auto dotdot = format83Bytes("..");
    std::copy(dotdot.begin(), dotdot.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(c_off + 32));
    m_buf[c_off + 32 + 11] = 0x10;
    writeLe16(&m_buf[c_off + 32 + 22], dos_time);
    writeLe16(&m_buf[c_off + 32 + 24], dos_date);
    writeLe16(&m_buf[c_off + 32 + 26], parent_cluster);

    const size_t slot_off = free_dir_slot_off.has_value() ? *free_dir_slot_off : allocDirEntrySlot(parent_cluster);
    std::fill(m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off),
              m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off + 32), 0x00);
    std::copy(target_raw.begin(), target_raw.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off));
    m_buf[slot_off + 11] = dir_attr;
    writeLe16(&m_buf[slot_off + 22], dos_time);
    writeLe16(&m_buf[slot_off + 24], dos_date);
    writeLe16(&m_buf[slot_off + 26], new_cluster);
    writeLe32(&m_buf[slot_off + 28], 0);
    return new_cluster;
}

void PureFat12Image::writeFileInCluster(
    uint16_t parent_cluster,
    const std::string& file_name_raw,
    const std::vector<uint8_t>& file_data,
    std::optional<uint8_t> preserve_attr,
    std::optional<std::pair<uint16_t, uint16_t>> preserve_dt,
    std::optional<std::array<uint8_t, 11>> preserve_raw_name
) {
    constexpr uint64_t kMaxFat32BitFileBytes64 = 0xFFFFFFFFULL;
    const uint64_t raw_size64 = static_cast<uint64_t>(file_data.size());
    const uint64_t cluster_size64 = static_cast<uint64_t>(m_clusterSize);
    const uint64_t total_data_clusters64 = (m_maxCluster >= 2) ? static_cast<uint64_t>(m_maxCluster - 1) : 0ULL;
    const uint64_t max_vol_data_bytes64 = total_data_clusters64 * cluster_size64;
    if (cluster_size64 == 0 || raw_size64 > max_vol_data_bytes64 || raw_size64 > kMaxFat32BitFileBytes64) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ファイルサイズが仮想FDの最大データ容量を超えています (ファイル: ") +
            std::to_string(raw_size64) + " Bytes / " +
            Raw2HDManager::I18n::tr("上限: ") + std::to_string(max_vol_data_bytes64) + Raw2HDManager::I18n::tr(" Bytes)。")
        );
    }

    std::set<uint16_t> parent_chain_set;
    if (parent_cluster != 0) {
        if (parent_cluster < 2 || parent_cluster > m_maxCluster) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        const auto parent_chain = getClusterChain(parent_cluster);
        if (parent_chain.empty() || getFatEntry(parent_chain.back()) < 0xFF8) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
        }
        for (uint16_t pc : parent_chain) {
            if (!isClusterOffsetValidInBuffer64(pc, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
                throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12クラスタオフセットがバッファ範囲外です。"));
            }
            parent_chain_set.insert(pc);
        }
    }

    std::string file_name = toUpperAscii(trimAscii(file_name_raw));

    std::array<uint8_t, 11> target_raw{};
    if (preserve_raw_name.has_value()) {
        target_raw = *preserve_raw_name;
        if (target_raw[0] == 0xE5u) target_raw[0] = 0x05u;
    } else {
        auto fmt = format83Bytes(file_name);
        std::copy(fmt.begin(), fmt.end(), target_raw.begin());
    }
    if (isBlankOrDotRaw83Entry(target_raw)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("重複回避用の8.3ファイル名を生成できませんでした: ") + file_name_raw);
    }
    const auto target_norm = normalizeRaw83ForCompare(target_raw);

    std::optional<size_t> reuse_slot_off;
    std::vector<size_t> extra_duplicate_slot_offs;
    std::set<uint16_t> reclaimable_set;
    for (const auto& e : listDirEntries(parent_cluster)) {
        if (normalizeRaw83ForCompare(e.raw_name) != target_norm) {
            continue;
        }
        if (e.is_dir) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("同名のフォルダが存在します: ") + raw83ToDisplayUtf8(target_raw));
        }
        if (e.entry_offset < 0 || static_cast<uint64_t>(e.entry_offset) + 32ULL > static_cast<uint64_t>(m_buf.size())) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 管理領域オフセットが不正です。"));
        }
        if (!reuse_slot_off.has_value()) {
            reuse_slot_off = static_cast<size_t>(e.entry_offset);
        } else {
            extra_duplicate_slot_offs.push_back(static_cast<size_t>(e.entry_offset));
        }

        if (e.start_cluster == 1 || e.start_cluster > m_maxCluster) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("不正なFAT12クラスタ番号が参照されました。"));
        }
        if (e.start_cluster >= 2) {
            // 0バイト既存エントリに未割当クラスタ番号が残留している特殊旧イメージは解放不要として二重計上を防ぐ
            if (e.size == 0 && getFatEntry(e.start_cluster) == 0x000) {
                continue;
            }
            const auto chain = getClusterChain(e.start_cluster);
            for (uint16_t c : chain) {
                if (!isClusterOffsetValidInBuffer64(c, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
                    throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12クラスタオフセットがバッファ範囲外です。"));
                }
                if (parent_chain_set.count(c) > 0) {
                    throw std::runtime_error(Raw2HDManager::I18n::tr("サブディレクトリのクラスタチェーンが不正です。"));
                }
                if (getFatEntry(c) != 0x000) {
                    reclaimable_set.insert(c);
                }
            }
        }
    }

    std::optional<size_t> target_slot_off = reuse_slot_off;
    if (!target_slot_off.has_value()) {
        for (size_t off : iterDirSlots(parent_cluster)) {
            if (m_buf[off] == 0x00 || m_buf[off] == 0xE5) {
                target_slot_off = off;
                break;
            }
        }
    }
    if (!target_slot_off.has_value() && parent_cluster == 0) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ルートディレクトリのエントリ上限 (") +
            std::to_string(m_rootEntries) +
            Raw2HDManager::I18n::tr("件) に達しました。")
        );
    }

    const uint64_t needed_file_clusters64 = (raw_size64 > 0)
        ? ((raw_size64 + cluster_size64 - 1ULL) / cluster_size64)
        : 0ULL;
    const uint64_t dir_expand_clusters64 = target_slot_off.has_value() ? 0ULL : 1ULL;
    const uint64_t total_clusters_needed64 = needed_file_clusters64 + dir_expand_clusters64;

    uint64_t free_clusters64 = 0;
    for (uint16_t c = 2; c <= m_maxCluster; ++c) {
        if (getFatEntry(c) == 0x000 &&
            reclaimable_set.count(c) == 0 &&
            isClusterOffsetValidInBuffer64(c, m_maxCluster, m_dataOffset, m_clusterSize, m_buf.size())) {
            ++free_clusters64;
        }
    }
    const uint64_t available_clusters64 = free_clusters64 + static_cast<uint64_t>(reclaimable_set.size());
    if (total_clusters_needed64 > available_clusters64 || needed_file_clusters64 > total_data_clusters64) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ディスク空き容量が不足しています (必要クラスタ数: ") +
            std::to_string(total_clusters_needed64) +
            Raw2HDManager::I18n::tr(", 空き: ") + std::to_string(available_clusters64) + Raw2HDManager::I18n::tr(")。")
        );
    }

    // ここから先はすべての64ビット容量・クラスタ・ディレクトリ枠が事前検証済みのため途中失敗しない
    for (uint16_t c : reclaimable_set) {
        setFatEntry(c, 0x000);
    }
    for (size_t dup_off : extra_duplicate_slot_offs) {
        m_buf[dup_off] = 0xE5;
    }

    const uint32_t size = static_cast<uint32_t>(raw_size64);
    const uint16_t needed_clusters = static_cast<uint16_t>(needed_file_clusters64);
    const auto clusters = allocClusters(needed_clusters);
    const uint16_t start_cluster = clusters.empty() ? 0 : clusters[0];

    for (size_t idx = 0; idx < clusters.size(); ++idx) {
        const size_t src_off = idx * static_cast<size_t>(m_clusterSize);
        const size_t copy_len = std::min<size_t>(static_cast<size_t>(m_clusterSize), static_cast<size_t>(size) - src_off);
        const size_t c_off = clusterToOffset(clusters[idx]);
        std::fill(m_buf.begin() + static_cast<std::ptrdiff_t>(c_off),
                  m_buf.begin() + static_cast<std::ptrdiff_t>(c_off + m_clusterSize), 0x00);
        if (copy_len > 0) {
            std::copy(file_data.begin() + static_cast<std::ptrdiff_t>(src_off),
                      file_data.begin() + static_cast<std::ptrdiff_t>(src_off + copy_len),
                      m_buf.begin() + static_cast<std::ptrdiff_t>(c_off));
        }
    }

    const size_t slot_off = target_slot_off.has_value() ? *target_slot_off : allocDirEntrySlot(parent_cluster);
    std::fill(m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off),
              m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off + 32), 0x00);
    auto [dos_time, dos_date] = preserve_dt.has_value() ? *preserve_dt : encodeCurrentDosDateTime();
    uint8_t file_attr = 0x20u;
    if (preserve_attr.has_value()) {
        file_attr = static_cast<uint8_t>(*preserve_attr & 0x27u);
    }
    std::copy(target_raw.begin(), target_raw.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(slot_off));
    m_buf[slot_off + 11] = file_attr;
    writeLe16(&m_buf[slot_off + 22], dos_time);
    writeLe16(&m_buf[slot_off + 24], dos_date);
    writeLe16(&m_buf[slot_off + 26], start_cluster);
    writeLe32(&m_buf[slot_off + 28], size);
}

std::vector<uint8_t> PureFat12Image::readFileFromEntry(const DirEntry& info) const {
    if (info.is_dir) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ファイルではありません: ") + raw83ToDisplayUtf8(info.raw_name));
    }
    if (info.size == 0) {
        return {};
    }
    if (info.start_cluster < 2 || info.start_cluster > m_maxCluster) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("不正なFAT12クラスタ番号が参照されました。"));
    }
    auto chain = getClusterChain(info.start_cluster);
    if (static_cast<uint64_t>(chain.size()) * static_cast<uint64_t>(m_clusterSize) < static_cast<uint64_t>(info.size)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("FAT12 クラスタ数が有効範囲外です。"));
    }
    std::vector<uint8_t> out;
    out.reserve(info.size);
    for (uint16_t c : chain) {
        size_t c_off = clusterToOffset(c);
        size_t remain = info.size - out.size();
        size_t take = std::min<size_t>(m_clusterSize, remain);
        if (c_off + take <= m_buf.size()) {
            out.insert(out.end(),
                       m_buf.begin() + static_cast<std::ptrdiff_t>(c_off),
                       m_buf.begin() + static_cast<std::ptrdiff_t>(c_off + take));
        }
        if (out.size() >= info.size) break;
    }
    return out;
}

void PureFat12Image::renameEntry(
    const std::string& fat_path,
    const std::string& new_name_83,
    std::optional<std::array<uint8_t, 11>> exact_leaf_raw
) {
    auto [parent_cluster, info] = resolvePath(fat_path, exact_leaf_raw);
    if (info.entry_offset < 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ルートは名前変更できません。"));
    }
    std::string new_upper = toUpperAscii(new_name_83);
    auto formatted = format83Bytes(new_upper);
    std::array<uint8_t, 11> new_raw{};
    std::copy(formatted.begin(), formatted.end(), new_raw.begin());
    const auto new_norm = normalizeRaw83ForCompare(new_raw);

    for (const auto& e : listDirEntries(parent_cluster)) {
        if (e.entry_offset != info.entry_offset && normalizeRaw83ForCompare(e.raw_name) == new_norm) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("同名のアイテムが既に存在します: ") + new_upper);
        }
    }
    std::copy(formatted.begin(), formatted.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(info.entry_offset));
}

void PureFat12Image::renameEntryByRawChain(
    const std::vector<std::array<uint8_t, 11>>& raw_chain,
    const std::array<uint8_t, 11>& new_raw_name
) {
    auto [parent_cluster, info] = resolveRawChain(raw_chain);
    if (info.entry_offset < 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ルートは名前変更できません。"));
    }
    std::array<uint8_t, 11> disk_raw = new_raw_name;
    if (disk_raw[0] == 0xE5u) {
        disk_raw[0] = 0x05u;
    }
    const auto new_norm = normalizeRaw83ForCompare(disk_raw);

    for (const auto& e : listDirEntries(parent_cluster)) {
        if (e.entry_offset != info.entry_offset && normalizeRaw83ForCompare(e.raw_name) == new_norm) {
            throw std::runtime_error(
                Raw2HDManager::I18n::tr("同名のアイテムが既に存在します: ") + raw83ToDisplayUtf8(disk_raw)
            );
        }
    }
    std::copy(disk_raw.begin(), disk_raw.end(), m_buf.begin() + static_cast<std::ptrdiff_t>(info.entry_offset));
}

void PureFat12Image::renameEntryByRawChain(
    const std::vector<std::array<uint8_t, 11>>& raw_chain,
    const std::string& new_name_83
) {
    std::string new_upper = toUpperAscii(new_name_83);
    auto formatted = format83Bytes(new_upper);
    std::array<uint8_t, 11> new_raw{};
    std::copy(formatted.begin(), formatted.end(), new_raw.begin());
    renameEntryByRawChain(raw_chain, new_raw);
}

void PureFat12Image::deleteEntryRecursiveInternal(
    const DirEntry& info,
    std::set<uint16_t>& visited_clusters,
    int depth
) {
    if (info.entry_offset < 0) return;
    if (depth > MAX_FAT_DIR_DEPTH) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ディレクトリ階層が深すぎます（上限64階層 / FAT循環参照または破損の可能性があります）。"));
    }

    if (info.is_dir) {
        uint16_t sub_cluster = info.start_cluster;
        if (sub_cluster >= 2 && sub_cluster <= m_maxCluster && visited_clusters.insert(sub_cluster).second) {
            for (const auto& child : listDirEntries(sub_cluster)) {
                deleteEntryRecursiveInternal(child, visited_clusters, depth + 1);
            }
            freeClusterChain(sub_cluster);
        }
        m_buf[static_cast<size_t>(info.entry_offset)] = 0xE5;
    } else {
        if (info.start_cluster >= 2 && info.start_cluster <= m_maxCluster) {
            freeClusterChain(info.start_cluster);
        }
        m_buf[static_cast<size_t>(info.entry_offset)] = 0xE5;
    }
}

void PureFat12Image::deletePathRecursive(
    const std::string& fat_path,
    std::optional<std::array<uint8_t, 11>> exact_leaf_raw
) {
    auto [_, info] = resolvePath(fat_path, exact_leaf_raw);
    (void)_;
    std::set<uint16_t> visited;
    deleteEntryRecursiveInternal(info, visited, 0);
}

void PureFat12Image::deleteRawChainRecursive(
    const std::vector<std::array<uint8_t, 11>>& raw_chain
) {
    auto [_, info] = resolveRawChain(raw_chain);
    (void)_;
    std::set<uint16_t> visited;
    deleteEntryRecursiveInternal(info, visited, 0);
}

std::vector<uint8_t> buildFat12BootSector(
    uint16_t bps, uint8_t spc, uint16_t res_sec, uint8_t num_fats,
    uint16_t root_entries, uint32_t tot_sec, uint8_t media,
    uint16_t fat_sec, uint16_t spt, uint16_t heads,
    const std::string& vol_label
) {
    (void)vol_label;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
    uint32_t serial = static_cast<uint32_t>(ms & 0xFFFFFFFFULL);

    std::vector<uint8_t> bs(bps, 0x00);
    bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
    std::memcpy(&bs[3], "MSDOS5.0", 8);
    writeLe16(&bs[11], bps);
    bs[13] = spc;
    writeLe16(&bs[14], res_sec);
    bs[16] = num_fats;
    writeLe16(&bs[17], root_entries);
    writeLe16(&bs[19], static_cast<uint16_t>(tot_sec));
    bs[21] = media;
    writeLe16(&bs[22], fat_sec);
    writeLe16(&bs[24], spt);
    writeLe16(&bs[26], heads);
    writeLe32(&bs[28], 0);
    writeLe32(&bs[32], 0);
    bs[36] = 0x00;
    bs[37] = 0x00;
    bs[38] = 0x29;
    writeLe32(&bs[39], serial);
    std::memcpy(&bs[43], "NO NAME    ", 11);
    std::memcpy(&bs[54], "FAT12   ", 8);
    bs[62] = 0xEB; bs[63] = 0xFE;
    bs[510] = 0x55; bs[511] = 0xAA;
    if (bps >= 1024) {
        bs[1022] = 0x55; bs[1023] = 0xAA;
    }
    return bs;
}

std::vector<uint8_t> generateBlankFat12Bytes(const std::string& fmt_mode, const std::string& vol_label) {
    validateAsciiVolumeLabelInput(vol_label);

    uint16_t bps = 512, res_sec = 1, root_entries = 224, fat_sec = 9, spt = 18, heads = 2;
    uint8_t spc = 1, num_fats = 2, media = 0xF0;
    uint32_t tot_sec = 2880;

    if (fmt_mode == "PC98_2HD") {
        bps = 1024; spc = 1; res_sec = 1; num_fats = 2; root_entries = 192;
        tot_sec = 1232; media = 0xFE; fat_sec = 3; spt = 8; heads = 2;
    } else if (fmt_mode == "PC98_2DD") {
        bps = 512; spc = 2; res_sec = 1; num_fats = 2; root_entries = 112;
        tot_sec = 1280; media = 0xFE; fat_sec = 2; spt = 8; heads = 2;
    } else if (fmt_mode == "WIN_2DD") {
        bps = 512; spc = 2; res_sec = 1; num_fats = 2; root_entries = 112;
        tot_sec = 1440; media = 0xF9; fat_sec = 3; spt = 9; heads = 2;
    } else if (fmt_mode != "WIN_2HD") {
        throw std::runtime_error(Raw2HDManager::I18n::trS("未対応のフォーマット規格です: ") + fmt_mode);
    }

    std::vector<uint8_t> raw(SLOT_DATA_MAX_SIZE, 0x00);
    auto boot_sec = buildFat12BootSector(
        bps, spc, res_sec, num_fats, root_entries, tot_sec, media, fat_sec, spt, heads, vol_label
    );
    std::copy(boot_sec.begin(), boot_sec.end(), raw.begin());

    size_t fat1_offset = static_cast<size_t>(res_sec) * bps;
    size_t fat2_offset = static_cast<size_t>(res_sec + fat_sec) * bps;
    raw[fat1_offset] = media; raw[fat1_offset + 1] = 0xFF; raw[fat1_offset + 2] = 0xFF;
    raw[fat2_offset] = media; raw[fat2_offset + 1] = 0xFF; raw[fat2_offset + 2] = 0xFF;

    if (!trimAscii(vol_label).empty()) {
        setVolumeLabelInBytes(raw, vol_label);
    }
    return raw;
}

} // namespace Raw2HDManager
