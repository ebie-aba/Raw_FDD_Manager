#ifndef ZIP_ARCHIVE_H
#define ZIP_ARCHIVE_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Raw2HDManager {

class ZipReader {
public:
    explicit ZipReader(const std::string& zip_path);

    std::vector<std::string> namelist() const;
    bool contains(const std::string& name) const;
    std::vector<uint8_t> read(const std::string& name) const;

private:
    struct EntryMeta {
        uint16_t method = 0;
        uint32_t crc32 = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_header_offset = 0;
    };

    std::vector<uint8_t> m_fileData;
    std::map<std::string, EntryMeta> m_entries;
    std::vector<std::string> m_order;
};

class ZipWriter {
public:
    explicit ZipWriter(const std::string& zip_path);
    ~ZipWriter();

    void writeEntry(const std::string& name, const std::vector<uint8_t>& data, int compress_level = 6);
    void writeText(const std::string& name, const std::string& utf8_text, int compress_level = 6);
    void close();

private:
    struct WrittenEntry {
        std::string name;
        uint32_t crc32 = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_header_offset = 0;
        uint16_t method = 8;
        uint16_t dos_time = 0;
        uint16_t dos_date = 0;
    };

    std::string m_zipPath;
    std::vector<uint8_t> m_outBuf;
    std::vector<WrittenEntry> m_written;
    bool m_closed = false;
};

} // namespace Raw2HDManager

#endif // ZIP_ARCHIVE_H
