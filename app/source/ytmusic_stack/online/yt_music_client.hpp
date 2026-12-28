#pragma once
#include "../upstream/track.hpp"

#include <string>
#include <vector>
#include <optional>
#include <functional>
#include <cstdint>
#include <mutex>

namespace switube {

enum class YtAuthMode {
  None = 0,
  Cookie = 1,
  OAuth = 2
};

struct YtAuthConfig {
  YtAuthMode mode = YtAuthMode::None;
  // Method 1: Browser Cookie Auth (music.youtube.com WEB_REMIX + SAPISIDHASH)
  std::string cookie;
  std::string sapisid;      // __Secure-3PAPISID or SAPISID
  std::string sapisid1p;    // __Secure-1PAPISID (optional)
  std::string authUser = "0";
  // Method 2: Google OAuth 2.0 TV Device Flow (QR + google.com/device)
  std::string oauthClientId;
  std::string oauthClientSecret;
  std::string accessToken;
  std::string refreshToken;
  int64_t     expiresAt = 0; // Unix UTC seconds
  // Profile metadata
  std::string accountName;
  std::string accountHandle;
  std::string avatarUrl;

  bool isSignedIn() const {
    if (mode == YtAuthMode::Cookie) return !cookie.empty() && !sapisid.empty();
    if (mode == YtAuthMode::OAuth)  return !accessToken.empty() || !refreshToken.empty();
    return false;
  }
};

struct YtDeviceCodeInfo {
  std::string deviceCode;
  std::string userCode;
  std::string verificationUrl;
  int intervalSec = 5;
  int expiresInSec = 1800;
  std::string error;
};

enum class YtSearchFilter {
  All,
  Songs,
  Videos,
  Albums,
  Artists,
  Playlists
};

struct YtShelf {
  std::string title;
  std::vector<YtTrack> tracks;
};

struct YtArtistPage {
  std::string id;
  std::string name;
  std::string description;
  std::string thumbnailUrl;
  std::string subscriberCount;
  std::string allSongsBrowseId;
  std::vector<YtTrack> topSongs;
  std::vector<YtShelf> sections; // Álbumes, Singles & EPs, Vídeos, Directo, Destacado en, Listas, Similares
};

struct AudioStreamUrl {
  std::string url;
  std::string mimeType;   // ej. "audio/webm; codecs=\"opus\""
  std::string codec;      // "opus" o "aac"
  int bitrate = 0;        // ej. 160000
  uint32_t approxDurationMs = 0;
  uint64_t contentLength = 0;
  bool isDirect = true;
};

class YtMusicClient {
 public:
  YtMusicClient();
  ~YtMusicClient();

  bool init();

  // 1. Resuelve la URL directa de audio Opus/AAC
  bool resolveAudioStream(const std::string& videoId, AudioStreamUrl& outStream);

  // 2. Búsqueda de pistas en YouTube Music con filtros y paginación
  bool searchTracks(const std::string& query,
                    YtSearchFilter filter,
                    std::vector<YtTrack>& outTracks,
                    std::string& outContinuationToken,
                    const std::string& continuationToken = "",
                    size_t limit = 25);

  bool searchTracks(const std::string& query, std::vector<YtTrack>& outTracks, size_t limit = 25) {
    std::string dummyToken;
    return searchTracks(query, YtSearchFilter::All, outTracks, dummyToken, "", limit);
  }

  // 3. Home Feed (Recomendaciones, temas populares) con paginación
  bool getHomeFeed(std::vector<YtShelf>& outShelves,
                   std::string& outContinuationToken,
                   const std::string& continuationToken = "");

  bool getHomeFeed(std::vector<YtShelf>& outShelves) {
    std::string dummyToken;
    return getHomeFeed(outShelves, dummyToken, "");
  }

  // 4. Obtener pistas dentro de una playlist o álbum (browseId) con paginación
  bool getPlaylistTracks(const std::string& browseId,
                         std::vector<YtTrack>& outTracks,
                         std::string& outContinuationToken,
                         const std::string& continuationToken = "");

  bool getPlaylistTracks(const std::string& browseId, std::vector<YtTrack>& outTracks) {
    std::string dummyToken;
    return getPlaylistTracks(browseId, outTracks, dummyToken, "");
  }

  // 5. Obtener página completa de artista (Canciones principales, álbumes, singles, vídeos, directo, listas, similares)
  bool getArtistPage(const std::string& artistBrowseId, YtArtistPage& outPage);

  // 6. Account Authentication (Browser Cookie + Google TV OAuth Device Code)
  void setAuth(const YtAuthConfig& auth);
  YtAuthConfig auth() const;
  void setTokenRefreshCallback(std::function<void(const YtAuthConfig&)> cb);

  static std::string extractCookieValue(const std::string& cookieStr, const std::string& name);
  static bool parseRawCookieOrHeaders(const std::string& raw, YtAuthConfig& outAuth, std::string& outErr);
  static std::string extractPlaylistIdFromInput(const std::string& input);

  bool verifyAndFetchAccountInfo(YtAuthConfig& inOutAuth, std::string& outErr);
  bool requestDeviceCode(const std::string& clientId, const std::string& clientSecret,
                         YtDeviceCodeInfo& outInfo);
  // Returns: 1 = authorized, 0 = authorization_pending, 2 = slow_down, -1 = error/denied/expired
  int  pollDeviceToken(const std::string& clientId, const std::string& clientSecret,
                       const std::string& deviceCode, YtAuthConfig& outAuth, std::string& outErr);
  bool ensureOAuthFresh(YtAuthConfig& inOutAuth);

  // Authenticated Account Library endpoints (Read + Two-Way Write Sync!)
  bool getAccountPlaylists(std::vector<YtTrack>& outPlaylists, std::string& outErr);
  bool getLikedTracks(std::vector<YtTrack>& outTracks, std::string& outErr);
  bool createRemotePlaylist(const std::string& title, std::string& outBrowseId, std::string& outErr);
  bool addTrackToRemotePlaylist(const std::string& browseId, const std::string& videoId, std::string& outErr);
  bool removeTrackFromRemotePlaylist(const std::string& browseId, const std::string& videoId, std::string& outErr);
  bool deleteRemotePlaylist(const std::string& browseId, std::string& outErr);
  bool setRemoteLikeStatus(const std::string& videoId, bool liked, std::string& outErr);

 private:
  mutable std::mutex authMutex_;
  YtAuthConfig auth_;
  std::function<void(const YtAuthConfig&)> refreshCb_;
  std::string visitorData_;
  std::string getVisitorData() const {
    std::lock_guard<std::mutex> lk(authMutex_);
    return visitorData_;
  }
  void setVisitorData(std::string v) {
    std::lock_guard<std::mutex> lk(authMutex_);
    visitorData_ = std::move(v);
  }
  void clearVisitorData() {
    std::lock_guard<std::mutex> lk(authMutex_);
    visitorData_.clear();
  }
  void ensureVisitorData();

  std::string httpGetWithBearer(const std::string& url, const std::string& bearer, long* outHttpCode = nullptr);
  std::string httpRequestWithBearer(const std::string& method, const std::string& url,
                                    const std::string& bearer, const std::string& jsonBody = "",
                                    long* outHttpCode = nullptr);
  std::string httpPostForm(const std::string& url, const std::string& formBody, long* outHttpCode = nullptr);
  bool fetchOAuthPlaylistTracks(const std::string& playlistId, std::vector<YtTrack>& outTracks);

  std::string postInnerTube(const std::string& endpoint, const std::string& jsonBody,
                           const std::string& baseHost = "https://music.youtube.com",
                           const std::string& userAgentOverride = "",
                           bool sendOrigin = true,
                           bool attachAuth = true);
};

} // namespace switube
