#ifndef FAT12_ENGINE_H
#define FAT12_ENGINE_H

#include "Constants.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Raw2HDManager {

struct DirEntry {
    std::string name;
    std::array<uint8_t, 11> raw_name{};
    bool is_dir = false;
    uint8_t attr = 0;
    uint16_t wrt_time = 0;
    uint16_t wrt_date = 0;
    uint16_t start_cluster = 0;
    uint32_t size = 0;
    int64_t entry_offset = -1;
};

class PureFat12Image {
public:
    static std::unique_ptr<PureFat12Image> fromBytes(
        const std::vector<uint8_t>& raw_bytes,
        size_t max_allowed_bytes = SLOT_DATA_MAX_SIZE
    );

    uint32_t clusterSize() const { return m_clusterSize; }
    uint16_t maxCluster() const { return m_maxCluster; }

    uint16_t getFatEntry(uint16_t cluster) const;
    void setFatEntry(uint16_t cluster, uint16_t value);
    size_t clusterToOffset(uint16_t cluster) const;
    std::vector<uint16_t> getClusterChain(uint16_t start_cluster) const;
    std::vector<uint16_t> allocClusters(uint16_t count);
    void freeClusterChain(uint16_t start_cluster);

    std::vector<DirEntry> listDirEntries(uint16_t dir_cluster) const;
    std::pair<uint16_t, DirEntry> resolvePath(
        const std::string& fat_path,
        std::optional<std::array<uint8_t, 11>> exact_leaf_raw = std::nullopt
    ) const;
    std::pair<uint16_t, DirEntry> resolveRawChain(
        const std::vector<std::array<uint8_t, 11>>& raw_chain
    ) const;
    bool exists(const std::string& fat_path) const;

    uint16_t makeDirInCluster(
        uint16_t parent_cluster,
        const std::string& dir_name,
        std::optional<uint8_t> preserve_attr = std::nullopt,
        std::optional<std::pair<uint16_t, uint16_t>> preserve_dt = std::nullopt,
        std::optional<std::array<uint8_t, 11>> preserve_raw_name = std::nullopt
    );
    void writeFileInCluster(
        uint16_t parent_cluster,
        const std::string& file_name,
        const std::vector<uint8_t>& file_data,
        std::optional<uint8_t> preserve_attr = std::nullopt,
        std::optional<std::pair<uint16_t, uint16_t>> preserve_dt = std::nullopt,
        std::optional<std::array<uint8_t, 11>> preserve_raw_name = std::nullopt
    );
    std::vector<uint8_t> readFileFromEntry(const DirEntry& info) const;
    void renameEntry(
        const std::string& fat_path,
        const std::string& new_name_83,
        std::optional<std::array<uint8_t, 11>> exact_leaf_raw = std::nullopt
    );
    void renameEntryByRawChain(
        const std::vector<std::array<uint8_t, 11>>& raw_chain,
        const std::string& new_name_83
    );
    void renameEntryByRawChain(
        const std::vector<std::array<uint8_t, 11>>& raw_chain,
        const std::array<uint8_t, 11>& new_raw_name
    );
    void deletePathRecursive(
        const std::string& fat_path,
        std::optional<std::array<uint8_t, 11>> exact_leaf_raw = std::nullopt
    );
    void deleteRawChainRecursive(
        const std::vector<std::array<uint8_t, 11>>& raw_chain
    );

    std::vector<uint8_t>& buffer() { return m_buf; }
    const std::vector<uint8_t>& buffer() const { return m_buf; }

private:
    PureFat12Image() = default;
    void initFromBuf(size_t max_allowed_bytes = SLOT_DATA_MAX_SIZE);
    void deleteEntryRecursiveInternal(const DirEntry& info, std::set<uint16_t>& visited_clusters, int depth);

    std::vector<uint8_t> format83Bytes(const std::string& name_83) const;
    std::string parse83Name(const uint8_t* entry_bytes) const;
    std::vector<size_t> iterDirSlots(uint16_t dir_cluster) const;
    size_t allocDirEntrySlot(uint16_t dir_cluster);

    std::vector<uint8_t> m_buf;

    uint16_t m_bps = 0;
    uint8_t  m_spc = 0;
    uint16_t m_resSec = 0;
    uint8_t  m_numFats = 0;
    uint16_t m_rootEntries = 0;
    uint32_t m_totSec = 0;
    uint8_t  m_media = 0;
    uint16_t m_fatSec = 0;

    uint32_t m_clusterSize = 0;
    uint32_t m_fat1Offset = 0;
    uint32_t m_fatBytes = 0;
    uint32_t m_rootOffset = 0;
    uint32_t m_dataStartSec = 0;
    uint32_t m_dataOffset = 0;
    uint16_t m_maxCluster = 0;
};

std::vector<uint8_t> buildFat12BootSector(
    uint16_t bps, uint8_t spc, uint16_t res_sec, uint8_t num_fats,
    uint16_t root_entries, uint32_t tot_sec, uint8_t media,
    uint16_t fat_sec, uint16_t spt, uint16_t heads,
    const std::string& vol_label = ""
);

std::vector<uint8_t> generateBlankFat12Bytes(const std::string& fmt_mode = "WIN_2HD", const std::string& vol_label = "");

} // namespace Raw2HDManager

#endif // FAT12_ENGINE_H
