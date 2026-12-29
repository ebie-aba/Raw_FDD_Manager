#ifndef HFE_ENGINE_H
#define HFE_ENGINE_H

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Raw2HDManager {

class HfeEngine {
public:
    static std::vector<uint8_t> decodeHfeToRawBytes(const std::vector<uint8_t>& hfe_bytes);
    static std::pair<std::vector<uint8_t>, std::string> loadDiskImageFileToSlotBytes(const std::string& file_path);
};

} // namespace Raw2HDManager

#endif // HFE_ENGINE_H
