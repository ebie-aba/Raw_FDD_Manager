#ifndef UTILS_H
#define UTILS_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Raw2DDManager {

using Raw83Name = std::array<uint8_t, 11>;

std::filesystem::path u8Path(const std::string& utf8_str);
std::string pathToUtf8(const std::filesystem::path& p);
#ifdef _WIN32
std::wstring pathToWinLongWString(const std::filesystem::path& p);
std::wstring pathToWinLongWString(const std::string& utf8_path);
inline std::wstring pathToWinLongWString(const char* utf8_cstr) {
    return pathToWinLongWString(std::string(utf8_cstr ? utf8_cstr : ""));
}
bool isAllowedWinTransparentReparseTag(uint32_t tag) noexcept;
bool isWinCloudReparseTag(uint32_t tag) noexcept;
bool hasWinUnhydratedOrRecallAttributes(uint32_t attrs, uint32_t reparse_tag_if_known = 0) noexcept;
bool queryWinHandleReparseTag(void* hRawHandle, uint32_t& out_tag) noexcept;
bool isAllowedWinOpenHandleZeroTrace(
    void* hRawHandle,
    uint32_t forbidden_attr_mask,
    bool require_directory
) noexcept;
#endif
#ifdef __APPLE__
bool isMacDatalessStatFlags(uint32_t st_flags_val) noexcept;
#endif
std::filesystem::path toHostStreamOpenPath(const std::filesystem::path& p);
std::filesystem::path toHostStreamOpenPath(const std::string& utf8_path);
inline std::filesystem::path toHostStreamOpenPath(const char* utf8_cstr) {
    return toHostStreamOpenPath(std::string(utf8_cstr ? utf8_cstr : ""));
}
std::string stripHostExtendedPathPrefix(const std::string& utf8_path);
std::string stripTrailingSlashesKeepRoot(std::string s);
bool isBlockedHostLinkOrReparse(const std::filesystem::path& p, bool* io_error_out = nullptr) noexcept;
bool isBlockedHostLinkOrReparse(const std::string& utf8_path, bool* io_error_out = nullptr) noexcept;
inline bool isBlockedHostLinkOrReparse(const char* utf8_cstr, bool* io_error_out = nullptr) noexcept {
    return isBlockedHostLinkOrReparse(std::string(utf8_cstr ? utf8_cstr : ""), io_error_out);
}
void chownPathToSudoUser(const std::string& path_utf8);

bool isRoot();

uint16_t readLe16(const uint8_t* p);
uint32_t readLe32(const uint8_t* p);
void writeLe16(uint8_t* p, uint16_t v);
void writeLe32(uint8_t* p, uint32_t v);

std::string toLowerAscii(const std::string& s);
std::string toUpperAscii(const std::string& s);
std::string trimAscii(const std::string& s);

// CP932 (Shift_JIS 全角・半角カナ) <-> UTF-8 / Raw83Name 双方向変換ヘルパー
bool isCp932LeadByte(uint8_t b);
bool isCp932TrailByte(uint8_t b);
std::string cp932ComponentToUtf8(const uint8_t* bytes, size_t len);
std::vector<uint8_t> utf8ComponentToCp932(const std::string& utf8_str);
std::vector<uint8_t> truncateCp932Bytes(const std::vector<uint8_t>& src, size_t max_bytes);

Raw83Name normalizeRaw83ForCompare(const Raw83Name& raw11);
Raw83Name makeRaw83FromHostName(const std::string& host_name, bool is_dir = false);
std::string unescapePuaForDisplay(const std::string& utf8_str);
std::string raw83ToDisplayUtf8(const Raw83Name& raw11);
std::pair<std::string, std::string> raw83ToDisplayStemExt(const Raw83Name& raw11);
Raw83Name generateUniqueRaw83Name(
    const Raw83Name& desired_raw,
    bool is_dir,
    const std::set<Raw83Name>& existing_norm_raws
);
bool checkDosPathLimitRawChain(const std::vector<Raw83Name>& raw_chain);
bool checkDosPathLimitRawChain(const std::vector<Raw83Name>& parent_chain, const Raw83Name& leaf_raw);
bool isWindowsReservedDeviceStem(const std::string& stem);
std::string sanitizeHostExtractName(const std::string& utf8_name);

std::pair<uint16_t, uint16_t> encodeCurrentDosDateTime();

bool hasExtension(const std::string& path, const std::vector<std::string>& exts);
std::string getLowerFileExtension(const std::string& path);
bool isRejectedArchiveExtension(const std::string& path);
bool isAbeExtension(const std::string& path);
bool isUnsupported2hdAbaExtension(const std::string& path);
std::string normalizeAndValidateSavePath(const std::string& path, const std::string& required_ext);

int estimateWriteSeconds(int affected_blocks, bool is_accurate_two_pass = false);
std::string formatDurationText(int seconds);

bool hasExtendedBpb29(const std::vector<uint8_t>& data);
bool isGenericFat12Block(const std::vector<uint8_t>& data);
std::string detectBlockMode(const std::vector<uint8_t>& data);
std::string formatModeToDisplay(const std::string& mode);
bool is2hdBlockMode(const std::string& mode);
std::vector<uint8_t> validateAndNormalize2ddSlotBytes(const std::vector<uint8_t>& raw_bytes);
std::vector<uint8_t> convertOrNormalizeImageTo2ddSlotBytes(
    const std::vector<uint8_t>& raw_bytes,
    bool* converted_out = nullptr,
    std::string* target_mode_out = nullptr
);
size_t computeEffective2ddSourceDisplayKb(const std::vector<uint8_t>& src_bytes);
bool isNonemptySlotProbe(const std::vector<uint8_t>& probe);

std::vector<uint8_t> applySlotPlacementRules(const std::vector<uint8_t>& block_bytes, int dest_slot_idx);

inline bool isFatVolumeLabelAttr(uint8_t attr) {
    // VFAT LFN (0x0F) を除外し、ディレクトリ属性 (0x10) を持たず Volume ID (0x08) を持つエントリ
    return (attr != 0x0F) && ((attr & 0x18) == 0x08);
}

std::string decodeCp932VolumeLabelField(const uint8_t* ptr, size_t len = 11);
bool hasVolumeLabelEntryInBytes(const std::vector<uint8_t>& data);
std::string decodeRootVolumeLabelInBytes(const std::vector<uint8_t>& data);
void validateAsciiVolumeLabelInput(const std::string& label_str);
std::string getVolumeLabelFromBytes(const std::vector<uint8_t>& data);
void setVolumeLabelInBytes(std::vector<uint8_t>& data, const std::string& new_label_str);

std::string formatSizeDisplay(uint64_t size_bytes);
std::string sanitizeDriveModelAscii(const std::string& raw);
std::string combineVendorAndModelAscii(const std::string& raw_vendor, const std::string& raw_model);
bool isLikelyFloppyModel(const std::string& model);
bool isLikelyCardReaderModel(const std::string& model);
bool isLikelySdOrMultiCardReaderModel(const std::string& model);
bool isLikelyUsbHddOrSsdModel(const std::string& model);

std::string formatSlotIndex(int idx);
std::string currentIsoTimestamp();
std::string currentFileTimestamp();

} // namespace Raw2DDManager

#endif // UTILS_H
