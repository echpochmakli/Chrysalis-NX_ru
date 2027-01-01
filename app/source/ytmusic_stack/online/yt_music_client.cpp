// Adapted by HomeNX from Switube by dl3g0, GPL-3.0-or-later.
#include "transport.hpp"
#include <regex>
namespace swui {
inline std::string upgradeThumbnailUrl(const std::string& rawUrl, int targetSize = 544) {
  if (rawUrl.empty() || targetSize < 300) return rawUrl;
  std::string url = rawUrl;
  if (url.find("googleusercontent.com") != std::string::npos ||
      url.find("ggpht.com") != std::string::npos) {
    static const std::regex whRegex("=w\\d+-h\\d+");
    url = std::regex_replace(url, whRegex, "=w" + std::to_string(targetSize) + "-h" + std::to_string(targetSize));
    static const std::regex sRegex("=s\\d+");
    url = std::regex_replace(url, sRegex, "=s" + std::to_string(targetSize));
    if (url.find("=w") == std::string::npos && url.find("=s") == std::string::npos && url.find('?') == std::string::npos) {
      url += "=w" + std::to_string(targetSize) + "-h" + std::to_string(targetSize) + "-l90-rj";
    }
  } else if (url.find("i.ytimg.com") != std::string::npos) {
    auto pos = url.find("/default.jpg");
    if (pos != std::string::npos) {
      url.replace(pos, 12, "/hqdefault.jpg");
    }
  }
  return url;
}
}
#include "yt_music_client.hpp"

#include <iostream>
#include <fstream>
#include <sstream>
#include <ctime>
#include <random>
#include <sys/stat.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include "NXConsoleLog.h"

using json = nlohmann::json;

namespace switube {

namespace {

// Minimal RFC 3174 SHA-1 for YouTube Music SAPISIDHASH authorization header
std::string sha1Hex(const std::string& input) {
  auto rol = [](uint32_t v, int bits) -> uint32_t { return (v << bits) | (v >> (32 - bits)); };
  uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
  std::vector<uint8_t> msg(input.begin(), input.end());
  const uint64_t bitLen = static_cast<uint64_t>(msg.size()) * 8ULL;
  msg.push_back(0x80u);
  while ((msg.size() % 64u) != 56u) msg.push_back(0u);
  for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));

  for (size_t off = 0; off < msg.size(); off += 64u) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(msg[off + i * 4 + 0]) << 24) |
             (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8)  |
             (static_cast<uint32_t>(msg[off + i * 4 + 3]));
    }
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0, k = 0;
      if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
      else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
      else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
      uint32_t temp = rol(a, 5) + f + e + k + w[i];
      e = d; d = c; c = rol(b, 30); b = a; a = temp;
    }
    h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
  }
  char hex[41]{};
  std::snprintf(hex, sizeof(hex), "%08x%08x%08x%08x%08x", h0, h1, h2, h3, h4);
  return hex;
}

extern "C" uint64_t chrysalis_clock_now_utc_sec(void);

int64_t currentUtcUnixSec() {
#ifdef __SWITCH__
  const uint64_t sec = chrysalis_clock_now_utc_sec();
  if (sec >= 1577836800ULL) return static_cast<int64_t>(sec);
#endif
  return static_cast<int64_t>(std::time(nullptr));
}

std::string trimSpaces(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

std::string urlEncodeForm(const std::string& s) {
  std::string out;
  out.reserve(s.size() * 2);
  char hex[4]{};
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      std::snprintf(hex, sizeof(hex), "%%%02X", c);
      out.append(hex);
    }
  }
  return out;
}

uint32_t parseIso8601DurationMs(const std::string& iso, std::string& outFmt) {
  // Parses PT#H#M#S -> ms and "M:SS" / "H:MM:SS"
  if (iso.size() < 3 || iso[0] != 'P') return 0;
  int h = 0, m = 0, s = 0, cur = 0;
  bool inTime = false;
  for (char c : iso) {
    if (c == 'T') { inTime = true; cur = 0; continue; }
    if (!inTime) continue;
    if (c >= '0' && c <= '9') { cur = cur * 10 + (c - '0'); }
    else if (c == 'H') { h = cur; cur = 0; }
    else if (c == 'M') { m = cur; cur = 0; }
    else if (c == 'S') { s = cur; cur = 0; }
  }
  uint32_t totalSec = static_cast<uint32_t>(h * 3600 + m * 60 + s);
  if (totalSec == 0) return 0;
  char buf[24]{};
  if (h > 0) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, s);
  else       std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
  outFmt = buf;
  return totalSec * 1000u;
}

std::string buildSapisidAuthHeader(const YtAuthConfig& auth, const std::string& origin) {
  if (auth.sapisid.empty()) return {};
  const int64_t ts = currentUtcUnixSec();
  const std::string tsStr = std::to_string(ts);
  std::string h3 = sha1Hex(tsStr + " " + auth.sapisid + " " + origin);
  std::string out = "SAPISIDHASH " + tsStr + "_" + h3;
  if (!auth.sapisid1p.empty()) {
    std::string h1 = sha1Hex(tsStr + " " + auth.sapisid1p + " " + origin);
    out += " SAPISID1PHASH " + tsStr + "_" + h1;
  }
  out += " SAPISID3PHASH " + tsStr + "_" + h3;
  return out;
}

size_t CurlWriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
  size_t totalSize = size * nmemb;
  std::string* str = static_cast<std::string*>(userp);
  if (totalSize > 2 * 1024 * 1024 - str->size()) return 0;
  str->append(static_cast<char*>(contents), totalSize);
  return totalSize;
}

// Búsqueda recursiva robusta de videoId en cualquier nivel del JSON
std::string findVideoId(const json& j, int depth = 0) {
  if (depth > 8) return "";
  if (j.is_object()) {
    if (j.contains("videoId") && j["videoId"].is_string()) {
      return j["videoId"].get<std::string>();
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (it.key() == "trackingParams") continue;
      std::string id = findVideoId(it.value(), depth + 1);
      if (!id.empty()) return id;
    }
  } else if (j.is_array()) {
    for (const auto& elem : j) {
      std::string id = findVideoId(elem, depth + 1);
      if (!id.empty()) return id;
    }
  }
  return "";
}

// Búsqueda recursiva de browseId (Playlists, Álbumes, Artistas)
std::string findBrowseId(const json& j, int depth = 0) {
  if (depth > 8) return "";
  if (j.is_object()) {
    if (j.contains("browseId") && j["browseId"].is_string()) {
      return j["browseId"].get<std::string>();
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (it.key() == "trackingParams") continue;
      std::string id = findBrowseId(it.value(), depth + 1);
      if (!id.empty()) return id;
    }
  } else if (j.is_array()) {
    for (const auto& elem : j) {
      std::string id = findBrowseId(elem, depth + 1);
      if (!id.empty()) return id;
    }
  }
  return "";
}

// Convierte cadenas "mm:ss" o "hh:mm:ss" a milisegundos
uint32_t parseDurationToMs(const std::string& str) {
  if (str.empty()) return 0;
  int parts[3] = {0, 0, 0};
  int partCount = 0;
  int current = 0;
  bool hasDigits = false;

  for (char c : str) {
    if (c >= '0' && c <= '9') {
      current = current * 10 + (c - '0');
      hasDigits = true;
    } else if (c == ':') {
      if (partCount < 2 && hasDigits) {
        parts[partCount++] = current;
        current = 0;
        hasDigits = false;
      } else {
        return 0;
      }
    } else {
      return 0;
    }
  }

  if (!hasDigits) return 0;
  parts[partCount++] = current;

  if (partCount == 2) {
    // mm:ss
    return static_cast<uint32_t>((parts[0] * 60 + parts[1]) * 1000);
  } else if (partCount == 3) {
    // hh:mm:ss
    return static_cast<uint32_t>((parts[0] * 3600 + parts[1] * 60 + parts[2]) * 1000);
  }
  return 0;
}

// Helper para extraer duración de flexColumns / fixedColumns
void extractDurationFromRow(const json& row, YtTrack& track) {
  if (row.contains("fixedColumns") && row["fixedColumns"].is_array()) {
    for (const auto& col : row["fixedColumns"]) {
      if (col.contains("musicResponsiveListItemFixedColumnRenderer")) {
        const auto& fixed = col["musicResponsiveListItemFixedColumnRenderer"];
        if (fixed.contains("text") && fixed["text"].contains("runs")) {
          const auto& runs = fixed["text"]["runs"];
          for (const auto& r : runs) {
            std::string txt = r.value("text", "");
            uint32_t ms = parseDurationToMs(txt);
            if (ms > 0) {
              track.durationMs = ms;
              track.durationStr = txt;
              return;
            }
          }
        }
      }
    }
  }

  if (row.contains("flexColumns") && row["flexColumns"].is_array()) {
    for (const auto& col : row["flexColumns"]) {
      if (col.contains("musicResponsiveListItemFlexColumnRenderer")) {
        const auto& flex = col["musicResponsiveListItemFlexColumnRenderer"];
        if (flex.contains("text") && flex["text"].contains("runs")) {
          const auto& runs = flex["text"]["runs"];
          for (const auto& r : runs) {
            std::string txt = r.value("text", "");
            uint32_t ms = parseDurationToMs(txt);
            if (ms > 0) {
              track.durationMs = ms;
              track.durationStr = txt;
              return;
            }
          }
        }
      }
    }
  }
}

// Búsqueda recursiva del token de continuación
std::string findContinuationToken(const json& j, int depth = 0) {
  if (depth > 28) return "";
  if (j.is_object()) {
    if (j.contains("nextContinuationData") && j["nextContinuationData"].contains("continuation") &&
        j["nextContinuationData"]["continuation"].is_string()) {
      return j["nextContinuationData"]["continuation"].get<std::string>();
    }
    if (j.contains("continuationCommand") && j["continuationCommand"].contains("token") &&
        j["continuationCommand"]["token"].is_string()) {
      return j["continuationCommand"]["token"].get<std::string>();
    }
    if (j.contains("reloadContinuationData") && j["reloadContinuationData"].contains("continuation") &&
        j["reloadContinuationData"]["continuation"].is_string()) {
      return j["reloadContinuationData"]["continuation"].get<std::string>();
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (it.key() == "trackingParams") continue;
      std::string tok = findContinuationToken(it.value(), depth + 1);
      if (!tok.empty()) return tok;
    }
  } else if (j.is_array()) {
    for (const auto& elem : j) {
      std::string tok = findContinuationToken(elem, depth + 1);
      if (!tok.empty()) return tok;
    }
  }
  return "";
}

std::string extractTextNode(const json& node) {
  if (!node.is_object()) return "";
  if (node.contains("simpleText") && node["simpleText"].is_string()) {
    return node["simpleText"].get<std::string>();
  }
  if (node.contains("runs") && node["runs"].is_array() && !node["runs"].empty()) {
    std::string out;
    for (const auto& r : node["runs"]) {
      out += r.value("text", "");
    }
    return out;
  }
  return "";
}

bool parseTvTile(const json& tile, YtTrack& outTrack) {
  if (!tile.is_object()) return false;

  std::string vid;
  std::string bid;
  std::string ctype = tile.value("contentType", "");

  if (tile.contains("onSelectCommand") && tile["onSelectCommand"].is_object()) {
    const auto& osc = tile["onSelectCommand"];
    if (osc.contains("watchEndpoint") && osc["watchEndpoint"].is_object()) {
      vid = osc["watchEndpoint"].value("videoId", "");
    }
    if (osc.contains("browseEndpoint") && osc["browseEndpoint"].is_object()) {
      bid = osc["browseEndpoint"].value("browseId", "");
    }
  }

  std::string cid = tile.value("contentId", "");
  if (vid.empty() && bid.empty() && !cid.empty()) {
    if (ctype == "TILE_CONTENT_TYPE_PLAYLIST" || cid.rfind("PL", 0) == 0 || cid.rfind("OL", 0) == 0 || cid.rfind("VL", 0) == 0) {
      bid = (cid.rfind("VL", 0) == 0) ? cid : ("VL" + cid);
    } else if (cid.size() == 11) {
      vid = cid;
    }
  }

  if (!vid.empty() && vid.size() == 11) {
    outTrack.id = vid;
    outTrack.isPlaylist = false;
    outTrack.isArtist = false;
  } else if (!bid.empty()) {
    // Ignorar botones de navegación interna de TV ("Ver todo", inicio de sesión, etc.)
    if (bid.rfind("FE", 0) == 0 || bid == "VLSE") return false;
    outTrack.id = bid;
    if (bid.rfind("UC", 0) == 0 || ctype == "TILE_CONTENT_TYPE_CHANNEL") {
      outTrack.isArtist = true;
      outTrack.isPlaylist = false;
    } else {
      outTrack.isPlaylist = true;
      outTrack.isArtist = false;
    }
  } else {
    return false;
  }

  // 1. Metadata: title & artist/subtitle
  if (tile.contains("metadata") && tile["metadata"].contains("tileMetadataRenderer")) {
    const auto& meta = tile["metadata"]["tileMetadataRenderer"];
    if (meta.contains("title")) {
      outTrack.title = extractTextNode(meta["title"]);
    }
    if (meta.contains("lines") && meta["lines"].is_array() && !meta["lines"].empty()) {
      for (const auto& lineObj : meta["lines"]) {
        if (!lineObj.contains("lineRenderer")) continue;
        const auto& lr = lineObj["lineRenderer"];
        if (!lr.contains("items") || !lr["items"].is_array()) continue;
        for (const auto& item : lr["items"]) {
          if (!item.contains("lineItemRenderer")) continue;
          const auto& lir = item["lineItemRenderer"];
          if (lir.contains("text")) {
            std::string txt = extractTextNode(lir["text"]);
            if (!txt.empty() && txt != "•") {
              outTrack.artist = txt;
              break;
            }
          }
        }
        if (!outTrack.artist.empty()) break;
      }
    }
  }

  // Fallback a showMenuCommand (usado en listas y spotlights de TVHTML5)
  if (tile.contains("onLongPressCommand") && tile["onLongPressCommand"].contains("showMenuCommand")) {
    const auto& smc = tile["onLongPressCommand"]["showMenuCommand"];
    if (outTrack.title.empty() && smc.contains("title")) {
      outTrack.title = extractTextNode(smc["title"]);
    }
    if (outTrack.artist.empty() && smc.contains("subtitle")) {
      std::string sub = extractTextNode(smc["subtitle"]);
      auto bulletPos = sub.find(" • @");
      if (bulletPos != std::string::npos) {
        sub = sub.substr(0, bulletPos);
      }
      outTrack.artist = sub;
    }
  }

  // Fallback a entityMetadataRenderer dentro de onFocusCommand
  if (outTrack.title.empty() && tile.contains("onFocusCommand")) {
    std::function<void(const json&, int)> findSpotlight = [&](const json& n, int depth) {
      if (depth > 20 || !outTrack.title.empty() || !n.is_object()) return;
      if (n.contains("entityMetadataRenderer") && n["entityMetadataRenderer"].is_object()) {
        const auto& emr = n["entityMetadataRenderer"];
        if (emr.contains("title")) {
          outTrack.title = extractTextNode(emr["title"]);
        }
        if (outTrack.artist.empty() && emr.contains("bylines") && emr["bylines"].is_array()) {
          for (const auto& by : emr["bylines"]) {
            if (!by.contains("lineRenderer") || !by["lineRenderer"].contains("items")) continue;
            for (const auto& it : by["lineRenderer"]["items"]) {
              if (it.contains("lineItemRenderer") && it["lineItemRenderer"].contains("text")) {
                std::string txt = extractTextNode(it["lineItemRenderer"]["text"]);
                if (!txt.empty() && txt != "•") {
                  outTrack.artist = txt;
                  break;
                }
              }
            }
            if (!outTrack.artist.empty()) break;
          }
        }
        return;
      }
      for (auto it = n.begin(); it != n.end(); ++it) {
        if (it.value().is_object()) findSpotlight(it.value(), depth + 1);
        else if (it.value().is_array()) {
          for (const auto& el : it.value()) findSpotlight(el, depth + 1);
        }
      }
    };
    findSpotlight(tile["onFocusCommand"], 0);
  }

  // 2. Thumbnail y duración en tileHeaderRenderer
  if (tile.contains("header") && tile["header"].contains("tileHeaderRenderer")) {
    const auto& thr = tile["header"]["tileHeaderRenderer"];
    if (thr.contains("thumbnail") && thr["thumbnail"].contains("thumbnails") &&
        thr["thumbnail"]["thumbnails"].is_array() && !thr["thumbnail"]["thumbnails"].empty()) {
      outTrack.imageUrl = thr["thumbnail"]["thumbnails"].back().value("url", "");
    }
    if (thr.contains("thumbnailOverlays") && thr["thumbnailOverlays"].is_array()) {
      for (const auto& ov : thr["thumbnailOverlays"]) {
        if (ov.contains("thumbnailOverlayTimeStatusRenderer")) {
          const auto& tots = ov["thumbnailOverlayTimeStatusRenderer"];
          if (tots.contains("text")) {
            std::string durStr = extractTextNode(tots["text"]);
            uint32_t ms = parseDurationToMs(durStr);
            if (ms > 0) {
              outTrack.durationStr = durStr;
              outTrack.durationMs = ms;
              break;
            }
          }
        }
      }
    }
  }

  if (outTrack.artist.empty()) {
    outTrack.artist = "YouTube Music";
  }

  return !outTrack.title.empty();
}

} // namespace

YtMusicClient::YtMusicClient() {}

YtMusicClient::~YtMusicClient() {}

bool YtMusicClient::init() {
  // HOME owns the network runtime. The native player uses guest requests.
  return true;
}

void YtMusicClient::ensureVisitorData() {
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return;
  if (!getVisitorData().empty()) return;

  CURL* curl = curl_easy_init();
  if (!curl) return;

  std::string responseStr;
  char errorBuffer[CURL_ERROR_SIZE] = {0};

  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36");

  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);
  const char* url = "https://www.youtube.com/sw.js_data";
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 8000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseStr);
  switube::native::configure(curl, switube::native::cancel);

  nxlog::push("ensureVisitorData: fetching fresh visitorData from sw.js_data...");
  CURLcode res = switchu::tls::perform(
      curl, url, switchu::tls::kHomeCerts, [&] { responseStr.clear(); },
      [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); });
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  if (res == CURLE_OK && !responseStr.empty()) {
    size_t pos = 0;
    while ((pos = responseStr.find("Cg", pos)) != std::string::npos) {
      size_t end = pos + 2;
      while (end < responseStr.size() &&
             (isalnum(static_cast<unsigned char>(responseStr[end])) ||
              responseStr[end] == '_' || responseStr[end] == '-' || responseStr[end] == '%')) {
        end++;
      }
      if (end - pos >= 40) {
        std::string vd = responseStr.substr(pos, end - pos);
        const size_t vdLen = vd.size();
        setVisitorData(std::move(vd));
        nxlog::pushf("ensureVisitorData: acquired visitorData (%zu chars)", vdLen);
        return;
      }
      pos = end;
    }
  }
}

std::string YtMusicClient::postInnerTube(const std::string& endpoint,
                                         const std::string& jsonBody,
                                         const std::string& baseHost,
                                         const std::string& userAgentOverride,
                                         bool sendOrigin,
                                         bool attachAuth) {
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return "";
  CURL* curl = curl_easy_init();
  if (!curl) {
    nxlog::push("postInnerTube: curl_easy_init failed!");
    return "";
  }

  const bool isTvClient = (jsonBody.find("\"TVHTML5\"") != std::string::npos);
  const std::string effectiveHost = isTvClient ? "https://www.youtube.com" : baseHost;
  std::string responseStr;
  std::string url = (endpoint.rfind("http", 0) == 0) ? endpoint : (effectiveHost + "/youtubei/v1/" + endpoint);
  char errorBuffer[CURL_ERROR_SIZE] = {0};

  YtAuthConfig authCopy;
  if (attachAuth) {
    authCopy = auth();
    if (authCopy.mode == YtAuthMode::OAuth && !authCopy.refreshToken.empty()) {
      ensureOAuthFresh(authCopy);
    }
  }

  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Content-Type: application/json");

  std::string ua = userAgentOverride.empty()
      ? (isTvClient
             ? "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version"
             : "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36")
      : userAgentOverride;
  std::string uaHdr = "User-Agent: " + ua;
  headers = curl_slist_append(headers, uaHdr.c_str());

  std::string cookieHdr, authHdr, xOriginHdr, authUserHdr;
  if (isTvClient) {
    headers = curl_slist_append(headers, "Origin: https://www.youtube.com");
    headers = curl_slist_append(headers, "Referer: https://www.youtube.com/tv");
    if (attachAuth && authCopy.mode == YtAuthMode::OAuth && !authCopy.accessToken.empty()) {
      authHdr = "Authorization: Bearer " + authCopy.accessToken;
      headers = curl_slist_append(headers, authHdr.c_str());
    }
  } else if (sendOrigin) {
    std::string originHdr = "Origin: " + baseHost;
    std::string refererHdr = "Referer: " + baseHost + "/";
    headers = curl_slist_append(headers, originHdr.c_str());
    headers = curl_slist_append(headers, refererHdr.c_str());
    if (attachAuth && authCopy.mode == YtAuthMode::Cookie && !authCopy.cookie.empty() && !authCopy.sapisid.empty()) {
      xOriginHdr = "X-Origin: " + baseHost;
      authUserHdr = "X-Goog-AuthUser: " + (authCopy.authUser.empty() ? std::string("0") : authCopy.authUser);
      authHdr = "Authorization: " + buildSapisidAuthHeader(authCopy, baseHost);
      cookieHdr = "Cookie: " + authCopy.cookie;
      headers = curl_slist_append(headers, xOriginHdr.c_str());
      headers = curl_slist_append(headers, authUserHdr.c_str());
      headers = curl_slist_append(headers, authHdr.c_str());
      headers = curl_slist_append(headers, cookieHdr.c_str());
    }
  }

  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonBody.c_str());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(jsonBody.length()));

  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);

  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseStr);

  switube::native::configure(curl, switube::native::cancel);

  nxlog::pushf("postInnerTube: performing POST to %s...", endpoint.c_str());
  const CURLcode res = switchu::tls::perform(
      curl, url, switchu::tls::kHomeCerts, [&] { responseStr.clear(); },
      [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); });

  long httpCode = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  if (res != CURLE_OK || httpCode < 200 || httpCode >= 300) {
    nxlog::pushf("postInnerTube failed (code %d, HTTP %ld): %s (detail: %s)",
                 static_cast<int>(res), httpCode, curl_easy_strerror(res), errorBuffer);
    return "";
  }

  nxlog::pushf("postInnerTube success: HTTP %ld, %zu bytes received", httpCode, responseStr.size());

  // Capturar visitorData bajo authMutex_ (evita data race con m_oauthThread)
  if (responseStr.size() > 50) {
    std::lock_guard<std::mutex> lk(authMutex_);
    if (visitorData_.empty()) {
      size_t vpos = responseStr.find("\"visitorData\":\"");
      if (vpos != std::string::npos) {
        vpos += 15;
        size_t vend = responseStr.find('"', vpos);
        if (vend != std::string::npos && vend > vpos) {
          visitorData_ = responseStr.substr(vpos, vend - vpos);
          nxlog::pushf("postInnerTube: captured visitorData (%zu chars)", visitorData_.size());
        }
      }
    }
  }

  return responseStr;
}

bool YtMusicClient::resolveAudioStream(const std::string& videoId, AudioStreamUrl& outStream) {
  if (videoId.empty() || videoId.size() != 11) {
    nxlog::pushf("resolveAudioStream rejected: '%s' is not an 11-char videoId", videoId.c_str());
    return false;
  }

  auto parsePlayerResponse = [&outStream](const std::string& resp, const char* tag) -> bool {
    if (resp.empty()) return false;
    try {
      auto j = json::parse(resp);
      if (!j.contains("streamingData")) {
        std::string status = j.value("playabilityStatus", json::object()).value("status", "UNKNOWN");
        std::string reason = j.value("playabilityStatus", json::object()).value("reason", "");
        nxlog::pushf("resolveAudioStream(%s): no streamingData (status: %s, reason: %s)",
                     tag, status.c_str(), reason.c_str());
        return false;
      }

      const auto& streamingData = j["streamingData"];
      uint32_t fallbackDurMs = 0;
      if (j.contains("videoDetails") && j["videoDetails"].is_object() &&
          j["videoDetails"].contains("lengthSeconds")) {
        try {
          const auto& ls = j["videoDetails"]["lengthSeconds"];
          if (ls.is_string()) fallbackDurMs = static_cast<uint32_t>(std::stoul(ls.get<std::string>()) * 1000UL);
          else if (ls.is_number_unsigned()) fallbackDurMs = static_cast<uint32_t>(ls.get<uint64_t>() * 1000ULL);
        } catch (...) {}
      }

      // Priority 0: Apple HLS audio manifest (itag 234 128kbps AAC ADTS segments).
      // Unlike direct adaptiveFormats URLs (which hit YouTube's PO-token HTTP 403 wall after
      // ~1 range chunk / ~40s), VISIONOS/IOS HLS segments stream 100% cleanly start-to-finish!
      if (streamingData.contains("hlsManifestUrl") && streamingData["hlsManifestUrl"].is_string()) {
        std::string hlsUrl = streamingData["hlsManifestUrl"].get<std::string>();
        if (hlsUrl.rfind("https://", 0) == 0) {
          outStream = AudioStreamUrl{};
          outStream.url = std::move(hlsUrl);
          outStream.mimeType = "application/vnd.apple.mpegurl";
          outStream.codec = "AAC HLS";
          outStream.bitrate = 128000;
          outStream.approxDurationMs = fallbackDurMs;
          outStream.contentLength = 0;
          outStream.isDirect = false;
          if (outStream.approxDurationMs == 0 && streamingData.contains("adaptiveFormats") &&
              streamingData["adaptiveFormats"].is_array()) {
            for (const auto& fmt : streamingData["adaptiveFormats"]) {
              if (fmt.contains("approxDurationMs") && fmt["approxDurationMs"].is_string()) {
                try {
                  outStream.approxDurationMs = static_cast<uint32_t>(
                      std::stoul(fmt["approxDurationMs"].get<std::string>()));
                  if (outStream.approxDurationMs > 0) break;
                } catch (...) {}
              }
            }
          }
          nxlog::pushf("resolveAudioStream(%s) SUCCESS: HLS audio manifest (dur=%u ms)",
                       tag, outStream.approxDurationMs);
          return true;
        }
      }

      if (!streamingData.contains("adaptiveFormats") || !streamingData["adaptiveFormats"].is_array()) {
        nxlog::pushf("resolveAudioStream(%s): no adaptiveFormats", tag);
        return false;
      }

      const auto& formats = streamingData["adaptiveFormats"];
      // Pick highest-bitrate Opus (prefer itag 251 over 249) or highest-bitrate AAC (itag 140)
      const json* bestOpus = nullptr;
      int bestOpusBr = -1;
      const json* bestAac = nullptr;
      int bestAacBr = -1;

      for (const auto& fmt : formats) {
        if (!fmt.contains("mimeType") || !fmt.contains("url")) continue;
        std::string mime = fmt["mimeType"].get<std::string>();
        int br = fmt.value("bitrate", 0);
        if (mime.find("audio/webm; codecs=\"opus\"") != std::string::npos) {
          if (br > bestOpusBr) { bestOpus = &fmt; bestOpusBr = br; }
        } else if (mime.find("audio/mp4; codecs=\"mp4a") != std::string::npos) {
          if (br > bestAacBr) { bestAac = &fmt; bestAacBr = br; }
        }
      }

      const json* picked = bestOpus ? bestOpus : bestAac;
      if (!picked) return false;

      outStream = AudioStreamUrl{};
      outStream.url = (*picked)["url"].get<std::string>();
      outStream.mimeType = (*picked)["mimeType"].get<std::string>();
      outStream.codec = (picked == bestOpus) ? "opus" : "aac";
      outStream.bitrate = picked->value("bitrate", 128000);
      outStream.approxDurationMs = fallbackDurMs;
      if (picked->contains("approxDurationMs") && (*picked)["approxDurationMs"].is_string()) {
        try {
          outStream.approxDurationMs = static_cast<uint32_t>(
              std::stoul((*picked)["approxDurationMs"].get<std::string>()));
        } catch (...) {}
      }
      if (picked->contains("contentLength") && (*picked)["contentLength"].is_string()) {
        try {
          outStream.contentLength = std::stoull((*picked)["contentLength"].get<std::string>());
        } catch (...) {}
      }
      outStream.isDirect = true;
      nxlog::pushf("resolveAudioStream(%s) SUCCESS: direct %s URL (bitrate: %d, bytes: %llu)",
                   tag, outStream.codec.c_str(), outStream.bitrate,
                   static_cast<unsigned long long>(outStream.contentLength));
      return true;
    } catch (const std::exception& e) {
      nxlog::pushf("resolveAudioStream(%s) parse error: %s", tag, e.what());
      return false;
    }
  };

  auto attemptVisionOs = [this, &videoId, &parsePlayerResponse]() -> bool {
    ensureVisitorData();
    json clientObj = {
        {"clientName", "VISIONOS"},
        {"clientVersion", "1.02"},
        {"deviceMake", "Apple"},
        {"deviceModel", "RealityDevice17,1"},
        {"osName", "visionOS"},
        {"osVersion", "26.5.23O471"},
        {"hl", "en"}, {"gl", "US"}
    };
    const std::string vd = getVisitorData();
    if (!vd.empty()) clientObj["visitorData"] = vd;

    json payload = {
        {"context", {{"client", clientObj}}},
        {"videoId", videoId},
        {"contentCheckOk", true},
        {"racyCheckOk", true}
    };
    std::string visionUa = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
    std::string resp = postInnerTube("player", payload.dump(), "https://www.youtube.com", visionUa, false, false);
    return parsePlayerResponse(resp, "VISIONOS");
  };

  auto attemptIos = [this, &videoId, &parsePlayerResponse]() -> bool {
    json clientObj = {
        {"clientName", "IOS"},
        {"clientVersion", "20.10.4"},
        {"deviceMake", "Apple"},
        {"deviceModel", "iPhone16,2"},
        {"osName", "iPhone"},
        {"osVersion", "18.3.2.22D82"},
        {"hl", "en"}, {"gl", "US"}
    };
    const std::string vd = getVisitorData();
    if (!vd.empty()) clientObj["visitorData"] = vd;

    json payload = {
        {"context", {{"client", clientObj}}},
        {"videoId", videoId},
        {"contentCheckOk", true},
        {"racyCheckOk", true}
    };
    std::string iosUa = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";
    std::string resp = postInnerTube("player", payload.dump(), "https://www.youtube.com", iosUa, false, false);
    return parsePlayerResponse(resp, "IOS");
  };

  auto attemptAndroidVr = [this, &videoId, &parsePlayerResponse]() -> bool {
    json clientObj = {
        {"clientName", "ANDROID_VR"},
        {"clientVersion", "1.61.48"},
        {"deviceMake", "Oculus"},
        {"deviceModel", "Quest 3"},
        {"osName", "Android"},
        {"osVersion", "12"},
        {"hl", "en"}, {"gl", "US"}
    };
    const std::string vd = getVisitorData();
    if (!vd.empty()) clientObj["visitorData"] = vd;

    json payload = {
        {"context", {{"client", clientObj}}},
        {"videoId", videoId},
        {"contentCheckOk", true},
        {"racyCheckOk", true}
    };
    std::string vrUa = "Mozilla/5.0 (Linux; Android 12; Quest 3) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Mobile Safari/537.36";
    std::string resp = postInnerTube("player", payload.dump(), "https://www.youtube.com", vrUa, false, false);
    return parsePlayerResponse(resp, "ANDROID_VR");
  };

  auto cancelled = [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); };
  if (cancelled()) return false;
  nxlog::pushf("resolveAudioStream: requesting stream for videoId '%s' (VisionOS)...", videoId.c_str());
  if (attemptVisionOs()) return true;

  if (cancelled()) return false;
  nxlog::push("resolveAudioStream: trying IOS HLS fallback...");
  if (attemptIos()) return true;

  if (cancelled()) return false;
  nxlog::push("resolveAudioStream: trying ANDROID_VR fallback...");
  if (attemptAndroidVr()) return true;

  if (cancelled()) return false;
  nxlog::push("resolveAudioStream: refreshing visitorData and retrying VisionOS...");
  clearVisitorData();
  ensureVisitorData();
  if (cancelled()) return false;
  return attemptVisionOs();
}

bool YtMusicClient::getPlaylistTracks(const std::string& browseId,
                                      std::vector<YtTrack>& outTracks,
                                      std::string& outContinuationToken,
                                      const std::string& continuationToken) {
  outContinuationToken.clear();
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return false;
  nxlog::pushf("getPlaylistTracks: fetching tracks for browseId '%s' (cont: %s)...",
               browseId.c_str(), continuationToken.empty() ? "NONE" : "YES");

  const bool isPersonalList = (browseId == "VLLM" || browseId == "FEmusic_liked_videos" || browseId == "LL");
  const bool isTvCont = (continuationToken.rfind("TV:", 0) == 0);
  const bool isWrCont = (continuationToken.rfind("WR:", 0) == 0);
  const YtAuthConfig curAuth = auth();
  const bool hasCookie = (curAuth.mode == YtAuthMode::Cookie && curAuth.isSignedIn());

  if ((!isPersonalList || hasCookie) && !isTvCont) {
    json clientObj = {
        {"clientName", "WEB_REMIX"},
        {"clientVersion", "1.20240101.01.00"},
        {"hl", "en"},
        {"gl", "US"}
    };
    const std::string vd = getVisitorData();
    if (!vd.empty()) {
      clientObj["visitorData"] = vd;
    }

    std::string endpoint = "browse";
    std::string rawWrTok;
    json payload = {{"context", {{"client", clientObj}}}};
    if (isWrCont) {
      rawWrTok = continuationToken.substr(3);
      const std::string enc = urlEncodeForm(rawWrTok);
      endpoint = "browse?ctoken=" + enc + "&continuation=" + enc + "&type=next";
      payload["continuation"] = rawWrTok;
    } else if (!continuationToken.empty()) {
      rawWrTok = continuationToken;
      const std::string enc = urlEncodeForm(rawWrTok);
      endpoint = "browse?ctoken=" + enc + "&continuation=" + enc + "&type=next";
      payload["continuation"] = rawWrTok;
    } else {
      payload["browseId"] = browseId;
    }

    std::string resp = postInnerTube(endpoint, payload.dump());
    if (!resp.empty()) {
      try {
        auto j = json::parse(resp);

        std::string nextTok = findContinuationToken(j);
        if (!nextTok.empty() && nextTok != rawWrTok) {
          outContinuationToken = "WR:" + nextTok;
        }

        // Extraer metadatos de cabecera del álbum / single / playlist (artista, título y portada por defecto)
        std::string defaultAlbum;
        std::string defaultArtist;
        std::string defaultThumb;

        std::function<void(const json&, int)> findHeaderMeta = [&](const json& node, int depth) {
          if (depth > 28 || (!node.is_object() && !node.is_array())) return;
          if (node.is_object()) {
            const json* hdr = nullptr;
            if (node.contains("musicResponsiveHeaderRenderer")) {
              hdr = &node["musicResponsiveHeaderRenderer"];
            } else if (node.contains("musicDetailHeaderRenderer")) {
              hdr = &node["musicDetailHeaderRenderer"];
            }
            if (hdr && hdr->is_object()) {
              if (defaultAlbum.empty() && hdr->contains("title") && (*hdr)["title"].contains("runs") &&
                  (*hdr)["title"]["runs"].is_array() && !(*hdr)["title"]["runs"].empty()) {
                defaultAlbum = (*hdr)["title"]["runs"][0].value("text", "");
              }
              if (defaultArtist.empty() && hdr->contains("straplineTextOne") &&
                  (*hdr)["straplineTextOne"].contains("runs") &&
                  (*hdr)["straplineTextOne"]["runs"].is_array() &&
                  !(*hdr)["straplineTextOne"]["runs"].empty()) {
                defaultArtist = (*hdr)["straplineTextOne"]["runs"][0].value("text", "");
              }
              if (defaultArtist.empty() && hdr->contains("subtitle") &&
                  (*hdr)["subtitle"].contains("runs") &&
                  (*hdr)["subtitle"]["runs"].is_array()) {
                const auto& sruns = (*hdr)["subtitle"]["runs"];
                if (sruns.size() >= 3) {
                  defaultArtist = sruns[2].value("text", "");
                } else if (!sruns.empty()) {
                  defaultArtist = sruns[0].value("text", "");
                }
              }
              if (defaultThumb.empty() && hdr->contains("thumbnail") &&
                  (*hdr)["thumbnail"].contains("musicThumbnailRenderer")) {
                const auto& mtr = (*hdr)["thumbnail"]["musicThumbnailRenderer"];
                if (mtr.contains("thumbnail") && mtr["thumbnail"].contains("thumbnails") &&
                    mtr["thumbnail"]["thumbnails"].is_array() && !mtr["thumbnail"]["thumbnails"].empty()) {
                  defaultThumb = mtr["thumbnail"]["thumbnails"].back().value("url", "");
                }
              }
            }
            for (auto it = node.begin(); it != node.end(); ++it) {
              if (it.key() == "trackingParams") continue;
              findHeaderMeta(it.value(), depth + 1);
            }
          } else if (node.is_array()) {
            for (const auto& item : node) {
              findHeaderMeta(item, depth + 1);
            }
          }
        };
        findHeaderMeta(j, 0);

        std::function<void(const json&, int)> findTrackRows = [&](const json& node, int depth) {
          if (depth > 28) return;
          if (node.is_object()) {
            if (node.contains("musicResponsiveListItemRenderer")) {
              const auto& row = node["musicResponsiveListItemRenderer"];
              std::string vid = findVideoId(row);
              if (!vid.empty() && vid.size() == 11) {
                YtTrack t;
                t.id = vid;
                t.isPlaylist = false;
                t.isArtist = false;
                if (row.contains("flexColumns") && row["flexColumns"].is_array() && !row["flexColumns"].empty()) {
                  const auto& col0 = row["flexColumns"][0];
                  if (col0.contains("musicResponsiveListItemFlexColumnRenderer")) {
                    const auto& flex0 = col0["musicResponsiveListItemFlexColumnRenderer"];
                    if (flex0.contains("text") && flex0["text"].contains("runs") &&
                        flex0["text"]["runs"].is_array() && !flex0["text"]["runs"].empty()) {
                      t.title = flex0["text"]["runs"][0].value("text", "Неизвестно");
                    }
                  }
                  if (row["flexColumns"].size() > 1) {
                    const auto& col1 = row["flexColumns"][1];
                    if (col1.contains("musicResponsiveListItemFlexColumnRenderer")) {
                      const auto& flex1 = col1["musicResponsiveListItemFlexColumnRenderer"];
                      if (flex1.contains("text") && flex1["text"].contains("runs") &&
                          flex1["text"]["runs"].is_array() && !flex1["text"]["runs"].empty()) {
                        const auto& runs = flex1["text"]["runs"];
                        t.artist = runs[0].value("text", "");
                        if (runs.size() >= 3) t.album = runs[2].value("text", "");
                      }
                    }
                  }
                }
                if (t.artist.empty()) t.artist = defaultArtist.empty() ? "Неизвестный исполнитель" : defaultArtist;
                if (t.album.empty() && !defaultAlbum.empty()) t.album = defaultAlbum;

                if (row.contains("thumbnail") && row["thumbnail"].contains("musicThumbnailRenderer")) {
                  const auto& mtr = row["thumbnail"]["musicThumbnailRenderer"];
                  if (mtr.contains("thumbnail") && mtr["thumbnail"].contains("thumbnails") &&
                      mtr["thumbnail"]["thumbnails"].is_array() && !mtr["thumbnail"]["thumbnails"].empty()) {
                    t.imageUrl = mtr["thumbnail"]["thumbnails"].back().value("url", "");
                  }
                }
                if (t.imageUrl.empty() && !defaultThumb.empty()) {
                  t.imageUrl = defaultThumb;
                }

                // Extraer duración precisa
                extractDurationFromRow(row, t);

                outTracks.push_back(t);
              }
            } else {
              for (auto it = node.begin(); it != node.end(); ++it) {
                if (it.key() == "trackingParams") continue;
                findTrackRows(it.value(), depth + 1);
              }
            }
          } else if (node.is_array()) {
            for (const auto& item : node) {
              findTrackRows(item, depth + 1);
            }
          }
        };

        findTrackRows(j, 0);
      } catch (const std::exception& e) {
        nxlog::pushf("getPlaylistTracks WEB_REMIX error: %s", e.what());
      }
    }
  }

  // Fallback o resolución autenticada mediante TVHTML5 (para listas personales, VLLM, etc.)
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return !outTracks.empty();
  if (outTracks.empty()) {
    outContinuationToken.clear();
    std::string tvBrowseId = (browseId == "FEmusic_liked_videos") ? "VLLM" : browseId;
    if (tvBrowseId.rfind("PL", 0) == 0 || tvBrowseId.rfind("OL", 0) == 0 || tvBrowseId == "LL") {
      tvBrowseId = "VL" + tvBrowseId;
    }

    json tvPayload = {
        {"context", {
            {"client", {
                {"clientName", "TVHTML5"},
                {"clientVersion", "7.20250101.00.00"},
                {"hl", "en"},
                {"gl", "US"}
            }}
        }}
    };

    std::string rawTvTok;
    if (isTvCont) {
      rawTvTok = continuationToken.substr(3);
      tvPayload["continuation"] = rawTvTok;
    } else if (!continuationToken.empty() && !isWrCont) {
      rawTvTok = continuationToken;
      tvPayload["continuation"] = rawTvTok;
    } else {
      tvPayload["browseId"] = tvBrowseId;
    }

    std::string tvResp = postInnerTube("browse", tvPayload.dump());
    if (!tvResp.empty()) {
      try {
        auto tj = json::parse(tvResp);
        std::string nextTok = findContinuationToken(tj);
        if (!nextTok.empty() && nextTok != rawTvTok) {
          outContinuationToken = "TV:" + nextTok;
        }

        std::function<void(const json&, int)> findTvTiles = [&](const json& node, int depth) {
          if (depth > 28) return;
          if (node.is_object()) {
            if (node.contains("tileRenderer")) {
              YtTrack t;
              if (parseTvTile(node["tileRenderer"], t) && !t.isPlaylist && !t.isArtist && t.id.size() == 11) {
                outTracks.push_back(t);
              }
              return;
            }
            for (auto it = node.begin(); it != node.end(); ++it) {
              if (it.key() == "trackingParams") continue;
              findTvTiles(it.value(), depth + 1);
            }
          } else if (node.is_array()) {
            for (const auto& elem : node) {
              findTvTiles(elem, depth + 1);
            }
          }
        };
        findTvTiles(tj, 0);
      } catch (const std::exception& e) {
        nxlog::pushf("getPlaylistTracks TVHTML5 error: %s", e.what());
      }
    }
  }

  // Official YouTube Data API v3 fallback for OAuth private playlists!
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return !outTracks.empty();
  if (outTracks.empty() && continuationToken.empty() &&
      curAuth.mode == YtAuthMode::OAuth && curAuth.isSignedIn()) {
    std::string pid = browseId;
    if (pid.rfind("VL", 0) == 0 && pid.size() > 2) pid = pid.substr(2);
    if (pid == "LM" || pid == "LL" || browseId == "FEmusic_liked_videos") {
      std::string err;
      getLikedTracks(outTracks, err);
    } else if (!pid.empty()) {
      fetchOAuthPlaylistTracks(pid, outTracks);
    }
  }

  nxlog::pushf("getPlaylistTracks: extracted %zu tracks from '%s' (hasMore: %s)",
               outTracks.size(), browseId.c_str(), outContinuationToken.empty() ? "NO" : "YES");
  return !outTracks.empty();
}

bool YtMusicClient::getArtistPage(const std::string& artistBrowseId, YtArtistPage& outPage) {
  outPage.id = artistBrowseId;
  nxlog::pushf("getArtistPage: fetching artist profile for '%s'...", artistBrowseId.c_str());

  json payload = {
      {"context", {
          {"client", {
              {"clientName", "WEB_REMIX"},
              {"clientVersion", "1.20240101.01.00"},
              {"hl", "en"}, {"gl", "US"}
          }}
      }},
      {"browseId", artistBrowseId}
  };

  std::string resp = postInnerTube("browse", payload.dump());
  if (resp.empty()) return false;

  try {
    auto j = json::parse(resp);

    // 1. Cabecera (Header: nombre, foto, suscriptores)
    const json* headerObj = nullptr;
    if (j.contains("header")) {
      const auto& h = j["header"];
      if (h.contains("musicImmersiveHeaderRenderer")) {
        headerObj = &h["musicImmersiveHeaderRenderer"];
      } else if (h.contains("musicVisualHeaderRenderer")) {
        headerObj = &h["musicVisualHeaderRenderer"];
      } else if (h.contains("musicHeaderRenderer")) {
        headerObj = &h["musicHeaderRenderer"];
      }
    }

    if (headerObj) {
      if (headerObj->contains("title") && (*headerObj)["title"].contains("runs") && !(*headerObj)["title"]["runs"].empty()) {
        outPage.name = (*headerObj)["title"]["runs"][0].value("text", "");
      }
      if (headerObj->contains("description") && (*headerObj)["description"].contains("runs") && !(*headerObj)["description"]["runs"].empty()) {
        outPage.description = (*headerObj)["description"]["runs"][0].value("text", "");
      }

      const json* thumbNode = nullptr;
      if (headerObj->contains("thumbnail")) thumbNode = &(*headerObj)["thumbnail"];
      else if (headerObj->contains("foregroundThumbnail")) thumbNode = &(*headerObj)["foregroundThumbnail"];

      if (thumbNode && thumbNode->contains("musicThumbnailRenderer")) {
        const auto& thumbs = (*thumbNode)["musicThumbnailRenderer"]["thumbnail"]["thumbnails"];
        if (!thumbs.empty()) {
          outPage.thumbnailUrl = swui::upgradeThumbnailUrl(thumbs.back().value("url", ""), 544);
        }
      }

      if (headerObj->contains("subscriptionButton") && (*headerObj)["subscriptionButton"].contains("subscribeButtonRenderer")) {
        const auto& btn = (*headerObj)["subscriptionButton"]["subscribeButtonRenderer"];
        if (btn.contains("subscriberCountText") && btn["subscriberCountText"].contains("runs") && !btn["subscriberCountText"]["runs"].empty()) {
          outPage.subscriberCount = btn["subscriberCountText"]["runs"][0].value("text", "");
        } else if (btn.contains("subscriberCountWithSubscribeText") && btn["subscriberCountWithSubscribeText"].contains("runs") && !btn["subscriberCountWithSubscribeText"]["runs"].empty()) {
          outPage.subscriberCount = btn["subscriberCountWithSubscribeText"]["runs"][0].value("text", "");
        }
      }
    }

    // 2. Secciones
    if (!j.contains("contents")) return !outPage.name.empty();
    const auto& singleCol = j["contents"].value("singleColumnBrowseResultsRenderer", json::object());
    if (!singleCol.contains("tabs") || singleCol["tabs"].empty()) return !outPage.name.empty();

    const auto& tab = singleCol["tabs"][0].value("tabRenderer", json::object());
    const auto& contentObj = tab.value("content", json::object());
    const auto& sectionList = contentObj.value("sectionListRenderer", json::object());
    const auto& sections = sectionList.value("contents", json::array());

    for (const auto& sec : sections) {
      // 2a. Canciones principales (musicShelfRenderer)
      if (sec.contains("musicShelfRenderer")) {
        const auto& shelf = sec["musicShelfRenderer"];
        if (shelf.contains("bottomEndpoint") && shelf["bottomEndpoint"].contains("browseEndpoint")) {
          outPage.allSongsBrowseId = shelf["bottomEndpoint"]["browseEndpoint"].value("browseId", "");
        } else if (shelf.contains("title") && shelf["title"].contains("runs") && !shelf["title"]["runs"].empty()) {
          const auto& run0 = shelf["title"]["runs"][0];
          if (run0.contains("navigationEndpoint") && run0["navigationEndpoint"].contains("browseEndpoint")) {
            outPage.allSongsBrowseId = run0["navigationEndpoint"]["browseEndpoint"].value("browseId", "");
          }
        }

        if (shelf.contains("contents")) {
          for (const auto& item : shelf["contents"]) {
            if (!item.contains("musicResponsiveListItemRenderer")) continue;
            const auto& row = item["musicResponsiveListItemRenderer"];
            std::string vid = findVideoId(row);
            if (vid.empty() || vid.size() != 11) continue;

            YtTrack t;
            t.id = vid;
            t.artist = outPage.name;
            t.isPlaylist = false;
            t.isArtist = false;

            if (row.contains("flexColumns") && row["flexColumns"].is_array() && !row["flexColumns"].empty()) {
              const auto& col0 = row["flexColumns"][0];
              if (col0.contains("musicResponsiveListItemFlexColumnRenderer")) {
                const auto& flex0 = col0["musicResponsiveListItemFlexColumnRenderer"];
                if (flex0.contains("text") && flex0["text"].contains("runs") &&
                    flex0["text"]["runs"].is_array() && !flex0["text"]["runs"].empty()) {
                  t.title = flex0["text"]["runs"][0].value("text", "Неизвестно");
                }
              }
              if (row["flexColumns"].size() > 1) {
                const auto& col1 = row["flexColumns"][1];
                if (col1.contains("musicResponsiveListItemFlexColumnRenderer")) {
                  const auto& flex1 = col1["musicResponsiveListItemFlexColumnRenderer"];
                  if (flex1.contains("text") && flex1["text"].contains("runs") &&
                      flex1["text"]["runs"].is_array() && !flex1["text"]["runs"].empty()) {
                    const auto& runs = flex1["text"]["runs"];
                    t.artist = runs[0].value("text", outPage.name);
                    if (runs.size() >= 3) t.album = runs[2].value("text", "");
                  }
                }
              }
            }

            if (row.contains("thumbnail") && row["thumbnail"].contains("musicThumbnailRenderer")) {
              const auto& mtr = row["thumbnail"]["musicThumbnailRenderer"];
              if (mtr.contains("thumbnail") && mtr["thumbnail"].contains("thumbnails") &&
                  mtr["thumbnail"]["thumbnails"].is_array() && !mtr["thumbnail"]["thumbnails"].empty()) {
                t.imageUrl = mtr["thumbnail"]["thumbnails"].back().value("url", "");
              }
            }

            extractDurationFromRow(row, t);
            outPage.topSongs.push_back(t);
          }
        }
      }
      // 2b. Carruseles (Álbumes, Singles, Vídeos, Directo, Destacado en, Listas, Similares)
      else if (sec.contains("musicCarouselShelfRenderer")) {
        const auto& carousel = sec["musicCarouselShelfRenderer"];
        YtShelf shelf;

        if (carousel.contains("header") && carousel["header"].contains("musicCarouselShelfBasicHeaderRenderer")) {
          const auto& hdr = carousel["header"]["musicCarouselShelfBasicHeaderRenderer"];
          if (hdr.contains("title") && hdr["title"].contains("runs") &&
              hdr["title"]["runs"].is_array() && !hdr["title"]["runs"].empty()) {
            shelf.title = hdr["title"]["runs"][0].value("text", "");
          }
        }
        if (shelf.title.empty()) continue;

        if (carousel.contains("contents") && carousel["contents"].is_array()) {
          for (const auto& citem : carousel["contents"]) {
            const json* rowPtr = nullptr;
            if (citem.contains("musicTwoRowItemRenderer")) {
              rowPtr = &citem["musicTwoRowItemRenderer"];
            } else if (citem.contains("musicResponsiveListItemRenderer")) {
              rowPtr = &citem["musicResponsiveListItemRenderer"];
            }
            if (!rowPtr || !rowPtr->is_object()) continue;
            const auto& row = *rowPtr;

            YtTrack track;
            if (row.contains("title") && row["title"].contains("runs") &&
                row["title"]["runs"].is_array() && !row["title"]["runs"].empty()) {
              track.title = row["title"]["runs"][0].value("text", "");
            }
            if (row.contains("subtitle") && row["subtitle"].contains("runs") &&
                row["subtitle"]["runs"].is_array() && !row["subtitle"]["runs"].empty()) {
              std::string sub;
              for (const auto& r : row["subtitle"]["runs"]) {
                sub += r.value("text", "");
              }
              track.artist = sub;
            }

            const json* thumbObj = nullptr;
            if (row.contains("thumbnail") && row["thumbnail"].contains("musicThumbnailRenderer")) {
              thumbObj = &row["thumbnail"]["musicThumbnailRenderer"];
            } else if (row.contains("thumbnailRenderer") && row["thumbnailRenderer"].contains("musicThumbnailRenderer")) {
              thumbObj = &row["thumbnailRenderer"]["musicThumbnailRenderer"];
            }
            if (thumbObj && (*thumbObj).contains("thumbnail") && (*thumbObj)["thumbnail"].contains("thumbnails")) {
              const auto& thumbs = (*thumbObj)["thumbnail"]["thumbnails"];
              if (!thumbs.empty()) track.imageUrl = thumbs.back().value("url", "");
            }

            extractDurationFromRow(row, track);

            std::string vid;
            if (row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("watchEndpoint")) {
              vid = row["navigationEndpoint"]["watchEndpoint"].value("videoId", "");
            }
            if (vid.empty() && row.contains("playlistItemData")) {
              vid = row["playlistItemData"].value("videoId", "");
            }

            std::string bid;
            std::string pageType;
            if (row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("browseEndpoint")) {
              const auto& bep = row["navigationEndpoint"]["browseEndpoint"];
              bid = bep.value("browseId", "");
              if (bep.contains("browseEndpointContextSupportedConfigs")) {
                const auto& cfg = bep["browseEndpointContextSupportedConfigs"];
                if (cfg.contains("browseEndpointContextMusicConfig")) {
                  pageType = cfg["browseEndpointContextMusicConfig"].value("pageType", "");
                }
              }
            }

            if (!vid.empty() && vid.size() == 11) {
              track.id = vid;
              track.isPlaylist = false;
              track.isArtist = false;
            } else if (!bid.empty()) {
              track.id = bid;
              if (pageType.find("ARTIST") != std::string::npos || (bid.rfind("UC", 0) == 0 && vid.empty())) {
                track.isArtist = true;
                track.isPlaylist = false;
              } else {
                track.isPlaylist = true;
                track.isArtist = false;
              }
            } else {
              continue;
            }

            if (!track.id.empty() && !track.title.empty()) {
              shelf.tracks.push_back(track);
            }
          }
        }

        if (!shelf.tracks.empty()) {
          outPage.sections.push_back(shelf);
        }
      }
    }

    nxlog::pushf("getArtistPage: artist '%s' loaded (topSongs: %zu, sections: %zu)",
                 outPage.name.c_str(), outPage.topSongs.size(), outPage.sections.size());
    return true;
  } catch (const std::exception& e) {
    nxlog::pushf("getArtistPage parse error: %s", e.what());
    return false;
  }
}

bool YtMusicClient::searchTracks(const std::string& query,
                                 YtSearchFilter filter,
                                 std::vector<YtTrack>& outTracks,
                                 std::string& outContinuationToken,
                                 const std::string& continuationToken,
                                 size_t limit) {
  outContinuationToken.clear();

  if (continuationToken == "ALL_FALLBACK_SONGS") {
    return searchTracks(query, YtSearchFilter::Songs, outTracks, outContinuationToken, "", limit);
  }

  std::string endpoint = "search";
  json payload = {
      {"context", {
          {"client", {
              {"clientName", "WEB_REMIX"},
              {"clientVersion", "1.20240101.01.00"},
              {"hl", "en"}, {"gl", "US"}
          }}
      }}
  };

  if (continuationToken.empty()) {
    payload["query"] = query;

    // BitChord exact InnerTube filter params
    std::string params = "";
    switch (filter) {
      case YtSearchFilter::Songs:
        params = "EgWKAQIIAWoKEAkQChAFEAMQBA==";
        break;
      case YtSearchFilter::Videos:
        params = "EgWKAQIQAWoKEAkQChAFEAMQBA==";
        break;
      case YtSearchFilter::Albums:
        params = "EgWKAQIYAWoKEAkQChAFEAMQBA==";
        break;
      case YtSearchFilter::Artists:
        params = "EgWKAQIgAWoKEAkQChAFEAMQBA==";
        break;
      case YtSearchFilter::Playlists:
        params = "EgWKAQIoAWoKEAkQChAFEAMQBA==";
        break;
      case YtSearchFilter::All:
      default:
        break;
    }
    if (!params.empty()) {
      payload["params"] = params;
    }
    nxlog::pushf("searchTracks: querying '%s' (filter: %d)...", query.c_str(), static_cast<int>(filter));
  } else {
    const std::string enc = urlEncodeForm(continuationToken);
    endpoint = "search?continuation=" + enc + "&ctoken=" + enc + "&type=next";
    payload["continuation"] = continuationToken;
    nxlog::pushf("searchTracks: fetching next page with continuation token (%zu chars)...", continuationToken.size());
  }

  std::string resp = postInnerTube(endpoint, payload.dump());
  if (resp.empty()) return false;

  try {
    auto j = json::parse(resp);

    // Extraer token de continuación si existe
    std::string nextTok = findContinuationToken(j);
    if (!nextTok.empty() && nextTok != continuationToken) {
      outContinuationToken = nextTok;
      nxlog::pushf("searchTracks: found next continuationToken (%zu chars)", outContinuationToken.size());
    }

    std::function<void(const json&, int)> findSearchTracks = [&](const json& node, int depth) {
      if (depth > 28 || outTracks.size() >= limit) return;
      if (node.is_object()) {
        if (node.contains("musicResponsiveListItemRenderer")) {
          const auto& row = node["musicResponsiveListItemRenderer"];
          std::string bid;
          std::string pageType;
          if (row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("browseEndpoint")) {
            const auto& bep = row["navigationEndpoint"]["browseEndpoint"];
            bid = bep.value("browseId", "");
            if (bep.contains("browseEndpointContextSupportedConfigs")) {
              const auto& cfg = bep["browseEndpointContextSupportedConfigs"];
              if (cfg.contains("browseEndpointContextMusicConfig")) {
                pageType = cfg["browseEndpointContextMusicConfig"].value("pageType", "");
              }
            }
          }
          if (bid.empty() && row.contains("flexColumns") && !row["flexColumns"].empty()) {
            const auto& col0 = row["flexColumns"][0];
            if (col0.contains("musicResponsiveListItemFlexColumnRenderer")) {
              const auto& flex0 = col0["musicResponsiveListItemFlexColumnRenderer"];
              if (flex0.contains("text") && flex0["text"].contains("runs") && !flex0["text"]["runs"].empty()) {
                const auto& r0 = flex0["text"]["runs"][0];
                if (r0.contains("navigationEndpoint") && r0["navigationEndpoint"].contains("browseEndpoint")) {
                  const auto& bep = r0["navigationEndpoint"]["browseEndpoint"];
                  bid = bep.value("browseId", "");
                  if (bep.contains("browseEndpointContextSupportedConfigs")) {
                    const auto& cfg = bep["browseEndpointContextSupportedConfigs"];
                    if (cfg.contains("browseEndpointContextMusicConfig")) {
                      pageType = cfg["browseEndpointContextMusicConfig"].value("pageType", "");
                    }
                  }
                }
              }
            }
          }

          const bool forceBrowseFilter =
              (filter == YtSearchFilter::Albums ||
               filter == YtSearchFilter::Artists ||
               filter == YtSearchFilter::Playlists);
          if (bid.empty() && forceBrowseFilter) {
            bid = findBrowseId(row);
          }

          std::string vid;
          if (bid.empty() && !forceBrowseFilter) {
            if (row.contains("playlistItemData") && row["playlistItemData"].is_object()) {
              vid = row["playlistItemData"].value("videoId", "");
            }
            if (vid.empty() && row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("watchEndpoint")) {
              vid = row["navigationEndpoint"]["watchEndpoint"].value("videoId", "");
            }
            if (vid.empty()) {
              vid = findVideoId(row);
            }
          }

          YtTrack track;
          if (!bid.empty() || forceBrowseFilter) {
            if (bid.empty()) bid = findBrowseId(row);
            track.id = bid;
            if (filter == YtSearchFilter::Artists ||
                pageType.find("ARTIST") != std::string::npos ||
                pageType.find("USER_CHANNEL") != std::string::npos ||
                bid.rfind("UC", 0) == 0) {
              track.isArtist = true;
              track.isPlaylist = false;
            } else {
              track.isPlaylist = true;
              track.isArtist = false;
            }
          } else if (!vid.empty() && vid.size() == 11) {
            track.id = vid;
            track.isPlaylist = false;
            track.isArtist = false;
          } else {
            std::string fallbackBid = findBrowseId(row);
            if (!fallbackBid.empty()) {
              track.id = fallbackBid;
              if (fallbackBid.rfind("UC", 0) == 0) {
                track.isArtist = true;
                track.isPlaylist = false;
              } else {
                track.isPlaylist = true;
                track.isArtist = false;
              }
            }
          }

          if (!track.id.empty()) {
            if (row.contains("flexColumns") && row["flexColumns"].is_array() && !row["flexColumns"].empty()) {
              const auto& col0 = row["flexColumns"][0];
              if (col0.contains("musicResponsiveListItemFlexColumnRenderer")) {
                const auto& flex0 = col0["musicResponsiveListItemFlexColumnRenderer"];
                if (flex0.contains("text") && flex0["text"].contains("runs") &&
                    flex0["text"]["runs"].is_array() && !flex0["text"]["runs"].empty()) {
                  track.title = flex0["text"]["runs"][0].value("text", "Неизвестно");
                }
              }
              if (row["flexColumns"].size() > 1) {
                const auto& col1 = row["flexColumns"][1];
                if (col1.contains("musicResponsiveListItemFlexColumnRenderer")) {
                  const auto& flex1 = col1["musicResponsiveListItemFlexColumnRenderer"];
                  if (flex1.contains("text") && flex1["text"].contains("runs") &&
                      flex1["text"]["runs"].is_array() && !flex1["text"]["runs"].empty()) {
                    const auto& runs = flex1["text"]["runs"];
                    if (track.isPlaylist || track.isArtist || filter == YtSearchFilter::All) {
                      std::string sub;
                      for (const auto& r : runs) {
                        sub += r.value("text", "");
                      }
                      track.artist = sub;
                    } else {
                      const auto type = runs.front().value("text", "");
                      const bool typePrefix = runs.size() > 2 && runs[1].value("text", "") == " • " &&
                          (type == "Song" || type == "Video");
                      auto artist = typePrefix ? 2u : 0u;
                      for (; artist < runs.size(); ++artist) {
                        const auto text = runs[artist].value("text", "");
                        if (text == " • ") break;
                        track.artist += text;
                      }
                      if (artist + 1 < runs.size()) track.album = runs[artist + 1].value("text", "");
                    }
                  }
                }
              }
            }

            if (track.title.empty() && row.contains("title") && row["title"].contains("runs") &&
                row["title"]["runs"].is_array() && !row["title"]["runs"].empty()) {
              track.title = row["title"]["runs"][0].value("text", "");
            }
            if (track.artist.empty() && row.contains("subtitle") && row["subtitle"].contains("runs") &&
                row["subtitle"]["runs"].is_array() && !row["subtitle"]["runs"].empty()) {
              std::string sub;
              for (const auto& r : row["subtitle"]["runs"]) {
                sub += r.value("text", "");
              }
              track.artist = sub;
            }

            if (row.contains("thumbnail") && row["thumbnail"].contains("musicThumbnailRenderer")) {
              const auto& mtr = row["thumbnail"]["musicThumbnailRenderer"];
              if (mtr.contains("thumbnail") && mtr["thumbnail"].contains("thumbnails") &&
                  mtr["thumbnail"]["thumbnails"].is_array() && !mtr["thumbnail"]["thumbnails"].empty()) {
                track.imageUrl = mtr["thumbnail"]["thumbnails"].front().value("url", "");
              }
            }

            // Extraer duración
            extractDurationFromRow(row, track);

            outTracks.push_back(track);
          }
        } else {
          for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.key() == "trackingParams") continue;
            findSearchTracks(it.value(), depth + 1);
          }
        }
      } else if (node.is_array()) {
        for (const auto& elem : node) {
          findSearchTracks(elem, depth + 1);
        }
      }
    };

    findSearchTracks(j, 0);
    if (outContinuationToken.empty() && continuationToken.empty() &&
        filter == YtSearchFilter::All && !outTracks.empty()) {
      outContinuationToken = "ALL_FALLBACK_SONGS";
    }
    nxlog::pushf("searchTracks: parsed %zu tracks (hasMore: %s)",
                 outTracks.size(), outContinuationToken.empty() ? "NO" : "YES");
    return !outTracks.empty();
  } catch (const std::exception& e) {
    nxlog::pushf("searchTracks parse error: %s", e.what());
    return false;
  }
}

bool YtMusicClient::getHomeFeed(std::vector<YtShelf>& outShelves,
                                std::string& outContinuationToken,
                                const std::string& continuationToken) {
  outContinuationToken.clear();
  auto parseCarouselSections = [this, &outShelves](const json& sections) {
    if (!sections.is_array()) return;
    for (const auto& sec : sections) {
      if (!sec.is_object() || !sec.contains("musicCarouselShelfRenderer")) continue;
      const auto& carousel = sec["musicCarouselShelfRenderer"];
      YtShelf shelf;

      if (carousel.contains("header") && carousel["header"].contains("musicCarouselShelfBasicHeaderRenderer")) {
        const auto& hdr = carousel["header"]["musicCarouselShelfBasicHeaderRenderer"];
        if (hdr.contains("title") && hdr["title"].contains("runs") &&
            hdr["title"]["runs"].is_array() && !hdr["title"]["runs"].empty()) {
          shelf.title = hdr["title"]["runs"][0].value("text", "");
        }
      }
      if (shelf.title.empty() ||
          shelf.title.find("nimo") != std::string::npos ||
          shelf.title.find("neros") != std::string::npos ||
          shelf.title.find("Moods") != std::string::npos ||
          shelf.title.find("Genres") != std::string::npos ||
          shelf.title.find("pisodios") != std::string::npos) {
        continue;
      }

      // Evitar secciones duplicadas
      bool exists = false;
      for (const auto& s : outShelves) {
        if (s.title == shelf.title) {
          exists = true;
          break;
        }
      }
      if (exists) continue;

      if (carousel.contains("contents") && carousel["contents"].is_array()) {
        for (const auto& item : carousel["contents"]) {
          const json* rowPtr = nullptr;
          if (item.contains("musicTwoRowItemRenderer")) {
            rowPtr = &item["musicTwoRowItemRenderer"];
          } else if (item.contains("musicResponsiveListItemRenderer")) {
            rowPtr = &item["musicResponsiveListItemRenderer"];
          }

          if (!rowPtr || !rowPtr->is_object()) continue;
          const auto& row = *rowPtr;
          YtTrack track;

          // 1. Verificar primero navigationEndpoint.browseEndpoint (Álbumes, Singles, Playlists, Artistas)
          std::string bid;
          std::string pageType;
          if (row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("browseEndpoint")) {
            const auto& bep = row["navigationEndpoint"]["browseEndpoint"];
            bid = bep.value("browseId", "");
            if (bep.contains("browseEndpointContextSupportedConfigs")) {
              const auto& cfg = bep["browseEndpointContextSupportedConfigs"];
              if (cfg.contains("browseEndpointContextMusicConfig")) {
                pageType = cfg["browseEndpointContextMusicConfig"].value("pageType", "");
              }
            }
          }

          // Ignorar categorías de ánimo/géneros y episodios de podcast no musicales
          if (bid == "FEmusic_moods_and_genres_category" ||
              bid.rfind("MPED", 0) == 0 ||
              bid.rfind("MPSP", 0) == 0) {
            continue;
          }

          std::string vid;
          if (bid.empty()) {
            if (row.contains("playlistItemData") && row["playlistItemData"].is_object()) {
              vid = row["playlistItemData"].value("videoId", "");
            }
            if (vid.empty() && row.contains("navigationEndpoint") && row["navigationEndpoint"].contains("watchEndpoint")) {
              vid = row["navigationEndpoint"]["watchEndpoint"].value("videoId", "");
            }
            if (vid.empty()) {
              vid = findVideoId(row);
            }
          }

          if (!bid.empty()) {
            track.id = bid;
            if (pageType.find("ARTIST") != std::string::npos ||
                pageType.find("USER_CHANNEL") != std::string::npos ||
                bid.rfind("UC", 0) == 0) {
              track.isArtist = true;
              track.isPlaylist = false;
            } else {
              track.isPlaylist = true;
              track.isArtist = false;
            }
          } else if (!vid.empty() && vid.size() == 11) {
            track.id = vid;
            track.isPlaylist = false;
            track.isArtist = false;
          } else {
            std::string fallbackBid = findBrowseId(row);
            if (fallbackBid.empty() ||
                fallbackBid == "FEmusic_moods_and_genres_category" ||
                fallbackBid.rfind("MPED", 0) == 0 ||
                fallbackBid.rfind("MPSP", 0) == 0) {
              continue;
            }
            track.id = fallbackBid;
            if (fallbackBid.rfind("UC", 0) == 0) {
              track.isArtist = true;
              track.isPlaylist = false;
            } else {
              track.isPlaylist = true;
              track.isArtist = false;
            }
          }

          // 2. Title & Artist (flexColumns para musicResponsiveListItemRenderer)
          if (row.contains("flexColumns") && row["flexColumns"].is_array() && !row["flexColumns"].empty()) {
            const auto& flex = row["flexColumns"];
            if (flex.size() > 0 && flex[0].contains("musicResponsiveListItemFlexColumnRenderer")) {
              const auto& flex0 = flex[0]["musicResponsiveListItemFlexColumnRenderer"];
              if (flex0.contains("text") && flex0["text"].contains("runs") &&
                  flex0["text"]["runs"].is_array() && !flex0["text"]["runs"].empty()) {
                track.title = flex0["text"]["runs"][0].value("text", "");
              }
            }
            if (flex.size() > 1 && flex[1].contains("musicResponsiveListItemFlexColumnRenderer")) {
              const auto& flex1 = flex[1]["musicResponsiveListItemFlexColumnRenderer"];
              if (flex1.contains("text") && flex1["text"].contains("runs") &&
                  flex1["text"]["runs"].is_array() && !flex1["text"]["runs"].empty()) {
                track.artist = flex1["text"]["runs"][0].value("text", "");
              }
            }
          }

          // Fallback a title / subtitle runs (musicTwoRowItemRenderer)
          if (track.title.empty() && row.contains("title") && row["title"].contains("runs") &&
              row["title"]["runs"].is_array() && !row["title"]["runs"].empty()) {
            track.title = row["title"]["runs"][0].value("text", "");
          }
          if (track.artist.empty() && row.contains("subtitle") && row["subtitle"].contains("runs") &&
              row["subtitle"]["runs"].is_array() && !row["subtitle"]["runs"].empty()) {
            std::string sub;
            for (const auto& r : row["subtitle"]["runs"]) {
              sub += r.value("text", "");
            }
            track.artist = sub;
          }

          // 3. Miniatura / Carátula (thumbnail y thumbnailRenderer)
          const json* thumbObj = nullptr;
          if (row.contains("thumbnail") && row["thumbnail"].contains("musicThumbnailRenderer")) {
            thumbObj = &row["thumbnail"]["musicThumbnailRenderer"];
          } else if (row.contains("thumbnailRenderer") && row["thumbnailRenderer"].contains("musicThumbnailRenderer")) {
            thumbObj = &row["thumbnailRenderer"]["musicThumbnailRenderer"];
          }

          if (thumbObj && thumbObj->contains("thumbnail") && (*thumbObj)["thumbnail"].contains("thumbnails") &&
              (*thumbObj)["thumbnail"]["thumbnails"].is_array() && !(*thumbObj)["thumbnail"]["thumbnails"].empty()) {
            track.imageUrl = (*thumbObj)["thumbnail"]["thumbnails"].back().value("url", "");
          }

          // Extraer duración
          extractDurationFromRow(row, track);

          if (!track.id.empty() && !track.title.empty()) {
            shelf.tracks.push_back(track);
          }
        }
      }

      if (!shelf.tracks.empty()) {
        outShelves.push_back(shelf);
      }
    }
  };

  auto fetchBrowseWithContinuations = [this, &parseCarouselSections, &outContinuationToken](
                                          const std::string& browseId,
                                          int maxContinuations,
                                          const std::string& startContToken = "") {
    std::string ctok = startContToken;
    if (ctok.empty()) {
      json clientObj = {
          {"clientName", "WEB_REMIX"},
          {"clientVersion", "1.20240101.01.00"},
          {"hl", "en"},
          {"gl", "US"}
      };
      const std::string vd = getVisitorData();
      if (!vd.empty()) {
        clientObj["visitorData"] = vd;
      }
      json payload = {
          {"context", {{"client", clientObj}}},
          {"browseId", browseId}
      };

      std::string resp = postInnerTube("browse", payload.dump());
      if (resp.empty()) return;

      try {
        auto j = json::parse(resp);
        if (j.contains("contents")) {
          auto singleCol = j["contents"].value("singleColumnBrowseResultsRenderer", json::object());
          if (singleCol.contains("tabs") && !singleCol["tabs"].empty()) {
            auto tab = singleCol["tabs"][0].value("tabRenderer", json::object());
            auto contentObj = tab.value("content", json::object());
            auto sectionList = contentObj.value("sectionListRenderer", json::object());
            parseCarouselSections(sectionList.value("contents", json::array()));
            ctok = findContinuationToken(sectionList);
          }
        }
      } catch (const std::exception& e) {
        nxlog::pushf("getHomeFeed parse error (%s): %s", browseId.c_str(), e.what());
      }
    }

    // Seguir páginas de continuación de FEmusic_home (como hace BitChord)
    for (int page = 0; page < maxContinuations && !ctok.empty(); ++page) {
      if (switube::native::cancel && switube::native::cancel->load()) return;
      json contClient = {
          {"clientName", "WEB_REMIX"},
          {"clientVersion", "1.20240101.01.00"},
          {"hl", "en"},
          {"gl", "US"}
      };
      const std::string vd = getVisitorData();
      if (!vd.empty()) {
        contClient["visitorData"] = vd;
      }
      json contPayload = {
          {"context", {{"client", contClient}}},
          {"continuation", ctok}
      };
      const std::string encTok = urlEncodeForm(ctok);
      std::string endpoint = "browse?ctoken=" + encTok + "&continuation=" + encTok + "&type=next";
      std::string prevTok = ctok;
      ctok.clear();

      std::string contResp = postInnerTube(endpoint, contPayload.dump());
      if (contResp.empty()) break;

      try {
        auto cj = json::parse(contResp);
        if (cj.contains("continuationContents") &&
            cj["continuationContents"].contains("sectionListContinuation")) {
          const auto& slc = cj["continuationContents"]["sectionListContinuation"];
          if (slc.contains("contents")) {
            parseCarouselSections(slc["contents"]);
          }
          std::string nextTok = findContinuationToken(slc);
          if (!nextTok.empty() && nextTok != prevTok) {
            ctok = nextTok;
          }
        }
      } catch (const std::exception& e) {
        nxlog::pushf("getHomeFeed continuation parse error: %s", e.what());
        break;
      }
    }
    if (!ctok.empty() && browseId == "FEmusic_home") {
      outContinuationToken = ctok;
    }
  };

  if (!continuationToken.empty()) {
    fetchBrowseWithContinuations("FEmusic_home", 1, continuationToken);
    nxlog::pushf("getHomeFeed continuation completed: %zu shelves (hasMore: %s)",
                 outShelves.size(), outContinuationToken.empty() ? "NO" : "YES");
    return !outShelves.empty();
  }

  // 1. Fetch Home shelves + at most 1 continuation (2 requests max -> ~3x faster startup, still 40+ items!)
  fetchBrowseWithContinuations("FEmusic_home", 1);
  if (switube::native::cancel && switube::native::cancel->load()) return !outShelves.empty();

  size_t totalItems = 0;
  for (const auto& sh : outShelves) totalItems += sh.tracks.size();

  // 2. Only fetch Explore if Home yielded fewer than 20 tracks (saves a full serial round-trip!)
  if (totalItems < 20) {
    fetchBrowseWithContinuations("FEmusic_explore", 0);
  }
  if (switube::native::cancel && switube::native::cancel->load()) return !outShelves.empty();

  // 3. Fallback de seguridad
  if (outShelves.empty()) {
    nxlog::push("getHomeFeed: FEmusic yielded no tracks, querying Top Hits for Home...");
    std::vector<YtTrack> topTracks;
    std::string dummyTok;
    if (searchTracks("Top Hits", YtSearchFilter::All, topTracks, dummyTok, "", 20)) {
      YtShelf trendingShelf;
      trendingShelf.title = "Популярные треки";
      trendingShelf.tracks = topTracks;
      outShelves.push_back(trendingShelf);
    }
  }

  nxlog::pushf("getHomeFeed completed: %zu shelves ready for display", outShelves.size());
  return !outShelves.empty();
}

// ═════════════════════════════════════════════════════════════════════════════
// ACCOUNT AUTHENTICATION (BROWSER COOKIE + GOOGLE TV OAUTH DEVICE CODE)
// ═════════════════════════════════════════════════════════════════════════════

void YtMusicClient::setAuth(const YtAuthConfig& auth) {
  std::lock_guard<std::mutex> lk(authMutex_);
  auth_ = auth;
  visitorData_.clear();
}

YtAuthConfig YtMusicClient::auth() const {
  std::lock_guard<std::mutex> lk(authMutex_);
  return auth_;
}

void YtMusicClient::setTokenRefreshCallback(std::function<void(const YtAuthConfig&)> cb) {
  std::lock_guard<std::mutex> lk(authMutex_);
  refreshCb_ = std::move(cb);
}

std::string YtMusicClient::extractCookieValue(const std::string& cookieStr, const std::string& name) {
  if (cookieStr.empty() || name.empty()) return {};
  size_t pos = 0;
  while (pos < cookieStr.size()) {
    while (pos < cookieStr.size() && (cookieStr[pos] == ' ' || cookieStr[pos] == ';')) ++pos;
    size_t semi = cookieStr.find(';', pos);
    std::string pair = (semi == std::string::npos) ? cookieStr.substr(pos) : cookieStr.substr(pos, semi - pos);
    size_t eq = pair.find('=');
    if (eq != std::string::npos) {
      std::string k = trimSpaces(pair.substr(0, eq));
      if (k == name) {
        return trimSpaces(pair.substr(eq + 1));
      }
    }
    if (semi == std::string::npos) break;
    pos = semi + 1;
  }
  return {};
}

bool YtMusicClient::parseRawCookieOrHeaders(const std::string& raw, YtAuthConfig& outAuth, std::string& outErr) {
  std::string text = trimSpaces(raw);
  if (text.empty()) {
    outErr = "Не введены cookie или заголовок";
    return false;
  }

  std::string cookie;
  std::string authUser = "0";

  // 1. JSON format (ytmusicapi browser.json or {"cookie": "..."})
  if (text.front() == '{') {
    try {
      auto j = json::parse(text);
      if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
          std::string kl = it.key();
          std::transform(kl.begin(), kl.end(), kl.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
          if (kl == "cookie" && it.value().is_string()) cookie = it.value().get<std::string>();
          if (kl == "x-goog-authuser" && it.value().is_string()) authUser = it.value().get<std::string>();
        }
      }
    } catch (...) {}
  }

  // 2. Chrome "Copy as cURL" format (-H 'cookie: ...' or -b '...')
  if (cookie.empty() && (text.find("curl ") != std::string::npos || text.find("-H ") != std::string::npos || text.find("-b ") != std::string::npos)) {
    auto extractQuotedAfter = [&](const std::string& marker) -> std::string {
      size_t p = text.find(marker);
      if (p == std::string::npos) return {};
      p += marker.size();
      while (p < text.size() && text[p] == ' ') ++p;
      if (p >= text.size()) return {};
      char q = text[p];
      if (q != '\'' && q != '"') return {};
      ++p;
      size_t end = text.find(q, p);
      if (end == std::string::npos) return {};
      return text.substr(p, end - p);
    };
    std::string bval = extractQuotedAfter("-b ");
    if (!bval.empty()) cookie = bval;
    if (cookie.empty()) {
      for (const char* m : {"-H 'cookie:", "-H \"cookie:", "-H 'Cookie:", "-H \"Cookie:"}) {
        size_t p = text.find(m);
        if (p != std::string::npos) {
          char q = m[3];
          p += std::strlen(m);
          size_t end = text.find(q, p);
          if (end != std::string::npos) { cookie = trimSpaces(text.substr(p, end - p)); break; }
        }
      }
    }
    // Also extract X-Goog-AuthUser from Chrome "Copy as cURL" for multi-brand Google accounts
    for (const char* m : {"-H 'x-goog-authuser:", "-H \"x-goog-authuser:",
                          "-H 'X-Goog-AuthUser:", "-H \"X-Goog-AuthUser:"}) {
      size_t p = text.find(m);
      if (p != std::string::npos) {
        char q = m[3];
        p += std::strlen(m);
        size_t end = text.find(q, p);
        if (end != std::string::npos) {
          std::string au = trimSpaces(text.substr(p, end - p));
          if (!au.empty()) authUser = au;
          break;
        }
      }
    }
  }

  // 3. Multi-line HTTP headers (Cookie: ... / X-Goog-AuthUser: ...)
  if (cookie.empty() && text.find('\n') != std::string::npos) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      size_t col = line.find(':');
      if (col == std::string::npos) continue;
      std::string k = trimSpaces(line.substr(0, col));
      std::string v = trimSpaces(line.substr(col + 1));
      std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (k == "cookie" && !v.empty()) cookie = v;
      if (k == "x-goog-authuser" && !v.empty()) authUser = v;
    }
  }

  // 4. Plain raw Cookie string (optional leading "Cookie:")
  if (cookie.empty()) {
    cookie = text;
    if (cookie.size() > 7) {
      std::string pref = cookie.substr(0, 7);
      std::transform(pref.begin(), pref.end(), pref.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (pref == "cookie:") cookie = trimSpaces(cookie.substr(7));
    }
  }

  // Strip any accidental newlines inside cookie
  cookie.erase(std::remove(cookie.begin(), cookie.end(), '\r'), cookie.end());
  cookie.erase(std::remove(cookie.begin(), cookie.end(), '\n'), cookie.end());

  std::string sapisid = extractCookieValue(cookie, "__Secure-3PAPISID");
  if (sapisid.empty()) sapisid = extractCookieValue(cookie, "SAPISID");
  std::string sapisid1p = extractCookieValue(cookie, "__Secure-1PAPISID");
  if (sapisid.empty() && !sapisid1p.empty()) sapisid = sapisid1p;

  if (sapisid.empty()) {
    outErr = "Нет __Secure-3PAPISID / SAPISID. Скопируйте cookie с music.youtube.com";
    return false;
  }

  outAuth.mode = YtAuthMode::Cookie;
  outAuth.cookie = cookie;
  outAuth.sapisid = sapisid;
  outAuth.sapisid1p = sapisid1p;
  outAuth.authUser = authUser.empty() ? "0" : authUser;
  return true;
}

std::string YtMusicClient::extractPlaylistIdFromInput(const std::string& input) {
  std::string s = trimSpaces(input);
  if (s.empty()) return {};
  size_t listPos = s.find("list=");
  if (listPos != std::string::npos) {
    s = s.substr(listPos + 5);
    size_t amp = s.find_first_of("&?# \t\r\n");
    if (amp != std::string::npos) s = s.substr(0, amp);
  }
  if (s.rfind("VL", 0) == 0 && s.size() > 4) return s;
  if (s.rfind("PL", 0) == 0 || s.rfind("OL", 0) == 0 || s.rfind("RD", 0) == 0 || s == "LM" || s == "LL")
    return "VL" + s;
  return s;
}

std::string YtMusicClient::httpGetWithBearer(const std::string& url, const std::string& bearer, long* outHttpCode) {
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return {};
  CURL* curl = curl_easy_init();
  if (!curl) return {};
  std::string body;
  struct curl_slist* headers = nullptr;
  std::string authHdr = "Authorization: Bearer " + bearer;
  headers = curl_slist_append(headers, authHdr.c_str());
  headers = curl_slist_append(headers, "Accept: application/json");

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  switube::native::configure(curl, switube::native::cancel);

  const CURLcode res = switchu::tls::perform(
      curl, url, switchu::tls::kHomeCerts, [&] { body.clear(); },
      [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); });
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  if (outHttpCode) *outHttpCode = code;
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return (res == CURLE_OK) ? body : std::string();
}

std::string YtMusicClient::httpRequestWithBearer(const std::string& method, const std::string& url,
                                                 const std::string& bearer, const std::string& jsonBody,
                                                 long* outHttpCode) {
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return {};
  CURL* curl = curl_easy_init();
  if (!curl) return {};
  std::string body;
  struct curl_slist* headers = nullptr;
  std::string authHdr = "Authorization: Bearer " + bearer;
  headers = curl_slist_append(headers, authHdr.c_str());
  headers = curl_slist_append(headers, "Accept: application/json");
  if (!jsonBody.empty() || method == "POST") {
    headers = curl_slist_append(headers, "Content-Type: application/json");
  }

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  if (method == "POST") {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonBody.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(jsonBody.size()));
  } else if (method == "DELETE") {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
  }
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  switube::native::configure(curl, switube::native::cancel);

  const CURLcode res = switchu::tls::perform(
      curl, url, switchu::tls::kHomeCerts, [&] { body.clear(); },
      [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); });
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  if (outHttpCode) *outHttpCode = code;
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return (res == CURLE_OK) ? body : std::string();
}

std::string YtMusicClient::httpPostForm(const std::string& url, const std::string& formBody, long* outHttpCode) {
  if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return {};
  CURL* curl = curl_easy_init();
  if (!curl) return {};
  std::string body;
  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
  headers = curl_slist_append(headers, "Accept: application/json");

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, formBody.c_str());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(formBody.size()));
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  switube::native::configure(curl, switube::native::cancel);

  const CURLcode res = switchu::tls::perform(
      curl, url, switchu::tls::kHomeCerts, [&] { body.clear(); },
      [] { return switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed); });
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  if (outHttpCode) *outHttpCode = code;
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  return (res == CURLE_OK) ? body : std::string();
}

bool YtMusicClient::requestDeviceCode(const std::string& clientId, const std::string& clientSecret,
                                      YtDeviceCodeInfo& outInfo) {
  (void)clientSecret;
  outInfo = {};
  if (clientId.empty()) {
    outInfo.error = "Сначала задайте Client ID Google Cloud TV OAuth";
    return false;
  }
  const std::string form = "client_id=" + urlEncodeForm(clientId) +
                           "&scope=" + urlEncodeForm("https://www.googleapis.com/auth/youtube");
  long code = 0;
  const std::string resp = httpPostForm("https://oauth2.googleapis.com/device/code", form, &code);
  if (resp.empty()) {
    outInfo.error = "Ошибка сети при подключении к Google OAuth";
    return false;
  }
  try {
    auto j = json::parse(resp);
    if (j.contains("error")) {
      outInfo.error = j.value("error_description", j.value("error", "Не удалось получить код устройства OAuth"));
      return false;
    }
    outInfo.deviceCode = j.value("device_code", "");
    outInfo.userCode = j.value("user_code", "");
    outInfo.verificationUrl = j.value("verification_url", j.value("verification_uri", "https://www.google.com/device"));
    outInfo.intervalSec = std::max(3, j.value("interval", 5));
    outInfo.expiresInSec = j.value("expires_in", 1800);
    if (outInfo.deviceCode.empty() || outInfo.userCode.empty()) {
      outInfo.error = "Неверный ответ Google OAuth (HTTP " + std::to_string(code) + ")";
      return false;
    }
    return true;
  } catch (...) {
    outInfo.error = "Ошибка разбора ответа Google OAuth";
    return false;
  }
}

int YtMusicClient::pollDeviceToken(const std::string& clientId, const std::string& clientSecret,
                                   const std::string& deviceCode, YtAuthConfig& outAuth, std::string& outErr) {
  std::string form = "client_id=" + urlEncodeForm(clientId) +
                     "&device_code=" + urlEncodeForm(deviceCode) +
                     "&grant_type=" + urlEncodeForm("urn:ietf:params:oauth:grant-type:device_code");
  if (!clientSecret.empty()) form += "&client_secret=" + urlEncodeForm(clientSecret);

  long code = 0;
  const std::string resp = httpPostForm("https://oauth2.googleapis.com/token", form, &code);
  if (resp.empty()) return 0; // Transient network hiccup: keep polling
  try {
    auto j = json::parse(resp);
    if (j.contains("access_token") && j["access_token"].is_string()) {
      outAuth.mode = YtAuthMode::OAuth;
      outAuth.oauthClientId = clientId;
      outAuth.oauthClientSecret = clientSecret;
      outAuth.accessToken = j["access_token"].get<std::string>();
      if (j.contains("refresh_token") && j["refresh_token"].is_string())
        outAuth.refreshToken = j["refresh_token"].get<std::string>();
      int expiresIn = j.value("expires_in", 3600);
      outAuth.expiresAt = currentUtcUnixSec() + expiresIn;
      return 1;
    }
    const std::string err = j.value("error", "");
    if (err == "authorization_pending") return 0;
    if (err == "slow_down") return 2;
    outErr = j.value("error_description", err.empty() ? "Доступ запрещён или срок авторизации истёк" : err);
    return -1;
  } catch (...) {
    return 0;
  }
}

bool YtMusicClient::ensureOAuthFresh(YtAuthConfig& inOutAuth) {
  if (inOutAuth.mode != YtAuthMode::OAuth) return false;
  const int64_t now = currentUtcUnixSec();
  if (!inOutAuth.accessToken.empty() && (inOutAuth.expiresAt == 0 || now < inOutAuth.expiresAt - 120)) {
    return true;
  }
  const bool stillUnexpired = !inOutAuth.accessToken.empty() && inOutAuth.expiresAt > now;
  if (inOutAuth.refreshToken.empty() || inOutAuth.oauthClientId.empty()) {
    return stillUnexpired;
  }
  std::string form = "client_id=" + urlEncodeForm(inOutAuth.oauthClientId) +
                     "&refresh_token=" + urlEncodeForm(inOutAuth.refreshToken) +
                     "&grant_type=refresh_token";
  if (!inOutAuth.oauthClientSecret.empty())
    form += "&client_secret=" + urlEncodeForm(inOutAuth.oauthClientSecret);

  long code = 0;
  const std::string resp = httpPostForm("https://oauth2.googleapis.com/token", form, &code);
  if (resp.empty() || code < 200 || code >= 300) return stillUnexpired;
  try {
    auto j = json::parse(resp);
    if (j.contains("access_token") && j["access_token"].is_string()) {
      inOutAuth.accessToken = j["access_token"].get<std::string>();
      inOutAuth.expiresAt = currentUtcUnixSec() + j.value("expires_in", 3600);
      std::function<void(const YtAuthConfig&)> cb;
      YtAuthConfig mergedAuth;
      bool shouldNotify = false;
      {
        std::lock_guard<std::mutex> lk(authMutex_);
        // Guard against race with signOut() or switch to Cookie while refresh POST was in flight!
        if (auth_.mode == YtAuthMode::OAuth && auth_.refreshToken == inOutAuth.refreshToken) {
          auth_.accessToken = inOutAuth.accessToken;
          auth_.expiresAt = inOutAuth.expiresAt;
          mergedAuth = auth_;
          cb = refreshCb_;
          shouldNotify = true;
        }
      }
      if (shouldNotify && cb) cb(mergedAuth);
      return true;
    }
  } catch (...) {}
  return stillUnexpired;
}

bool YtMusicClient::verifyAndFetchAccountInfo(YtAuthConfig& inOutAuth, std::string& outErr) {
  if (inOutAuth.mode == YtAuthMode::Cookie) {
    setAuth(inOutAuth);
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}}
    };
    const std::string resp = postInnerTube("account/account_menu", payload.dump(),
                                           "https://music.youtube.com", "", true, true);
    if (resp.empty()) {
      outErr = "Нет связи с music.youtube.com";
      return false;
    }
    try {
      auto j = json::parse(resp);
      bool found = false;
      std::function<void(const json&, int)> findAcct = [&](const json& node, int depth) {
        if (found || depth > 28) return;
        if (node.is_object()) {
          if (node.contains("activeAccountHeaderRenderer") && node["activeAccountHeaderRenderer"].is_object()) {
            const auto& h = node["activeAccountHeaderRenderer"];
            if (h.contains("accountName")) inOutAuth.accountName = extractTextNode(h["accountName"]);
            if (h.contains("channelHandle")) inOutAuth.accountHandle = extractTextNode(h["channelHandle"]);
            if (h.contains("accountPhoto") && h["accountPhoto"].contains("thumbnails") &&
                h["accountPhoto"]["thumbnails"].is_array() && !h["accountPhoto"]["thumbnails"].empty()) {
              inOutAuth.avatarUrl = h["accountPhoto"]["thumbnails"].back().value("url", "");
            }
            if (!inOutAuth.accountName.empty()) { found = true; return; }
          }
          for (auto it = node.begin(); it != node.end(); ++it) findAcct(it.value(), depth + 1);
        } else if (node.is_array()) {
          for (const auto& el : node) findAcct(el, depth + 1);
        }
      };
      findAcct(j, 0);
      if (!found) {
        outErr = "Cookie отклонён или устарел. Скопируйте новый с music.youtube.com";
        return false;
      }
      setAuth(inOutAuth);
      return true;
    } catch (...) {
      outErr = "Неверный ответ при проверке cookie YouTube Music";
      return false;
    }
  }

  if (inOutAuth.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(inOutAuth)) {
      outErr = "Токен OAuth истёк. Войдите снова";
      return false;
    }
    long code = 0;
    const std::string resp = httpGetWithBearer(
        "https://www.googleapis.com/youtube/v3/channels?part=snippet&mine=true",
        inOutAuth.accessToken, &code);
    if (code == 401) {
      outErr = "Токен Google OAuth отклонён (HTTP 401)";
      return false;
    }
    if (code == 403) {
      outErr = "Отказ YouTube Data API v3 (HTTP 403). Проверьте права OAuth и квоту API";
      return false;
    }
    if (code < 200 || code >= 300) {
      outErr = "Сбой проверки YouTube OAuth (HTTP " + std::to_string(code) + ")";
      return false;
    }
    if (!resp.empty()) {
      try {
        auto j = json::parse(resp);
        if (j.contains("items") && j["items"].is_array() && !j["items"].empty()) {
          const auto& sn = j["items"][0]["snippet"];
          inOutAuth.accountName = sn.value("title", "Аккаунт YouTube");
          inOutAuth.accountHandle = sn.value("customUrl", "");
          if (sn.contains("thumbnails") && sn["thumbnails"].is_object()) {
            for (const char* k : {"medium", "default", "high"}) {
              if (sn["thumbnails"].contains(k) && sn["thumbnails"][k].contains("url")) {
                inOutAuth.avatarUrl = sn["thumbnails"][k]["url"].get<std::string>();
                break;
              }
            }
          }
        }
      } catch (...) {}
    }
    if (inOutAuth.accountName.empty()) inOutAuth.accountName = "Аккаунт YouTube";
    setAuth(inOutAuth);
    return true;
  }

  outErr = "Вход не выполнен";
  return false;
}

bool YtMusicClient::fetchOAuthPlaylistTracks(const std::string& playlistId, std::vector<YtTrack>& outTracks) {
  YtAuthConfig cur = auth();
  if (cur.mode != YtAuthMode::OAuth || !ensureOAuthFresh(cur)) return false;
  std::string pageToken;
  for (int page = 0; page < 2; ++page) {
    if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) break;
    std::string url = "https://www.googleapis.com/youtube/v3/playlistItems?part=snippet,contentDetails&maxResults=50&playlistId=" +
                      urlEncodeForm(playlistId);
    if (!pageToken.empty()) url += "&pageToken=" + urlEncodeForm(pageToken);
    long code = 0;
    const std::string resp = httpGetWithBearer(url, cur.accessToken, &code);
    if (resp.empty() || code < 200 || code >= 300) break;
    try {
      auto j = json::parse(resp);
      if (!j.contains("items") || !j["items"].is_array()) break;
      for (const auto& item : j["items"]) {
        if (!item.contains("snippet") || !item["snippet"].is_object()) continue;
        const auto& sn = item["snippet"];
        std::string vid;
        if (sn.contains("resourceId") && sn["resourceId"].is_object())
          vid = sn["resourceId"].value("videoId", "");
        if (vid.size() != 11) continue;
        YtTrack t;
        t.id = vid;
        t.title = sn.value("title", "");
        if (t.title == "Deleted video" || t.title == "Private video" || t.title.empty()) continue;
        t.artist = sn.value("videoOwnerChannelTitle", sn.value("channelTitle", "YouTube Music"));
        if (t.artist.size() > 8 && t.artist.substr(t.artist.size() - 8) == " - Topic")
          t.artist.resize(t.artist.size() - 8);
        if (sn.contains("thumbnails") && sn["thumbnails"].is_object()) {
          for (const char* k : {"high", "medium", "default"}) {
            if (sn["thumbnails"].contains(k) && sn["thumbnails"][k].contains("url")) {
              t.imageUrl = swui::upgradeThumbnailUrl(sn["thumbnails"][k]["url"].get<std::string>());
              break;
            }
          }
        }
        if (t.imageUrl.empty()) t.imageUrl = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";
        outTracks.push_back(std::move(t));
      }
      pageToken = j.value("nextPageToken", "");
      if (pageToken.empty()) break;
    } catch (...) { break; }
  }

  // Backfill track durations (ISO-8601 PT#H#M#S) via YouTube Data API v3 videos endpoint in 50-ID batches
  if (!outTracks.empty()) {
    auto parseIso8601Ms = [](const std::string& iso) -> uint32_t {
      if (iso.size() < 3 || iso[0] != 'P') return 0;
      uint32_t hrs = 0, mins = 0, secs = 0, val = 0;
      bool inTime = false;
      for (char ch : iso) {
        if (ch == 'T') { inTime = true; val = 0; continue; }
        if (ch >= '0' && ch <= '9') { val = val * 10u + static_cast<uint32_t>(ch - '0'); continue; }
        if (inTime) {
          if (ch == 'H') hrs = val;
          else if (ch == 'M') mins = val;
          else if (ch == 'S') secs = val;
        }
        val = 0;
      }
      return (hrs * 3600u + mins * 60u + secs) * 1000u;
    };
    for (size_t off = 0; off < outTracks.size(); off += 50) {
      if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) break;
      std::string ids;
      size_t end = std::min(outTracks.size(), off + 50);
      for (size_t i = off; i < end; ++i) {
        if (!ids.empty()) ids.push_back(',');
        ids += outTracks[i].id;
      }
      long vcode = 0;
      const std::string vresp = httpGetWithBearer(
          "https://www.googleapis.com/youtube/v3/videos?part=contentDetails&id=" + urlEncodeForm(ids),
          cur.accessToken, &vcode);
      if (vcode < 200 || vcode >= 300 || vresp.empty()) continue;
      try {
        auto vj = json::parse(vresp);
        if (vj.contains("items") && vj["items"].is_array()) {
          std::unordered_map<std::string, uint32_t> durById;
          for (const auto& vi : vj["items"]) {
            std::string id = vi.value("id", "");
            if (id.empty() || !vi.contains("contentDetails") || !vi["contentDetails"].is_object()) continue;
            uint32_t ms = parseIso8601Ms(vi["contentDetails"].value("duration", ""));
            if (ms > 0) durById[id] = ms;
          }
          for (size_t i = off; i < end; ++i) {
            auto it = durById.find(outTracks[i].id);
            if (it != durById.end()) outTracks[i].durationMs = it->second;
          }
        }
      } catch (...) {}
    }
  }
  return !outTracks.empty();
}

bool YtMusicClient::getAccountPlaylists(std::vector<YtTrack>& outPlaylists, std::string& outErr) {
  outPlaylists.clear();
  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) {
    outErr = "Сначала войдите в YouTube Music";
    return false;
  }

  if (cur.mode == YtAuthMode::Cookie) {
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"browseId", "FEmusic_liked_playlists"}
    };
    const std::string resp = postInnerTube("browse", payload.dump(), "https://music.youtube.com", "", true, true);
    if (resp.empty()) {
      outErr = "Не удалось загрузить плейлисты YouTube Music";
      return false;
    }
    try {
      auto j = json::parse(resp);
      std::unordered_set<std::string> seen;
      std::function<void(const json&, int)> scan = [&](const json& node, int depth) {
        if (depth > 28) return;
        if (node.is_object()) {
          if (node.contains("musicTwoRowItemRenderer") && node["musicTwoRowItemRenderer"].is_object()) {
            const auto& item = node["musicTwoRowItemRenderer"];
            std::string bid = findBrowseId(item);
            if (!bid.empty() && bid != "FEmusic_liked_playlists" && bid.rfind("FE", 0) != 0 &&
                seen.insert(bid).second) {
              YtTrack pl;
              pl.id = bid;
              pl.isPlaylist = true;
              if (item.contains("title")) pl.title = extractTextNode(item["title"]);
              if (item.contains("subtitle")) pl.artist = extractTextNode(item["subtitle"]);
              if (item.contains("thumbnailRenderer") &&
                  item["thumbnailRenderer"].contains("musicThumbnailRenderer")) {
                const auto& th = item["thumbnailRenderer"]["musicThumbnailRenderer"];
                if (th.contains("thumbnail") && th["thumbnail"].contains("thumbnails") &&
                    th["thumbnail"]["thumbnails"].is_array() && !th["thumbnail"]["thumbnails"].empty()) {
                  pl.imageUrl = swui::upgradeThumbnailUrl(th["thumbnail"]["thumbnails"].back().value("url", ""));
                }
              }
              if (!pl.title.empty()) outPlaylists.push_back(std::move(pl));
            }
            return;
          }
          for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.key() == "trackingParams") continue;
            scan(it.value(), depth + 1);
          }
        } else if (node.is_array()) {
          for (const auto& el : node) scan(el, depth + 1);
        }
      };
      scan(j, 0);
    } catch (...) {
      outErr = "Ошибка разбора плейлистов YouTube Music";
      return false;
    }
    if (outPlaylists.empty()) outErr = "Плейлисты не найдены. Возможно, cookie устарел";
    return !outPlaylists.empty();
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) {
      outErr = "Токен Google OAuth истёк. Войдите снова";
      return false;
    }
    long code = 0;
    const std::string resp = httpGetWithBearer(
        "https://www.googleapis.com/youtube/v3/playlists?part=snippet,contentDetails&mine=true&maxResults=50",
        cur.accessToken, &code);
    if (resp.empty() || code < 200 || code >= 300) {
      outErr = "Ошибка API YouTube (HTTP " + std::to_string(code) + ")";
      return false;
    }
    try {
      auto j = json::parse(resp);
      if (j.contains("items") && j["items"].is_array()) {
        for (const auto& it : j["items"]) {
          std::string pid = it.value("id", "");
          if (pid.empty() || !it.contains("snippet")) continue;
          const auto& sn = it["snippet"];
          YtTrack pl;
          pl.id = "VL" + pid;
          pl.isPlaylist = true;
          pl.title = sn.value("title", "Плейлист без названия");
          int cnt = (it.contains("contentDetails") && it["contentDetails"].is_object())
              ? it["contentDetails"].value("itemCount", 0) : 0;
          pl.artist = cnt > 0 ? (std::to_string(cnt) + " тр.") : "Плейлист YouTube";
          if (sn.contains("thumbnails") && sn["thumbnails"].is_object()) {
            for (const char* k : {"high", "medium", "default"}) {
              if (sn["thumbnails"].contains(k) && sn["thumbnails"][k].contains("url")) {
                pl.imageUrl = swui::upgradeThumbnailUrl(sn["thumbnails"][k]["url"].get<std::string>());
                break;
              }
            }
          }
          outPlaylists.push_back(std::move(pl));
        }
      }
    } catch (...) {
      outErr = "Ошибка разбора плейлистов YouTube";
      return false;
    }
    if (outPlaylists.empty()) outErr = "В аккаунте YouTube нет плейлистов";
    return !outPlaylists.empty();
  }

  return false;
}

bool YtMusicClient::getLikedTracks(std::vector<YtTrack>& outTracks, std::string& outErr) {
  outTracks.clear();
  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) {
    outErr = "Сначала войдите в YouTube Music";
    return false;
  }

  if (cur.mode == YtAuthMode::Cookie) {
    std::string cont;
    getPlaylistTracks("VLLM", outTracks, cont, "");
    if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) return !outTracks.empty();
    if (!cont.empty() && outTracks.size() < 120) {
      std::vector<YtTrack> more;
      std::string cont2;
      if (getPlaylistTracks("VLLM", more, cont2, cont)) {
        for (auto& t : more) outTracks.push_back(std::move(t));
      }
    }
    if (outTracks.empty()) outErr = "Нет понравившихся треков. Проверьте срок действия cookie";
    return !outTracks.empty();
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) {
      outErr = "Токен Google OAuth истёк. Войдите снова";
      return false;
    }
    std::string pageToken;
    for (int page = 0; page < 2; ++page) {
      if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) break;
      std::string url = "https://www.googleapis.com/youtube/v3/videos?part=snippet,contentDetails&myRating=like&maxResults=50";
      if (!pageToken.empty()) url += "&pageToken=" + urlEncodeForm(pageToken);
      long code = 0;
      const std::string resp = httpGetWithBearer(url, cur.accessToken, &code);
      if (resp.empty() || code < 200 || code >= 300) {
        if (outTracks.empty()) outErr = "Не удалось загрузить понравившиеся треки (HTTP " + std::to_string(code) + ")";
        break;
      }
      try {
        auto j = json::parse(resp);
        if (j.contains("items") && j["items"].is_array()) {
          for (const auto& it : j["items"]) {
            std::string vid = it.value("id", "");
            if (vid.size() != 11 || !it.contains("snippet")) continue;
            const auto& sn = it["snippet"];
            YtTrack t;
            t.id = vid;
            t.title = sn.value("title", "");
            if (t.title.empty()) continue;
            t.artist = sn.value("channelTitle", "YouTube");
            if (t.artist.size() > 8 && t.artist.substr(t.artist.size() - 8) == " - Topic")
              t.artist.resize(t.artist.size() - 8);
            if (it.contains("contentDetails") && it["contentDetails"].is_object()) {
              std::string durStr;
              t.durationMs = parseIso8601DurationMs(it["contentDetails"].value("duration", ""), durStr);
              t.durationStr = durStr;
            }
            if (sn.contains("thumbnails") && sn["thumbnails"].is_object()) {
              for (const char* k : {"high", "medium", "default"}) {
                if (sn["thumbnails"].contains(k) && sn["thumbnails"][k].contains("url")) {
                  t.imageUrl = swui::upgradeThumbnailUrl(sn["thumbnails"][k]["url"].get<std::string>());
                  break;
                }
              }
            }
            if (t.imageUrl.empty()) t.imageUrl = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";
            outTracks.push_back(std::move(t));
          }
        }
        pageToken = j.value("nextPageToken", "");
        if (pageToken.empty()) break;
      } catch (...) {
        if (outTracks.empty()) outErr = "Ошибка разбора понравившихся треков";
        break;
      }
    }
    if (outTracks.empty() && outErr.empty()) outErr = "В аккаунте YouTube нет понравившихся треков";
    return !outTracks.empty();
  }

  return false;
}

// ═════════════════════════════════════════════════════════════════════════════
// TWO-WAY PLAYLIST & LIKES SYNC (COOKIE music.youtube.com + OAUTH youtube/v3)
// ═════════════════════════════════════════════════════════════════════════════

static std::string stripVlPrefix(const std::string& browseId) {
  if (browseId.rfind("VL", 0) == 0 && browseId.size() > 2) return browseId.substr(2);
  return browseId;
}

static bool isLikedBrowseId(const std::string& browseId) {
  return browseId == "VLLM" || browseId == "LM" || browseId == "LL" ||
         browseId == "VLLL" || browseId == "FEmusic_liked_videos";
}

bool YtMusicClient::setRemoteLikeStatus(const std::string& videoId, bool liked, std::string& outErr) {
  if (videoId.size() != 11) { outErr = "Неверный ID видео"; return false; }
  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) { outErr = "Вход не выполнен"; return false; }

  if (cur.mode == YtAuthMode::Cookie) {
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"target", {{"videoId", videoId}}}
    };
    const std::string ep = liked ? "like/like" : "like/removelike";
    const std::string resp = postInnerTube(ep, payload.dump(), "https://music.youtube.com", "", true, true);
    if (resp.empty()) { outErr = "Не удалось изменить отметку «Нравится» в YouTube Music"; return false; }
    return true;
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) { outErr = "Токен OAuth истёк"; return false; }
    const std::string url = "https://www.googleapis.com/youtube/v3/videos/rate?id=" +
                            urlEncodeForm(videoId) + "&rating=" + (liked ? "like" : "none");
    long code = 0;
    httpRequestWithBearer("POST", url, cur.accessToken, "", &code);
    if (code >= 200 && code < 300) return true;
    if (code == 403) outErr = "Выйдите и снова войдите по QR-коду для записи в YouTube";
    else outErr = "Ошибка синхронизации отметки YouTube (HTTP " + std::to_string(code) + ")";
    return false;
  }
  return false;
}

bool YtMusicClient::createRemotePlaylist(const std::string& title, std::string& outBrowseId, std::string& outErr) {
  outBrowseId.clear();
  if (title.empty()) { outErr = "Пустое название плейлиста"; return false; }
  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) { outErr = "Вход не выполнен"; return false; }

  if (cur.mode == YtAuthMode::Cookie) {
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"title", title},
        {"privacyStatus", "PRIVATE"}
    };
    const std::string resp = postInnerTube("playlist/create", payload.dump(),
                                           "https://music.youtube.com", "", true, true);
    if (resp.empty()) { outErr = "Не удалось создать плейлист YouTube Music"; return false; }
    try {
      auto j = json::parse(resp);
      std::string pid = j.value("playlistId", "");
      if (!pid.empty()) {
        outBrowseId = (pid.rfind("VL", 0) == 0) ? pid : ("VL" + pid);
        return true;
      }
    } catch (...) {}
    outErr = "YouTube Music не вернул ID плейлиста";
    return false;
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) { outErr = "Токен OAuth истёк"; return false; }
    json payload = {
        {"snippet", {{"title", title}, {"description", "Created on Chrysalis"}}},
        {"status", {{"privacyStatus", "private"}}}
    };
    long code = 0;
    const std::string resp = httpRequestWithBearer(
        "POST", "https://www.googleapis.com/youtube/v3/playlists?part=snippet,status",
        cur.accessToken, payload.dump(), &code);
    if (code >= 200 && code < 300 && !resp.empty()) {
      try {
        auto j = json::parse(resp);
        std::string pid = j.value("id", "");
        if (!pid.empty()) {
          outBrowseId = "VL" + pid;
          return true;
        }
      } catch (...) {}
    }
    if (code == 403) outErr = "Для синхронизации плейлистов выйдите и снова войдите по QR-коду";
    else outErr = "Не удалось создать плейлист YouTube (HTTP " + std::to_string(code) + ")";
    return false;
  }
  return false;
}

bool YtMusicClient::addTrackToRemotePlaylist(const std::string& browseId, const std::string& videoId, std::string& outErr) {
  if (browseId.empty() || videoId.size() != 11) { outErr = "Неверный ID плейлиста или трека"; return false; }
  if (isLikedBrowseId(browseId)) return setRemoteLikeStatus(videoId, true, outErr);

  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) { outErr = "Вход не выполнен"; return false; }
  const std::string pid = stripVlPrefix(browseId);

  if (cur.mode == YtAuthMode::Cookie) {
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"playlistId", pid},
        {"actions", json::array({
            {{"action", "ACTION_ADD_VIDEO"}, {"addedVideoId", videoId}}
        })}
    };
    const std::string resp = postInnerTube("browse/edit_playlist", payload.dump(),
                                           "https://music.youtube.com", "", true, true);
    if (!resp.empty() && resp.find("STATUS_FAILED") == std::string::npos) return true;
    outErr = "Не удалось добавить трек в плейлист YouTube Music";
    return false;
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) { outErr = "Токен OAuth истёк"; return false; }
    json payload = {
        {"snippet", {
            {"playlistId", pid},
            {"resourceId", {{"kind", "youtube#video"}, {"videoId", videoId}}}
        }}
    };
    long code = 0;
    httpRequestWithBearer("POST", "https://www.googleapis.com/youtube/v3/playlistItems?part=snippet",
                          cur.accessToken, payload.dump(), &code);
    if (code >= 200 && code < 300) return true;
    if (code == 403) outErr = "Для синхронизации плейлистов выйдите и снова войдите по QR-коду";
    else outErr = "Не удалось добавить трек в плейлист YouTube (HTTP " + std::to_string(code) + ")";
    return false;
  }
  return false;
}

bool YtMusicClient::removeTrackFromRemotePlaylist(const std::string& browseId, const std::string& videoId, std::string& outErr) {
  if (browseId.empty() || videoId.size() != 11) { outErr = "Неверный ID плейлиста или трека"; return false; }
  if (isLikedBrowseId(browseId)) return setRemoteLikeStatus(videoId, false, outErr);

  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) { outErr = "Вход не выполнен"; return false; }
  const std::string pid = stripVlPrefix(browseId);

  if (cur.mode == YtAuthMode::Cookie) {
    // Look up playlistSetVideoId for this videoId (paginate past 100 tracks via continuation tokens!)
    std::string setVideoId;
    std::string contToken;
    for (int page = 0; page < 5 && setVideoId.empty(); ++page) {
      if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) {
        outErr = "Отменено";
        return false;
      }
      json browsePayload = {
          {"context", {{"client", {
              {"clientName", "WEB_REMIX"},
              {"clientVersion", "1.20240101.01.00"},
              {"hl", "en"},
              {"gl", "US"}
          }}}}
      };
      std::string endpoint = "browse";
      if (page == 0) {
        browsePayload["browseId"] = "VL" + pid;
      } else {
        // M-14: Align continuation handling with getPlaylistTracks() (ctoken + continuation + type=next + body continuation).
        const std::string enc = urlEncodeForm(contToken);
        endpoint = "browse?ctoken=" + enc + "&continuation=" + enc + "&type=next";
        browsePayload["continuation"] = contToken;
      }
      const std::string bResp = postInnerTube(endpoint, browsePayload.dump(),
                                              "https://music.youtube.com", "", true, true);
      if (bResp.empty()) break;
      std::string nextCont;
      try {
        auto bj = json::parse(bResp);
        // M-14: Cap findSetId recursion depth at 28.
        std::function<void(const json&, int)> findSetId = [&](const json& node, int depth) {
          if (depth > 28 || !setVideoId.empty()) return;
          if (node.is_object()) {
            if (node.contains("playlistItemData") && node["playlistItemData"].is_object()) {
              const auto& pd = node["playlistItemData"];
              if (pd.value("videoId", "") == videoId && pd.contains("playlistSetVideoId") &&
                  pd["playlistSetVideoId"].is_string()) {
                setVideoId = pd["playlistSetVideoId"].get<std::string>();
                return;
              }
            }
            if (nextCont.empty()) {
              if (node.contains("nextContinuationData") && node["nextContinuationData"].is_object()) {
                nextCont = node["nextContinuationData"].value("continuation", "");
              } else if (node.contains("continuationCommand") && node["continuationCommand"].is_object()) {
                nextCont = node["continuationCommand"].value("token", "");
              }
            }
            for (auto it = node.begin(); it != node.end(); ++it) {
              if (it.key() == "trackingParams") continue;
              findSetId(it.value(), depth + 1);
            }
          } else if (node.is_array()) {
            for (const auto& el : node) findSetId(el, depth + 1);
          }
        };
        findSetId(bj, 0);
      } catch (...) { break; }
      if (!setVideoId.empty() || nextCont.empty() || nextCont == contToken) break;
      contToken = std::move(nextCont);
    }
    if (switube::native::cancel && switube::native::cancel->load(std::memory_order_relaxed)) {
      outErr = "Отменено";
      return false;
    }
    if (setVideoId.empty()) { outErr = "Трек не найден в плейлисте YouTube Music"; return false; }

    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"playlistId", pid},
        {"actions", json::array({
            {{"action", "ACTION_REMOVE_VIDEO"}, {"removedVideoId", videoId}, {"setVideoId", setVideoId}}
        })}
    };
    const std::string resp = postInnerTube("browse/edit_playlist", payload.dump(),
                                           "https://music.youtube.com", "", true, true);
    if (!resp.empty() && resp.find("STATUS_FAILED") == std::string::npos) return true;
    outErr = "Не удалось убрать трек из плейлиста YouTube Music";
    return false;
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) { outErr = "Токен OAuth истёк"; return false; }
    const std::string findUrl = "https://www.googleapis.com/youtube/v3/playlistItems?part=id&maxResults=5&playlistId=" +
                                urlEncodeForm(pid) + "&videoId=" + urlEncodeForm(videoId);
    long code = 0;
    const std::string findResp = httpGetWithBearer(findUrl, cur.accessToken, &code);
    std::string itemId;
    if (!findResp.empty()) {
      try {
        auto j = json::parse(findResp);
        if (j.contains("items") && j["items"].is_array() && !j["items"].empty()) {
          itemId = j["items"][0].value("id", "");
        }
      } catch (...) {}
    }
    if (itemId.empty()) { outErr = "Трек не найден в плейлисте YouTube"; return false; }
    long delCode = 0;
    httpRequestWithBearer("DELETE",
                          "https://www.googleapis.com/youtube/v3/playlistItems?id=" + urlEncodeForm(itemId),
                          cur.accessToken, "", &delCode);
    if (delCode >= 200 && delCode < 300) return true;
    if (delCode == 403) outErr = "Для синхронизации плейлистов выйдите и снова войдите по QR-коду";
    else outErr = "Не удалось удалить трек на YouTube (HTTP " + std::to_string(delCode) + ")";
    return false;
  }
  return false;
}

bool YtMusicClient::deleteRemotePlaylist(const std::string& browseId, std::string& outErr) {
  if (browseId.empty() || isLikedBrowseId(browseId)) return false;
  YtAuthConfig cur = auth();
  if (!cur.isSignedIn()) { outErr = "Вход не выполнен"; return false; }
  const std::string pid = stripVlPrefix(browseId);

  if (cur.mode == YtAuthMode::Cookie) {
    json payload = {
        {"context", {{"client", {
            {"clientName", "WEB_REMIX"},
            {"clientVersion", "1.20240101.01.00"},
            {"hl", "en"},
            {"gl", "US"}
        }}}},
        {"playlistId", pid}
    };
    const std::string resp = postInnerTube("playlist/delete", payload.dump(),
                                           "https://music.youtube.com", "", true, true);
    return !resp.empty();
  }

  if (cur.mode == YtAuthMode::OAuth) {
    if (!ensureOAuthFresh(cur)) { outErr = "Токен OAuth истёк"; return false; }
    long code = 0;
    httpRequestWithBearer("DELETE",
                          "https://www.googleapis.com/youtube/v3/playlists?id=" + urlEncodeForm(pid),
                          cur.accessToken, "", &code);
    if (code >= 200 && code < 300) return true;
    if (code == 403) outErr = "Для синхронизации плейлистов выйдите и снова войдите по QR-коду";
    else outErr = "Не удалось удалить плейлист YouTube (HTTP " + std::to_string(code) + ")";
    return false;
  }
  return false;
}

} // namespace switube
