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

/// One object behind an http:// or https:// URL, read by HTTP range requests (libcurl). Opening it sends
/// a HEAD for the size; a read outside the buffered window sends one `Range: bytes=a-b` GET of at least
/// `read_ahead` bytes, so the consecutive small slices of an external blob cost one request per window.
/// Only http and https are followed, redirects included. Proxies and CA bundles come from the
/// usual environment variables (https_proxy, SSL_CERT_FILE, CURL_CA_BUNDLE);
/// NANO_LANCE_HTTP_USER_AGENT replaces the User-Agent. Not thread-safe: one per thread.
class HttpObject {
public:
    static std::unique_ptr<HttpObject> open(const std::string& url, std::string& error);

    std::uint64_t size() const noexcept { return size_; }
    /// Up to `n` bytes at `offset` (fewer only at the end of the object) into `dst`; `got` is how many.
    bool read_at(std::uint64_t offset, std::size_t n, std::uint8_t* dst, std::size_t& got, std::string& error);

private:
    bool fill(std::uint64_t offset, std::size_t n, std::string& error);

    std::string url_;
    std::uint64_t size_ = 0;
    std::vector<std::uint8_t> window_;
    std::uint64_t window_start_ = 0;
};

}  // namespace nano_lance::io
