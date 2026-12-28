#include "media_transfer.hpp"
#include "transport.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <strings.h>
#include <vector>

namespace switube::native {
namespace {

constexpr std::size_t rangeSize = 256 * 1024;
constexpr const char* kVisionUa =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";

struct Range {
    std::vector<std::uint8_t> bytes;
    std::size_t first = 0, last = 0, total = 0;
    bool hasRange = false;
};

bool isAudioContainer(std::span<const std::uint8_t> bytes) {
    constexpr std::uint8_t webm[] = {0x1a, 0x45, 0xdf, 0xa3};
    return (bytes.size() >= sizeof(webm) && std::memcmp(bytes.data(), webm, sizeof(webm)) == 0)
        || (bytes.size() >= 8 && std::memcmp(bytes.data() + 4, "ftyp", 4) == 0);
}

bool isHlsManifestUrl(const std::string& url) {
    return url.find("/hls_variant/") != std::string::npos
        || url.find("/hls_playlist/") != std::string::npos
        || url.find(".m3u8") != std::string::npos;
}

std::string trimLine(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    if (p > 0) s.erase(0, p);
    return s;
}

bool fetchSimple(CURL* handle, const std::string& targetUrl,
                 const std::atomic<bool>& cancelled,
                 std::vector<std::uint8_t>& outBytes,
                 std::size_t maxBytes,
                 long& outStatus, CURLcode& outRc) {
    outBytes.clear();
    outStatus = 0;
    if (cancelled.load(std::memory_order_relaxed)) {
        outRc = CURLE_ABORTED_BY_CALLBACK;
        return false;
    }
    curl_easy_setopt(handle, CURLOPT_URL, targetUrl.c_str());
    curl_easy_setopt(handle, CURLOPT_RANGE, static_cast<const char*>(nullptr));

    struct Sink {
        std::vector<std::uint8_t>* bytes = nullptr;
        std::size_t limit = 0;
    } sink{&outBytes, maxBytes};

    curl_easy_setopt(handle, CURLOPT_HEADERDATA, &sink);
    curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION,
        +[](char* data, size_t size, size_t count, void* context) -> size_t {
            const auto length = size * count;
            if (length >= 5 && std::memcmp(data, "HTTP/", 5) == 0) {
                static_cast<Sink*>(context)->bytes->clear();
            }
            return length;
        });
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION,
        +[](char* data, size_t size, size_t count, void* context) -> size_t {
            auto* s = static_cast<Sink*>(context);
            const auto length = size * count;
            if (length > s->limit - s->bytes->size()) return 0;
            try {
                s->bytes->insert(s->bytes->end(), data, data + length);
            } catch (...) {
                return 0;
            }
            return length;
        });

    auto reset = [&] { outBytes.clear(); };
    outRc = switchu::tls::perform(
        handle, targetUrl, switchu::tls::kHomeCerts, reset,
        [&cancelled]() { return cancelled.load(std::memory_order_relaxed); });
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &outStatus);
    return (outRc == CURLE_OK && outStatus >= 200 && outStatus < 300);
}

std::string pickAudioPlaylistFromMaster(const std::string& m3u8) {
    std::istringstream iss(m3u8);
    std::string line;
    std::string bestUri;
    int bestScore = -1;

    while (std::getline(iss, line)) {
        line = trimLine(line);
        if (line.rfind("#EXT-X-MEDIA:", 0) != 0) continue;
        if (line.find("TYPE=AUDIO") == std::string::npos) continue;
        size_t upos = line.find("URI=\"");
        if (upos == std::string::npos) continue;
        upos += 5;
        size_t uend = line.find('"', upos);
        if (uend == std::string::npos || uend <= upos) continue;
        std::string uri = line.substr(upos, uend - upos);
        if (uri.rfind("https://", 0) != 0) continue;

        int score = 0;
        if (line.find("DEFAULT=YES") != std::string::npos) score += 100;
        if (uri.find("/itag/234/") != std::string::npos) score += 50; // 128 kbps AAC-LC
        else if (uri.find("/itag/140/") != std::string::npos) score += 40;
        else if (uri.find("/itag/233/") != std::string::npos) score += 10; // 48 kbps AAC

        if (score > bestScore) {
            bestScore = score;
            bestUri = std::move(uri);
        }
    }
    return bestUri;
}

std::string transferHlsAudio(const std::string& manifestUrl,
                             const std::atomic<bool>& cancelled,
                             const std::function<bool(std::span<const std::uint8_t>)>& consume) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) return "Could not initialize the audio connection.";

    auto* handle = curl.get();
    configure(handle, &cancelled);
    curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(handle, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_TIME, 8L);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(handle, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(handle, CURLOPT_USERAGENT, kVisionUa);

    std::vector<std::uint8_t> buf;
    buf.reserve(256 * 1024);
    long status = 0;
    CURLcode rc = CURLE_OK;

    if (!fetchSimple(handle, manifestUrl, cancelled, buf, 2 * 1024 * 1024, status, rc)) {
        if (cancelled) return "Audio request cancelled.";
        if (status >= 400) return "Audio playlist returned HTTP " + std::to_string(status) + ".";
        return std::string("Audio playlist failed: ") + curl_easy_strerror(rc) + ".";
    }

    std::string playlist(reinterpret_cast<const char*>(buf.data()), buf.size());
    if (playlist.find("#EXTINF:") == std::string::npos) {
        std::string audioUri = pickAudioPlaylistFromMaster(playlist);
        if (audioUri.empty()) return "No HLS audio stream found in playlist.";
        if (!fetchSimple(handle, audioUri, cancelled, buf, 2 * 1024 * 1024, status, rc)) {
            if (cancelled) return "Audio request cancelled.";
            if (status >= 400) return "Audio variant returned HTTP " + std::to_string(status) + ".";
            return std::string("Audio variant failed: ") + curl_easy_strerror(rc) + ".";
        }
        playlist.assign(reinterpret_cast<const char*>(buf.data()), buf.size());
    }

    std::vector<std::string> segments;
    {
        std::istringstream iss(playlist);
        std::string line;
        while (std::getline(iss, line)) {
            line = trimLine(line);
            if (line.empty() || line[0] == '#') continue;
            if (line.rfind("https://", 0) == 0) segments.push_back(std::move(line));
        }
    }
    if (segments.empty()) return "HLS audio playlist had no segments.";

    for (size_t i = 0; i < segments.size() && !cancelled; ++i) {
        bool ok = false;
        for (int attempt = 0; attempt < 2 && !cancelled; ++attempt) {
            if (attempt > 0) curl_easy_setopt(handle, CURLOPT_FRESH_CONNECT, 1L);
            ok = fetchSimple(handle, segments[i], cancelled, buf, 4 * 1024 * 1024, status, rc);
            if (attempt > 0) curl_easy_setopt(handle, CURLOPT_FRESH_CONNECT, 0L);
            if (ok && !buf.empty()) break;
        }
        if (cancelled) return "Audio request cancelled.";
        if (!ok || buf.empty()) {
            if (status >= 400) return "Audio server returned HTTP " + std::to_string(status) + ".";
            return std::string("Audio segment failed: ") + curl_easy_strerror(rc) + ".";
        }

        // YouTube HLS AAC segments begin with a short ID3v2 timestamp tag ("ID3" + 10 + synchsafe size)
        // followed immediately by raw 0xFFF1 ADTS AAC frames. Stripping the ID3 header produces a
        // seamless, gapless continuous ADTS AAC stream for FFmpeg's ff_aac_demuxer!
        size_t off = 0;
        if (buf.size() >= 10 && buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3') {
            const size_t id3Len = (static_cast<size_t>(buf[6] & 0x7Fu) << 21)
                                | (static_cast<size_t>(buf[7] & 0x7Fu) << 14)
                                | (static_cast<size_t>(buf[8] & 0x7Fu) << 7)
                                | (static_cast<size_t>(buf[9] & 0x7Fu));
            if (10 + id3Len < buf.size()) {
                off = 10 + id3Len;
            }
        }
        if (!consume(std::span<const std::uint8_t>(buf.data() + off, buf.size() - off))) {
            return cancelled ? "Audio request cancelled." : "Could not buffer the audio.";
        }
    }

    return cancelled ? "Audio request cancelled." : std::string{};
}

} // namespace

std::string transferAudio(const std::string& url, std::uint64_t expectedBytes,
    const std::atomic<bool>& cancelled,
    const std::function<bool(std::span<const std::uint8_t>)>& consume) {
    if (url.rfind("https://", 0) != 0)
        return "Audio URL or size is unsupported.";

    if (isHlsManifestUrl(url)) {
        return transferHlsAudio(url, cancelled, consume);
    }

    if (expectedBytes > maxAudioBytes)
        return "Audio URL or size is unsupported.";

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) return "Could not initialize the audio connection.";

    auto* handle = curl.get();
    configure(handle, &cancelled);
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(handle, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_TIME, 5L);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(handle, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(handle, CURLOPT_USERAGENT, kVisionUa);

    Range response;
    curl_easy_setopt(handle, CURLOPT_HEADERDATA, &response);
    curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, +[](char* data, size_t size, size_t count, void* context) -> size_t {
        auto& range = *static_cast<Range*>(context);
        const auto length = size * count;
        if (length >= 5 && std::memcmp(data, "HTTP/", 5) == 0) {
            range.bytes.clear();
            range.hasRange = false;
        } else if (length > 14 && length < 128 && strncasecmp(data, "Content-Range:", 14) == 0) {
            char header[128]{};
            std::memcpy(header, data + 14, length - 14);
            unsigned long long first = 0;
            unsigned long long last = 0;
            unsigned long long total = 0;
            if (std::sscanf(header, " bytes %llu-%llu/%llu", &first, &last, &total) == 3 &&
                first <= last && last < total && total <= maxAudioBytes) {
                range.first = first;
                range.last = last;
                range.total = total;
                range.hasRange = true;
            }
        }
        return length;
    });
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* context) -> size_t {
        auto& range = *static_cast<Range*>(context);
        auto& bytes = range.bytes;
        const auto length = size * count;
#ifdef HOMENX_STREAMING_MODULE
        // Enforce 256 KiB cap on 206 partial ranges; allow full audio cap on HTTP 200 non-range responses
        const size_t limit = range.hasRange ? rangeSize : maxAudioBytes;
        if (length > limit - bytes.size()) return 0;
#else
        if (length > maxAudioBytes - bytes.size()) return 0;
#endif
        try {
            bytes.insert(bytes.end(), data, data + length);
        } catch (...) {
            return 0;
        }
        return length;
    });

    std::size_t offset = 0;
    std::size_t total = static_cast<std::size_t>(expectedBytes);
    do {
        const auto end = std::min(total ? total : maxAudioBytes, offset + rangeSize) - 1;
        const auto request = std::to_string(offset) + "-" + std::to_string(end);
        curl_easy_setopt(handle, CURLOPT_RANGE, request.c_str());
        const auto reset = [&] { response.bytes.clear(); response.hasRange = false; };
        reset();
        const auto rc = switchu::tls::perform(
            handle, url, switchu::tls::kHomeCerts, reset,
            [&cancelled]() { return cancelled.load(std::memory_order_relaxed); });
        long status = 0;
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
        if (cancelled) return "Audio request cancelled.";
        if (rc != CURLE_OK) {
            if (status >= 400) return "Audio server returned HTTP " + std::to_string(status) + ".";
            return std::string("Audio connection failed: ") + curl_easy_strerror(rc) + ".";
        }
        if (status == 200 && !offset && !response.bytes.empty() &&
            (!total || response.bytes.size() == total)) {
            total = response.bytes.size();
        } else if (status == 206 && response.hasRange && response.first == offset &&
                   response.bytes.size() == response.last - response.first + 1 &&
                   (!offset || response.total == total)) {
            total = response.total;
        } else {
            return "The audio server returned an incomplete byte range.";
        }

        if (!offset && !isAudioContainer(response.bytes))
            return "The audio server did not return a WebM or M4A stream.";
        if (!consume(response.bytes)) return "Could not save or buffer the audio.";
        offset += response.bytes.size();
    } while (offset < total && !cancelled);

    return cancelled ? "Audio request cancelled." : std::string{};
}

} // namespace switube::native
