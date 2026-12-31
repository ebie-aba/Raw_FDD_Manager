#ifndef CONSTANTS_H
#define CONSTANTS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Raw2DDManager {

inline constexpr const char* APP_VERSION = "0.1";
inline constexpr const char* APP_WINDOW_TITLE = "RAW 2DD FDD Block Manager - Untested_Beta";

// --- 物理・論理サイズ定義 (Win/DOS 2DD + PC-98 / FM TOWNS 2DD 専用版 / 1MB区切り) ---
inline constexpr size_t SLOT_DATA_MAX_SIZE              = 720 * 1024;  // 737,280 bytes (2DDスロット内の最大データ領域)
inline constexpr size_t FORMAT_WIN_2DD_SIZE             = 720 * 1024;  // 80C * 2H * 9S * 512B
inline constexpr size_t FORMAT_PC98_2DD_SIZE            = 640 * 1024;  // 80C * 2H * 8S * 512B
inline constexpr size_t MAX_CONVERTIBLE_2HD_IMAGE_BYTES = 1440 * 1024; // 1,474,560 bytes (個別イメージ投入時に2DD変換解析可能な最大2HD論理サイズ)

// 2DD用実機の物理配置間隔（想定値・未検証）: 1MB (1024KB = 1,048,576 bytes)
inline constexpr size_t STRIDE_2DD_SIZE               = 1024 * 1024;
// 実機 USB-FDD (1.44MB / 1.25MB / 720KB 等) 誤認防止用の下限値
// ※リムーバブル USB フラッシュメモリ・SD カードの容量上限は設けず、USB 外付け HDD/SSD・固定ディスクはデバイス属性・プロトコルで除外
inline constexpr uint64_t MIN_USB_STORAGE_BYTES       = 3ULL * 1024ULL * 1024ULL;
inline constexpr int MAX_BLOCKS_LIMIT                 = 1000;
inline constexpr int MAX_CREATE_INSERT_LIMIT          = 999;
inline constexpr size_t MAX_DOS_PATH_LEN              = 64;
inline constexpr int MAX_FAT_DIR_DEPTH                = 64;

// ブートセクタ + FAT1/FAT2 + ルートディレクトリ管理領域を一括カバー
inline constexpr size_t QUICK_MGMT_CLEAR_SIZE         = 36 * 1024;

struct LabelKeyPair {
    const char* label;
    const char* key;
};

inline const std::vector<LabelKeyPair>& formatChoices() {
    static const std::vector<LabelKeyPair> choices = {
        {"Win/DOS 2DD (720KB)",  "WIN_2DD"},
        {"PC-98 2DD (640KB)",    "PC98_2DD"},
    };
    return choices;
}

inline const std::vector<LabelKeyPair>& operationModeChoices() {
    static const std::vector<LabelKeyPair> choices = {
        {"速度優先モード (高速)",   "QUICK"},
        {"正確性優先モード (低速)", "NORMAL"},
    };
    return choices;
}

inline const std::vector<LabelKeyPair>& slotFilterChoices() {
    static const std::vector<LabelKeyPair> choices = {
        {"フォーマット済みのみ表示",         "FORMATTED"},
        {"すべて表示（未フォーマット含む）", "ALL"},
        {"未フォーマットのみ表示",           "UNFORMATTED"},
    };
    return choices;
}

// --- .abe (All Block Early) バックアップ / .img 個別エクスポートおよび拒否対象アーカイブ拡張子定義 ---
inline const std::vector<std::string>& abeExts() {
    static const std::vector<std::string> exts = {".abe"};
    return exts;
}

inline const std::vector<std::string>& unsupported2hdAbaExts() {
    static const std::vector<std::string> exts = {".aba"};
    return exts;
}

inline const std::vector<std::string>& rejectedArchiveExts() {
    static const std::vector<std::string> exts = {".zip", ".7z", ".rar", ".tar", ".gz", ".xz", ".bz2"};
    return exts;
}

inline const std::vector<std::string>& supportedHfeExts() {
    static const std::vector<std::string> exts = {".hfe"};
    return exts;
}

inline const std::vector<std::string>& supportedAllImgExts() {
    static const std::vector<std::string> exts = {".img", ".ima", ".hdm", ".2dd", ".bin", ".hfe"};
    return exts;
}

} // namespace Raw2DDManager

#endif // CONSTANTS_H
