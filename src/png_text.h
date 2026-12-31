// Text kept in a PNG (its tEXt chunks): what EP1ReTraced writes into its pictures to find their view again
// (Renderer::saveScreenshot, --from-picture).
#pragma once

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace png_text {

inline uint32_t crc(const uint8_t* data, size_t size, uint32_t c = 0xffffffffu) {
    static uint32_t table[256];
    static bool made = false;
    if (!made) {
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t v = n;
            for (int k = 0; k < 8; ++k) v = v & 1u ? 0xedb88320u ^ (v >> 1) : v >> 1;
            table[n] = v;
        }
        made = true;
    }
    for (size_t i = 0; i < size; ++i) c = table[(c ^ data[i]) & 0xffu] ^ (c >> 8);
    return c;
}

// The texts added to a PNG file, before its end (each a key, at most 79 characters, and its text).
inline bool add(const std::string& path, const std::vector<std::pair<std::string, std::string>>& texts) {
    std::vector<uint8_t> file;
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (file.size() < 20 || std::string(file.end() - 8, file.end() - 4) != "IEND") return false;
    std::vector<uint8_t> chunks;
    for (const auto& [key, text] : texts) {
        std::vector<uint8_t> body{'t', 'E', 'X', 't'};
        body.insert(body.end(), key.begin(), key.begin() + std::min<size_t>(key.size(), 79));
        body.push_back(0);
        body.insert(body.end(), text.begin(), text.end());
        const uint32_t length = uint32_t(body.size() - 4), sum = crc(body.data(), body.size()) ^ 0xffffffffu;
        for (int s = 24; s >= 0; s -= 8) chunks.push_back(uint8_t(length >> s));
        chunks.insert(chunks.end(), body.begin(), body.end());
        for (int s = 24; s >= 0; s -= 8) chunks.push_back(uint8_t(sum >> s));
    }
    file.insert(file.end() - 12, chunks.begin(), chunks.end());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size()));
    return bool(out);
}

// The texts of a PNG file (key, text), in order; none when it is not one.
inline std::vector<std::pair<std::string, std::string>> read(const std::string& path) {
    std::vector<std::pair<std::string, std::string>> texts;
    std::ifstream in(path, std::ios::binary);
    if (!in) return texts;
    const std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (file.size() < 8 || file[1] != 'P' || file[2] != 'N' || file[3] != 'G') return texts;
    for (size_t at = 8; at + 12 <= file.size();) {
        const uint32_t length = uint32_t(file[at]) << 24 | uint32_t(file[at + 1]) << 16 | uint32_t(file[at + 2]) << 8 | file[at + 3];
        if (at + 12 + size_t(length) > file.size()) break;
        const std::string type(file.begin() + long long(at + 4), file.begin() + long long(at + 8));
        if (type == "tEXt") {
            const std::string body(file.begin() + long long(at + 8), file.begin() + long long(at + 8 + length));
            const size_t zero = body.find('\0');
            if (zero != std::string::npos) texts.push_back({body.substr(0, zero), body.substr(zero + 1)});
        }
        if (type == "IEND") break;
        at += 12 + size_t(length);
    }
    return texts;
}

} // namespace png_text
