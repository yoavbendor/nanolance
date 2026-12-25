// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "nanolance/work_stats.hpp"
#include "base/utf8_path.hpp"
#include "io/external_blob.hpp"
#ifdef NANO_LANCE_READER_HAS_HTTP
#include "nanos3reader/http_range.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <list>
#include <memory>
#include <string>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#ifdef NANO_LANCE_READER_HAS_S3
#ifdef NANO_LANCE_S3_AWS_SDK
#include <s3_aws_sdk_stream.h>
using NanoLanceS3Factory = AwsSdkStreamFactory;
#else
#include "nanos3reader/s3_reader.h"
using NanoLanceS3Factory = nanos3reader::S3MinStreamFactory;
#endif
#endif

// The on-disk LRU block cache lives in nanos3reader and is only reachable through its provider (not the
// AWS-SDK seam) and only once that reader is new enough to expose configure_disk_cache (added in 0.2.0).
// Gate on the version it now publishes so an older or SDK build still compiles — nano_lance_block_cache_*
// then degrade to a non-fatal "unsupported" instead of failing to link.
#if defined(NANO_LANCE_READER_HAS_S3) && !defined(NANO_LANCE_S3_AWS_SDK) && \
    defined(NANOS3READER_VERSION) && NANOS3READER_VERSION >= 200
#define NANO_LANCE_HAS_BLOCK_CACHE 1
#endif

// External-blob fetch. The workload reads millions of small ranged slices out of each external object
// (one pcapng/hour), often several times (L1/L2/L3 augmentation passes), so reopening the object per
// fetch is fatal: for file:// it is an open()/close() per row; for s3:// it was a fresh S3 GET per row,
// each pulling a 32 MiB read-ahead that was then discarded. Instead we keep a small per-thread LRU of
// OPEN handles keyed by URI and reuse them: file:// seeks within one fd, and s3:// reuses one seekable
// stream so its read-ahead buffer serves the consecutive slices (≈1 GET per buffer, not per row). The
// cache is thread_local, so parallel bulk fetch needs no locking and each thread keeps its own position.

namespace {

// "file:///C:/x" -> "C:/x" (drop the slash before a Windows drive letter); "file:///path" -> "/path".
std::string file_uri_to_path(const std::string& suri) {
    std::string path = suri.substr(7);  // strip "file://"
    if (path.size() >= 3 && path[0] == '/' &&
        ((path[1] >= 'A' && path[1] <= 'Z') || (path[1] >= 'a' && path[1] <= 'z')) && path[2] == ':') {
        path.erase(0, 1);
    }
    return path;
}

// Validate a file:// blob path before opening it. The (uri, position, size) triple is attacker-controlled
// (it comes out of the untrusted file), so a hostile file must not be able to steer the fetch to an
// arbitrary path. Two defenses, neither of which affects the normal absolute-path workload:
//   * always reject any ".." component — canonical URIs never contain one, and it's the classic escape;
//   * an OPTIONAL jail: when NANO_LANCE_BLOB_BASE_DIR is set, confine every fetch under that directory.
// Returns false and fills `reason` when the path is rejected.
bool file_blob_path_allowed(const std::string& path, std::string& reason) {
    const std::filesystem::path fs_path = nano_lance::utf8::from_utf8(path);
    for (const auto& part : fs_path) {
        if (part == "..") {
            reason = "file:// blob path contains a '..' traversal component";
            return false;
        }
    }
    const char* base_env = std::getenv("NANO_LANCE_BLOB_BASE_DIR");
    if (base_env != nullptr && base_env[0] != '\0') {
        const std::filesystem::path base = std::filesystem::path(base_env).lexically_normal();
        const std::filesystem::path norm = fs_path.lexically_normal();
        const std::filesystem::path rel = norm.lexically_relative(base);
        if (rel.empty() || *rel.begin() == "..") {
            reason = "file:// blob path is outside NANO_LANCE_BLOB_BASE_DIR";
            return false;
        }
    }
    return true;
}

#ifdef NANO_LANCE_READER_HAS_S3
// Process-lifetime S3 stream factory. Intentionally leaked (never destroyed) so cached S3 streams can
// always destruct without an SDK-shutdown ordering hazard at program exit; the OS reclaims at exit.
NanoLanceS3Factory& s3_factory() {
    static NanoLanceS3Factory* factory = new NanoLanceS3Factory();
    return *factory;
}
constexpr std::size_t kS3ReadAheadBytes = 32U * 1024U * 1024U;
#endif

// What a local file is, to see that the one a handle has open is still the one at its path: a file
// replaced (written elsewhere and renamed over it, as editors and atomic writers do) or rewritten has
// another inode, size or modification time, and its handle is reopened.
struct FileStamp {
    std::uintmax_t size = 0;
    std::filesystem::file_time_type modified{};
    unsigned long long device = 0;
    unsigned long long inode = 0;
    bool operator==(const FileStamp& o) const {
        return size == o.size && modified == o.modified && device == o.device && inode == o.inode;
    }
};

bool stamp_file(const std::string& path, FileStamp& out) {
    const std::filesystem::path fs_path = nano_lance::utf8::from_utf8(path);
    std::error_code ec;
    out.size = std::filesystem::file_size(fs_path, ec);
    if (ec) {
        return false;
    }
    out.modified = std::filesystem::last_write_time(fs_path, ec);
    if (ec) {
        return false;
    }
#ifndef _WIN32
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    out.device = static_cast<unsigned long long>(st.st_dev);
    out.inode = static_cast<unsigned long long>(st.st_ino);
#endif
    return true;
}

// One open object handle: a file stream, a (seekable, range-GET-backed) S3 stream, or an http(s) object.
struct BlobHandle {
    bool is_s3 = false;
    std::ifstream file;
    FileStamp stamp;  // file:// only: the file as it was when opened
    std::unique_ptr<std::istream> s3stream;
#ifdef NANO_LANCE_READER_HAS_HTTP
    std::unique_ptr<nanos3reader::HttpRangeSource> http;
#endif
    std::istream* stream() noexcept { return is_s3 ? s3stream.get() : static_cast<std::istream*>(&file); }
};

// Per-thread LRU keyed by URI. Small cap: the access pattern is "drain one object's slices, then the
// next", so even a few entries cover light interleaving across augmentation passes.
constexpr std::size_t kMaxHandles = 8;
thread_local std::list<std::pair<std::string, std::unique_ptr<BlobHandle>>> g_handles;

BlobHandle* find_handle(const std::string& uri) {
    for (auto it = g_handles.begin(); it != g_handles.end(); ++it) {
        if (it->first == uri) {
            g_handles.splice(g_handles.begin(), g_handles, it);  // promote to most-recently-used
            return g_handles.front().second.get();
        }
    }
    return nullptr;
}

void drop_front_handle() {
    if (!g_handles.empty()) {
        g_handles.pop_front();
    }
}

enum class Scheme { File, S3, Http, Unsupported };

Scheme scheme_of(const std::string& suri) {
    if (suri.rfind("file://", 0) == 0) {
        return Scheme::File;
    }
#ifdef NANO_LANCE_READER_HAS_S3
    if (suri.rfind("s3://", 0) == 0) {
        return Scheme::S3;
    }
#endif
#ifdef NANO_LANCE_READER_HAS_HTTP
    if (nanos3reader::is_http_uri(suri)) {
        return Scheme::Http;
    }
#endif
    return Scheme::Unsupported;
}

std::string unsupported_scheme_text() {
    return "unsupported URI scheme (expected file://"
#ifdef NANO_LANCE_READER_HAS_S3
           ", s3://"
#endif
#ifdef NANO_LANCE_READER_HAS_HTTP
           ", http:// or https://"
#else
           "; http:// and https:// need a build with nanos3reader: -DNANOLANCE_ENABLE_S3=ON"
#endif
           ")";
}

// Opens `suri` and puts it at the front of this thread's cache; nullptr and `error` when it cannot be opened.
BlobHandle* open_handle(const std::string& suri, Scheme scheme, std::string& error) {
    auto fresh = std::make_unique<BlobHandle>();
    if (scheme == Scheme::File) {
        const std::string path = file_uri_to_path(suri);
        if (!stamp_file(path, fresh->stamp)) {
            error = "failed to open file:// path";
            return nullptr;
        }
        fresh->file.open(path, std::ios::binary);
        if (!fresh->file) {
            error = "failed to open file:// path";
            return nullptr;
        }
    }
#ifdef NANO_LANCE_READER_HAS_S3
    if (scheme == Scheme::S3) {
        fresh->is_s3 = true;
        fresh->s3stream = s3_factory().open(suri, kS3ReadAheadBytes);
        if (!fresh->s3stream) {
            error = s3_factory().error().empty() ? "failed to open s3:// stream" : s3_factory().error();
            return nullptr;
        }
    }
#endif
#ifdef NANO_LANCE_READER_HAS_HTTP
    if (scheme == Scheme::Http && (fresh->http = nanos3reader::HttpRangeSource::open(suri, error)) == nullptr) {
        return nullptr;
    }
#endif
    g_handles.emplace_front(suri, std::move(fresh));
    if (g_handles.size() > kMaxHandles) {
        g_handles.pop_back();
    }
    return g_handles.front().second.get();
}

// Whether the file at a file:// handle's path is still the one it has open (one stat per read).
bool file_unchanged(const BlobHandle& handle, const std::string& suri) {
    FileStamp now;
    return stamp_file(file_uri_to_path(suri), now) && now == handle.stamp;
}

#ifdef NANO_LANCE_READER_HAS_HTTP
nano_lance::io::BlobStatus read_http(nanos3reader::HttpRangeSource& object, std::uint64_t position, std::uint64_t size,
                                     std::uint8_t* out_buf, std::size_t out_cap, std::size_t& bytes_read,
                                     std::string& error) {
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(size, out_cap));
    if (!object.read_some(position, want, out_buf, bytes_read, error)) {
        drop_front_handle();  // the next call reopens (and re-sizes) the object
        return nano_lance::io::BlobStatus::IoError;
    }
    nano_lance::work_stats::count_read(bytes_read);
    return nano_lance::io::BlobStatus::Ok;
}
#endif

}  // namespace

namespace nano_lance::io {

BlobStatus fetch_external_blob(const std::string& suri, std::uint64_t position, std::uint64_t size, std::uint8_t* out_buf,
                               std::size_t out_cap, std::size_t& bytes_read, std::string& error) {
    error.clear();
    bytes_read = 0U;
    if (suri.empty() || out_buf == nullptr || out_cap == 0U) {
        error = "invalid argument";
        return BlobStatus::InvalidArgument;
    }
    const Scheme scheme = scheme_of(suri);
    if (scheme == Scheme::Unsupported) {
        error = unsupported_scheme_text();
        return BlobStatus::IoError;
    }
    // A file:// path is checked on every read, not only when its handle opens: NANO_LANCE_BLOB_BASE_DIR may
    // have been set since (a cached handle must not read outside it).
    if (scheme == Scheme::File) {
        std::string reject_reason;
        if (!file_blob_path_allowed(file_uri_to_path(suri), reject_reason)) {
            error = reject_reason;
            return BlobStatus::InvalidArgument;
        }
    }
    BlobHandle* handle = find_handle(suri);
    if (handle != nullptr && scheme == Scheme::File && !file_unchanged(*handle, suri)) {
        drop_front_handle();  // the file at the path is not the one open: read the one there now
        handle = nullptr;
    }
    if (handle == nullptr && (handle = open_handle(suri, scheme, error)) == nullptr) {
        return BlobStatus::IoError;
    }
#ifdef NANO_LANCE_READER_HAS_HTTP
    if (handle->http) {
        return read_http(*handle->http, position, size, out_buf, out_cap, bytes_read, error);
    }
#endif
    std::istream* in = handle->stream();
    in->clear();  // a previous read may have set eof/fail; clear before repositioning
    in->seekg(static_cast<std::streamoff>(position), std::ios::beg);
    if (!*in) {
        const bool was_s3 = handle->is_s3;
        drop_front_handle();  // stale/unsuitable handle — evict so the next call reopens
#ifdef NANO_LANCE_READER_HAS_S3
        if (was_s3 && !s3_factory().error().empty()) {
            error = s3_factory().error();
        } else
#else
        (void)was_s3;
#endif
        error = "failed to seek external blob";
        return BlobStatus::IoError;
    }
    std::streamsize to_read = static_cast<std::streamsize>(out_cap);
    if (size != std::numeric_limits<uint64_t>::max()) {
        to_read = static_cast<std::streamsize>(std::min<uint64_t>(size, static_cast<uint64_t>(out_cap)));
    }
    in->read(reinterpret_cast<char*>(out_buf), to_read);
    bytes_read = static_cast<std::size_t>(std::max<std::streamsize>(0, in->gcount()));
    nano_lance::work_stats::count_read(bytes_read);
#ifdef NANO_LANCE_READER_HAS_S3
    // A range GET that failed mid-read (transport/HTTP error, not a clean EOF) leaves a thread error set.
    // Surface it instead of silently returning a short read.
    if (handle->is_s3 && !s3_factory().error().empty()) {
        drop_front_handle();
        error = s3_factory().error();
        return BlobStatus::IoError;
    }
#endif
    return BlobStatus::Ok;
}

BlobStatus external_blob_size(const std::string& suri, std::uint64_t& out_size, std::string& error) {
    error.clear();
    out_size = 0U;
    if (suri.empty()) {
        error = "invalid argument";
        return BlobStatus::InvalidArgument;
    }
    if (suri.rfind("file://", 0) == 0) {
        const std::string fpath = file_uri_to_path(suri);
        std::string reject_reason;
        if (!file_blob_path_allowed(fpath, reject_reason)) {
            error = reject_reason;
            return BlobStatus::InvalidArgument;
        }
        std::error_code ec;
        const auto size = std::filesystem::file_size(fpath, ec);
        if (ec) {
            error = "failed to stat file:// path";
            return BlobStatus::IoError;
        }
        out_size = static_cast<std::uint64_t>(size);
        return BlobStatus::Ok;
    }
#ifdef NANO_LANCE_READER_HAS_S3
    if (suri.rfind("s3://", 0) == 0) {
        auto stream = s3_factory().open(suri, kS3ReadAheadBytes);
        if (!stream) {
            error = s3_factory().error().empty() ? "failed to open s3:// stream" : s3_factory().error();
            return BlobStatus::IoError;
        }
        stream->seekg(0, std::ios::end);
        const auto end = stream->tellg();
        if (!*stream || end < 0) {
            error = "failed to size s3:// object";
            return BlobStatus::IoError;
        }
        out_size = static_cast<std::uint64_t>(end);
        return BlobStatus::Ok;
    }
#endif
#ifdef NANO_LANCE_READER_HAS_HTTP
    if (nanos3reader::is_http_uri(suri)) {
        const auto object = nanos3reader::HttpRangeSource::open(suri, error);
        if (!object) {
            return BlobStatus::IoError;
        }
        out_size = object->size();
        return BlobStatus::Ok;
    }
#endif
    error = "unsupported URI scheme";
    return BlobStatus::IoError;
}

BlobStatus configure_block_cache(const char* cache_dir, int max_blocks, std::string& error) {
    error.clear();
#ifdef NANO_LANCE_HAS_BLOCK_CACHE
    if (max_blocks > 0 && (cache_dir == nullptr || cache_dir[0] == '\0')) {
        error = "block cache: cache_dir is required when max_blocks > 0";
        return BlobStatus::InvalidArgument;
    }
    if (!nanos3reader::configure_disk_cache(cache_dir != nullptr ? cache_dir : "", max_blocks)) {
        error = "block cache: could not create cache directory";
        return BlobStatus::IoError;
    }
    error.clear();
    return BlobStatus::Ok;
#else
    (void)cache_dir;
    if (max_blocks > 0) {
        // Asked for, but this build can't honor it (no S3, the AWS-SDK seam, or nanos3reader < 0.2.0).
        // Report it as non-fatal so the caller can warn and keep streaming without a cache.
        error = "disk block cache unavailable in this build (needs the nanos3reader S3 provider >= 0.2.0)";
        return BlobStatus::Unsupported;
    }
    error.clear();
    return BlobStatus::Ok;  // disabling a cache that was never available is a no-op success
#endif
}

void block_cache_stats(std::uint64_t* out_hits, std::uint64_t* out_misses) {
#ifdef NANO_LANCE_HAS_BLOCK_CACHE
    nanos3reader::disk_cache_stats(out_hits, out_misses);
#else
    if (out_hits != nullptr) *out_hits = 0;
    if (out_misses != nullptr) *out_misses = 0;
#endif
}

}  // namespace nano_lance::io
