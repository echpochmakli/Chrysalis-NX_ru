#include <switchu/tls_roots.hpp>
#include "net/http.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include <curl/curl.h>

#include "util/log.h"

namespace Http {
namespace {

std::atomic<bool> g_insecure{false};
std::atomic<bool> g_abort{false};
thread_local CURL* t_curl = nullptr;

struct Sink {
    std::string* body;
    size_t max;
    bool overflow = false;
    bool abortable = true;
    const std::atomic<bool>* stopFlag = nullptr;
};

struct ProgressCtx {
    bool abortable = true;
    const std::atomic<bool>* stopFlag = nullptr;
};

bool ShouldAbort(bool abortable, const std::atomic<bool>* stopFlag) {
    return (abortable && g_abort.load(std::memory_order_relaxed)) ||
           (stopFlag && stopFlag->load(std::memory_order_relaxed));
}

size_t OnBody(char* ptr, size_t size, size_t nmemb, void* user) {
    Sink* s = static_cast<Sink*>(user);
    if (ShouldAbort(s->abortable, s->stopFlag)) return 0;
    size_t n = size * nmemb;
    if (s->body->size() + n > s->max) {
        s->overflow = true;
        return 0;
    }
    try { // an exception must never unwind through curl (it leaves the handle unusable)
        s->body->append(ptr, n);
    } catch (...) {
        s->overflow = true;
        return 0;
    }
    return n;
}

size_t OnHeader(char* buf, size_t size, size_t nitems, void* user) {
    size_t n = size * nitems;
    Response* r = static_cast<Response*>(user);
    static const char kRetry[] = "retry-after:";
    if (n > sizeof(kRetry) - 1 && strncasecmp(buf, kRetry, sizeof(kRetry) - 1) == 0) {
        r->retryAfter = atof(buf + sizeof(kRetry) - 1);
    }
    return n;
}

int OnProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* ctx = static_cast<const ProgressCtx*>(user);
    return (ctx && ShouldAbort(ctx->abortable, ctx->stopFlag)) ? 1 : 0;
}

}  // namespace

void AbortAll() { g_abort.store(true, std::memory_order_relaxed); }
void ResetAbort() { g_abort.store(false, std::memory_order_relaxed); }
bool IsAborted() { return g_abort.load(std::memory_order_relaxed); }

void GlobalInit() { curl_global_init(CURL_GLOBAL_DEFAULT); }
void GlobalCleanup() { curl_global_cleanup(); }
void SetInsecure(bool insecure) { g_insecure = insecure; }

void ThreadCleanup() {
    if (t_curl) {
        curl_easy_cleanup(t_curl);
        t_curl = nullptr;
    }
}

Response Perform(const Request& req) {
    Response res;
    if (ShouldAbort(req.abortable, req.stopFlag)) {
        res.error = "aborted";
        return res;
    }
    if (!t_curl) t_curl = curl_easy_init();
    CURL* c = t_curl;
    if (!c) {
        res.error = "Ошибка запуска curl";
        return res;
    }
    curl_easy_reset(c);

    Sink sink{&res.body, req.maxBytes, false, req.abortable, req.stopFlag};
    ProgressCtx prog{req.abortable, req.stopFlag};
    bool hasAuthHeader = false;
    struct curl_slist* hdrs = nullptr;
    for (const auto& h : req.headers) {
        if (h.size() >= 14 && strncasecmp(h.c_str(), "authorization:", 14) == 0) hasAuthHeader = true;
        hdrs = curl_slist_append(hdrs, h.c_str());
    }

    const bool isHttps = (req.url.size() >= 8 && strncasecmp(req.url.c_str(), "https://", 8) == 0);

    curl_easy_setopt(c, CURLOPT_URL, req.url.c_str());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    // Never forward Authorization across redirects on libcurl 7.69.1 (CVE-2022-27776).
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, hasAuthHeader ? 0L : 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
#if LIBCURL_VERSION_NUM >= 0x075500
    const char* allowedProtosStr = isHttps ? "https" : "http,https";
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, allowedProtosStr);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, allowedProtosStr);
#else
    const long allowedProtos = isHttps ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, allowedProtos);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, allowedProtos);
#endif
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, req.timeoutMs);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, OnBody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, OnHeader);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &res);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, (req.abortable || req.stopFlag) ? 0L : 1L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, OnProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &prog);
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    if (g_insecure) {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    if (req.method == "GET") {
        curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    } else {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, req.method.c_str());
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, req.body.c_str());
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)req.body.size());
        }
    }

    // A server the console's older store refuses: HomeNX's roots (switchu/tls_roots.hpp).
    CURLcode rc = switchu::tls::perform(
        c, req.url, switchu::tls::kHomeCerts, [&res]() { res.body.clear(); },
        [&]() { return ShouldAbort(req.abortable, req.stopFlag); });
    if (rc != CURLE_OK && !sink.overflow) {
        res.error = curl_easy_strerror(rc);
        LOG("http %s %s failed: %s", req.method.c_str(), req.url.c_str(), res.error.c_str());
    } else if (sink.overflow) {
        res.error = "Слишком большой ответ";
    }
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &res.status);
    if (hdrs) curl_slist_free_all(hdrs);
    return res;
}

}  // namespace Http
