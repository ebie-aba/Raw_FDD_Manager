#include "I18n.h"
#include "HfeEngine.h"
#include "Constants.h"
#include "Utils.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace Raw2DDManager {

namespace {

constexpr size_t kImageIoChunkBytes = 65536; // 64 KiB

bool isAppleDoublePath(const std::string& file_path, const std::filesystem::path& fs_path) {
    const std::string base_fs = pathToUtf8(fs_path.filename());
    if (base_fs.size() >= 2 && base_fs[0] == '.' && base_fs[1] == '_') {
        return true;
    }
#ifdef _WIN32
    const size_t sep = file_path.find_last_of("/\\");
#else
    const size_t sep = file_path.rfind('/');
#endif
    const std::string base_raw = (sep == std::string::npos) ? file_path : file_path.substr(sep + 1);
    return base_raw.size() >= 2 && base_raw[0] == '.' && base_raw[1] == '_';
}

bool hasAppleDoubleMagic(const std::vector<uint8_t>& bytes) {
    return bytes.size() >= 4 &&
           bytes[0] == 0x00u &&
           bytes[1] == 0x05u &&
           bytes[2] == 0x16u &&
           bytes[3] == 0x07u;
}

static inline uint8_t bitReverse8(uint8_t b) {
    b = static_cast<uint8_t>(((b & 0xF0u) >> 4) | ((b & 0x0Fu) << 4));
    b = static_cast<uint8_t>(((b & 0xCCu) >> 2) | ((b & 0x33u) << 2));
    b = static_cast<uint8_t>(((b & 0xAAu) >> 1) | ((b & 0x55u) << 1));
    return b;
}

static uint16_t crc16CcittUpdate(uint16_t crc, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(static_cast<uint16_t>(data[i]) << 8);
        for (int b = 0; b < 8; ++b) {
            if ((crc & 0x8000u) != 0) {
                crc = static_cast<uint16_t>((crc << 1) ^ 0x1021u);
            } else {
                crc = static_cast<uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

static bool verifyMfmCrc16(int sync_count, uint8_t am_byte, const uint8_t* payload, size_t payload_len, uint8_t crc_hi, uint8_t crc_lo) {
    const uint16_t expected = static_cast<uint16_t>((static_cast<uint16_t>(crc_hi) << 8) | crc_lo);
    static const uint8_t kSyncA1[3] = {0xA1u, 0xA1u, 0xA1u};
    {
        uint16_t crc = crc16CcittUpdate(0xFFFFu, kSyncA1, 3);
        crc = crc16CcittUpdate(crc, &am_byte, 1);
        crc = crc16CcittUpdate(crc, payload, payload_len);
        if (crc == expected) {
            return true;
        }
    }
    if (sync_count == 2) {
        uint16_t crc = crc16CcittUpdate(0xFFFFu, kSyncA1, 2);
        crc = crc16CcittUpdate(crc, &am_byte, 1);
        crc = crc16CcittUpdate(crc, payload, payload_len);
        if (crc == expected) {
            return true;
        }
    }
    return false;
}

std::vector<uint8_t> extractMfmBitstream(const std::vector<uint8_t>& track_bytes, bool is_v3) {
    std::vector<uint8_t> bits;
    bits.reserve(track_bytes.size() * 8);

    size_t byte_i = 0;
    const size_t n = track_bytes.size();
    while (byte_i < n) {
        const uint8_t b = track_bytes[byte_i];
        if (is_v3) {
            const uint8_t op = bitReverse8(b);
            if ((op & 0xF0u) == 0xF0u) {
                if (op == 0xF0u || op == 0xF1u) {
                    byte_i += 1;
                    continue;
                } else if (op == 0xF2u) {
                    byte_i += 2;
                    continue;
                } else if (op == 0xF3u) {
                    if (byte_i + 2 < n) {
                        const uint8_t skip_cnt = bitReverse8(track_bytes[byte_i + 1]);
                        const uint8_t data_b = track_bytes[byte_i + 2];
                        if (skip_cnt < 8) {
                            for (int b_i = static_cast<int>(skip_cnt); b_i < 8; ++b_i) {
                                bits.push_back(static_cast<uint8_t>((data_b >> b_i) & 1u));
                            }
                        }
                    }
                    byte_i += 3;
                    continue;
                } else if (op == 0xF4u) {
                    for (int b_i = 0; b_i < 8; ++b_i) {
                        bits.push_back(0);
                    }
                    byte_i += 1;
                    continue;
                } else {
                    byte_i += 1;
                    continue;
                }
            }
        }

        for (int b_i = 0; b_i < 8; ++b_i) {
            bits.push_back(static_cast<uint8_t>((b >> b_i) & 1u));
        }
        byte_i += 1;
    }

    return bits;
}

std::map<std::tuple<int, int, int>, std::vector<uint8_t>> decodeTrackSectors(const std::vector<uint8_t>& raw_track, bool is_v3) {
    std::vector<uint8_t> bits = extractMfmBitstream(raw_track, is_v3);
    std::map<std::tuple<int, int, int>, std::vector<uint8_t>> sectors_found;
    if (bits.size() < 64) {
        return sectors_found;
    }

    const size_t total_bits = bits.size();
    const size_t wrap_len = std::min<size_t>(total_bits, 32768);
    std::vector<uint8_t> bits_ext;
    bits_ext.reserve(total_bits + wrap_len);
    bits_ext.insert(bits_ext.end(), bits.begin(), bits.end());
    bits_ext.insert(bits_ext.end(), bits.begin(), bits.begin() + static_cast<std::ptrdiff_t>(wrap_len));

    static constexpr uint8_t kSync4489[16] = {0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1};

    auto matchSync = [&](size_t pos) -> bool {
        if (pos + 16 > bits_ext.size()) return false;
        for (size_t i = 0; i < 16; ++i) {
            if (bits_ext[pos + i] != kSync4489[i]) return false;
        }
        return true;
    };

    auto readMfmDataByte = [&](size_t pos) -> uint8_t {
        uint8_t val = 0;
        for (size_t i = 0; i < 8; ++i) {
            val = static_cast<uint8_t>((val << 1) | bits_ext[pos + i * 2 + 1]);
        }
        return val;
    };

    std::optional<std::tuple<int, int, int, size_t>> current_id;
    size_t bit_pos = 0;
    const size_t search_limit = bits_ext.size() - 16;

    while (bit_pos <= search_limit) {
        if (!matchSync(bit_pos)) {
            bit_pos += 1;
            continue;
        }

        int sync_count = 0;
        while (bit_pos + 16 <= bits_ext.size() && matchSync(bit_pos)) {
            sync_count += 1;
            bit_pos += 16;
        }

        if (sync_count < 2 || bit_pos + 16 > bits_ext.size()) {
            continue;
        }

        const uint8_t am_byte = readMfmDataByte(bit_pos);
        bit_pos += 16;

        if (am_byte == 0xFEu) {
            if (bit_pos + 6 * 16 > bits_ext.size()) {
                break;
            }
            uint8_t id_bytes[6];
            for (size_t i = 0; i < 6; ++i) {
                id_bytes[i] = readMfmDataByte(bit_pos + i * 16);
            }
            bit_pos += 6 * 16;

            if (!verifyMfmCrc16(sync_count, am_byte, id_bytes, 4, id_bytes[4], id_bytes[5])) {
                current_id.reset();
                continue;
            }

            const int c_num = static_cast<int>(id_bytes[0]);
            const int h_num = static_cast<int>(id_bytes[1]);
            const int r_num = static_cast<int>(id_bytes[2]);
            const uint8_t n_code = id_bytes[3];
            if (n_code <= 6) {
                const size_t sec_size = static_cast<size_t>(128u) << n_code;
                current_id = std::make_tuple(c_num, h_num, r_num, sec_size);
            } else {
                current_id.reset();
            }
        } else if ((am_byte == 0xFBu || am_byte == 0xF8u) && current_id.has_value()) {
            const auto [c_num, h_num, r_num, sec_size] = *current_id;
            current_id.reset();

            if (bit_pos + (sec_size + 2) * 16 > bits_ext.size()) {
                continue;
            }

            std::vector<uint8_t> sec_buf(sec_size);
            for (size_t i = 0; i < sec_size; ++i) {
                sec_buf[i] = readMfmDataByte(bit_pos + i * 16);
            }
            const uint8_t crc_hi = readMfmDataByte(bit_pos + sec_size * 16);
            const uint8_t crc_lo = readMfmDataByte(bit_pos + (sec_size + 1) * 16);

            if (!verifyMfmCrc16(sync_count, am_byte, sec_buf.data(), sec_size, crc_hi, crc_lo)) {
                continue;
            }
            bit_pos += (sec_size + 2) * 16;

            const auto key = std::make_tuple(c_num, h_num, r_num);
            if (sectors_found.find(key) == sectors_found.end()) {
                sectors_found.emplace(key, std::move(sec_buf));
            }
        }
    }

    return sectors_found;
}

} // namespace

std::vector<uint8_t> HfeEngine::decodeHfeToRawBytes(const std::vector<uint8_t>& hfe_bytes) {
    if (hasAppleDoubleMagic(hfe_bytes)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("macOS AppleDouble メタデータ (リソースフォーク) はディスクイメージとして復号できません。")
        );
    }
    if (hfe_bytes.size() < 512) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("HFE ファイルサイズが小さすぎます。"));
    }

    bool is_v3 = false;
    if (std::memcmp(hfe_bytes.data(), "HXCPICFE", 8) == 0) {
        is_v3 = false;
    } else if (std::memcmp(hfe_bytes.data(), "HXCHFEV3", 8) == 0) {
        is_v3 = true;
    } else {
        throw std::runtime_error(Raw2DDManager::I18n::tr("有効な HFE ヘッダ (HXCPICFE / HXCHFEV3) が見つかりません。"));
    }

    const uint8_t num_tracks = hfe_bytes[9];
    const uint8_t num_sides = hfe_bytes[10];
    const uint8_t track_encoding = hfe_bytes[11];
    const uint16_t lut_offset_blocks = readLe16(&hfe_bytes[18]);

    if (num_tracks == 0 || (num_sides != 1 && num_sides != 2)) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("不正なトラック/ヘッド構成です (Tracks=") + std::to_string(num_tracks) +
                                 ", Sides=" + std::to_string(num_sides) + Raw2DDManager::I18n::tr(")。"));
    }
    if (track_encoding != 0 && track_encoding != 1 && track_encoding != 2 &&
        track_encoding != 3 && track_encoding != 0xFF) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("未対応のトラックエンコード方式です: ") + std::to_string(track_encoding));
    }

    const uint64_t hfe_size64 = static_cast<uint64_t>(hfe_bytes.size());
    const uint64_t lut_offset64 = static_cast<uint64_t>(lut_offset_blocks) * 512ULL;
    const uint64_t lut_bytes64 = static_cast<uint64_t>(num_tracks) * 4ULL;
    if (lut_offset_blocks == 0 || lut_offset64 > hfe_size64 || lut_bytes64 > hfe_size64 - lut_offset64) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("HFE トラック LUT がファイル範囲外です。"));
    }
    const size_t lut_offset = static_cast<size_t>(lut_offset64);

    std::map<std::tuple<int, int, int>, std::vector<uint8_t>> all_sectors;
    for (int trk = 0; trk < num_tracks; ++trk) {
        const size_t entry_off = lut_offset + static_cast<size_t>(trk) * 4;
        const uint16_t trk_off_blocks = readLe16(&hfe_bytes[entry_off]);
        const uint16_t trk_len = readLe16(&hfe_bytes[entry_off + 2]);
        const uint64_t trk_byte_off64 = static_cast<uint64_t>(trk_off_blocks) * 512ULL;
        if (trk_byte_off64 == 0 || trk_len == 0 || trk_byte_off64 >= hfe_size64) {
            continue;
        }

        std::vector<uint8_t> side0_buf;
        std::vector<uint8_t> side1_buf;
        side0_buf.reserve((static_cast<size_t>(trk_len) + 1) / 2);
        if (num_sides >= 2) {
            side1_buf.reserve(static_cast<size_t>(trk_len) / 2);
        }

        uint64_t blk_off64 = 0;
        const uint64_t trk_len64 = static_cast<uint64_t>(trk_len);
        while (blk_off64 < trk_len64) {
            if (blk_off64 >= hfe_size64 - trk_byte_off64) {
                break;
            }
            const size_t block_pos = static_cast<size_t>(trk_byte_off64 + blk_off64);
            const size_t avail = hfe_bytes.size() - block_pos;
            const size_t rem = static_cast<size_t>(trk_len64 - blk_off64);
            const uint8_t* block_ptr = hfe_bytes.data() + block_pos;

            if (rem >= 512) {
                const size_t s0_take = std::min<size_t>(256, avail);
                side0_buf.insert(side0_buf.end(), block_ptr, block_ptr + s0_take);
                if (num_sides >= 2 && avail > 256) {
                    const size_t s1_take = std::min<size_t>(256, avail - 256);
                    side1_buf.insert(side1_buf.end(), block_ptr + 256, block_ptr + 256 + s1_take);
                }
            } else {
                if (num_sides >= 2) {
                    const size_t s0_len = std::min<size_t>(256, (rem + 1) / 2);
                    const size_t s1_len = std::min<size_t>(256, rem / 2);
                    const size_t s0_take = std::min<size_t>(s0_len, avail);
                    side0_buf.insert(side0_buf.end(), block_ptr, block_ptr + s0_take);
                    if (avail >= 256 + s1_len) {
                        side1_buf.insert(side1_buf.end(), block_ptr + 256, block_ptr + 256 + s1_len);
                    } else if (avail > 256) {
                        side1_buf.insert(side1_buf.end(), block_ptr + 256, block_ptr + avail);
                    } else if (avail > s0_take) {
                        const size_t s1_take = std::min<size_t>(s1_len, avail - s0_take);
                        side1_buf.insert(side1_buf.end(), block_ptr + s0_take, block_ptr + s0_take + s1_take);
                    }
                } else {
                    const size_t s0_take = std::min<size_t>(std::min<size_t>(256, rem), avail);
                    side0_buf.insert(side0_buf.end(), block_ptr, block_ptr + s0_take);
                }
            }
            blk_off64 += 512ULL;
        }

        if (!side0_buf.empty()) {
            auto found = decodeTrackSectors(side0_buf, is_v3);
            for (auto& kv : found) {
                all_sectors[kv.first] = std::move(kv.second);
            }
        }
        if (num_sides == 2 && !side1_buf.empty()) {
            auto found = decodeTrackSectors(side1_buf, is_v3);
            for (auto& kv : found) {
                all_sectors[kv.first] = std::move(kv.second);
            }
        }
    }

    if (all_sectors.empty()) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("HFE から MFM 標準セクタを復号できませんでした。\n（単密FMディスク・特殊コピープロテクトディスク・非標準フォーマットの可能性があります）")
        );
    }

    const size_t sec_len = all_sectors.begin()->second.size();
    int max_c = 0, max_h = 0, max_r = 0;
    for (const auto& kv : all_sectors) {
        if (kv.second.size() != sec_len) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("HFE 内に異なるセクタサイズが混在しているため復号できません（特殊フォーマットまたはプロテクトディスクの可能性があります）。")
            );
        }
        max_c = std::max(max_c, std::get<0>(kv.first));
        max_h = std::max(max_h, std::get<1>(kv.first));
        max_r = std::max(max_r, std::get<2>(kv.first));
    }

    int target_cyls = 0, target_heads = 0, target_spt = 0;
    if (sec_len == 1024 && max_r >= 1 && max_r <= 8) {
        target_cyls = std::max(77, max_c + 1);
        target_heads = 2;
        target_spt = 8;
    } else if (sec_len == 512 && max_r >= 1 && max_r <= 8) {
        target_cyls = std::max(80, max_c + 1);
        target_heads = 2;
        target_spt = 8;
    } else if (sec_len == 512 && max_r == 9) {
        target_cyls = std::max(80, max_c + 1);
        target_heads = 2;
        target_spt = 9;
    } else if (sec_len == 512 && max_r == 18) {
        target_cyls = std::max(80, max_c + 1);
        target_heads = 2;
        target_spt = 18;
    } else {
        target_cyls = max_c + 1;
        target_heads = max_h + 1;
        target_spt = max_r;
    }

    constexpr uint64_t MAX_RAW_IMAGE = 1638400ULL; // 84トラック相当上限 (1600 KB)
    if (target_cyls <= 0 || target_heads <= 0 || target_spt <= 0 || sec_len == 0) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("HFE の復号後論理サイズが上限を超えているか不正なジオメトリです（プロテクトディスクや破損ファイルの可能性があります）。")
        );
    }
    const uint64_t total_expected_sectors64 = static_cast<uint64_t>(target_cyls) *
                                              static_cast<uint64_t>(target_heads) *
                                              static_cast<uint64_t>(target_spt);
    if (total_expected_sectors64 == 0 ||
        total_expected_sectors64 > MAX_RAW_IMAGE / static_cast<uint64_t>(sec_len)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("HFE の復号後論理サイズが上限を超えているか不正なジオメトリです（プロテクトディスクや破損ファイルの可能性があります）。")
        );
    }
    const uint64_t total_raw_bytes = total_expected_sectors64 * static_cast<uint64_t>(sec_len);
    if (total_raw_bytes == 0 || total_raw_bytes > MAX_RAW_IMAGE) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("HFE の復号後論理サイズが上限を超えているか不正なジオメトリです（プロテクトディスクや破損ファイルの可能性があります）。")
        );
    }

    std::vector<uint8_t> raw_out;
    raw_out.reserve(static_cast<size_t>(total_raw_bytes));
    std::vector<uint8_t> zero_sec(sec_len, 0x00);
    uint64_t missing_count = 0;

    for (int c = 0; c < target_cyls; ++c) {
        for (int h = 0; h < target_heads; ++h) {
            for (int r = 1; r <= target_spt; ++r) {
                auto it = all_sectors.find(std::make_tuple(c, h, r));
                if (it != all_sectors.end()) {
                    raw_out.insert(raw_out.end(), it->second.begin(), it->second.end());
                } else {
                    raw_out.insert(raw_out.end(), zero_sec.begin(), zero_sec.end());
                    ++missing_count;
                }
            }
        }
    }

    if (missing_count > total_expected_sectors64 / 4ULL) {
        throw std::runtime_error(
            Raw2DDManager::I18n::tr("HFE のセクタ欠落が多すぎるため中断しました（欠落: ") +
            std::to_string(missing_count) + " / " + std::to_string(total_expected_sectors64) +
            Raw2DDManager::I18n::tr(" セクタ）。\nプロテクトディスクや特殊フォーマットの可能性があります。")
        );
    }

    return raw_out;
}

std::pair<std::vector<uint8_t>, std::string> HfeEngine::loadDiskImageFileToSlotBytes(const std::string& file_path) {
    const auto fs_path = u8Path(file_path);
    if (isAppleDoublePath(file_path, fs_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("macOS AppleDouble メタデータファイル (._* / リソースフォーク) はディスクイメージとして読み込めません: ") +
            pathToUtf8(fs_path.filename())
        );
    }
    if (isRejectedArchiveExtension(file_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("汎用圧縮ファイル（.zip / .7z / .rar / .tar / .gz / .xz / .bz2）はブロック書き込み対象外です: ") + file_path
        );
    }
    if (isUnsupported2hdAbaExtension(file_path)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("2HD 用の全ブロック一括アーカイブ (.aba) は 2DD 版では使用できません（.abe を指定してください）: ") +
            pathToUtf8(fs_path.filename())
        );
    }
    if (!hasExtension(file_path, supportedAllImgExts())) {
        throw std::runtime_error(Raw2DDManager::I18n::trS("未対応のイメージ拡張子です: ") + file_path);
    }

    const bool is_hfe = hasExtension(file_path, supportedHfeExts());
    constexpr uint64_t kMaxRawDiskImageReadBytes = 4ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMaxHfeFileReadBytes = 16ULL * 1024ULL * 1024ULL;
    const uint64_t max_allowed_file_bytes = is_hfe ? kMaxHfeFileReadBytes : kMaxRawDiskImageReadBytes;

    const auto open_path = toHostStreamOpenPath(fs_path);
    bool link_err = false;
    std::error_code dir_ec;
    if (isBlockedHostLinkOrReparse(fs_path, &link_err) || link_err ||
        std::filesystem::is_directory(open_path, dir_ec)) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + file_path);
    }

    std::error_code sz_ec;
    const uintmax_t fsize_hint = std::filesystem::file_size(open_path, sz_ec);
    if (!sz_ec && fsize_hint > max_allowed_file_bytes) {
        if (is_hfe) {
            throw std::runtime_error(
                Raw2DDManager::I18n::tr("HFE ファイルサイズが上限 (16MB) を超えています: ") +
                std::to_string(fsize_hint) + " Bytes"
            );
        }
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("イメージファイルサイズが読み込み上限 (4MB / 2HD変換上限 ") +
            std::to_string(MAX_CONVERTIBLE_2HD_IMAGE_BYTES) +
            Raw2DDManager::I18n::trS(" Bytes) を超えています: ") + std::to_string(fsize_hint) + " Bytes"
        );
    }

    std::ifstream ifs(open_path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + file_path);
    }
    std::vector<uint8_t> raw_file;
    if (!sz_ec && fsize_hint > 0 && fsize_hint <= max_allowed_file_bytes) {
        raw_file.reserve(static_cast<size_t>(fsize_hint));
    }
    char chunk[kImageIoChunkBytes];
    while (ifs) {
        ifs.read(chunk, sizeof(chunk));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        const uint64_t got64 = static_cast<uint64_t>(got);
        if (got64 > max_allowed_file_bytes ||
            static_cast<uint64_t>(raw_file.size()) > max_allowed_file_bytes - got64) {
            if (is_hfe) {
                throw std::runtime_error(
                    Raw2DDManager::I18n::tr("HFE ファイルサイズが上限 (16MB) を超えています: ") + file_path
                );
            }
            throw std::runtime_error(
                Raw2DDManager::I18n::trS("イメージファイルサイズが読み込み上限 (4MB / 2HD変換上限 ") +
                std::to_string(MAX_CONVERTIBLE_2HD_IMAGE_BYTES) +
                Raw2DDManager::I18n::trS(" Bytes) を超えています: ") +
                std::to_string(static_cast<uint64_t>(raw_file.size()) + got64) + " Bytes"
            );
        }
        raw_file.insert(
            raw_file.end(),
            reinterpret_cast<const uint8_t*>(chunk),
            reinterpret_cast<const uint8_t*>(chunk) + static_cast<size_t>(got)
        );
    }
    if (ifs.bad() || (!ifs.eof() && ifs.fail())) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("ファイルを開けません: ") + file_path);
    }
    if (raw_file.empty()) {
        throw std::runtime_error(Raw2DDManager::I18n::tr("空のイメージファイルです。"));
    }
    if (hasAppleDoubleMagic(raw_file)) {
        throw std::runtime_error(
            Raw2DDManager::I18n::trS("macOS AppleDouble メタデータファイル (._* / リソースフォーク) はディスクイメージとして読み込めません: ") +
            pathToUtf8(fs_path.filename())
        );
    }

    std::vector<uint8_t> normalized;
    std::string src_desc;
    bool converted = false;
    std::string target_mode;
    if (is_hfe) {
        auto raw_sectors = decodeHfeToRawBytes(raw_file);
        normalized = convertOrNormalizeImageTo2ddSlotBytes(raw_sectors, &converted, &target_mode);
        if (converted) {
            const size_t dst_kb = (target_mode == "PC98_2DD") ? 640 : 720;
            src_desc = Raw2DDManager::I18n::trS("HFE復号 / ") +
                       Raw2DDManager::I18n::trS("2HD->2DD変換 (") + std::to_string(dst_kb) + "KB)";
        } else {
            const size_t disp_kb = computeEffective2ddSourceDisplayKb(raw_sectors);
            src_desc = Raw2DDManager::I18n::trS("HFE復号 (") + std::to_string(disp_kb) + "KB)";
        }
    } else {
        normalized = convertOrNormalizeImageTo2ddSlotBytes(raw_file, &converted, &target_mode);
        if (converted) {
            const size_t dst_kb = (target_mode == "PC98_2DD") ? 640 : 720;
            src_desc = Raw2DDManager::I18n::trS("2HD->2DD変換 (") + std::to_string(dst_kb) + "KB)";
        } else {
            const size_t disp_kb = computeEffective2ddSourceDisplayKb(raw_file);
            src_desc = "RAW (" + std::to_string(disp_kb) + "KB)";
        }
    }
    return {std::move(normalized), std::move(src_desc)};
}

} // namespace Raw2DDManager
