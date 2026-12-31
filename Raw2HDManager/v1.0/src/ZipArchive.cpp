#include "I18n.h"
#include "ZipArchive.h"
#include "Utils.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <zlib.h>

namespace Raw2HDManager {

namespace {

constexpr uint64_t kMaxZipArchiveBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GiB
constexpr size_t kMaxAbaEntryUncompressedBytes = 16ULL * 1024ULL * 1024ULL;  // 16 MiB
constexpr size_t kZipIoChunkBytes = 65536;                                   // 64 KiB

uint32_t computeCrc32Bytes(const uint8_t* data, size_t len) {
    uint32_t crc = static_cast<uint32_t>(::crc32(0L, Z_NULL, 0));
    size_t rem = len;
    const uint8_t* ptr = data;
    while (rem > 0) {
        const uInt chunk = static_cast<uInt>(std::min<size_t>(rem, 0x40000000ULL));
        crc = static_cast<uint32_t>(::crc32(crc, ptr, chunk));
        ptr += chunk;
        rem -= chunk;
    }
    return crc;
}

std::vector<uint8_t> inflateRaw(const uint8_t* src, size_t src_len, size_t expected_size) {
    z_stream strm{};
    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP Deflate 展開の初期化に失敗しました。"));
    }

    std::vector<uint8_t> out;
    const size_t fallback_hint = (src_len <= kMaxAbaEntryUncompressedBytes / 2)
                                     ? (src_len * 2)
                                     : kMaxAbaEntryUncompressedBytes;
    const size_t reserve_hint = std::min<size_t>(
        expected_size > 0 ? expected_size : fallback_hint,
        kMaxAbaEntryUncompressedBytes
    );
    out.reserve(reserve_hint);

    const uint8_t* in_ptr = src;
    size_t rem_in = src_len;
    uint8_t chunk[kZipIoChunkBytes];
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        if (strm.avail_in == 0 && rem_in > 0) {
            const uInt take = static_cast<uInt>(std::min<size_t>(rem_in, 0x40000000ULL));
            strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in_ptr));
            strm.avail_in = take;
            in_ptr += take;
            rem_in -= take;
        }
        strm.next_out = chunk;
        strm.avail_out = sizeof(chunk);
        ret = inflate(&strm, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - strm.avail_out;
        if (produced > 0) {
            if (produced > kMaxAbaEntryUncompressedBytes ||
                out.size() > kMaxAbaEntryUncompressedBytes - produced) {
                inflateEnd(&strm);
                throw std::runtime_error(Raw2HDManager::I18n::tr("アーカイブ内のエントリ展開サイズが上限を超えています。"));
            }
            out.insert(out.end(), chunk, chunk + produced);
        }
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK || (produced == 0 && strm.avail_in == 0 && rem_in == 0)) {
            inflateEnd(&strm);
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP Deflate データの展開に失敗しました。"));
        }
    }
    inflateEnd(&strm);
    return out;
}

std::vector<uint8_t> deflateRaw(const std::vector<uint8_t>& src, int level) {
    z_stream strm{};
    if (deflateInit2(&strm, level, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP Deflate 圧縮の初期化に失敗しました。"));
    }

    const uint8_t* in_ptr = src.data();
    size_t rem_in = src.size();

    std::vector<uint8_t> out;
    out.reserve(src.size() / 2 + 64);
    uint8_t chunk[kZipIoChunkBytes];
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        if (strm.avail_in == 0 && rem_in > 0) {
            const uInt take = static_cast<uInt>(std::min<size_t>(rem_in, 0x40000000ULL));
            strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in_ptr));
            strm.avail_in = take;
            in_ptr += take;
            rem_in -= take;
        }
        const int flush_mode = (rem_in == 0 && strm.avail_in == 0)
                                   ? Z_FINISH
                                   : ((rem_in == 0) ? Z_FINISH : Z_NO_FLUSH);
        strm.next_out = chunk;
        strm.avail_out = sizeof(chunk);
        ret = deflate(&strm, flush_mode);
        const size_t produced = sizeof(chunk) - strm.avail_out;
        if (produced > 0) {
            if (static_cast<uint64_t>(produced) > kMaxZipArchiveBytes ||
                static_cast<uint64_t>(out.size()) > kMaxZipArchiveBytes - static_cast<uint64_t>(produced)) {
                deflateEnd(&strm);
                throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています。"));
            }
            out.insert(out.end(), chunk, chunk + produced);
        }
        if (ret == Z_STREAM_END) break;
        if (ret != Z_OK && ret != Z_BUF_ERROR) {
            deflateEnd(&strm);
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP Deflate 圧縮中にエラーが発生しました。"));
        }
        if (ret == Z_BUF_ERROR && produced == 0 && strm.avail_in == 0 && rem_in == 0) {
            deflateEnd(&strm);
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP Deflate 圧縮中にエラーが発生しました。"));
        }
    }
    deflateEnd(&strm);
    return out;
}

void appendLe16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void appendLe32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void currentDosDateTime(uint16_t& dos_time, uint16_t& dos_date) {
    const auto [t, d] = encodeCurrentDosDateTime();
    dos_time = t;
    dos_date = d;
}

} // namespace

ZipReader::ZipReader(const std::string& zip_path) {
    const auto fs_path = toHostStreamOpenPath(zip_path);
    bool link_err = false;
    std::error_code ec;
    if (isBlockedHostLinkOrReparse(zip_path, &link_err) || link_err ||
        std::filesystem::is_directory(fs_path, ec)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルを開けません: ") + zip_path);
    }
    ec.clear();
    const uintmax_t fsize_hint = std::filesystem::file_size(fs_path, ec);
    if (!ec && fsize_hint > kMaxZipArchiveBytes) {
        throw std::runtime_error(
            Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています: ") + zip_path
        );
    }

    std::ifstream ifs(fs_path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルを開けません: ") + zip_path);
    }
    if (!ec && fsize_hint > 0 && fsize_hint <= kMaxZipArchiveBytes) {
        m_fileData.reserve(static_cast<size_t>(fsize_hint));
    }

    char chunk[kZipIoChunkBytes];
    while (ifs) {
        ifs.read(chunk, sizeof(chunk));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        const uint64_t got64 = static_cast<uint64_t>(got);
        if (got64 > kMaxZipArchiveBytes ||
            static_cast<uint64_t>(m_fileData.size()) > kMaxZipArchiveBytes - got64) {
            throw std::runtime_error(
                Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています: ") + zip_path
            );
        }
        m_fileData.insert(
            m_fileData.end(),
            reinterpret_cast<const uint8_t*>(chunk),
            reinterpret_cast<const uint8_t*>(chunk) + static_cast<size_t>(got)
        );
    }
    if (ifs.bad() || (!ifs.eof() && ifs.fail())) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルの読み込み中にI/Oエラーが発生しました: ") + zip_path);
    }

    const uint64_t file_size64 = static_cast<uint64_t>(m_fileData.size());
    if (file_size64 < 22ULL) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("有効なZIPファイルではありません（サイズ不足）。"));
    }

    const uint64_t min_eocd64 = (file_size64 > 65557ULL) ? (file_size64 - 65557ULL) : 0ULL;
    uint64_t eocd_pos64 = UINT64_MAX;
    uint64_t fallback_eocd_pos64 = UINT64_MAX;
    for (uint64_t pos64 = file_size64 - 22ULL; ; --pos64) {
        if (readLe32(&m_fileData[static_cast<size_t>(pos64)]) == 0x06054b50u) {
            const uint16_t eocd_comment_len = readLe16(&m_fileData[static_cast<size_t>(pos64) + 20]);
            if (pos64 + 22ULL + static_cast<uint64_t>(eocd_comment_len) == file_size64) {
                eocd_pos64 = pos64;
                break;
            }
            if (fallback_eocd_pos64 == UINT64_MAX) {
                fallback_eocd_pos64 = pos64;
            }
        }
        if (pos64 == min_eocd64) break;
    }
    if (eocd_pos64 == UINT64_MAX) {
        eocd_pos64 = fallback_eocd_pos64;
    }
    if (eocd_pos64 == UINT64_MAX) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ終端 (EOCD) が見つかりません。"));
    }

    const size_t eocd_pos = static_cast<size_t>(eocd_pos64);
    const uint16_t disk_no = readLe16(&m_fileData[eocd_pos + 4]);
    const uint16_t cd_disk = readLe16(&m_fileData[eocd_pos + 6]);
    const uint16_t disk_entries = readLe16(&m_fileData[eocd_pos + 8]);
    const uint16_t total_entries = readLe16(&m_fileData[eocd_pos + 10]);
    const uint32_t cd_size = readLe32(&m_fileData[eocd_pos + 12]);
    const uint32_t cd_offset = readLe32(&m_fileData[eocd_pos + 16]);

    if (disk_no != 0 || cd_disk != 0 || disk_entries != total_entries ||
        total_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
    }

    const uint64_t cd_offset64 = static_cast<uint64_t>(cd_offset);
    const uint64_t cd_size64 = static_cast<uint64_t>(cd_size);
    if (cd_offset64 > eocd_pos64 || cd_size64 > eocd_pos64 - cd_offset64) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
    }
    const uint64_t cd_end64 = cd_offset64 + cd_size64;

    uint64_t pos64 = cd_offset64;
    for (uint16_t i = 0; i < total_entries; ++i) {
        if (pos64 > cd_end64 || cd_end64 - pos64 < 46ULL) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
        }
        const size_t pos = static_cast<size_t>(pos64);
        if (readLe32(&m_fileData[pos]) != 0x02014b50u) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
        }
        const uint16_t gp_flag = readLe16(&m_fileData[pos + 8]);
        if ((gp_flag & 0x0001u) != 0) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("暗号化されたZIPエントリには対応していません。"));
        }

        EntryMeta meta;
        meta.method = readLe16(&m_fileData[pos + 10]);
        meta.crc32 = readLe32(&m_fileData[pos + 16]);
        meta.comp_size = readLe32(&m_fileData[pos + 20]);
        meta.uncomp_size = readLe32(&m_fileData[pos + 24]);
        const uint16_t name_len = readLe16(&m_fileData[pos + 28]);
        const uint16_t extra_len = readLe16(&m_fileData[pos + 30]);
        const uint16_t comment_len = readLe16(&m_fileData[pos + 32]);
        meta.local_header_offset = readLe32(&m_fileData[pos + 42]);

        if (meta.comp_size == 0xFFFFFFFFu || meta.uncomp_size == 0xFFFFFFFFu ||
            meta.local_header_offset == 0xFFFFFFFFu) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
        }

        const uint64_t name_end_rel64 = 46ULL + static_cast<uint64_t>(name_len);
        if (name_end_rel64 > file_size64 - pos64 || name_end_rel64 > cd_end64 - pos64) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPエントリ名が範囲外です。"));
        }
        const uint64_t entry_total64 = name_end_rel64 +
                                       static_cast<uint64_t>(extra_len) +
                                       static_cast<uint64_t>(comment_len);
        if (entry_total64 > file_size64 - pos64 || entry_total64 > cd_end64 - pos64) {
            throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPの中央ディレクトリ構造が破損しています。"));
        }

        std::string name(reinterpret_cast<const char*>(&m_fileData[pos + 46]), name_len);
        pos64 += entry_total64;

        if (!name.empty() && name.back() == '/') {
            continue;
        }
        if (m_entries.find(name) == m_entries.end()) {
            m_order.push_back(name);
        }
        m_entries[name] = meta;
    }
}

std::vector<std::string> ZipReader::namelist() const {
    return m_order;
}

bool ZipReader::contains(const std::string& name) const {
    return m_entries.find(name) != m_entries.end();
}

std::vector<uint8_t> ZipReader::read(const std::string& name) const {
    auto it = m_entries.find(name);
    if (it == m_entries.end()) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIP内にエントリが見つかりません: ") + name);
    }
    const EntryMeta& meta = it->second;
    if (meta.uncomp_size > kMaxAbaEntryUncompressedBytes ||
        (meta.method == 0 && meta.comp_size > kMaxAbaEntryUncompressedBytes)) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("アーカイブ内のエントリ展開サイズが上限を超えています。"));
    }

    const uint64_t file_size64 = static_cast<uint64_t>(m_fileData.size());
    const uint64_t lh_off64 = static_cast<uint64_t>(meta.local_header_offset);
    if (lh_off64 > file_size64 || file_size64 - lh_off64 < 30ULL ||
        readLe32(&m_fileData[static_cast<size_t>(lh_off64)]) != 0x04034b50u) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPローカルヘッダが不正です: ") + name);
    }
    const size_t lh_off = static_cast<size_t>(lh_off64);
    const uint16_t lh_gp_flag = readLe16(&m_fileData[lh_off + 6]);
    if ((lh_gp_flag & 0x0001u) != 0) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("暗号化されたZIPエントリには対応していません。"));
    }
    const uint16_t lh_name_len = readLe16(&m_fileData[lh_off + 26]);
    const uint16_t lh_extra_len = readLe16(&m_fileData[lh_off + 28]);
    const uint64_t lh_header_bytes64 = 30ULL + static_cast<uint64_t>(lh_name_len) + static_cast<uint64_t>(lh_extra_len);
    if (lh_header_bytes64 > file_size64 - lh_off64) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPローカルヘッダが不正です: ") + name);
    }
    const uint64_t data_off64 = lh_off64 + lh_header_bytes64;
    const uint64_t comp_size64 = static_cast<uint64_t>(meta.comp_size);
    if (comp_size64 > file_size64 - data_off64) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPデータ領域が範囲外です: ") + name);
    }

    const size_t data_off = static_cast<size_t>(data_off64);
    std::vector<uint8_t> out;
    if (meta.method == 0) {
        out.assign(m_fileData.begin() + static_cast<std::ptrdiff_t>(data_off),
                   m_fileData.begin() + static_cast<std::ptrdiff_t>(data_off + meta.comp_size));
    } else if (meta.method == 8) {
        out = inflateRaw(&m_fileData[data_off], meta.comp_size, meta.uncomp_size);
    } else {
        throw std::runtime_error(Raw2HDManager::I18n::tr("未対応のZIP圧縮方式です: ") + std::to_string(meta.method));
    }

    if (out.size() != meta.uncomp_size) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPエントリの展開サイズが一致しません（データ破損）: ") + name);
    }
    const uint32_t calc_crc = computeCrc32Bytes(out.data(), out.size());
    if (calc_crc != meta.crc32) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPエントリのCRC-32が一致しません（データ破損）: ") + name);
    }
    return out;
}

ZipWriter::ZipWriter(const std::string& zip_path) : m_zipPath(zip_path) {}

ZipWriter::~ZipWriter() {
    if (!m_closed && std::uncaught_exceptions() == 0) {
        try {
            close();
        } catch (...) {
        }
    }
}

void ZipWriter::writeEntry(const std::string& name, const std::vector<uint8_t>& data, int compress_level) {
    if (m_closed) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("既に閉じられたZIPへは書き込めません。"));
    }
    if (m_written.size() >= 0xFFFEu) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPエントリ数が上限を超えています。"));
    }
    if (name.size() > 0xFFFFu) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPエントリ名が長すぎます。"));
    }
    if (static_cast<uint64_t>(data.size()) > kMaxZipArchiveBytes) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています。"));
    }

    WrittenEntry entry;
    entry.name = name;
    entry.crc32 = computeCrc32Bytes(data.data(), data.size());
    entry.uncomp_size = static_cast<uint32_t>(data.size());
    currentDosDateTime(entry.dos_time, entry.dos_date);

    std::vector<uint8_t> payload;
    if (compress_level > 0 && !data.empty()) {
        payload = deflateRaw(data, compress_level);
        entry.method = 8;
    } else {
        payload = data;
        entry.method = 0;
    }

    const uint64_t entry_record_bytes64 =
        30ULL + static_cast<uint64_t>(name.size()) + static_cast<uint64_t>(payload.size());
    if (entry_record_bytes64 > kMaxZipArchiveBytes ||
        static_cast<uint64_t>(m_outBuf.size()) > kMaxZipArchiveBytes - entry_record_bytes64) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています。"));
    }

    entry.comp_size = static_cast<uint32_t>(payload.size());
    entry.local_header_offset = static_cast<uint32_t>(m_outBuf.size());

    // Local file header
    appendLe32(m_outBuf, 0x04034b50u);
    appendLe16(m_outBuf, 20);          // version needed
    appendLe16(m_outBuf, 0x0800);      // UTF-8 filename flag
    appendLe16(m_outBuf, entry.method);
    appendLe16(m_outBuf, entry.dos_time);
    appendLe16(m_outBuf, entry.dos_date);
    appendLe32(m_outBuf, entry.crc32);
    appendLe32(m_outBuf, entry.comp_size);
    appendLe32(m_outBuf, entry.uncomp_size);
    appendLe16(m_outBuf, static_cast<uint16_t>(name.size()));
    appendLe16(m_outBuf, 0);           // extra len
    m_outBuf.insert(m_outBuf.end(), name.begin(), name.end());
    m_outBuf.insert(m_outBuf.end(), payload.begin(), payload.end());

    m_written.push_back(std::move(entry));
}

void ZipWriter::writeText(const std::string& name, const std::string& utf8_text, int compress_level) {
    std::vector<uint8_t> bytes(utf8_text.begin(), utf8_text.end());
    writeEntry(name, bytes, compress_level);
}

void ZipWriter::close() {
    if (m_closed) return;
    m_closed = true;

    uint64_t cd_total_bytes64 = 0;
    for (const auto& e : m_written) {
        cd_total_bytes64 += 46ULL + static_cast<uint64_t>(e.name.size());
    }
    const uint64_t footer_bytes64 = cd_total_bytes64 + 22ULL;
    if (footer_bytes64 > kMaxZipArchiveBytes ||
        static_cast<uint64_t>(m_outBuf.size()) > kMaxZipArchiveBytes - footer_bytes64) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPアーカイブのサイズが安全上限 (2 GiB) を超えています。"));
    }

    const uint32_t cd_offset = static_cast<uint32_t>(m_outBuf.size());
    for (const auto& e : m_written) {
        appendLe32(m_outBuf, 0x02014b50u);
        appendLe16(m_outBuf, 20);      // version made by
        appendLe16(m_outBuf, 20);      // version needed
        appendLe16(m_outBuf, 0x0800);  // UTF-8 flag
        appendLe16(m_outBuf, e.method);
        appendLe16(m_outBuf, e.dos_time);
        appendLe16(m_outBuf, e.dos_date);
        appendLe32(m_outBuf, e.crc32);
        appendLe32(m_outBuf, e.comp_size);
        appendLe32(m_outBuf, e.uncomp_size);
        appendLe16(m_outBuf, static_cast<uint16_t>(e.name.size()));
        appendLe16(m_outBuf, 0);       // extra
        appendLe16(m_outBuf, 0);       // comment
        appendLe16(m_outBuf, 0);       // disk start
        appendLe16(m_outBuf, 0);       // internal attrs
        appendLe32(m_outBuf, 0);       // external attrs
        appendLe32(m_outBuf, e.local_header_offset);
        m_outBuf.insert(m_outBuf.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(m_outBuf.size()) - cd_offset;

    // EOCD
    appendLe32(m_outBuf, 0x06054b50u);
    appendLe16(m_outBuf, 0);
    appendLe16(m_outBuf, 0);
    appendLe16(m_outBuf, static_cast<uint16_t>(m_written.size()));
    appendLe16(m_outBuf, static_cast<uint16_t>(m_written.size()));
    appendLe32(m_outBuf, cd_size);
    appendLe32(m_outBuf, cd_offset);
    appendLe16(m_outBuf, 0);

    const auto zip_disp_p = u8Path(stripTrailingSlashesKeepRoot(stripHostExtendedPathPrefix(m_zipPath)));
    const auto zip_dst_path = toHostStreamOpenPath(zip_disp_p);
    const auto zip_parent_disp = zip_disp_p.parent_path();
    bool link_err = false;
    bool parent_link_err = false;
    if (isBlockedHostLinkOrReparse(zip_disp_p, &link_err) || link_err ||
        (!zip_parent_disp.empty() &&
         (isBlockedHostLinkOrReparse(zip_parent_disp, &parent_link_err) || parent_link_err))) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルの書き込み先を開けません: ") + m_zipPath);
    }
    std::ofstream ofs(zip_dst_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open() || !ofs) {
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルの書き込み先を開けません: ") + m_zipPath);
    }
    auto abortAndRemoveIncomplete = [&]() {
        if (ofs.is_open()) {
            ofs.close();
        }
        std::error_code ec_rm;
        std::filesystem::remove(zip_dst_path, ec_rm);
        throw std::runtime_error(Raw2HDManager::I18n::tr("ZIPファイルの保存に失敗しました: ") + m_zipPath);
    };

    size_t written = 0;
    while (written < m_outBuf.size()) {
        const size_t chunk = std::min<size_t>(m_outBuf.size() - written, kZipIoChunkBytes);
        ofs.write(reinterpret_cast<const char*>(m_outBuf.data() + written), static_cast<std::streamsize>(chunk));
        if (!ofs) {
            abortAndRemoveIncomplete();
        }
        written += chunk;
    }
    ofs.flush();
    const bool flush_ok = static_cast<bool>(ofs);
    ofs.close();
    if (!flush_ok || ofs.fail()) {
        abortAndRemoveIncomplete();
    }
}

} // namespace Raw2HDManager
