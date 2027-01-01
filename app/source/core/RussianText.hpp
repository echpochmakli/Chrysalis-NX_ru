#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace chrysalis {
// Russian cardinal forms for non-negative counts (1, 2–4, 5–20, 21, ...).
constexpr const char* countForm(std::uint64_t n, const char* one, const char* few, const char* many) {
    if (n % 100 >= 11 && n % 100 <= 14) return many;
    if (n % 10 == 1) return one;
    return n % 10 >= 2 && n % 10 <= 4 ? few : many;
}

// Only for user-facing search. Do not normalize filenames, service IDs or keys.
inline std::string foldSearchText(std::string_view text) {
    std::string out(text);
    for (size_t i = 0; i < out.size(); ++i) {
        const unsigned char lead = out[i];
        if (lead >= 'A' && lead <= 'Z') {
            out[i] += 'a' - 'A';
        } else if (lead == 0xd0 && i + 1 < out.size()) {
            const unsigned char tail = out[i + 1];
            if (tail == 0x81) { // Ё
                out[i] = char(0xd1);
                out[++i] = char(0x91);
            } else if (tail >= 0x90 && tail <= 0xaf) { // А..Я
                out[i] = char(tail < 0xa0 ? 0xd0 : 0xd1);
                out[++i] = char(tail < 0xa0 ? tail + 0x20 : tail - 0x20);
            }
        }
    }
    return out;
}
} // namespace chrysalis
