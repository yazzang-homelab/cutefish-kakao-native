#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cutefish_kakao {

inline std::string base64Encode(const uint8_t* data, size_t len)
{
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || len == 0) return {};

    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(triple >> 18) & 0x3F]);
        out.push_back(kTable[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTable[(triple >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTable[triple & 0x3F] : '=');
    }
    return out;
}

inline std::string base64Encode(std::string_view bytes)
{
    return base64Encode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

inline bool base64Decode(std::string_view input, std::string& out)
{
    out.clear();
    std::string clean;
    clean.reserve(input.size());
    for (unsigned char c : input) {
        if (!std::isspace(c)) {
            clean.push_back(static_cast<char>(c));
        }
    }
    if (clean.empty()) return true;
    if (clean.size() % 4 != 0) return false;

    out.reserve((clean.size() / 4) * 3);
    const size_t chunks = clean.size() / 4;
    for (size_t c = 0; c < chunks; ++c) {
        uint32_t vals[4] = {0, 0, 0, 0};
        int pad = 0;
        for (int i = 0; i < 4; ++i) {
            unsigned char ch = static_cast<unsigned char>(clean[c * 4 + i]);
            if (ch == '=') {
                if (c + 1 != chunks || i < 2) return false;
                ++pad;
                vals[i] = 0;
            } else if (pad > 0) {
                return false;
            } else if (ch >= 'A' && ch <= 'Z') {
                vals[i] = static_cast<uint32_t>(ch - 'A');
            } else if (ch >= 'a' && ch <= 'z') {
                vals[i] = static_cast<uint32_t>(ch - 'a' + 26);
            } else if (ch >= '0' && ch <= '9') {
                vals[i] = static_cast<uint32_t>(ch - '0' + 52);
            } else if (ch == '+') {
                vals[i] = 62;
            } else if (ch == '/') {
                vals[i] = 63;
            } else {
                return false;
            }
        }
        const uint32_t triple = (vals[0] << 18) | (vals[1] << 12) | (vals[2] << 6) | vals[3];
        out.push_back(static_cast<char>((triple >> 16) & 0xFF));
        if (pad < 2) out.push_back(static_cast<char>((triple >> 8) & 0xFF));
        if (pad == 0) out.push_back(static_cast<char>(triple & 0xFF));
    }
    return true;
}

} // namespace cutefish_kakao
