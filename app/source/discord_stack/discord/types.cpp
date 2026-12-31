#include "discord/types.h"

#include <atomic>

#include "util/strings.h"

namespace {
// Map fancy Unicode styled Latin letters (Math Bold/Italic/Script/Fraktur/Sans/Mono,
// Fullwidth ASCII, Enclosed Alphanumerics, Small Caps) back to plain ASCII.
char mapStyledUnicodeToAscii(uint32_t cp) {
    // Fullwidth ASCII (!..~)
    if (cp >= 0xFF01 && cp <= 0xFF5E) return static_cast<char>(cp - 0xFF01 + 0x21);
    if (cp == 0x3000) return ' ';
    // Mathematical Alphanumeric Symbols (U+1D400..U+1D7FF)
    // 13 alphabets of 52 letters (A-Z, a-z): Bold, Italic, BoldItalic, Script, BoldScript,
    // Fraktur, Double-Struck, BoldFraktur, Sans, SansBold, SansItalic, SansBoldItalic, Monospace
    if (cp >= 0x1D400 && cp <= 0x1D6A3) {
        uint32_t off = (cp - 0x1D400) % 52;
        return static_cast<char>(off < 26 ? ('A' + off) : ('a' + (off - 26)));
    }
    // Mathematical digits (Bold, Double-Struck, Sans, SansBold, Mono: 5 sets of 10)
    if (cp >= 0x1D7CE && cp <= 0x1D7FF) {
        return static_cast<char>('0' + ((cp - 0x1D7CE) % 10));
    }
    // Common letterlike math exceptions (script/fraktur/double-struck holes in U+2100..U+214F)
    switch (cp) {
        case 0x2102: return 'C'; case 0x210A: return 'g'; case 0x210B: case 0x210C: case 0x210D: return 'H';
        case 0x210E: return 'h'; case 0x2110: case 0x2111: return 'I'; case 0x2112: return 'L';
        case 0x2115: return 'N'; case 0x2119: return 'P'; case 0x211A: return 'Q';
        case 0x211B: case 0x211C: case 0x211D: return 'R'; case 0x2124: return 'Z';
        case 0x212C: return 'B'; case 0x212D: return 'C'; case 0x212F: return 'e';
        case 0x2130: return 'E'; case 0x2131: return 'F'; case 0x2133: return 'M';
        case 0x2134: return 'o';
        default: break;
    }
    // Circled / Parenthesized / Squared Latin letters
    if (cp >= 0x24B6 && cp <= 0x24CF) return static_cast<char>('A' + (cp - 0x24B6));
    if (cp >= 0x24D0 && cp <= 0x24E9) return static_cast<char>('a' + (cp - 0x24D0));
    if (cp >= 0x1F130 && cp <= 0x1F149) return static_cast<char>('A' + (cp - 0x1F130));
    if (cp >= 0x1F150 && cp <= 0x1F169) return static_cast<char>('A' + (cp - 0x1F150));
    if (cp >= 0x1F170 && cp <= 0x1F189) return static_cast<char>('A' + (cp - 0x1F170));
    // Common Small Caps (Latin Extensions)
    switch (cp) {
        case 0x1D00: return 'a'; case 0x0299: return 'b'; case 0x1D04: return 'c'; case 0x1D05: return 'd';
        case 0x1D07: return 'e'; case 0xA730: return 'f'; case 0x0262: return 'g'; case 0x029C: return 'h';
        case 0x026A: return 'i'; case 0x1D0A: return 'j'; case 0x1D0B: return 'k'; case 0x029F: return 'l';
        case 0x1D0D: return 'm'; case 0x0274: return 'n'; case 0x1D0F: return 'o'; case 0x1D18: return 'p';
        case 0x0280: return 'r'; case 0xA731: return 's'; case 0x1D1B: return 't'; case 0x1D1C: return 'u';
        case 0x1D20: return 'v'; case 0x1D21: return 'w'; case 0x028F: return 'y'; case 0x1D22: return 'z';
        default: break;
    }
    return 0;
}

bool isCleanPrintableCp(uint32_t cp) {
    // Standard ASCII + Latin-1 Supplement + Latin Extended-A/B (covers Đ/đ, Ơ/ơ, Ư/ư, European accents)
    if (cp >= 0x20 && cp <= 0x7E) return true;
    if (cp >= 0x00A0 && cp <= 0x024F) return true;
    // Combining Diacritical Marks (NFD decomposed Latin / Vietnamese accents)
    if (cp >= 0x0300 && cp <= 0x036F) return true;
    // Latin Extended Additional (precomposed Vietnamese letters: ế, ệ, ạ, ợ, ự, ằ, ữ, etc.)
    if (cp >= 0x1E00 && cp <= 0x1EFF) return true;
    // Common punctuation & currency (bullets, smart quotes, dashes, ₫ Dong, € Euro)
    if (cp >= 0x2010 && cp <= 0x2027) return true;
    if (cp == 0x20AB || cp == 0x20AC) return true;
    // Standard CJK / Hiragana / Katakana / Hangul (covered cleanly by Switch SharedFonts!)
    if (cp >= 0x3040 && cp <= 0x30FF) return true;
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
    if (cp >= 0xAC00 && cp <= 0xD7AF) return true;
    return false;
}

bool isIgnoredFormattingCp(uint32_t cp) {
    return cp == 0xFE0E || cp == 0xFE0F || cp == 0x200B || cp == 0x200C ||
           cp == 0x200D || cp == 0xFEFF || (cp >= 0xE0000 && cp <= 0x10FFFF);
}
} // namespace

std::string CleanDiscordText(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    const char* p = raw.data();
    const char* end = p + raw.size();
    while (p < end) {
        uint32_t cp = Str::NextCp(p, end);
        if (cp == '\n' || cp == '\r' || cp == '\t') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        if (isIgnoredFormattingCp(cp)) continue;
        // Strip raw Unicode emojis & Private Use (SwitchCord U+F0000+ emoji placeholders!) so zero tofu boxes appear!
        if ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF) ||
            (cp >= 0xE000 && cp <= 0xF8FF)) {
            if (char mapped = mapStyledUnicodeToAscii(cp)) {
                out.push_back(mapped);
            }
            continue;
        }
        if (char mapped = mapStyledUnicodeToAscii(cp)) {
            out.push_back(mapped);
        } else if (isCleanPrintableCp(cp)) {
            Str::AppendCp(out, cp);
        }
    }
    return Str::Trim(out);
}

std::string User::DisplayName() const {
    if (globalName.empty()) return username;
    // Inspect globalName: if it uses special/unrenderable fonts (even after styled-Latin check)
    // or contains tofu-prone exotic symbols, resort directly to the real Discord username!
    const char* p = globalName.data();
    const char* end = p + globalName.size();
    bool hasSpecialOrUnrenderable = false;
    std::string normalized;
    while (p < end) {
        uint32_t cp = Str::NextCp(p, end);
        if (isIgnoredFormattingCp(cp)) continue;
        if (char mapped = mapStyledUnicodeToAscii(cp)) {
            normalized.push_back(mapped);
        } else if (isCleanPrintableCp(cp)) {
            Str::AppendCp(normalized, cp);
        } else {
            // Special font / exotic symbol / emoji / unsupported script -> prefer clean real username!
            hasSpecialOrUnrenderable = true;
        }
    }
    normalized = Str::Trim(normalized);
    if (hasSpecialOrUnrenderable || normalized.empty()) {
        return !username.empty() ? username : normalized;
    }
    return normalized;
}

std::string User::AvatarUrl(int size) const {
    if (avatar.empty()) {
        int index = (discriminator.empty() || discriminator == "0") ? (int)((id >> 22) % 6)
                                                                     : atoi(discriminator.c_str()) % 5;
        return Str::Format("https://cdn.discordapp.com/embed/avatars/%d.png", index);
    }
    return Str::Format("https://cdn.discordapp.com/avatars/%llu/%s.png?size=%d", (unsigned long long)id,
                       avatar.c_str(), size);
}

std::string Guild::IconUrl(int size) const {
    if (icon.empty()) return "";
    return Str::Format("https://cdn.discordapp.com/icons/%llu/%s.png?size=%d", (unsigned long long)id, icon.c_str(),
                       size);
}

std::string Guild::Initials() const {
    std::string out;
    bool start = true;
    const char* p = name.data();
    const char* end = p + name.size();
    while (p < end) {
        const char* before = p;
        uint32_t cp = Str::NextCp(p, end);
        if (cp == ' ' || cp == '\t') {
            start = true;
            continue;
        }
        if (start) {
            out.append(before, p - before);
            start = false;
            if (Str::CpCount(out) >= 4) break;
        }
    }
    return out;
}

bool Attachment::IsImage() const {
    if (Str::StartsWith(contentType, "image/")) return true;
    std::string f = Str::Lower(filename);
    return Str::EndsWith(f, ".png") || Str::EndsWith(f, ".jpg") || Str::EndsWith(f, ".jpeg") ||
           Str::EndsWith(f, ".gif") || Str::EndsWith(f, ".webp");
}

bool Attachment::IsVideo() const {
    if (Str::StartsWith(contentType, "video/")) return true;
    std::string f = Str::Lower(filename);
    return Str::EndsWith(f, ".mp4") || Str::EndsWith(f, ".webm") || Str::EndsWith(f, ".mov");
}

std::string Reaction::Key() const { return emojiId ? emojiName + ":" + Str::Id(emojiId) : emojiName; }

std::string Reaction::UrlParam() const { return Str::UrlEncode(Key()); }

int64_t Message::TimeMs() const { return Str::SnowflakeMs(id); }

namespace Client {

const char* kUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";

namespace {
std::atomic<int> g_build{440000};
}

void SetBuildNumber(int n) {
    if (n > 0) g_build = n;
}

std::string SuperPropertiesJson() {
    return Str::Format(
        "{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\",\"system_locale\":\"en-US\","
        "\"has_client_mods\":false,\"browser_user_agent\":%s,\"browser_version\":\"134.0.0.0\","
        "\"os_version\":\"\",\"referrer\":\"\",\"referring_domain\":\"\",\"referrer_current\":\"\","
        "\"referring_domain_current\":\"\",\"release_channel\":\"stable\",\"client_build_number\":%d,"
        "\"client_event_source\":null}",
        Str::Json(kUserAgent).c_str(), g_build.load());
}

std::string SuperPropertiesB64() {
    std::string j = SuperPropertiesJson();
    return Str::Base64(reinterpret_cast<const uint8_t*>(j.data()), j.size());
}

}  // namespace Client
