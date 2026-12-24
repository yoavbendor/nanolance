// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nano_lance::io {

/// True for an http:// or https:// URI (the scheme compared without regard to case).
bool is_http_uri(const std::string& uri);

struct HttpResponse;  // one answer, defined in http_range.cpp

/// One object behind an http:// or https:// URL, read with HTTP range requests (libcurl).
///
/// - Opening sends one `Range: bytes=0-…` GET for the first 1 MiB, with no HEAD. The answer gives the size:
///   the total of a 206's Content-Range, or the body of a 200.
/// - A 206 is used only when its Content-Range is the range asked for. A 200 is the whole object (the
///   server ignored the range, whatever Accept-Ranges said), so the slice is cut out of it here.
/// - An object fetched whole is kept in a process-wide cache, shared by every thread, so many passages
///   of one page cost one download. NANO_LANCE_HTTP_CACHE_MB is its size, 64 by default; 0 turns it off.
///   Two threads opening the same URL wait for one download.
/// - A read of a larger object outside the buffered window fetches one window of at least 4 MiB.
/// - 429 and 503 answers are retried after Retry-After, or with a growing backoff when there is none.
///   NANO_LANCE_HTTP_RETRIES (5 by default) sets the number of retries.
/// - NANO_LANCE_HTTP_MAX_CONNECTIONS limits requests in flight across threads (4 by default).
/// - NANO_LANCE_HTTP_USER_AGENT replaces the User-Agent.
/// - An HTML answer for a URL whose path names another kind of file (.pdf, .png, ...) is refused: a login,
///   consent or error page sent with 200. NANO_LANCE_HTTP_ALLOW_HTML=1 reads it anyway.
/// - If the size changes between answers, the read fails instead of returning bytes of another version.
/// - Only http and https are followed, redirects included. Proxies and CA bundles come from the usual
///   environment variables (https_proxy, SSL_CERT_FILE, CURL_CA_BUNDLE).
///
/// One object is not thread-safe: use one per thread.
class HttpObject {
public:
    static std::unique_ptr<HttpObject> open(const std::string& url, std::string& error);

    std::uint64_t size() const noexcept { return size_; }
    /// Up to `n` bytes at `offset` (fewer only at the end of the object) into `dst`; `got` is how many.
    bool read_at(std::uint64_t offset, std::size_t n, std::uint8_t* dst, std::size_t& got, std::string& error);

private:
    bool fill(std::uint64_t offset, std::size_t n, std::string& error);
    bool accept(HttpResponse& response, std::uint64_t offset, std::string& error);
    bool accept_whole(HttpResponse& response, std::string& error);
    bool accept_range(HttpResponse& response, std::uint64_t offset, std::string& error);
    bool check_size(std::uint64_t total, std::string& error);

    std::string url_;
    std::uint64_t size_ = 0;
    bool size_known_ = false;
    std::shared_ptr<const std::vector<std::uint8_t>> window_;
    std::uint64_t window_start_ = 0;
};

}  // namespace nano_lance::io
