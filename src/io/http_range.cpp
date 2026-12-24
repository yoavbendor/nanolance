// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "io/http_range.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>

// External blobs (blob v2 kind 3) whose URI is http:// or https://. Lance resolves such a URI through its
// object store; this is the same read done with libcurl, which the S3 reader already links.

namespace nano_lance::io {

namespace {

constexpr std::size_t kReadAheadBytes = 4U * 1024U * 1024U;
constexpr long kConnectTimeoutSeconds = 30;
constexpr long kLowSpeedSeconds = 60;  // abort a transfer that stays under 1 byte/s this long

void ensure_curl_init() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct EasyHandle {
    CURL* h = curl_easy_init();
    curl_slist* headers = nullptr;
    ~EasyHandle() {
        curl_slist_free_all(headers);
        if (h != nullptr) {
            curl_easy_cleanup(h);
        }
    }
};

// libcurl reads the proxy variables itself but not the CA-bundle ones, which curl(1) and the S3 reader honour.
void apply_ca_bundle(CURL* h) {
    for (const char* var : {"CURL_CA_BUNDLE", "SSL_CERT_FILE"}) {
        const char* value = std::getenv(var);
        if (value != nullptr && value[0] != '\0') {
            curl_easy_setopt(h, CURLOPT_CAINFO, value);
            break;
        }
    }
    const char* dir = std::getenv("SSL_CERT_DIR");
    if (dir != nullptr && dir[0] != '\0') {
        curl_easy_setopt(h, CURLOPT_CAPATH, dir);
    }
}

void apply_common(CURL* h, const std::string& url) {
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 10L);
    // The URI comes out of the file being read: never let it, or a redirect, reach file:// or another protocol.
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    // Some servers (Wikimedia among them) throttle clients with no descriptive User-Agent; it can be replaced.
    const char* agent = std::getenv("NANO_LANCE_HTTP_USER_AGENT");
    curl_easy_setopt(h, CURLOPT_USERAGENT, agent != nullptr && agent[0] != '\0' ? agent : "nanolance-blob-reader/1.0 (libcurl)");
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, kLowSpeedSeconds);
    apply_ca_bundle(h);
}

std::string transfer_error(CURLcode rc, const char* detail) {
    return std::string("HTTP request failed: ") + (detail[0] != '\0' ? detail : curl_easy_strerror(rc));
}

struct Body {
    std::vector<std::uint8_t>* out;
    std::size_t limit;
};

std::size_t write_body(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* body = static_cast<Body*>(userdata);
    const std::size_t n = size * nmemb;
    if (body->out->size() + n > body->limit) {
        return 0;  // more than was asked for (a server that ignored the range): stop the transfer
    }
    body->out->insert(body->out->end(), ptr, ptr + n);
    return n;
}

}  // namespace

bool is_http_uri(const std::string& uri) {
    auto starts = [&uri](const char* prefix) {
        const std::size_t n = std::strlen(prefix);
        return uri.size() >= n && std::equal(prefix, prefix + n, uri.begin(), [](char a, char b) {
                   return a == std::tolower(static_cast<unsigned char>(b));
               });
    };
    return starts("http://") || starts("https://");
}

std::unique_ptr<HttpObject> HttpObject::open(const std::string& url, std::string& error) {
    ensure_curl_init();
    EasyHandle e;
    if (e.h == nullptr) {
        error = "cannot start an HTTP request";
        return nullptr;
    }
    char detail[CURL_ERROR_SIZE] = {0};
    apply_common(e.h, url);
    curl_easy_setopt(e.h, CURLOPT_ERRORBUFFER, detail);
    curl_easy_setopt(e.h, CURLOPT_NOBODY, 1L);
    const CURLcode rc = curl_easy_perform(e.h);
    if (rc != CURLE_OK) {
        error = transfer_error(rc, detail);
        return nullptr;
    }
    long status = 0;
    curl_off_t length = -1;
    curl_easy_getinfo(e.h, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(e.h, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    if (status < 200 || status >= 300) {
        error = "HTTP " + std::to_string(status) + " for " + url;
        return nullptr;
    }
    if (length < 0) {
        error = "the server gave no Content-Length for " + url;
        return nullptr;
    }
    auto object = std::unique_ptr<HttpObject>(new HttpObject());
    object->url_ = url;
    object->size_ = static_cast<std::uint64_t>(length);
    return object;
}

bool HttpObject::fill(const std::uint64_t offset, const std::size_t n, std::string& error) {
    window_.clear();
    window_start_ = offset;
    const std::uint64_t want = std::min<std::uint64_t>(std::max(n, kReadAheadBytes), size_ - offset);
    EasyHandle e;
    if (e.h == nullptr) {
        error = "cannot start an HTTP request";
        return false;
    }
    char detail[CURL_ERROR_SIZE] = {0};
    const std::string range = std::to_string(offset) + "-" + std::to_string(offset + want - 1U);
    Body body{&window_, static_cast<std::size_t>(want)};
    apply_common(e.h, url_);
    curl_easy_setopt(e.h, CURLOPT_ERRORBUFFER, detail);
    curl_easy_setopt(e.h, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(e.h, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(e.h, CURLOPT_WRITEDATA, &body);
    const CURLcode rc = curl_easy_perform(e.h);
    long status = 0;
    curl_easy_getinfo(e.h, CURLINFO_RESPONSE_CODE, &status);
    if (rc == CURLE_WRITE_ERROR || (rc == CURLE_OK && status == 200 && want != size_)) {
        error = "the server does not answer range requests for " + url_;
    } else if (rc != CURLE_OK) {
        error = transfer_error(rc, detail);
    } else if (status != 206 && status != 200) {
        error = "HTTP " + std::to_string(status) + " for " + url_;
    } else if (window_.size() != want) {
        error = "short HTTP read: " + std::to_string(window_.size()) + " of " + std::to_string(want) + " bytes";
    } else {
        return true;
    }
    window_.clear();
    return false;
}

bool HttpObject::read_at(const std::uint64_t offset, const std::size_t n, std::uint8_t* dst, std::size_t& got,
                         std::string& error) {
    got = 0;
    if (offset >= size_ || n == 0U) {
        return true;
    }
    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(n, size_ - offset));
    const bool inside = offset >= window_start_ && offset - window_start_ + take <= window_.size();
    if (!inside && !fill(offset, take, error)) {
        return false;
    }
    std::memcpy(dst, window_.data() + (offset - window_start_), take);
    got = take;
    return true;
}

}  // namespace nano_lance::io
