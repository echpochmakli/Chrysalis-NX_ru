#include "services/CompanionServer.hpp"
#include "core/WorkerAffinity.hpp"
#include "third_party/qrcodegen.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <switch.h>
#include <switchu/sd_commit.hpp>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <unordered_map>

namespace fs = std::filesystem;

namespace chrysalis {

struct CompanionServer::InternalAlbumEntry {
    bool useCustom = false;
    bool useCapsa = false;
    bool isVideo = false;
    CapsAlbumFileId fileId{};
    uint64_t titleId = 0;
    std::string customId;
    std::string path;
    std::string filename;
    std::string dateLabel;
    std::string timeLabel;
    std::string sortKey;
    uint64_t sizeBytes = 0;
};

struct CompanionServer::HttpRequest {
    std::string method;
    std::string rawTarget;
    std::string path;
    std::string query;
    std::unordered_map<std::string, std::string> headers; // lowercased keys
    std::vector<uint8_t> body;
};

namespace {

constexpr size_t kStreamChunkBytes      = 64u * 1024u;
constexpr uint64_t kCapsaBlockSize      = 0x40000ULL; // 256 KiB aligned reads required by caps:a
constexpr size_t kMaxHeaderBytes        = 16u * 1024u;
constexpr size_t kMaxUploadBodyBytes    = 12u * 1024u * 1024u;
constexpr size_t kMaxJsonBodyBytes      = 32u * 1024u;
constexpr size_t kInitialBodyReserve    = 256u * 1024u;
constexpr int    kPollSliceMs           = 20;    // Fast stop/exit responsiveness (M-07)
constexpr int    kFirstByteTimeoutMs    = 400;   // Drop speculative preconnects fast (M-07)
constexpr int    kHeaderTimeoutMs       = 5000;
constexpr int    kBodyIdleTimeoutMs     = 15000;
constexpr int    kBodyTotalTimeoutMs    = 30000; // Total body deadline vs Slowloris (H-21)
constexpr int    kWriteIdleTimeoutMs    = 15000;

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    int get() const { return fd; }
    void reset(int f = -1) {
        if (fd >= 0) ::close(fd);
        fd = f;
    }
};

bool parseCapsaUniqueKey(const std::string& key, CapsAlbumFileId& outId) {
    // Matches AlbumManager::makeCapsaShot format: "capsa:<storage>:<content>:<16-hex-tid>:<16-digit-dt>"
    if (key.rfind("capsa:", 0) != 0) return false;
    unsigned storage = 0, content = 0;
    unsigned long long appId = 0;
    unsigned yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0, id = 0;
    const int matched = std::sscanf(
        key.c_str(), "capsa:%u:%u:%16llx:%4u%2u%2u%2u%2u%2u%2u",
        &storage, &content, &appId, &yr, &mo, &dy, &hr, &mn, &sc, &id);
    if (matched != 10) return false;
    outId = CapsAlbumFileId{};
    outId.application_id = static_cast<u64>(appId);
    outId.datetime.year   = static_cast<u16>(yr);
    outId.datetime.month  = static_cast<u8>(mo);
    outId.datetime.day    = static_cast<u8>(dy);
    outId.datetime.hour   = static_cast<u8>(hr);
    outId.datetime.minute = static_cast<u8>(mn);
    outId.datetime.second = static_cast<u8>(sc);
    outId.datetime.id     = static_cast<u8>(id);
    outId.storage         = static_cast<u8>(storage);
    outId.content         = static_cast<u8>(content);
    return true;
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

constexpr const char* kCspHeader =
    "Content-Security-Policy: default-src 'none'; script-src 'unsafe-inline'; "
    "style-src 'unsafe-inline'; img-src 'self' data: blob:; media-src 'self' blob:; "
    "connect-src 'self'; form-action 'self'; frame-ancestors 'none'\r\n"
    "X-Content-Type-Options: nosniff\r\n"
    "Referrer-Policy: no-referrer\r\n"
    "Cache-Control: no-store\r\n";

constexpr const char* kVideoThumbSvg =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 320 180'>"
    "<rect width='320' height='180' fill='#151b26'/>"
    "<circle cx='160' cy='90' r='34' fill='#28e09e' fill-opacity='0.22' stroke='#28e09e' stroke-width='3'/>"
    "<polygon points='150,74 178,90 150,106' fill='#28e09e'/>"
    "</svg>";

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trimAscii(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
    size_t b = sv.size();
    while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
    return std::string(sv.substr(a, b - a));
}

bool ctEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string sanitizeKeyForFs(const std::string& key) {
    std::string out;
    out.reserve(key.size());
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.size() > 64) out = out.substr(out.size() - 64);
    if (out.empty()) out = "unknown_game";
    return out;
}

std::string sanitizeFilenameHeader(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        }
    }
    return out.empty() ? "capture.bin" : out;
}

std::string getQueryParam(std::string_view query, std::string_view key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string_view pair = (amp == std::string_view::npos)
            ? query.substr(pos)
            : query.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (k == key) {
            return (eq == std::string_view::npos) ? std::string{} : std::string(pair.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return {};
}

bool setNonBlocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

const char* detectImageExtension(const uint8_t* data, size_t len) {
    if (!data || len < 12) return nullptr;
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) return ".jpg";
    if (data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47 &&
        data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
        return ".png";
    }
    return nullptr;
}

bool writeBytesAtomic(const std::string& dstPath, const uint8_t* data, size_t len,
                      std::string* outBakPath = nullptr, bool* outHadExisting = nullptr) {
    if (outBakPath) outBakPath->clear();
    if (outHadExisting) *outHadExisting = false;
    std::error_code ec;
    fs::create_directories(fs::path(dstPath).parent_path(), ec);
    const std::string tmpPath = dstPath + ".tmp";
    const std::string bakPath = dstPath + ".bak";

    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) return false;
    const bool writeOk = (len == 0) || (std::fwrite(data, 1, len, f) == len);
    const bool flushOk = (std::fflush(f) == 0);
    const bool closeOk = (std::fclose(f) == 0);
    if (!writeOk || !flushOk || !closeOk) {
        fs::remove(tmpPath, ec);
        return false;
    }

    ec.clear();
    const bool hadExisting = fs::is_regular_file(dstPath, ec) && !ec;
    if (hadExisting) {
        ec.clear();
        fs::remove(bakPath, ec);
        ec.clear();
        fs::rename(dstPath, bakPath, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmpPath, rmEc);
            return false;
        }
    }

    ec.clear();
    fs::rename(tmpPath, dstPath, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        if (hadExisting) {
            std::error_code rbEc;
            fs::rename(bakPath, dstPath, rbEc);
        }
        return false;
    }

    if (outBakPath) *outBakPath = bakPath;
    if (outHadExisting) *outHadExisting = hadExisting;
    return true;
}

const char* monthShort(int m) {
    static constexpr const char* kM[12] = {
        "янв", "фев", "мар", "апр", "май", "июн",
        "июл", "авг", "сен", "окт", "ноя", "дек"
    };
    return (m >= 1 && m <= 12) ? kM[m - 1] : "---";
}

std::vector<std::string> discoverAlbumRoots() {
    std::vector<std::string> roots;
    std::error_code ec;
    if (fs::is_directory("sdmc:/Nintendo/Album", ec) && !ec) {
        roots.emplace_back("sdmc:/Nintendo/Album");
    }
    ec.clear();
    if (fs::is_directory("sdmc:/emuMMC", ec) && !ec) {
        fs::directory_iterator it("sdmc:/emuMMC", fs::directory_options::skip_permission_denied, ec);
        const fs::directory_iterator end;
        while (!ec && it != end) {
            std::error_code iec;
            if (it->is_directory(iec) && !iec) {
                const fs::path candidate = it->path() / "Nintendo" / "Album";
                iec.clear();
                if (fs::is_directory(candidate, iec) && !iec) {
                    roots.push_back(candidate.string());
                }
            }
            ec.clear();
            it.increment(ec);
        }
    }
    return roots;
}

std::string findAlbumFileOnSd(const CapsAlbumFileId& fid, bool isVideo, const std::vector<std::string>& roots) {
    const auto& dt = fid.datetime;
    char prefix[24]{};
    std::snprintf(prefix, sizeof(prefix), "%04u%02u%02u%02u%02u%02u%02u",
                  dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, dt.id);
    char subDir[32]{};
    std::snprintf(subDir, sizeof(subDir), "/%04u/%02u/%02u", dt.year, dt.month, dt.day);

    std::error_code ec;
    for (const auto& root : roots) {
        const fs::path dir = root + subDir;
        ec.clear();
        if (!fs::is_directory(dir, ec) || ec) continue;
        fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        const fs::directory_iterator end;
        while (!ec && it != end) {
            std::error_code iec;
            if (it->is_regular_file(iec) && !iec) {
                const std::string fn = it->path().filename().string();
                const std::string ext = toLowerAscii(it->path().extension().string());
                const bool extMatch = isVideo ? (ext == ".mp4") : (ext == ".jpg" || ext == ".jpeg" || ext == ".png");
                if (extMatch && fn.rfind(prefix, 0) == 0) {
                    return it->path().string();
                }
            }
            ec.clear();
            it.increment(ec);
        }
    }
    return {};
}

struct ByteRange {
    bool hasRange = false;
    bool invalid = false;
    uint64_t start = 0;
    uint64_t end = 0; // inclusive
};

ByteRange parseHttpByteRange(const std::string& header, uint64_t totalLen) {
    ByteRange r{};
    if (header.empty()) return r;
    const std::string low = toLowerAscii(trimAscii(header));
    if (low.rfind("bytes=", 0) != 0) return r;

    r.hasRange = true;
    if (totalLen == 0) {
        r.invalid = true;
        return r;
    }

    std::string spec = low.substr(6);
    const size_t comma = spec.find(',');
    if (comma != std::string::npos) spec.erase(comma); // Single range
    spec = trimAscii(spec);

    const size_t dash = spec.find('-');
    if (dash == std::string::npos) {
        r.invalid = true;
        return r;
    }

    const std::string left = trimAscii(std::string_view(spec).substr(0, dash));
    const std::string right = trimAscii(std::string_view(spec).substr(dash + 1));

    try {
        if (left.empty() && right.empty()) {
            r.invalid = true;
            return r;
        }
        if (left.empty()) {
            // Suffix range: bytes=-N
            const uint64_t suffix = std::stoull(right);
            if (suffix == 0) {
                r.invalid = true;
                return r;
            }
            r.start = (suffix >= totalLen) ? 0ULL : (totalLen - suffix);
            r.end = totalLen - 1;
        } else {
            r.start = std::stoull(left);
            if (r.start >= totalLen) {
                r.invalid = true;
                return r;
            }
            if (right.empty()) {
                r.end = totalLen - 1;
            } else {
                r.end = std::stoull(right);
                if (r.end < r.start) {
                    r.invalid = true;
                    return r;
                }
                if (r.end >= totalLen) r.end = totalLen - 1;
            }
        }
    } catch (...) {
        r.invalid = true;
    }
    return r;
}

std::string buildCompanionHtml() {
    // Sleek, mobile-friendly single-page HTML/CSS/JS companion UI served right from RAM (0 external CDNs!).
    static constexpr const char kHtml[] = R"CHRYSALIS_HTML(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Chrysalis-NX Companion</title>
<style>
:root{
  --bg:#0d1117;--bg2:#151b24;--card:#1b2230;--border:rgba(255,255,255,.09);
  --text:#f3f6fb;--muted:#93a1b7;--mint:#28e09e;--mint2:#1bb880;--danger:#ff6474;
  --radius:18px;
}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;padding:0;background:radial-gradient(circle at top,#16242b 0%,var(--bg) 58%);color:var(--text);font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;min-height:100vh}
.wrap{max-width:720px;margin:0 auto;padding:18px 14px calc(28px + env(safe-area-inset-bottom))}
header{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:14px}
.brand{display:flex;align-items:center;gap:10px}
.dot{width:12px;height:12px;border-radius:50%;background:var(--mint);box-shadow:0 0 14px var(--mint)}
h1{font-size:19px;margin:0;font-weight:700;letter-spacing:-.2px}
.sub{font-size:12px;color:var(--muted);margin-top:2px}
.pill{font-size:12px;padding:6px 11px;border-radius:999px;background:rgba(40,224,158,.14);color:var(--mint);border:1px solid rgba(40,224,158,.32);max-width:52%;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.tabs{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;background:var(--bg2);padding:6px;border-radius:16px;border:1px solid var(--border);margin-bottom:16px;position:sticky;top:8px;z-index:20;backdrop-filter:blur(12px)}
.tab{appearance:none;border:0;background:transparent;color:var(--muted);font-weight:600;font-size:13px;padding:11px 6px;border-radius:12px;cursor:pointer;transition:.16s}
.tab.active{background:var(--mint);color:#06231a;box-shadow:0 4px 16px rgba(40,224,158,.28)}
.panel{display:none}
.panel.active{display:block}
.card{background:var(--card);border:1px solid var(--border);border-radius:var(--radius);padding:16px;margin-bottom:14px;box-shadow:0 8px 24px rgba(0,0,0,.22)}
.card h2{margin:0 0 6px;font-size:16px}
.hint{font-size:13px;color:var(--muted);margin:0 0 14px;line-height:1.45}
label{display:block;font-size:12px;font-weight:600;color:var(--muted);margin:12px 0 6px;text-transform:uppercase;letter-spacing:.4px}
input[type=text],input[type=password]{width:100%;padding:12px 13px;border-radius:12px;border:1px solid var(--border);background:#0f141d;color:var(--text);font-size:15px;outline:none}
input:focus{border-color:var(--mint)}
.row{display:flex;gap:8px;align-items:center}
.btn{appearance:none;border:0;border-radius:13px;padding:13px 16px;font-size:15px;font-weight:700;cursor:pointer;width:100%;background:var(--mint);color:#06231a;transition:.15s;margin-top:14px}
.btn:active{transform:scale(.985)}
.btn:disabled{opacity:.45;cursor:not-allowed}
.btn-ghost{background:rgba(255,255,255,.07);color:var(--text);border:1px solid var(--border);width:auto;margin-top:0;padding:10px 13px;font-size:13px}
.targets{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;margin-bottom:12px}
.tbtn{appearance:none;border:1px solid var(--border);background:#101620;color:var(--text);border-radius:13px;padding:11px 10px;text-align:left;cursor:pointer;transition:.15s}
.tbtn strong{display:block;font-size:13px}
.tbtn span{display:block;font-size:11px;color:var(--muted);margin-top:2px}
.tbtn.active{border-color:var(--mint);background:rgba(40,224,158,.12)}
.tbtn:disabled{opacity:.4;cursor:not-allowed}
.drop{display:block;border:1.5px dashed rgba(40,224,158,.4);border-radius:15px;padding:22px 14px;text-align:center;background:rgba(40,224,158,.04);cursor:pointer}
.drop input{display:none}
.preview-box{margin-top:12px;display:none;text-align:center}
.preview-box img{max-width:100%;max-height:240px;border-radius:12px;border:1px solid var(--border);background:repeating-conic-gradient(#1f2735 0% 25%,#141a24 0% 50%) 50%/16px 16px}
.meta{font-size:12px;color:var(--muted);margin-top:6px}
.album-bar{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;gap:8px}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(145px,1fr));gap:10px}
.shot{position:relative;border-radius:13px;overflow:hidden;background:#0e131b;border:1px solid var(--border);cursor:pointer;aspect-ratio:16/9}
.shot img{width:100%;height:100%;object-fit:cover;display:block}
.badge{position:absolute;top:7px;right:7px;background:rgba(0,0,0,.74);color:var(--mint);font-size:10px;font-weight:700;padding:3px 7px;border-radius:999px;border:1px solid rgba(40,224,158,.4)}
.cap{position:absolute;left:0;right:0;bottom:0;padding:16px 8px 6px;background:linear-gradient(transparent,rgba(0,0,0,.82));font-size:11px;color:#e8eef8;display:flex;justify-content:space-between;gap:4px}
.toast{position:fixed;left:50%;bottom:calc(18px + env(safe-area-inset-bottom));transform:translateX(-50%) translateY(90px);background:#102921;color:#d6ffef;border:1px solid rgba(40,224,158,.45);padding:11px 16px;border-radius:999px;font-size:13px;font-weight:600;box-shadow:0 12px 30px rgba(0,0,0,.45);transition:.22s;z-index:100;max-width:92vw;text-align:center}
.toast.err{background:#2d1218;color:#ffd5dc;border-color:rgba(255,100,116,.5)}
.toast.show{transform:translateX(-50%) translateY(0)}
.modal{position:fixed;inset:0;background:rgba(6,9,14,.92);display:none;flex-direction:column;justify-content:center;align-items:center;padding:16px;z-index:90}
.modal.open{display:flex}
.modal-media{max-width:100%;max-height:72vh;border-radius:14px;border:1px solid var(--border);background:#000}
.modal-actions{display:flex;gap:10px;margin-top:14px;width:100%;max-width:420px}
.modal-actions a,.modal-actions button{flex:1;text-align:center;text-decoration:none}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <span class="dot"></span>
      <div>
        <h1>Chrysalis-NX Companion</h1>
        <div class="sub">По Wi-Fi напрямую к Switch</div>
      </div>
    </div>
    <div class="pill" id="gamePill">Игра не выбрана</div>
  </header>

  <nav class="tabs">
    <button class="tab active" data-tab="keys">Ключи</button>
    <button class="tab" data-tab="art">Графика</button>
    <button class="tab" data-tab="album">Альбом</button>
  </nav>

  <section class="panel active" id="tab-keys">
    <div class="card">
      <h2>Ввод ключей API</h2>
      <p class="hint">Заполните только нужные поля. Если поле пустое, значение на Switch не изменится.</p>
      <form id="keysForm">
        <label for="sgdbKey">Ключ API SteamGridDB</label>
        <input id="sgdbKey" type="text" autocomplete="off" spellcheck="false" placeholder="Ключ SteamGridDB из 32 знаков">

        <label for="raUser">Имя пользователя RetroAchievements</label>
        <input id="raUser" type="text" autocomplete="off" spellcheck="false" placeholder="Имя пользователя">

        <label for="raKey">Ключ Web API RetroAchievements</label>
        <input id="raKey" type="text" autocomplete="off" spellcheck="false" placeholder="Ключ API RetroAchievements">

        <label for="discordTok">Токен Discord (необязательно)</label>
        <div class="row">
          <input id="discordTok" type="password" autocomplete="off" spellcheck="false" placeholder="Токен Discord (необязательно)">
          <button type="button" class="btn btn-ghost" id="toggleTok">Показать</button>
        </div>

        <button type="submit" class="btn" id="sendKeysBtn">Отправить ключи на Switch</button>
      </form>
    </div>
  </section>

  <section class="panel" id="tab-art">
    <div class="card">
      <h2>Загрузка изображений и обоев</h2>
      <p class="hint">Перед отправкой телефон автоматически преобразует HEIC, WebP и крупные снимки и подберёт размер.</p>
      <div class="targets">
        <button type="button" class="tbtn active" data-target="home">
          <strong>Обои HOME</strong><span>JPEG · до 1920×1080</span>
        </button>
        <button type="button" class="tbtn" data-target="lock">
          <strong>Экран блокировки</strong><span>JPEG · до 1920×1080</span>
        </button>
        <button type="button" class="tbtn" data-target="hero" id="targetHero">
          <strong>Фон игры</strong><span id="heroSub">Выберите игру на Switch</span>
        </button>
        <button type="button" class="tbtn" data-target="logo" id="targetLogo">
          <strong>Логотип игры</strong><span id="logoSub">Прозрачный PNG · до 1024×512</span>
        </button>
      </div>

      <label class="drop">
        <input type="file" id="artFile" accept="image/*">
        <strong style="color:var(--mint)">Выбрать фото</strong>
        <div class="meta">Форматы: JPG, PNG, WebP, HEIC</div>
      </label>

      <div class="preview-box" id="previewBox">
        <img id="previewImg" alt="Предпросмотр">
        <div class="meta" id="previewMeta"></div>
      </div>

      <button type="button" class="btn" id="uploadBtn" disabled>Отправить на Switch</button>
    </div>
  </section>

  <section class="panel" id="tab-album">
    <div class="card">
      <div class="album-bar">
        <div>
          <h2 style="margin:0">Альбом Switch</h2>
          <div class="sub" id="albumCount">Нажмите «Обновить» для загрузки</div>
        </div>
        <button type="button" class="btn btn-ghost" id="refreshAlbum">Обновить</button>
      </div>
      <div class="grid" id="albumGrid"></div>
      <button type="button" class="btn btn-ghost" id="moreAlbum" style="width:100%;margin-top:12px;display:none">Загрузить ещё</button>
    </div>
  </section>
</div>

<div class="modal" id="mediaModal">
  <div id="modalBody" style="width:100%;display:flex;justify-content:center"></div>
  <div class="meta" id="modalCaption" style="margin-top:8px"></div>
  <div class="modal-actions">
    <a class="btn" id="modalDownload" style="margin-top:0" download>Сохранить на телефон</a>
    <button type="button" class="btn btn-ghost" id="modalClose">Закрыть</button>
  </div>
</div>

<div class="toast" id="toast"></div>

<script>
(() => {
  const base = location.pathname.endsWith('/') ? location.pathname : (location.pathname + '/');
  const $ = id => document.getElementById(id);
  let toastTimer = null;
  function toast(msg, isErr) {
    const t = $('toast');
    t.textContent = msg;
    t.className = 'toast show' + (isErr ? ' err' : '');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { t.className = 'toast'; }, 3200);
  }

  document.querySelectorAll('.tab').forEach(btn => {
    btn.addEventListener('click', () => {
      document.querySelectorAll('.tab').forEach(b => b.classList.remove('active'));
      document.querySelectorAll('.panel').forEach(p => p.classList.remove('active'));
      btn.classList.add('active');
      $('tab-' + btn.dataset.tab).classList.add('active');
      if (btn.dataset.tab === 'album' && !albumLoaded) loadAlbum(true);
    });
  });

  $('toggleTok').addEventListener('click', () => {
    const inp = $('discordTok');
    const isPw = inp.type === 'password';
    inp.type = isPw ? 'text' : 'password';
    $('toggleTok').textContent = isPw ? 'Скрыть' : 'Показать';
  });

  let activeGame = { hasActiveGame: false, activeGameTitle: '' };
  async function fetchStatus() {
    try {
      const r = await fetch(base + 'api/status');
      if (!r.ok) return;
      activeGame = await r.json();
      if (activeGame.hasActiveGame && activeGame.activeGameTitle) {
        $('gamePill').textContent = activeGame.activeGameTitle;
        $('heroSub').textContent = activeGame.activeGameTitle;
        $('logoSub').textContent = activeGame.activeGameTitle + ' (PNG)';
        $('targetHero').disabled = false;
        $('targetLogo').disabled = false;
      } else {
        $('gamePill').textContent = 'Игра не выбрана';
        $('targetHero').disabled = true;
        $('targetLogo').disabled = true;
      }
    } catch (_) {}
  }
  fetchStatus();

  $('keysForm').addEventListener('submit', async e => {
    e.preventDefault();
    const payload = {
      sgdbApiKey: $('sgdbKey').value.trim(),
      raUsername: $('raUser').value.trim(),
      raApiKey: $('raKey').value.trim(),
      discordToken: $('discordTok').value.trim()
    };
    if (!payload.sgdbApiKey && !payload.raUsername && !payload.raApiKey && !payload.discordToken) {
      toast('Введите хотя бы один ключ.', true);
      return;
    }
    const btn = $('sendKeysBtn');
    btn.disabled = true;
    try {
      const r = await fetch(base + 'api/keys', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      const j = await r.json();
      if (!r.ok || !j.ok) throw new Error(j.error || 'Ошибка отправки');
      toast(j.message || 'Ключи отправлены на Switch!');
      $('sgdbKey').value = '';
      $('raUser').value = '';
      $('raKey').value = '';
      $('discordTok').value = '';
    } catch (err) {
      toast(err.message || 'Не удалось отправить ключи', true);
    } finally {
      btn.disabled = false;
    }
  });

  let uploadTarget = 'home';
  let preparedBlob = null;
  let preparedExt = 'jpg';
  let lastPickedFile = null;

  document.querySelectorAll('.tbtn').forEach(b => {
    b.addEventListener('click', () => {
      if (b.disabled) return;
      document.querySelectorAll('.tbtn').forEach(x => x.classList.remove('active'));
      b.classList.add('active');
      uploadTarget = b.dataset.target;
      if (lastPickedFile) convertImage(lastPickedFile);
    });
  });

  async function decodeToCanvasSource(file) {
    if (window.createImageBitmap) {
      try { return await createImageBitmap(file); } catch (_) {}
    }
    return new Promise((resolve, reject) => {
      const url = URL.createObjectURL(file);
      const img = new Image();
      img.onload = () => { URL.revokeObjectURL(url); resolve(img); };
      img.onerror = () => { URL.revokeObjectURL(url); reject(new Error('Формат изображения не поддерживается')); };
      img.src = url;
    });
  }

  async function convertImage(file) {
    $('uploadBtn').disabled = true;
    $('previewMeta').textContent = 'Обработка на телефоне...';
    $('previewBox').style.display = 'block';
    try {
      const src = await decodeToCanvasSource(file);
      const maxW = (uploadTarget === 'logo') ? 1024 : 1920;
      const maxH = (uploadTarget === 'logo') ? 512 : 1080;
      const sw = src.width || src.naturalWidth;
      const sh = src.height || src.naturalHeight;
      const scale = Math.min(1, maxW / sw, maxH / sh);
      const dw = Math.max(1, Math.round(sw * scale));
      const dh = Math.max(1, Math.round(sh * scale));

      const canvas = document.createElement('canvas');
      canvas.width = dw;
      canvas.height = dh;
      const ctx = canvas.getContext('2d');
      const isLogo = (uploadTarget === 'logo');
      if (!isLogo) {
        ctx.fillStyle = '#0d1117';
        ctx.fillRect(0, 0, dw, dh);
      }
      ctx.drawImage(src, 0, 0, dw, dh);
      if (src.close) src.close();

      const mime = isLogo ? 'image/png' : 'image/jpeg';
      preparedExt = isLogo ? 'png' : 'jpg';
      preparedBlob = await new Promise((res, rej) =>
        canvas.toBlob(b => b ? res(b) : rej(new Error('Ошибка кодирования Canvas')), mime, isLogo ? undefined : 0.90)
      );

      $('previewImg').src = URL.createObjectURL(preparedBlob);
      $('previewMeta').textContent = `${dw}×${dh} · ${preparedExt.toUpperCase()} · ${(preparedBlob.size / 1024).toFixed(0)} КБ`;
      $('uploadBtn').disabled = false;
    } catch (err) {
      preparedBlob = null;
      $('previewMeta').textContent = err.message || 'Ошибка преобразования изображения';
      toast('Не удалось открыть изображение', true);
    }
  }

  $('artFile').addEventListener('change', e => {
    const f = e.target.files && e.target.files[0];
    if (!f) return;
    lastPickedFile = f;
    convertImage(f);
  });

  $('uploadBtn').addEventListener('click', async () => {
    if (!preparedBlob) return;
    const btn = $('uploadBtn');
    btn.disabled = true;
    btn.textContent = 'Отправка...';
    try {
      const r = await fetch(base + `api/upload?target=${encodeURIComponent(uploadTarget)}&ext=${preparedExt}`, {
        method: 'POST',
        headers: { 'Content-Type': preparedExt === 'png' ? 'image/png' : 'image/jpeg' },
        body: preparedBlob
      });
      const j = await r.json();
      if (!r.ok || !j.ok) throw new Error(j.error || 'Ошибка загрузки');
      toast(j.message || 'Отправлено на Switch!');
    } catch (err) {
      toast(err.message || 'Ошибка загрузки', true);
    } finally {
      btn.textContent = 'Отправить на Switch';
      btn.disabled = !preparedBlob;
    }
  });

  let albumLoaded = false;
  let albumOffset = 0;
  const fileForms = {one: 'файл', few: 'файла', many: 'файлов'};
  const filePlural = new Intl.PluralRules('ru');
  let albumTotal = 0;
  const pageSize = 48;

  async function loadAlbum(reset, refreshFlag) {
    if (reset) {
      albumOffset = 0;
      $('albumGrid').innerHTML = '';
      $('albumCount').textContent = 'Загрузка снимков и видео...';
    }
    try {
      const q = `offset=${albumOffset}&limit=${pageSize}` + (refreshFlag ? '&refresh=1' : '');
      const r = await fetch(base + 'api/album?' + q);
      const j = await r.json();
      if (!r.ok) throw new Error(j.error || 'Ошибка загрузки альбома');
      albumLoaded = true;
      albumTotal = j.total || 0;
      $('albumCount').textContent = albumTotal === 0 ? 'Нет снимков и видео' : `${albumTotal} ${fileForms[filePlural.select(albumTotal)]}`;
      const grid = $('albumGrid');
      (j.items || []).forEach(it => {
        const card = document.createElement('div');
        card.className = 'shot';
        const img = document.createElement('img');
        img.loading = 'lazy';
        img.src = base + `api/album/thumb?id=${it.id}`;
        img.alt = it.filename;
        card.appendChild(img);
        if (it.isVideo) {
          const b = document.createElement('span');
          b.className = 'badge';
          b.textContent = 'MP4';
          card.appendChild(b);
        }
        const cap = document.createElement('div');
        cap.className = 'cap';
        cap.innerHTML = `<span>${it.date || ''}</span><span>${it.time || ''}</span>`;
        card.appendChild(cap);
        card.addEventListener('click', () => openLightbox(it));
        grid.appendChild(card);
      });
      albumOffset += (j.items || []).length;
      $('moreAlbum').style.display = (albumOffset < albumTotal) ? 'block' : 'none';
    } catch (err) {
      $('albumCount').textContent = 'Не удалось загрузить альбом';
      toast(err.message || 'Ошибка альбома', true);
    }
  }

  function openLightbox(it) {
    const body = $('modalBody');
    body.innerHTML = '';
    const mediaUrl = base + `api/album/media?id=${it.id}`;
    if (it.isVideo) {
      const v = document.createElement('video');
      v.className = 'modal-media';
      v.controls = true;
      v.playsInline = true;
      v.src = mediaUrl;
      body.appendChild(v);
    } else {
      const img = document.createElement('img');
      img.className = 'modal-media';
      img.src = mediaUrl;
      body.appendChild(img);
    }
    $('modalCaption').textContent = `${it.date || ''} ${it.time || ''} · ${it.filename || ''}`;
    const dl = $('modalDownload');
    dl.href = mediaUrl + '&dl=1';
    dl.download = it.filename || (it.isVideo ? 'clip.mp4' : 'screenshot.jpg');
    $('mediaModal').classList.add('open');
  }

  function closeLightbox() {
    $('modalBody').innerHTML = '';
    $('mediaModal').classList.remove('open');
  }
  $('modalClose').addEventListener('click', closeLightbox);
  $('mediaModal').addEventListener('click', e => { if (e.target === $('mediaModal')) closeLightbox(); });
  $('refreshAlbum').addEventListener('click', () => loadAlbum(true, true));
  $('moreAlbum').addEventListener('click', () => loadAlbum(false, false));
})();
</script>
</body>
</html>
)CHRYSALIS_HTML";
    return std::string(kHtml);
}

} // namespace

CompanionServer::CompanionServer() = default;

CompanionServer::~CompanionServer() {
    stop();
}

bool CompanionServer::queryLanIp(std::string& outIp) {
    outIp.clear();
    const bool alreadyInit = serviceIsActive(nifmGetServiceSession_GeneralService());
    bool openedHere = false;
    if (!alreadyInit) {
        if (R_FAILED(nifmInitialize(NifmServiceType_User))) return false;
        openedHere = true;
    }

    u32 ip = 0;
    const Result rc = nifmGetCurrentIpAddress(&ip);

    if (openedHere) {
        nifmExit();
    }

    if (R_FAILED(rc) || ip == 0) return false;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
    outIp = buf;
    return true;
}

std::string CompanionServer::generateToken() {
    static constexpr char kAlphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    constexpr size_t kAlphaLen = sizeof(kAlphabet) - 1;
    uint8_t rnd[6]{};
    randomGet(rnd, sizeof(rnd));
    std::string tok;
    tok.reserve(6);
    for (uint8_t b : rnd) {
        tok.push_back(kAlphabet[b % kAlphaLen]);
    }
    return tok;
}

bool CompanionServer::generateQrMatrix(const std::string& text, std::vector<uint8_t>& outModules, int& outSize) {
    outModules.clear();
    outSize = 0;
    if (text.empty()) return false;
    try {
        const auto qr = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
        const int sz = qr.getSize();
        if (sz <= 0) return false;
        outSize = sz;
        outModules.resize(static_cast<size_t>(sz) * static_cast<size_t>(sz));
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                outModules[static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x)] =
                    qr.getModule(x, y) ? 1u : 0u;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool CompanionServer::start(const CompanionCallbacks& callbacks) {
    stop();

    std::string ip;
    if (!queryLanIp(ip)) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_status = CompanionStatus{};
        m_status.lastError = "Switch не подключена к Wi-Fi или LAN.";
        return false;
    }

    int listenFd = -1;
    uint16_t boundPort = 0;
    for (uint16_t port = kPortStart; port <= kPortEnd; ++port) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;

        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setNonBlocking(fd);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);

        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
            ::listen(fd, 8) == 0) {
            listenFd = fd;
            boundPort = port;
            break;
        }
        ::close(fd);
    }

    if (listenFd < 0 || boundPort == 0) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_status = CompanionStatus{};
        m_status.ipAddress = ip;
        m_status.lastError = "Не удалось открыть порты 8090-8094 локального сервера.";
        return false;
    }

    const std::string tok = generateToken();
    const std::string fullUrl = "http://" + ip + ":" + std::to_string(boundPort) + "/" + tok + "/";

    std::vector<uint8_t> qrMods;
    int qrSz = 0;
    if (!generateQrMatrix(fullUrl, qrMods, qrSz)) {
        ::close(listenFd);
        std::lock_guard<std::mutex> lk(m_mutex);
        m_status = CompanionStatus{};
        m_status.lastError = "Не удалось создать QR-код.";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_callbacks = callbacks;
        m_listenFd = listenFd;
        m_status = CompanionStatus{};
        m_status.running = true;
        m_status.ipAddress = ip;
        m_status.port = boundPort;
        m_status.token = tok;
        m_status.url = fullUrl;
        m_status.qrSize = qrSz;
        m_status.qrModules = std::move(qrMods);
        m_status.activeGameKey = callbacks.activeGameKey;
        m_status.activeTitleId = callbacks.activeTitleId;
        m_status.activeGameTitle = callbacks.activeGameTitle;
    }
    {
        std::lock_guard<std::mutex> lk(m_albumMutex);
        m_albumLoaded = false;
        m_album.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_eventMutex);
        m_events.clear();
    }

    m_stop.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    m_worker = std::thread([this]() {
        while (!m_stop.load(std::memory_order_acquire)) {
            try {
                serverLoop();
                break;
            } catch (...) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    });
    return true;
}

void CompanionServer::stop() {
    m_stop.store(true, std::memory_order_release);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    int fdToClose = -1;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        fdToClose = m_listenFd;
        m_listenFd = -1;
        m_status.running = false;
    }
    if (fdToClose >= 0) {
        ::close(fdToClose);
    }
    m_running.store(false, std::memory_order_release);
}

void CompanionServer::setActiveGame(const std::string& gameKey, uint64_t titleId, const std::string& gameTitle) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_status.activeGameKey = gameKey;
    m_status.activeTitleId = titleId;
    m_status.activeGameTitle = gameTitle;
}

std::vector<CompanionEvent> CompanionServer::pollEvents() {
    std::vector<CompanionEvent> out;
    std::lock_guard<std::mutex> lk(m_eventMutex);
    out.swap(m_events);
    return out;
}

CompanionStatus CompanionServer::status() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status;
}

std::string CompanionServer::url() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.url;
}

std::string CompanionServer::ipAddress() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.ipAddress;
}

uint16_t CompanionServer::port() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.port;
}

std::string CompanionServer::token() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.token;
}

std::string CompanionServer::lastError() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.lastError;
}

int CompanionServer::qrSize() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.qrSize;
}

std::vector<uint8_t> CompanionServer::qrModules() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_status.qrModules;
}

void CompanionServer::pushEvent(CompanionEvent ev) {
    std::function<void(const CompanionEvent&)> cb;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        cb = m_callbacks.onEvent;
    }
    {
        std::lock_guard<std::mutex> lk(m_eventMutex);
        m_events.push_back(ev);
    }
    if (cb) {
        cb(ev);
    }
}

void CompanionServer::serverLoop() {
    moveToWorkerCores();

    while (!m_stop.load(std::memory_order_acquire)) {
        int listenFd = -1;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            listenFd = m_listenFd;
        }
        if (listenFd < 0) break;

        struct pollfd pfd{};
        pfd.fd = listenFd;
        pfd.events = POLLIN;
        const int prc = ::poll(&pfd, 1, kPollSliceMs);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (!(pfd.revents & POLLIN)) continue;

        sockaddr_in cliAddr{};
        socklen_t cliLen = sizeof(cliAddr);
        ScopedFd clientFd(::accept(listenFd, reinterpret_cast<sockaddr*>(&cliAddr), &cliLen));
        if (clientFd.get() < 0) {
            continue;
        }

        setNonBlocking(clientFd.get());
        try {
            handleClient(clientFd.get());
        } catch (...) {
            // ScopedFd guarantees socket closure even on std::bad_alloc (H-21).
        }
    }

    int fdToClose = -1;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        fdToClose = m_listenFd;
        m_listenFd = -1;
        m_status.running = false;
    }
    if (fdToClose >= 0) {
        ::close(fdToClose);
    }
    m_running.store(false, std::memory_order_release);
}

bool CompanionServer::readHttpHeaders(int clientFd, HttpRequest& outReq,
                                      std::string& outLeftover, int& outStatusError) {
    outReq = HttpRequest{};
    outLeftover.clear();
    outStatusError = 0;

    std::string raw;
    raw.reserve(2048);
    size_t headerEnd = std::string::npos;

    const auto startTime = std::chrono::steady_clock::now();
    bool gotFirstByte = false;

    while (!m_stop.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        const int elapsedMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - startTime).count());
        const int limitMs = gotFirstByte ? kHeaderTimeoutMs : kFirstByteTimeoutMs;
        if (elapsedMs >= limitMs) {
            return false; // Drop idle or speculative preconnect socket cleanly
        }

        struct pollfd pfd{};
        pfd.fd = clientFd;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, std::min(kPollSliceMs, limitMs - elapsedMs));
        if (rc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (rc == 0) continue;

        char buf[2048];
        const ssize_t n = ::recv(clientFd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;

        gotFirstByte = true;
        raw.append(buf, static_cast<size_t>(n));
        headerEnd = raw.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
        if (raw.size() > kMaxHeaderBytes) {
            outStatusError = 431;
            return false;
        }
    }

    if (headerEnd == std::string::npos) return false;

    const std::string_view hdrBlock(raw.data(), headerEnd);
    const size_t firstEol = hdrBlock.find("\r\n");
    if (firstEol == std::string_view::npos) {
        outStatusError = 400;
        return false;
    }

    // Parse request line: METHOD TARGET HTTP/1.x
    const std::string_view reqLine = hdrBlock.substr(0, firstEol);
    const size_t sp1 = reqLine.find(' ');
    const size_t sp2 = (sp1 != std::string_view::npos) ? reqLine.find(' ', sp1 + 1) : std::string_view::npos;
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        outStatusError = 400;
        return false;
    }

    outReq.method = std::string(reqLine.substr(0, sp1));
    outReq.rawTarget = std::string(reqLine.substr(sp1 + 1, sp2 - (sp1 + 1)));

    const size_t qPos = outReq.rawTarget.find('?');
    if (qPos == std::string::npos) {
        outReq.path = outReq.rawTarget;
    } else {
        outReq.path = outReq.rawTarget.substr(0, qPos);
        outReq.query = outReq.rawTarget.substr(qPos + 1);
    }

    // Parse headers
    size_t pos = firstEol + 2;
    while (pos < hdrBlock.size()) {
        size_t eol = hdrBlock.find("\r\n", pos);
        const std::string_view line = (eol == std::string_view::npos)
            ? hdrBlock.substr(pos)
            : hdrBlock.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string k = toLowerAscii(trimAscii(line.substr(0, colon)));
            std::string v = trimAscii(line.substr(colon + 1));
            outReq.headers[std::move(k)] = std::move(v);
        }
        if (eol == std::string_view::npos) break;
        pos = eol + 2;
    }

    const size_t bodyStart = headerEnd + 4;
    if (raw.size() > bodyStart) {
        outLeftover.assign(raw.data() + bodyStart, raw.size() - bodyStart);
    }
    return true;
}

bool CompanionServer::readHttpBody(int clientFd, HttpRequest& req, const std::string& leftover,
                                   size_t contentLength, int& outStatusError) {
    outStatusError = 0;
    req.body.clear();
    if (contentLength == 0) return true;

    try {
        // Grow incrementally from a small cap rather than pre-reserving 12 MiB up front (H-21).
        req.body.reserve(std::min<size_t>(contentLength, kInitialBodyReserve));
        if (!leftover.empty()) {
            const size_t take = std::min(contentLength, leftover.size());
            req.body.insert(req.body.end(),
                            reinterpret_cast<const uint8_t*>(leftover.data()),
                            reinterpret_cast<const uint8_t*>(leftover.data() + take));
        }

        const auto bodyStartTime = std::chrono::steady_clock::now();
        auto lastActivity = bodyStartTime;
        std::vector<uint8_t> tmp(32 * 1024);

        while (req.body.size() < contentLength && !m_stop.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            const int idleMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastActivity).count());
            const int totalMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - bodyStartTime).count());
            if (idleMs >= kBodyIdleTimeoutMs || totalMs >= kBodyTotalTimeoutMs) {
                outStatusError = 408;
                return false;
            }

            struct pollfd pfd{};
            pfd.fd = clientFd;
            pfd.events = POLLIN;
            const int rc = ::poll(&pfd, 1, kPollSliceMs);
            if (rc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (rc == 0) continue;

            const size_t need = std::min(tmp.size(), contentLength - req.body.size());
            const ssize_t n = ::recv(clientFd, tmp.data(), need, 0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;

            req.body.insert(req.body.end(), tmp.data(), tmp.data() + n);
            lastActivity = std::chrono::steady_clock::now();
        }
    } catch (const std::bad_alloc&) {
        req.body.clear();
        req.body.shrink_to_fit();
        outStatusError = 503;
        return false;
    }

    return req.body.size() == contentLength;
}

bool CompanionServer::sendAll(int fd, const void* data, size_t len) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    auto lastProgress = std::chrono::steady_clock::now();

    while (sent < len && !m_stop.load(std::memory_order_acquire)) {
        const ssize_t n = ::send(fd, ptr + sent, len - sent, kSendFlags);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            lastProgress = std::chrono::steady_clock::now();
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            const int idleMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - lastProgress).count());
            if (idleMs >= kWriteIdleTimeoutMs) return false;

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            ::poll(&pfd, 1, kPollSliceMs);
            continue;
        }
        return false;
    }
    return sent == len;
}

bool CompanionServer::sendResponse(int fd, int statusCode, const char* statusText,
                                   const char* contentType, const void* body, size_t bodyLen,
                                   const std::string& extraHeaders, bool headOnly) {
    char head[512]{};
    const int n = std::snprintf(
        head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n",
        statusCode, statusText, contentType, bodyLen);
    if (n <= 0) return false;

    std::string header(head, static_cast<size_t>(n));
    header += kCspHeader;
    if (!extraHeaders.empty()) header += extraHeaders;
    header += "\r\n";

    if (!sendAll(fd, header.data(), header.size())) return false;
    if (!headOnly && body && bodyLen > 0) {
        return sendAll(fd, body, bodyLen);
    }
    return true;
}

bool CompanionServer::sendJson(int fd, int statusCode, const std::string& jsonBody) {
    const char* stText = (statusCode == 200) ? "OK"
                       : (statusCode == 400) ? "Bad Request"
                       : (statusCode == 403) ? "Forbidden"
                       : (statusCode == 404) ? "Not Found"
                       : (statusCode == 408) ? "Request Timeout"
                       : (statusCode == 413) ? "Payload Too Large"
                       : (statusCode == 431) ? "Request Header Fields Too Large"
                       : (statusCode == 503) ? "Service Unavailable"
                       : "Internal Server Error";
    return sendResponse(fd, statusCode, stText, "application/json; charset=utf-8",
                        jsonBody.data(), jsonBody.size());
}

bool CompanionServer::streamMemoryWithRange(int fd, const uint8_t* data, size_t totalLen,
                                            const char* contentType, const std::string& rangeHeader,
                                            const std::string& downloadFilename, bool headOnly) {
    const ByteRange range = parseHttpByteRange(rangeHeader, totalLen);
    if (range.hasRange && range.invalid) {
        const std::string extra = "Accept-Ranges: bytes\r\nContent-Range: bytes */" + std::to_string(totalLen) + "\r\n";
        return sendResponse(fd, 416, "Range Not Satisfiable", "text/plain", "", 0, extra, headOnly);
    }

    const uint64_t start = range.hasRange ? range.start : 0ULL;
    const uint64_t end   = range.hasRange ? range.end : (totalLen > 0 ? totalLen - 1 : 0ULL);
    const size_t sendLen = (totalLen == 0) ? 0u : static_cast<size_t>(end - start + 1);

    std::string extra = "Accept-Ranges: bytes\r\n";
    if (!downloadFilename.empty()) {
        extra += "Content-Disposition: attachment; filename=\"" + sanitizeFilenameHeader(downloadFilename) + "\"\r\n";
    }
    if (range.hasRange) {
        extra += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) +
                 "/" + std::to_string(totalLen) + "\r\n";
    }

    if (!sendResponse(fd, range.hasRange ? 206 : 200,
                      range.hasRange ? "Partial Content" : "OK",
                      contentType, nullptr, sendLen, extra, true)) {
        return false;
    }
    if (headOnly || sendLen == 0) return true;

    size_t off = static_cast<size_t>(start);
    size_t remaining = sendLen;
    while (remaining > 0 && !m_stop.load(std::memory_order_acquire)) {
        const size_t chunk = std::min(kStreamChunkBytes, remaining);
        if (!sendAll(fd, data + off, chunk)) return false;
        off += chunk;
        remaining -= chunk;
    }
    return remaining == 0;
}

bool CompanionServer::streamFileWithRange(int fd, const std::string& path, const char* contentType,
                                          const std::string& rangeHeader,
                                          const std::string& downloadFilename, bool headOnly) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 0) {
        return sendJson(fd, 404, "{\"ok\":false,\"error\":\"Файл не найден\"}");
    }
    const uint64_t totalLen = static_cast<uint64_t>(st.st_size);
    const ByteRange range = parseHttpByteRange(rangeHeader, totalLen);
    if (range.hasRange && range.invalid) {
        const std::string extra = "Accept-Ranges: bytes\r\nContent-Range: bytes */" + std::to_string(totalLen) + "\r\n";
        return sendResponse(fd, 416, "Range Not Satisfiable", "text/plain", "", 0, extra, headOnly);
    }

    const uint64_t start = range.hasRange ? range.start : 0ULL;
    const uint64_t end   = range.hasRange ? range.end : (totalLen > 0 ? totalLen - 1 : 0ULL);
    const uint64_t sendLen = (totalLen == 0) ? 0ULL : (end - start + 1ULL);

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        return sendJson(fd, 404, "{\"ok\":false,\"error\":\"Не удалось открыть файл\"}");
    }
    if (start > 0 && fseeko(fp, static_cast<off_t>(start), SEEK_SET) != 0) {
        std::fclose(fp);
        return sendJson(fd, 500, "{\"ok\":false,\"error\":\"Ошибка перемотки\"}");
    }

    std::string extra = "Accept-Ranges: bytes\r\n";
    if (!downloadFilename.empty()) {
        extra += "Content-Disposition: attachment; filename=\"" + sanitizeFilenameHeader(downloadFilename) + "\"\r\n";
    }
    if (range.hasRange) {
        extra += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) +
                 "/" + std::to_string(totalLen) + "\r\n";
    }

    char head[512]{};
    const int n = std::snprintf(
        head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %llu\r\n"
        "Connection: close\r\n",
        range.hasRange ? 206 : 200,
        range.hasRange ? "Partial Content" : "OK",
        contentType,
        static_cast<unsigned long long>(sendLen));

    std::string header(head, static_cast<size_t>(std::max(0, n)));
    header += kCspHeader;
    header += extra;
    header += "\r\n";

    bool ok = sendAll(fd, header.data(), header.size());
    if (ok && !headOnly && sendLen > 0) {
        std::vector<uint8_t> buf(kStreamChunkBytes);
        uint64_t remaining = sendLen;
        while (remaining > 0 && !m_stop.load(std::memory_order_acquire)) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
            const size_t got = std::fread(buf.data(), 1, want, fp);
            if (got == 0) {
                ok = false;
                break;
            }
            if (!sendAll(fd, buf.data(), got)) {
                ok = false;
                break;
            }
            remaining -= got;
        }
    }
    std::fclose(fp);
    return ok;
}

bool CompanionServer::streamCapsaMovieWithRange(int fd, const void* fileIdPtr,
                                                const std::string& rangeHeader,
                                                const std::string& downloadFilename, bool headOnly) {
    if (!fileIdPtr) return false;
    const auto& fileId = *static_cast<const CapsAlbumFileId*>(fileIdPtr);

    const bool alreadyInit = serviceIsActive(capsaGetServiceSession());
    bool openedHere = false;
    if (!alreadyInit) {
        if (R_FAILED(capsaInitialize())) return false;
        openedHere = true;
    }

    u64 stream = 0;
    Result rc = capsaOpenAlbumMovieStream(&stream, &fileId);
    if (R_FAILED(rc) || stream == 0) {
        if (openedHere) capsaExit();
        return false;
    }

    u64 totalLen = 0;
    rc = capsaGetAlbumMovieStreamSize(stream, &totalLen);
    if (R_FAILED(rc) || totalLen == 0) {
        capsaCloseAlbumMovieStream(stream);
        if (openedHere) capsaExit();
        return false;
    }

    const ByteRange range = parseHttpByteRange(rangeHeader, totalLen);
    if (range.hasRange && range.invalid) {
        capsaCloseAlbumMovieStream(stream);
        if (openedHere) capsaExit();
        const std::string extra = "Accept-Ranges: bytes\r\nContent-Range: bytes */" + std::to_string(totalLen) + "\r\n";
        return sendResponse(fd, 416, "Range Not Satisfiable", "text/plain", "", 0, extra, headOnly);
    }

    const uint64_t start = range.hasRange ? range.start : 0ULL;
    const uint64_t end   = range.hasRange ? range.end : (totalLen - 1ULL);
    const uint64_t sendLen = end - start + 1ULL;

    std::string extra = "Accept-Ranges: bytes\r\n";
    if (!downloadFilename.empty()) {
        extra += "Content-Disposition: attachment; filename=\"" + sanitizeFilenameHeader(downloadFilename) + "\"\r\n";
    }
    if (range.hasRange) {
        extra += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) +
                 "/" + std::to_string(totalLen) + "\r\n";
    }

    char head[512]{};
    const int n = std::snprintf(
        head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: video/mp4\r\n"
        "Content-Length: %llu\r\n"
        "Connection: close\r\n",
        range.hasRange ? 206 : 200,
        range.hasRange ? "Partial Content" : "OK",
        static_cast<unsigned long long>(sendLen));

    std::string header(head, static_cast<size_t>(std::max(0, n)));
    header += kCspHeader;
    header += extra;
    header += "\r\n";

    bool ok = sendAll(fd, header.data(), header.size());
    if (ok && !headOnly && sendLen > 0) {
        std::vector<uint8_t> blkBuf(static_cast<size_t>(kCapsaBlockSize));
        int64_t cachedBlk = -1;
        size_t cachedBytes = 0;
        uint64_t pos = start;
        uint64_t remaining = sendLen;

        while (remaining > 0 && !m_stop.load(std::memory_order_acquire)) {
            const uint64_t blk = (pos / kCapsaBlockSize) * kCapsaBlockSize;
            if (static_cast<int64_t>(blk) != cachedBlk) {
                u64 actual = 0;
                Result rrc = capsaReadMovieDataFromAlbumMovieReadStream(
                    stream, static_cast<s64>(blk), blkBuf.data(), kCapsaBlockSize, &actual);
                if (R_FAILED(rrc) || actual == 0) {
                    ok = false;
                    break;
                }
                cachedBlk = static_cast<int64_t>(blk);
                cachedBytes = static_cast<size_t>(std::min<u64>(actual, kCapsaBlockSize));
            }
            const size_t offInBlk = static_cast<size_t>(pos - blk);
            if (offInBlk >= cachedBytes) {
                ok = false;
                break;
            }
            const size_t avail = cachedBytes - offInBlk;
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(
                std::min<size_t>(avail, kStreamChunkBytes), remaining));
            if (!sendAll(fd, blkBuf.data() + offInBlk, chunk)) {
                ok = false;
                break;
            }
            pos += chunk;
            remaining -= chunk;
        }
    }

    capsaCloseAlbumMovieStream(stream);
    if (openedHere) capsaExit();
    return ok;
}

void CompanionServer::handleClient(int clientFd) {
    HttpRequest req;
    std::string leftover;
    int parseErr = 0;
    if (!readHttpHeaders(clientFd, req, leftover, parseErr)) {
        if (parseErr == 431) {
            sendJson(clientFd, 431, "{\"ok\":false,\"error\":\"Слишком большие заголовки\"}");
        } else if (parseErr == 400) {
            sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверный HTTP-запрос\"}");
        }
        return;
    }

    size_t contentLength = 0;
    if (auto it = req.headers.find("content-length"); it != req.headers.end()) {
        try {
            contentLength = static_cast<size_t>(std::stoull(it->second));
        } catch (...) {
            sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверное значение Content-Length\"}");
            return;
        }
    }
    dispatchRequest(clientFd, req, leftover, contentLength);
}

void CompanionServer::dispatchRequest(int clientFd, HttpRequest& req,
                                      const std::string& leftover, size_t contentLength) {
    // Allow browser favicon probe silently without counting toward invalid-token limit
    if (req.path == "/favicon.ico") {
        sendResponse(clientFd, 204, "No Content", "image/x-icon", nullptr, 0);
        return;
    }

    std::string expectedTok;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        expectedTok = m_status.token;
    }

    // Extract first path segment: "/<token>" or "/<token>/<subpath>" BEFORE reading any body (H-21)!
    std::string_view p = req.path;
    std::string_view tokSeg;
    std::string_view subPath;
    bool tokenMatches = false;

    if (!p.empty() && p[0] == '/') {
        const size_t nextSlash = p.find('/', 1);
        if (nextSlash == std::string_view::npos) {
            tokSeg = p.substr(1);
            subPath = "";
        } else {
            tokSeg = p.substr(1, nextSlash - 1);
            subPath = p.substr(nextSlash);
        }
        tokenMatches = (!expectedTok.empty() && ctEqual(tokSeg, expectedTok));
    }

    if (!tokenMatches) {
        bool hitLimit = false;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            ++m_status.badTokenCount;
            if (m_status.badTokenCount >= kMaxBadTokenGuesses) {
                m_status.autoStopped = true;
                m_status.lastError = "Автоостановка после 40 неверных токенов.";
                hitLimit = true;
            }
        }
        sendResponse(clientFd, 403, "Forbidden", "text/plain", "Forbidden", 9);
        if (hitLimit) {
            CompanionEvent ev;
            ev.type = CompanionEvent::Type::ServerStopped;
            ev.summary = "Сервер остановлен из-за слишком большого числа неверных токенов.";
            pushEvent(std::move(ev));
            m_stop.store(true, std::memory_order_release);
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        ++m_status.requestsServed;
    }

    // Redirect "/<token>" -> "/<token>/" so relative fetches resolve properly
    if (subPath.empty()) {
        const std::string extra = "Location: /" + expectedTok + "/\r\n";
        sendResponse(clientFd, 302, "Found", "text/plain", "", 0, extra);
        return;
    }

    const bool isGetOrHead = (req.method == "GET" || req.method == "HEAD");

    if (subPath == "/" && isGetOrHead) {
        const std::string html = buildCompanionHtml();
        sendResponse(clientFd, 200, "OK", "text/html; charset=utf-8",
                     html.data(), html.size(), {}, req.method == "HEAD");
        return;
    }
    if (subPath == "/api/status" && req.method == "GET") {
        handleApiStatus(clientFd);
        return;
    }
    if (subPath == "/api/keys" && req.method == "POST") {
        if (contentLength > kMaxJsonBodyBytes) {
            sendJson(clientFd, 413, "{\"ok\":false,\"error\":\"Данные ключей слишком велики\"}");
            return;
        }
        int bodyErr = 0;
        if (!readHttpBody(clientFd, req, leftover, contentLength, bodyErr)) {
            if (bodyErr == 408) sendJson(clientFd, 408, "{\"ok\":false,\"error\":\"Время получения данных истекло\"}");
            else if (bodyErr == 503) sendJson(clientFd, 503, "{\"ok\":false,\"error\":\"Недостаточно памяти\"}");
            return;
        }
        handleApiKeys(clientFd, req);
        return;
    }
    if (subPath == "/api/upload" && req.method == "POST") {
        if (contentLength > kMaxUploadBodyBytes) {
            sendJson(clientFd, 413, "{\"ok\":false,\"error\":\"Файл больше 12 МБ\"}");
            return;
        }
        // Validate upload target query before allocating/reading up to 12 MiB (H-21).
        const std::string target = toLowerAscii(getQueryParam(req.query, "target"));
        if (target != "home" && target != "lock" && target != "hero" && target != "logo") {
            sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверное назначение загрузки\"}");
            return;
        }
        int bodyErr = 0;
        if (!readHttpBody(clientFd, req, leftover, contentLength, bodyErr)) {
            if (bodyErr == 408) sendJson(clientFd, 408, "{\"ok\":false,\"error\":\"Время загрузки истекло\"}");
            else if (bodyErr == 503) sendJson(clientFd, 503, "{\"ok\":false,\"error\":\"Недостаточно памяти\"}");
            return;
        }
        handleApiUpload(clientFd, req);
        return;
    }
    if (subPath == "/api/album" && req.method == "GET") {
        handleApiAlbumList(clientFd, req);
        return;
    }
    if (subPath == "/api/album/thumb" && isGetOrHead) {
        handleApiAlbumThumb(clientFd, req);
        return;
    }
    if (subPath == "/api/album/media" && isGetOrHead) {
        handleApiAlbumMedia(clientFd, req);
        return;
    }

    sendJson(clientFd, 404, "{\"ok\":false,\"error\":\"Не найдено\"}");
}

void CompanionServer::handleApiStatus(int clientFd) {
    nlohmann::json j;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        j["app"] = "Chrysalis-NX";
        j["hasActiveGame"] = !m_status.activeGameKey.empty();
        j["activeGameKey"] = m_status.activeGameKey;
        char tidBuf[20]{};
        if (m_status.activeTitleId != 0) {
            std::snprintf(tidBuf, sizeof(tidBuf), "%016llX",
                          static_cast<unsigned long long>(m_status.activeTitleId));
        }
        j["activeTitleId"] = tidBuf;
        j["activeGameTitle"] = m_status.activeGameTitle;
    }
    sendJson(clientFd, 200, j.dump());
}

void CompanionServer::handleApiKeys(int clientFd, const HttpRequest& req) {
    if (req.body.empty()) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Нет данных\"}");
        return;
    }
    try {
        auto j = nlohmann::json::parse(req.body.begin(), req.body.end());
        if (!j.is_object()) {
            sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверный JSON\"}");
            return;
        }

        CompanionEvent ev;
        ev.type = CompanionEvent::Type::KeysUpdated;
        std::vector<std::string> updatedNames;

        auto pullStr = [&](const char* field, bool& flag, std::string& dst, const char* label) {
            if (j.contains(field) && j[field].is_string()) {
                std::string v = trimAscii(j[field].get<std::string>());
                if (!v.empty() && v.size() <= 512) {
                    flag = true;
                    dst = std::move(v);
                    updatedNames.emplace_back(label);
                }
            }
        };

        pullStr("sgdbApiKey", ev.hasSgdbApiKey, ev.sgdbApiKey, "SteamGridDB");
        pullStr("raUsername", ev.hasRaUsername, ev.raUsername, "Имя RA");
        pullStr("raApiKey", ev.hasRaApiKey, ev.raApiKey, "Ключ RA");
        pullStr("discordToken", ev.hasDiscordToken, ev.discordToken, "Discord");

        if (updatedNames.empty()) {
            sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Нет заполненных полей\"}");
            return;
        }

        std::string summary = "Получены ключи: ";
        for (size_t i = 0; i < updatedNames.size(); ++i) {
            if (i > 0) summary += ", ";
            summary += updatedNames[i];
        }
        ev.summary = summary;
        pushEvent(std::move(ev));

        nlohmann::json resp{{"ok", true}, {"message", summary}};
        sendJson(clientFd, 200, resp.dump());
    } catch (...) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Ошибка синтаксиса JSON\"}");
    }
}

void CompanionServer::handleApiUpload(int clientFd, const HttpRequest& req) {
    const std::string target = toLowerAscii(getQueryParam(req.query, "target"));
    if (target != "home" && target != "lock" && target != "hero" && target != "logo") {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверное назначение загрузки\"}");
        return;
    }
    if (req.body.size() < 16 || req.body.size() > kMaxUploadBodyBytes) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверный размер изображения\"}");
        return;
    }

    const char* ext = detectImageExtension(req.body.data(), req.body.size());
    if (!ext) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Допустимы только JPEG и PNG\"}");
        return;
    }

    std::string activeKey, activeTitle;
    uint64_t activeTid = 0;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        activeKey = m_status.activeGameKey;
        activeTid = m_status.activeTitleId;
        activeTitle = m_status.activeGameTitle;
    }

    if ((target == "hero" || target == "logo") && activeKey.empty()) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"На Switch не выбрана игра\"}");
        return;
    }

    std::string baseNoExt;
    std::string dstPath;
    CompanionEvent ev;
    ev.gameKey = activeKey;
    ev.titleId = activeTid;
    ev.gameTitle = activeTitle;

    if (target == "home") {
        baseNoExt = std::string(kWallpapersDir) + "/home_wallpaper";
        ev.type = CompanionEvent::Type::WallpaperUploaded;
        ev.summary = "Обои HOME обновлены с телефона";
    } else if (target == "lock") {
        baseNoExt = std::string(kWallpapersDir) + "/lock_wallpaper";
        ev.type = CompanionEvent::Type::LockScreenUploaded;
        ev.summary = "Обои экрана блокировки обновлены с телефона";
    } else if (target == "hero") {
        baseNoExt = std::string(kCustomArtDir) + "/" + sanitizeKeyForFs(activeKey) + "/hero";
        ev.type = CompanionEvent::Type::GameHeroUploaded;
        ev.summary = "Обновлён фон: " + (activeTitle.empty() ? activeKey : activeTitle);
    } else {
        baseNoExt = std::string(kCustomArtDir) + "/" + sanitizeKeyForFs(activeKey) + "/logo";
        ev.type = CompanionEvent::Type::GameLogoUploaded;
        ev.summary = "Обновлён логотип: " + (activeTitle.empty() ? activeKey : activeTitle);
    }
    dstPath = baseNoExt + ext;

    std::string bakPath;
    bool hadExisting = false;
    if (!writeBytesAtomic(dstPath, req.body.data(), req.body.size(), &bakPath, &hadExisting)) {
        sendJson(clientFd, 500, "{\"ok\":false,\"error\":\"Не удалось сохранить изображение на microSD\"}");
        return;
    }

    // Remove all competing art extensions (.img, .png, .jpg, .jpeg, .webp) except dstPath before commit (H-21).
    static constexpr const char* kArtExts[] = {".img", ".png", ".jpg", ".jpeg", ".webp"};
    for (const char* altExt : kArtExts) {
        if (std::strcmp(altExt, ext) != 0) {
            std::error_code rmEc;
            fs::remove(baseNoExt + altExt, rmEc);
        }
    }

    if (!switchu::commitSdCard("companion_upload")) {
        std::error_code rbEc;
        fs::remove(dstPath, rbEc);
        if (hadExisting && !bakPath.empty()) {
            rbEc.clear();
            fs::rename(bakPath, dstPath, rbEc);
        }
        switchu::commitSdCard("companion_upload_rollback");
        sendJson(clientFd, 500, "{\"ok\":false,\"error\":\"Не удалось завершить запись изображения на microSD\"}");
        return;
    }
    if (hadExisting && !bakPath.empty()) {
        std::error_code rmEc;
        fs::remove(bakPath, rmEc);
    }

    ev.savedPath = dstPath;
    const std::string msg = ev.summary;
    pushEvent(std::move(ev));

    nlohmann::json resp{{"ok", true}, {"path", dstPath}, {"message", msg}};
    sendJson(clientFd, 200, resp.dump());
}

void CompanionServer::ensureAlbumScanned(bool forceRefresh) {
    std::lock_guard<std::mutex> lk(m_albumMutex);
    if (m_albumLoaded && !forceRefresh) return;

    m_album.clear();
    m_albumLoaded = true;

    std::function<std::vector<CompanionAlbumItem>()> customList;
    std::function<std::vector<CompanionAlbumItem>(const std::function<bool()>&)> customListCancellable;
    {
        std::lock_guard<std::mutex> mlk(m_mutex);
        customList = m_callbacks.listAlbum;
        customListCancellable = m_callbacks.listAlbumCancellable;
    }

    if (customListCancellable || customList) {
        auto items = customListCancellable
            ? customListCancellable([this]() { return m_stop.load(std::memory_order_acquire); })
            : customList();
        m_album.reserve(items.size());
        for (auto& it : items) {
            if (m_stop.load(std::memory_order_acquire)) break;
            InternalAlbumEntry e;
            e.useCustom = true;
            e.isVideo = it.isVideo;
            e.titleId = it.titleId;
            e.customId = std::move(it.id);
            e.path = std::move(it.filePath);
            e.filename = std::move(it.filename);
            e.dateLabel = std::move(it.dateLabel);
            e.timeLabel = std::move(it.timeLabel);
            e.sizeBytes = it.sizeBytes;
            if (parseCapsaUniqueKey(e.customId, e.fileId)) {
                e.useCapsa = true;
            }
            m_album.push_back(std::move(e));
        }
        return;
    }

    const auto sdRoots = discoverAlbumRoots();

    // Primary: Horizon caps:a (uses existing session or scoped open->query->close; 0 pinned IPC!)
    const bool capsaActive = serviceIsActive(capsaGetServiceSession());
    bool capsaOpenedHere = false;
    bool capsaReady = capsaActive;
    if (!capsaReady) {
        if (R_SUCCEEDED(capsaInitialize())) {
            capsaOpenedHere = true;
            capsaReady = true;
        }
    }

    if (capsaReady) {
        for (CapsAlbumStorage stor : {CapsAlbumStorage_Sd, CapsAlbumStorage_Nand}) {
            if (m_stop.load(std::memory_order_acquire)) break;
            u64 count = 0;
            if (R_FAILED(capsaGetAlbumFileCount(stor, &count)) || count == 0) continue;
            const u64 cap = std::min<u64>(count, 8000);
            std::vector<CapsAlbumEntry> entries(cap);
            u64 outCount = 0;
            if (R_SUCCEEDED(capsaGetAlbumFileList(stor, &outCount, entries.data(), cap))) {
                for (u64 i = 0; i < outCount; ++i) {
                    const u8 c = entries[i].file_id.content;
                    bool isVid = false;
                    if (c == CapsAlbumFileContents_ScreenShot || c == CapsAlbumFileContents_ExtraScreenShot) {
                        isVid = false;
                    } else if (c == CapsAlbumFileContents_Movie || c == CapsAlbumFileContents_ExtraMovie) {
                        isVid = true;
                    } else {
                        continue;
                    }

                    const auto& dt = entries[i].file_id.datetime;
                    char sortBuf[24]{};
                    std::snprintf(sortBuf, sizeof(sortBuf), "%04u%02u%02u%02u%02u%02u%02u",
                                  dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second, dt.id);

                    char dBuf[32]{};
                    std::snprintf(dBuf, sizeof(dBuf), "%s %u, %04u", monthShort(dt.month), dt.day, dt.year);
                    int hr12 = dt.hour % 12;
                    if (hr12 == 0) hr12 = 12;
                    char tBuf[24]{};
                    std::snprintf(tBuf, sizeof(tBuf), "%d:%02u %s", hr12, dt.minute, (dt.hour >= 12) ? "PM" : "AM");

                    InternalAlbumEntry e;
                    e.useCapsa = true;
                    e.isVideo = isVid;
                    e.fileId = entries[i].file_id;
                    e.titleId = entries[i].file_id.application_id;
                    e.sortKey = sortBuf;
                    e.dateLabel = dBuf;
                    e.timeLabel = tBuf;
                    e.filename = std::string(sortBuf) + (isVid ? ".mp4" : ".jpg");
                    e.sizeBytes = entries[i].size;
                    m_album.push_back(std::move(e));
                }
            }
        }
    }
    if (capsaOpenedHere) {
        capsaExit();
    }

    // Fallback: SD filesystem scan across Nintendo/Album and emuMMC/*/Nintendo/Album
    if (m_album.empty()) {
        std::error_code ec;
        for (const auto& root : sdRoots) {
            if (m_stop.load(std::memory_order_acquire)) break;
            ec.clear();
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
            const fs::recursive_directory_iterator end;
            while (!m_stop.load(std::memory_order_acquire) && !ec && it != end) {
                const auto& ent = *it;
                std::error_code iec;
                if (ent.is_regular_file(iec) && !iec) {
                    const std::string ext = toLowerAscii(ent.path().extension().string());
                    bool isVid = false;
                    bool supported = false;
                    if (ext == ".jpg" || ext == ".jpeg" || ext == ".png") { isVid = false; supported = true; }
                    else if (ext == ".mp4") { isVid = true; supported = true; }
                    if (supported) {
                        const std::string fn = ent.path().filename().string();
                        InternalAlbumEntry e;
                        e.useCapsa = false;
                        e.isVideo = isVid;
                        e.path = ent.path().string();
                        e.filename = fn;
                        std::error_code szEc;
                        const uintmax_t sz = ent.file_size(szEc);
                        e.sizeBytes = (!szEc && sz != static_cast<uintmax_t>(-1)) ? static_cast<uint64_t>(sz) : 0ULL;
                        if (fn.size() >= 14 && std::all_of(fn.begin(), fn.begin() + 14, [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
                            e.sortKey = fn.substr(0, 14);
                            const int yr = std::atoi(fn.substr(0, 4).c_str());
                            const int mo = std::atoi(fn.substr(4, 2).c_str());
                            const int dy = std::atoi(fn.substr(6, 2).c_str());
                            const int hr = std::atoi(fn.substr(8, 2).c_str());
                            const int mn = std::atoi(fn.substr(10, 2).c_str());
                            char dBuf[32]{};
                            std::snprintf(dBuf, sizeof(dBuf), "%s %d, %04d", monthShort(mo), dy, yr);
                            e.dateLabel = dBuf;
                            int hr12 = hr % 12;
                            if (hr12 == 0) hr12 = 12;
                            char tBuf[24]{};
                            std::snprintf(tBuf, sizeof(tBuf), "%d:%02d %s", hr12, mn, (hr >= 12) ? "PM" : "AM");
                            e.timeLabel = tBuf;
                        } else {
                            e.sortKey = fn;
                            e.dateLabel = isVid ? "Видео" : "Снимок";
                        }
                        m_album.push_back(std::move(e));
                        if (m_album.size() >= 2000) break;
                    }
                }
                ec.clear();
                it.increment(ec);
            }
            if (!m_album.empty()) break;
        }
    }

    std::sort(m_album.begin(), m_album.end(), [](const InternalAlbumEntry& a, const InternalAlbumEntry& b) {
        return a.sortKey > b.sortKey;
    });
}

void CompanionServer::handleApiAlbumList(int clientFd, const HttpRequest& req) {
    const bool forceRefresh = (getQueryParam(req.query, "refresh") == "1");
    ensureAlbumScanned(forceRefresh);

    size_t offset = 0;
    size_t limit = 48;
    try {
        const std::string o = getQueryParam(req.query, "offset");
        const std::string l = getQueryParam(req.query, "limit");
        if (!o.empty()) offset = static_cast<size_t>(std::stoull(o));
        if (!l.empty()) limit = std::clamp<size_t>(static_cast<size_t>(std::stoull(l)), 1, 120);
    } catch (...) {}

    nlohmann::json resp;
    nlohmann::json arr = nlohmann::json::array();
    {
        std::lock_guard<std::mutex> lk(m_albumMutex);
        resp["total"] = m_album.size();
        resp["offset"] = offset;
        const size_t end = std::min(m_album.size(), offset + limit);
        for (size_t i = offset; i < end; ++i) {
            const auto& e = m_album[i];
            char tidBuf[20]{};
            if (e.titleId != 0) {
                std::snprintf(tidBuf, sizeof(tidBuf), "%016llX", static_cast<unsigned long long>(e.titleId));
            }
            arr.push_back({
                {"id", i},
                {"isVideo", e.isVideo},
                {"date", e.dateLabel},
                {"time", e.timeLabel},
                {"titleId", tidBuf},
                {"filename", e.filename},
                {"size", e.sizeBytes}
            });
        }
    }
    resp["items"] = std::move(arr);
    sendJson(clientFd, 200, resp.dump());
}

void CompanionServer::handleApiAlbumThumb(int clientFd, const HttpRequest& req) {
    ensureAlbumScanned(false);

    size_t idx = 0;
    try {
        idx = static_cast<size_t>(std::stoull(getQueryParam(req.query, "id")));
    } catch (...) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверный ID\"}");
        return;
    }

    InternalAlbumEntry entry;
    {
        std::lock_guard<std::mutex> lk(m_albumMutex);
        if (idx >= m_album.size()) {
            sendJson(clientFd, 404, "{\"ok\":false,\"error\":\"Файл альбома не найден\"}");
            return;
        }
        entry = m_album[idx];
    }

    const bool headOnly = (req.method == "HEAD");

    // Stream direct SD image files without buffering up to 16 MiB into RAM via loadAlbumAsset (M-07).
    if (!entry.isVideo && !entry.useCapsa && !entry.path.empty()) {
        const std::string ext = toLowerAscii(fs::path(entry.path).extension().string());
        const char* mime = (ext == ".png") ? "image/png" : "image/jpeg";
        streamFileWithRange(clientFd, entry.path, mime, {}, {}, headOnly);
        return;
    }

    if (entry.useCustom) {
        std::function<bool(const std::string&, bool, std::vector<uint8_t>&, std::string&)> loader;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            loader = m_callbacks.loadAlbumAsset;
        }
        if (loader) {
            std::vector<uint8_t> bytes;
            std::string mime;
            if (loader(entry.customId, true, bytes, mime) && !bytes.empty()) {
                sendResponse(clientFd, 200, "OK", mime.empty() ? "image/jpeg" : mime.c_str(),
                             bytes.data(), bytes.size(), {}, headOnly);
                return;
            }
        }
    }

    if (entry.useCapsa) {
        const bool alreadyInit = serviceIsActive(capsaGetServiceSession());
        bool openedHere = false;
        if (alreadyInit || R_SUCCEEDED(capsaInitialize())) {
            openedHere = !alreadyInit;
            std::vector<uint8_t> buf(256 * 1024);
            u64 outSize = 0;
            Result rc = capsaLoadAlbumFileThumbnail(&entry.fileId, &outSize, buf.data(), buf.size());
            if ((R_FAILED(rc) || outSize <= 32) && !entry.isVideo) {
                buf.resize(2 * 1024 * 1024);
                rc = capsaLoadAlbumFile(&entry.fileId, &outSize, buf.data(), buf.size());
            }
            if (openedHere) capsaExit();
            if (R_SUCCEEDED(rc) && outSize > 32 && outSize <= buf.size()) {
                sendResponse(clientFd, 200, "OK", "image/jpeg",
                             buf.data(), static_cast<size_t>(outSize), {}, headOnly);
                return;
            }
        }
    }

    if (!entry.isVideo && !entry.path.empty()) {
        const std::string ext = toLowerAscii(fs::path(entry.path).extension().string());
        const char* mime = (ext == ".png") ? "image/png" : "image/jpeg";
        streamFileWithRange(clientFd, entry.path, mime, {}, {}, headOnly);
        return;
    }

    if (entry.isVideo) {
        sendResponse(clientFd, 200, "OK", "image/svg+xml",
                     kVideoThumbSvg, std::strlen(kVideoThumbSvg), {}, headOnly);
        return;
    }

    sendJson(clientFd, 404, "{\"ok\":false,\"error\":\"Миниатюра недоступна\"}");
}

void CompanionServer::handleApiAlbumMedia(int clientFd, const HttpRequest& req) {
    ensureAlbumScanned(false);

    size_t idx = 0;
    try {
        idx = static_cast<size_t>(std::stoull(getQueryParam(req.query, "id")));
    } catch (...) {
        sendJson(clientFd, 400, "{\"ok\":false,\"error\":\"Неверный ID\"}");
        return;
    }

    InternalAlbumEntry entry;
    {
        std::lock_guard<std::mutex> lk(m_albumMutex);
        if (idx >= m_album.size()) {
            sendJson(clientFd, 404, "{\"ok\":false,\"error\":\"Файл альбома не найден\"}");
            return;
        }
        entry = m_album[idx];
    }

    const bool headOnly = (req.method == "HEAD");
    const bool wantDl = (getQueryParam(req.query, "dl") == "1");
    const std::string dlName = wantDl ? entry.filename : std::string{};
    std::string rangeHeader;
    if (auto it = req.headers.find("range"); it != req.headers.end()) {
        rangeHeader = it->second;
    }

    // 1. Direct SD file streaming (best path for .mp4 with full HTTP 206 Range + 64 KiB chunks!)
    std::string sdPath = entry.path;
    if (sdPath.empty() && entry.useCapsa && entry.isVideo) {
        const auto roots = discoverAlbumRoots();
        sdPath = findAlbumFileOnSd(entry.fileId, true, roots);
        if (!sdPath.empty()) {
            std::lock_guard<std::mutex> lk(m_albumMutex);
            if (idx < m_album.size()) m_album[idx].path = sdPath;
        }
    }

    if (!sdPath.empty()) {
        const std::string ext = toLowerAscii(fs::path(sdPath).extension().string());
        const char* mime = entry.isVideo ? "video/mp4"
                         : (ext == ".png") ? "image/png" : "image/jpeg";
        streamFileWithRange(clientFd, sdPath, mime, rangeHeader, dlName, headOnly);
        return;
    }

    // 1b. Stream NAND (or unresolved SD) videos via Horizon caps:a movie stream with 206 Range (M-07)!
    if (entry.isVideo && entry.useCapsa) {
        if (streamCapsaMovieWithRange(clientFd, &entry.fileId, rangeHeader, dlName, headOnly)) {
            return;
        }
    }

    // 2. Custom callback loader if provided
    if (entry.useCustom) {
        std::function<bool(const std::string&, bool, std::vector<uint8_t>&, std::string&)> loader;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            loader = m_callbacks.loadAlbumAsset;
        }
        if (loader) {
            std::vector<uint8_t> bytes;
            std::string mime;
            if (loader(entry.customId, false, bytes, mime) && !bytes.empty()) {
                const char* ct = mime.empty() ? (entry.isVideo ? "video/mp4" : "image/jpeg") : mime.c_str();
                streamMemoryWithRange(clientFd, bytes.data(), bytes.size(), ct, rangeHeader, dlName, headOnly);
                return;
            }
        }
    }

    // 3. Horizon caps:a full screenshot read (or SD-resolved screenshot fallback)
    if (entry.useCapsa && !entry.isVideo) {
        const bool alreadyInit = serviceIsActive(capsaGetServiceSession());
        bool openedHere = false;
        if (alreadyInit || R_SUCCEEDED(capsaInitialize())) {
            openedHere = !alreadyInit;
            u64 fileSz = 0;
            if (R_FAILED(capsaGetAlbumFileSize(&entry.fileId, &fileSz)) || fileSz == 0) {
                fileSz = 4u * 1024u * 1024u;
            }
            if (fileSz <= 8u * 1024u * 1024u) {
                std::vector<uint8_t> buf(static_cast<size_t>(fileSz));
                u64 outSize = 0;
                const Result rc = capsaLoadAlbumFile(&entry.fileId, &outSize, buf.data(), buf.size());
                if (openedHere) capsaExit();
                if (R_SUCCEEDED(rc) && outSize > 32 && outSize <= buf.size()) {
                    streamMemoryWithRange(clientFd, buf.data(), static_cast<size_t>(outSize),
                                          "image/jpeg", rangeHeader, dlName, headOnly);
                    return;
                }
            } else if (openedHere) {
                capsaExit();
            }
        }
    }

    // 4. Last-chance SD lookup for caps:a screenshot if caps:a load failed
    if (entry.useCapsa && !entry.isVideo) {
        const auto roots = discoverAlbumRoots();
        const std::string fallback = findAlbumFileOnSd(entry.fileId, false, roots);
        if (!fallback.empty()) {
            streamFileWithRange(clientFd, fallback, "image/jpeg", rangeHeader, dlName, headOnly);
            return;
        }
    }

    sendJson(clientFd, 404, "{\"ok\":false,\"error\":\"Медиафайл недоступен\"}");
}

} // namespace chrysalis
