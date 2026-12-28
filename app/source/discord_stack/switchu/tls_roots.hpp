#pragma once
#include <curl/curl.h>

#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>

// HomeNX's root certificates (CardsNX's certs/, from Mozilla's list), one per
// file because the console's TLS reads one CA from a file: Let's Encrypt (ISRG
// X1, X2) and Google Trust Services (Cloudflare's sites: nlib.cc, SteamGridDB,
// Discord). The console's own store is older and refuses some chains. perform()
// tries a refused host with each of them once (still verified), keeps the one
// that worked for that host, and only drops it on genuine certificate failures.
namespace switchu::tls {

// Bundled in Chrysalis-NX RomFS (.nro) or microSD assets (QLaunch ECS) so TLS verification works on any firmware.
#ifdef CHRYSALIS_QLAUNCH
inline constexpr const char* kHomeCerts = "sdmc:/switch/ChrysalisNX/assets/certs/";
#else
inline constexpr const char* kHomeCerts = "romfs:/certs/";
#endif
inline constexpr const char* kLegacyHomeCerts = "";
inline constexpr const char* kRootFiles[] = {"gts-root-r4.pem",        "gts-root-r1.pem",      "isrg-root-x1.pem",
                                             "isrg-root-x2.pem",       "gts-root-r3.pem",      "globalsign-root-r3.pem",
                                             "sectigo-root-e46.pem",   "usertrust-ecc-ca.pem"};

// Genuine certificate verification failures (excludes transient handshake errors like CURLE_SSL_CONNECT_ERROR).
inline bool isStrictCertError(CURLcode rc) {
    return rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_ISSUER_ERROR
        || rc == CURLE_SSL_INVALIDCERTSTATUS || rc == CURLE_SSL_CACERT_BADFILE;
}

inline bool certRefused(CURLcode rc) {
    return isStrictCertError(rc) || rc == CURLE_SSL_CONNECT_ERROR;
}

inline std::string hostOf(const std::string& url) {
    size_t at = url.find("://");
    at = at == std::string::npos ? 0 : at + 3;
    const size_t end = url.find_first_of(":/?#", at);
    std::string h = url.substr(at, end == std::string::npos ? std::string::npos : end - at);
    for (char& ch : h) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return h;
}

struct Host {
    std::string file;     // the root that works for it ("": the console's store)
    bool tried = false;   // all roots failed with genuine cert errors this session
    bool probing = false; // a thread is actively probing roots for this host
};

// Immortal heap singletons: abandoned network threads at exit must never hit static destructors (C-01).
inline std::mutex& hostsMutex() {
    static std::mutex& mu = *new std::mutex;
    return mu;
}
inline std::condition_variable& hostsCv() {
    static std::condition_variable& cv = *new std::condition_variable;
    return cv;
}
inline std::map<std::string, Host>& hosts() {
    static auto& h = *new std::map<std::string, Host>;
    return h;
}

inline bool exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

// A host known to need one of them (GameTDB: Let's Encrypt), straight away.
inline void preferRoot(const std::string& url, const char* file) {
    std::lock_guard<std::mutex> lk(hostsMutex());
    Host& h = hosts()[hostOf(url)];
    if (h.file.empty() && !h.tried) h.file = file;
}

// curl_easy_perform, with the roots for a host the console's store refuses.
// `again` empties what a failed try wrote, before the next one.
inline CURLcode perform(CURL* c, const std::string& url, const std::string& certDir,
                        const std::function<void()>& again = nullptr,
                        const std::function<bool()>& shouldAbort = nullptr) {
    if (shouldAbort && shouldAbort()) return CURLE_ABORTED_BY_CALLBACK;
    const std::string host = hostOf(url);

    auto resolveFile = [&](const std::string& file) -> std::string {
        if (file.empty()) return {};
        std::string primary = certDir + file;
        if (exists(primary)) return primary;
        if (kLegacyHomeCerts[0] != '\0') {
            std::string legacy = std::string(kLegacyHomeCerts) + file;
            if (exists(legacy)) return legacy;
        }
        return {};
    };
    auto use = [&](const std::string& file) {
        if (file.empty()) {
            curl_easy_setopt(c, CURLOPT_CAINFO, static_cast<const char*>(nullptr));
        } else {
            const std::string full = resolveFile(file);
            curl_easy_setopt(c, CURLOPT_CAINFO, full.empty() ? static_cast<const char*>(nullptr) : full.c_str());
        }
    };
    auto waitProbeLocked = [&](std::unique_lock<std::mutex>& lk) -> bool {
        while (hosts()[host].probing) {
            if (shouldAbort && shouldAbort()) return false;
            hostsCv().wait_for(lk, std::chrono::milliseconds(50), [&]() {
                return !hosts()[host].probing || (shouldAbort && shouldAbort());
            });
            if (shouldAbort && shouldAbort()) return false;
        }
        return true;
    };

    std::string known;
    {
        std::unique_lock<std::mutex> lk(hostsMutex());
        if (!waitProbeLocked(lk)) return CURLE_ABORTED_BY_CALLBACK;
        known = hosts()[host].file;
    }

    // Always set/clear CURLOPT_CAINFO so reused CURL* handles never inherit a prior host's CA file.
    use(known);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_OK) return rc;
    if (rc == CURLE_ABORTED_BY_CALLBACK || (shouldAbort && shouldAbort())) {
        use({});
        return CURLE_ABORTED_BY_CALLBACK;
    }
    if (!certRefused(rc)) return rc;

    // Never poison a known-working cached root on transient CURLE_SSL_CONNECT_ERROR (Wi-Fi blip / wake).
    if (!known.empty() && !isStrictCertError(rc)) {
        return rc;
    }

    // Serialize per-host root probing so concurrent threads don't stampede or skip probing.
    std::string peerDiscovered;
    {
        std::unique_lock<std::mutex> lk(hostsMutex());
        if (!waitProbeLocked(lk)) {
            use({});
            return CURLE_ABORTED_BY_CALLBACK;
        }
        Host& h = hosts()[host];
        // If another thread probed while we were busy and found a working root, reuse it directly.
        if (!h.file.empty() && h.file != known) {
            peerDiscovered = h.file;
        } else {
            if (!known.empty() && isStrictCertError(rc) && h.file == known) {
                h.file.clear();
                h.tried = false; // genuine cert failure on known root: re-enable full root probe
            }
            if (h.tried) {
                lk.unlock();
                use({});
                return rc;
            }
            h.probing = true;
        }
    }

    if (!peerDiscovered.empty()) {
        if (shouldAbort && shouldAbort()) {
            use({});
            return CURLE_ABORTED_BY_CALLBACK;
        }
        use(peerDiscovered);
        if (again) again();
        rc = curl_easy_perform(c);
        if (rc != CURLE_OK) use({});
        return rc;
    }

    struct ProbeGuard {
        const std::string& host;
        ~ProbeGuard() {
            {
                std::lock_guard<std::mutex> lk(hostsMutex());
                hosts()[host].probing = false;
            }
            hostsCv().notify_all();
        }
    } probeGuard{host};

    bool allStrictCert = isStrictCertError(rc);
    bool aborted = false;
    bool sawNonCert = false;

    // If a previously cached root failed with a strict cert error, try the console's own store first.
    if (!known.empty()) {
        if (shouldAbort && shouldAbort()) {
            aborted = true;
        } else {
            use({});
            if (again) again();
            rc = curl_easy_perform(c);
            if (rc == CURLE_OK) {
                std::lock_guard<std::mutex> lk(hostsMutex());
                Host& h = hosts()[host];
                h.file.clear();
                h.tried = false;
                return rc;
            }
            if (rc == CURLE_ABORTED_BY_CALLBACK || (shouldAbort && shouldAbort())) {
                aborted = true;
            } else if (!certRefused(rc)) {
                sawNonCert = true;
            } else if (!isStrictCertError(rc)) {
                allStrictCert = false;
            }
        }
    }

    bool triedAnyRoot = false;
    if (!aborted && !sawNonCert) {
        for (const char* file : kRootFiles) {
            if (shouldAbort && shouldAbort()) {
                aborted = true;
                break;
            }
            if (known == file || resolveFile(file).empty()) continue;
            triedAnyRoot = true;
            use(file);
            if (again) again();
            rc = curl_easy_perform(c);
            if (rc == CURLE_OK) {
                std::lock_guard<std::mutex> lk(hostsMutex());
                Host& h = hosts()[host];
                h.file = file;
                h.tried = true;
                return rc;
            }
            if (rc == CURLE_ABORTED_BY_CALLBACK || (shouldAbort && shouldAbort())) {
                aborted = true;
                break;
            }
            if (!certRefused(rc)) {
                sawNonCert = true; // network/timeout error: never mark host.tried = true
                break;
            }
            if (!isStrictCertError(rc)) {
                allStrictCert = false;
            }
        }
    }

    // Only suppress future probes this session if every attempted root failed with a true cert error.
    if (!aborted && !sawNonCert && triedAnyRoot && allStrictCert) {
        std::lock_guard<std::mutex> lk(hostsMutex());
        hosts()[host].tried = true;
    }

    use({});
    return aborted ? CURLE_ABORTED_BY_CALLBACK : rc;
}

// The first failure per host, kept for the next bug report (a few lines at most).
inline void noteFailure(const std::string& url, CURLcode rc, const char* logPath) {
    static std::mutex& mu = *new std::mutex;
    static auto& noted = *new std::set<std::string>;
    const std::string key = hostOf(url) + "#" + std::to_string(static_cast<int>(rc));
    std::lock_guard<std::mutex> lk(mu);
    if (!noted.insert(key).second) return;
    if (std::FILE* f = std::fopen(logPath, "a")) {
        std::fprintf(f, "%s: curl error %d (%s)\n", hostOf(url).c_str(), static_cast<int>(rc), curl_easy_strerror(rc));
        std::fclose(f);
    }
}

} // namespace switchu::tls
