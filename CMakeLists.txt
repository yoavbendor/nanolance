cmake_minimum_required(VERSION 3.22)

# macOS 13.3 is the first release whose C++ library has floating-point to_chars and from_chars, which
# the tree uses. A build can still pick its own target by passing CMAKE_OSX_DEPLOYMENT_TARGET.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3")
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(NANOLANCE_STANDALONE ON)
else()
    set(NANOLANCE_STANDALONE OFF)
endif()

# Bump here when releasing; also keep in sync with project() below when standalone.
set(NANOLANCE_VERSION_MAJOR 0)
set(NANOLANCE_VERSION_MINOR 2)
set(NANOLANCE_VERSION_PATCH 0)
set(NANOLANCE_VERSION_STRING
    "${NANOLANCE_VERSION_MAJOR}.${NANOLANCE_VERSION_MINOR}.${NANOLANCE_VERSION_PATCH}")

if(NANOLANCE_STANDALONE)
    # C is enabled so tests/test_readme_quickstart.c can compile the documented C snippet as real
    # C -- nano_lance_writer.h is an extern "C" header whose only other consumers are C++, so
    # nothing else in the tree would notice it drifting into C++-only syntax.
    project(nanolance VERSION ${NANOLANCE_VERSION_MAJOR}.${NANOLANCE_VERSION_MINOR}.${NANOLANCE_VERSION_PATCH} LANGUAGES C CXX)
    enable_testing()

    # Developer ergonomics for a standalone build (skipped when embedded):
    #   * compile_commands.json so clangd / IDEs index our sources AND the FetchContent'd deps
    #     (nanoarrow/zstd/CLI11/nanos3reader) we compile against. (Already gitignored.)
    #   * park FetchContent's downloads in a stable, IDE-indexable ./.deps-<generator> that survives
    #     `rm -rf build` (gitignored). Honour a caller-provided FETCHCONTENT_BASE_DIR (e.g. a CI
    #     cache) if already set.
    #
    # The directory is keyed by generator on purpose. FetchContent's sub-build trees bake in the
    # generator that created them, so a single shared ./.deps is poisoned the moment two generators
    # are used against the same source tree -- which is the DEFAULT path for a new user:
    # `pip install -e bindings/python` runs scikit-build-core (Ninja), and the documented
    # `cmake -S . -B build` then uses Makefiles and dies with "Does not match the generator used
    # previously: Ninja". Keying by generator lets both coexist.
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    if(NOT DEFINED FETCHCONTENT_BASE_DIR)
        string(REGEX REPLACE "[^A-Za-z0-9_.-]+" "_" _nanolance_generator_slug "${CMAKE_GENERATOR}")
        set(FETCHCONTENT_BASE_DIR "${CMAKE_SOURCE_DIR}/.deps-${_nanolance_generator_slug}"
            CACHE PATH "Fetched dependency sources")
        unset(_nanolance_generator_slug)
    endif()
endif()

# nanom (a dependency) uses C++23 `if consteval`, which GCC supports from 12. Say so up front rather
# than failing deep inside a header. CI builds with GCC 13 (and Clang for wasm / macOS).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
    message(FATAL_ERROR "nanolance needs GCC 12 or newer (found ${CMAKE_CXX_COMPILER_VERSION}). "
                        "Install g++-13 and configure with CC=gcc-13 CXX=g++-13 (a fresh build directory).")
endif()

option(ENABLE_NANO_LANCE_WRITER "Build nanolance (legacy cache name; OFF skips this tree)" ON)
if(DEFINED ENABLE_NANO_LANCE_WRITER AND NOT ENABLE_NANO_LANCE_WRITER)
    message(STATUS "nanolance: disabled (ENABLE_NANO_LANCE_WRITER=OFF)")
    return()
endif()

if(DEFINED ENABLE_DUAL_NANOBRIDGE AND NOT ENABLE_DUAL_NANOBRIDGE)
    message(STATUS "nanolance: skipped (ENABLE_DUAL_NANOBRIDGE=OFF)")
    return()
endif()

if(NANOLANCE_STANDALONE)
    option(NANOLANCE_BUILD_TESTS "Build nanolance tests and register CTest" ON)
else()
    option(NANOLANCE_BUILD_TESTS "Build nanolance tests and register CTest" OFF)
endif()
option(NANOLANCE_BUILD_TOOLS "Build arrowipc2lance CLI" ON)
option(NANOLANCE_ENABLE_S3 "S3 external blob support (needs NANOLANCE_S3_TARGET + NANOLANCE_S3_INCLUDE_DIR)" OFF)
# Raises the minimum supported CPU to Haswell-class (AVX2 + BMI2 + FMA, ubiquitous on x86_64 hardware
# since ~2013, including all current GitHub-hosted Actions runners). OFF by default: this is a real
# portability tradeoff for anyone embedding nanolance, not a free win, so it must be opted into
# explicitly rather than silently raised. Measured to meaningfully speed up the FastLanes bitpack
# pack_1024/unpack_1024 kernels (and whatever else the compiler can auto-vectorize wider) when the
# *whole* translation unit is compiled at this target -- unlike a scoped per-function target attribute,
# which was measured to give no benefit here since it blocks inlining across the attribute boundary.
option(NANOLANCE_TARGET_CLONES "Build the k-means kernel for AVX2 too, picked by a CPU check at run time (GCC, x86-64)" ON)
option(NANOLANCE_ENABLE_AVX2 "Compile with -march=haswell (AVX2+BMI2+FMA); raises minimum CPU requirement" OFF)

set(NANOLANCE_S3_TARGET "" CACHE STRING "Target for S3 reads (e.g. stream_helper_s3)")
set(NANOLANCE_S3_INCLUDE_DIR "" CACHE PATH "Dir containing s3_aws_sdk_stream.h")

# ── Memory-safety / hardening build knobs (opt-in; used by the safety CI jobs) ────────────────────
# The reader parses untrusted on-disk bytes, so these let CI (and users) run the read path under
# sanitizers and fuzz it. They are OFF/empty by default and never affect a normal build.
set(NANOLANCE_SANITIZER "" CACHE STRING "Sanitizers to enable for all targets, e.g. 'address,undefined' or 'thread'")
option(NANOLANCE_WERROR "Treat warnings as errors on nanolance's own targets" OFF)
option(NANOLANCE_BUILD_FUZZERS "Build libFuzzer harnesses over the untrusted decode path (needs Clang)" OFF)

if(NANOLANCE_SANITIZER)
    message(STATUS "nanolance: sanitizers enabled: ${NANOLANCE_SANITIZER}")
    add_compile_options(-fsanitize=${NANOLANCE_SANITIZER} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${NANOLANCE_SANITIZER})
endif()

if(NANOLANCE_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "NANOLANCE_BUILD_FUZZERS requires a Clang toolchain (needs -fsanitize=fuzzer)")
    endif()
    message(STATUS "nanolance: building libFuzzer harnesses (coverage + address,undefined)")
    # Instrument the whole library for coverage feedback + ASan/UBSan; the harness executables add the
    # libFuzzer driver itself via -fsanitize=fuzzer at link.
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

if(NANOLANCE_WERROR)
    set(NANOLANCE_WARNING_FLAGS -Wall -Wextra -Werror)
else()
    set(NANOLANCE_WARNING_FLAGS)
endif()

# MSVC reads a source file in the system code page unless told it is UTF-8. The sources hold UTF-8 literals
# (the FTS tokenizer test's "Café" line, for one), which would otherwise compile to other bytes.
if(MSVC)
    add_compile_options(/utf-8)
endif()

include(FetchContent)
# NANOLANCE_GIT_BASE and NANOLANCE_GIT_URL_*: where the dependencies below are cloned from (GitHub, or a mirror).
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/NanolanceDeps.cmake")

# Fetch nanoarrow, zstd and CLI11 when they are missing. A standalone build always does. Embedded with
# add_subdirectory, nanolance skips itself when its parent does not provide them, unless the parent sets
# NANOLANCE_FETCH_DEPS=ON.
option(NANOLANCE_FETCH_DEPS "Fetch nanoarrow, zstd and CLI11 when the parent project does not provide them"
       ${NANOLANCE_STANDALONE})

# --- nanoarrow ---
if(NOT TARGET nanoarrow_static OR NOT DEFINED nanoarrow_SOURCE_DIR)
    if(NOT NANOLANCE_FETCH_DEPS)
        message(STATUS "nanolance: skipped (nanoarrow IPC targets missing)")
        return()
    endif()
    set(NANOARROW_IPC ON CACHE BOOL "" FORCE)
    set(NANOARROW_IPC_WITH_ZSTD OFF CACHE BOOL "" FORCE)
    set(NANOARROW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(NANOARROW_BUILD_APPS OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(nanoarrow
        GIT_REPOSITORY ${NANOLANCE_GIT_URL_NANOARROW}
        GIT_TAG ffe61d3cd2d02da9e60cfc405cd6c50c512f64b9
        # Pinned to a commit hash: a shallow clone can't check out an arbitrary SHA on many git servers
        # (corporate mirrors, GitHub Enterprise), which fails standalone configure with "reference is not a
        # tree". A full clone can, so shallow must stay off here.
        GIT_SHALLOW FALSE
    )
    FetchContent_Populate(nanoarrow)
    # Build into THIS build tree, not ${nanoarrow_BINARY_DIR} -- that lives under the shared
    # FETCHCONTENT_BASE_DIR, so two build trees would compile nanoarrow into the same object
    # directory. Keying that directory by generator is not enough: a sanitizer/fuzzer build
    # (-DNANOLANCE_BUILD_FUZZERS=ON adds -fsanitize=... globally) and a plain build share a generator
    # but must not share objects. Left shared, the fuzzer build's instrumented nanoarrow leaked into
    # the plain build, which then failed to link on __sanitizer_cov_* / __asan_* symbols. Sharing the
    # SOURCE checkout is the point of .deps and stays; sharing compiled output never was.
    # (_nanolance_zstd below already builds into CMAKE_CURRENT_BINARY_DIR for the same reason.)
    add_subdirectory(${nanoarrow_SOURCE_DIR} "${CMAKE_CURRENT_BINARY_DIR}/_nanolance_nanoarrow_build"
                     EXCLUDE_FROM_ALL)
    set(nanoarrow_SOURCE_DIR "${nanoarrow_SOURCE_DIR}" CACHE PATH "Nanoarrow source for nanolance" FORCE)
endif()

# --- zstd ---
set(NANOLANCE_ZSTD_TARGET "")
if(TARGET libzstd_static)
    set(NANOLANCE_ZSTD_TARGET libzstd_static)
elseif(TARGET zstd::libzstd_static)
    set(NANOLANCE_ZSTD_TARGET zstd::libzstd_static)
elseif(TARGET zstd::libzstd)
    set(NANOLANCE_ZSTD_TARGET zstd::libzstd)
else()
    find_package(zstd QUIET)
    if(TARGET zstd::libzstd_static)
        set(NANOLANCE_ZSTD_TARGET zstd::libzstd_static)
    elseif(TARGET zstd::libzstd)
        set(NANOLANCE_ZSTD_TARGET zstd::libzstd)
    endif()
endif()

if(NOT NANOLANCE_ZSTD_TARGET AND NANOLANCE_FETCH_DEPS)
    set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(_nanolance_zstd
        GIT_REPOSITORY ${NANOLANCE_GIT_URL_ZSTD}
        GIT_TAG v1.5.6
        GIT_SHALLOW TRUE
    )
    FetchContent_GetProperties(_nanolance_zstd)
    if(NOT _nanolance_zstd_POPULATED)
        FetchContent_Populate(_nanolance_zstd)
        add_subdirectory(
            "${_nanolance_zstd_SOURCE_DIR}/build/cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/_nanolance_zstd_build"
            EXCLUDE_FROM_ALL
        )
    endif()
    if(TARGET libzstd_static)
        set(NANOLANCE_ZSTD_TARGET libzstd_static)
    endif()
endif()

if(NOT NANOLANCE_ZSTD_TARGET)
    message(STATUS "nanolance: skipped (zstd target missing)")
    return()
endif()

# --- CLI11 (tools only) ---
if(NANOLANCE_BUILD_TOOLS)
    if(NOT TARGET CLI11::CLI11)
        if(NOT NANOLANCE_FETCH_DEPS)
            message(FATAL_ERROR "nanolance: CLI11::CLI11 missing; set NANOLANCE_BUILD_TOOLS=OFF or add CLI11 to parent")
        endif()
        FetchContent_Declare(_nanolance_cli11
            GIT_REPOSITORY ${NANOLANCE_GIT_URL_CLI11}
            GIT_TAG v2.4.2
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(_nanolance_cli11)
    endif()
endif()

set(_NANOLANCE_GEN_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/include")
file(MAKE_DIRECTORY "${_NANOLANCE_GEN_INCLUDE}/nanolance")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.h.in"
    "${_NANOLANCE_GEN_INCLUDE}/nanolance/version.h"
    @ONLY
)

if(NOT NANO_LANCE_WRITER_PYTHON)
    set(_nl_uv "${CMAKE_SOURCE_DIR}/uv_for_farmhosts/.venv/bin/python")
    if(EXISTS "${_nl_uv}")
        set(NANO_LANCE_WRITER_PYTHON "${_nl_uv}" CACHE FILEPATH "Python for nanolance fixture checks" FORCE)
    endif()
endif()
if(NOT NANO_LANCE_WRITER_PYTHON)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(NANO_LANCE_WRITER_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH "Python for nanolance fixture checks" FORCE)
endif()
set(NANOLANCE_PYTHON "${NANO_LANCE_WRITER_PYTHON}" CACHE FILEPATH "Alias of NANO_LANCE_WRITER_PYTHON" FORCE)

set(NANO_LANCE_BLOB_V2_GOLDEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/golden/blob_v2")

# --- nanom (header-only): Lance's protobuf metadata model and codec ---
# The manifest / file-descriptor / column-metadata wire format is nanom_formats::lance
# (nanom/formats/lance_protobuf.hpp), read and written by nanom's protobuf codec. Pinned; point
# FETCHCONTENT_SOURCE_DIR_NANOM at a local checkout to develop both together. Headers only: nanom's
# own tests and benches are not pulled into this build, and only nanolance_proto's one .cpp sees
# them (C++23), so nanolance's public headers stay C++20.
FetchContent_Declare(nanom
    GIT_REPOSITORY ${NANOLANCE_GIT_URL_NANOM}
    GIT_TAG 16f8ec1d1113bb6b99160949d1a9b87dcf88c374
    GIT_SHALLOW FALSE)
FetchContent_GetProperties(nanom)
if(NOT nanom_POPULATED)
    FetchContent_Populate(nanom)
endif()
add_library(nanolance_nanom INTERFACE)
target_include_directories(nanolance_nanom SYSTEM INTERFACE "${nanom_SOURCE_DIR}/include")
# MSVC's default preprocessor passes __VA_ARGS__ on as one argument, which NANOM_DESCRIBE needs split.
target_compile_options(nanolance_nanom INTERFACE $<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>)

add_library(nanolance_proto STATIC generated/lance_minimal.pb.cpp src/base/roaring_bitmap.cpp src/encoding/page_layout.cpp)
target_compile_features(nanolance_proto PUBLIC cxx_std_20 PRIVATE cxx_std_23)
target_include_directories(nanolance_proto PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/generated")
target_include_directories(nanolance_proto PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
# Private headers are included by their path below src/ ("index/fts/fts_fst.hpp"), the layer they belong to.
set(NANOLANCE_PRIVATE_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(nanolance_proto PRIVATE "${NANOLANCE_PRIVATE_INCLUDE}")
target_link_libraries(nanolance_proto PRIVATE nanolance_nanom)

add_library(nanolance_reader STATIC
    src/io/byte_source.cpp
    src/io/byte_sink.cpp
    src/table/manifest_reader.cpp
    src/api/nano_lance_reader.cpp
    src/io/external_blob.cpp
    src/api/nano_lance_external_blob.cpp
)
target_compile_features(nanolance_reader PUBLIC cxx_std_20)
target_include_directories(nanolance_reader PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${_NANOLANCE_GEN_INCLUDE}"
)
target_link_libraries(nanolance_reader PUBLIC nanolance_proto)
target_include_directories(nanolance_reader PRIVATE "${NANOLANCE_PRIVATE_INCLUDE}")

set(NANOLANCE_S3_CRYPTO "openssl" CACHE STRING
    "SigV4 crypto backend, forwarded to nanos3reader: openssl (default) | bundled")

# S3 external-blob reads. Two providers:
#   1. External AWS-SDK seam (legacy): the parent project supplies NANOLANCE_S3_TARGET + a directory with
#      s3_aws_sdk_stream.h. Used when NANOLANCE_S3_TARGET is set, so existing embedders are unaffected.
#   2. nanos3reader (default): the standalone read-only S3 range reader (the same code that used to live
#      in-tree as src/s3_min_reader.cpp), pulled in via FetchContent. Used whenever S3 is enabled and no
#      external AWS-SDK target is given.
if(NANOLANCE_ENABLE_S3 AND NANOLANCE_S3_TARGET AND TARGET "${NANOLANCE_S3_TARGET}" AND NANOLANCE_S3_INCLUDE_DIR)
    target_include_directories(nanolance_reader PRIVATE "${NANOLANCE_S3_INCLUDE_DIR}")
    target_link_libraries(nanolance_reader PRIVATE "${NANOLANCE_S3_TARGET}")
    target_compile_definitions(nanolance_reader PRIVATE NANO_LANCE_READER_HAS_S3=1 NANO_LANCE_S3_AWS_SDK=1)
elseif(NANOLANCE_ENABLE_S3)
    include(FetchContent)
    set(NANOS3READER_CRYPTO "${NANOLANCE_S3_CRYPTO}" CACHE STRING "" FORCE)  # forward the SigV4 crypto backend
    set(NANOS3READER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(NANOS3READER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    # nanos3reader 0.2.0 adds the on-disk LRU block cache (configure_disk_cache) that
    # nano_lance_block_cache_configure() forwards to; 0.4.0 adds S3Client (HEAD, exact range reads,
    # ListObjectsV2), which s3:// datasets read through. Pinned to the 0.4.0 commit. An older reader
    # still builds -- the wrapper version-gates on NANOS3READER_VERSION.
    FetchContent_Declare(nanos3reader
        GIT_REPOSITORY ${NANOLANCE_GIT_URL_NANOS3READER}
        GIT_TAG 65aa2e7a561a934d59b9f7c123420018502213de)  # nanos3reader 0.6.0 (on claude/ecstatic-noether-4ozfgu) (range source, spilling writer)
    FetchContent_MakeAvailable(nanos3reader)
    target_link_libraries(nanolance_reader PRIVATE nanos3reader::nanos3reader)
    target_compile_definitions(nanolance_reader PRIVATE NANO_LANCE_READER_HAS_S3=1)
    # s3:// datasets: the byte source and lister over S3Client (registered for "s3" by byte_source.cpp).
    target_sources(nanolance_reader PRIVATE src/io/s3_byte_source.cpp src/io/s3_byte_sink.cpp)
    target_compile_definitions(nanolance_reader PRIVATE NANO_LANCE_HAS_S3_BYTE_SOURCE=1)
    set(NANOLANCE_S3_NANOS3READER_ACTIVE ON)
endif()

# http:// and https:// external blobs (blob v2 kind 3): range GETs through libcurl, which the S3 reader
# already needs. Without libcurl (the wasm build, a build with S3 off and no curl) such a URI is refused by name.
if(NOT EMSCRIPTEN)
    find_package(CURL QUIET)
endif()
if(CURL_FOUND)
    target_sources(nanolance_reader PRIVATE src/io/http_range.cpp)
    target_link_libraries(nanolance_reader PRIVATE CURL::libcurl)
    target_compile_definitions(nanolance_reader PRIVATE NANO_LANCE_READER_HAS_HTTP=1)
endif()

# The jieba base tokenizer (base_tokenizer "jieba/<model>") compiles in jieba-rs's HMM model (about 170 KB,
# zstd-compressed). Off in the wasm build, where a jieba index is refused by name.
if(EMSCRIPTEN)
    set(_nanolance_jieba_default OFF)
else()
    set(_nanolance_jieba_default ON)
endif()
option(NANOLANCE_WITH_JIEBA "Build the jieba tokenizer (embeds its HMM model)" ${_nanolance_jieba_default})

add_library(nanolance STATIC
    src/base/version.cpp
    src/arrow/array_accessor.cpp
    src/arrow/blob_builder.cpp
    src/file/blob_v2_external.cpp
    src/base/buffer_pool.cpp
    src/encoding/column_slice.cpp
    src/table/frag_reuse.cpp
    src/table/index_maintenance.cpp
    src/file/lance_file_writer.cpp
    src/index/scalar/scalar_index.cpp
    src/index/scalar/bloom_filter.cpp
    src/index/index_search.cpp
    src/index/index_files.cpp
    src/base/unicode.cpp
    src/base/uuid.cpp
    src/arrow/arrow_owned.cpp
    src/table/index_location.cpp
    src/index/vector/vector_search.cpp
    src/index/vector/vector_index_build.cpp
    src/index/vector/hnsw_build.cpp
    src/dataset/index_segments.cpp
    src/index/fts/fts_tokenizer.cpp
    src/index/fts/fts_jieba.cpp
    src/index/fts/fts_lindera.cpp
    src/index/fts/fts_fst.cpp
    src/index/fts/fts_posting.cpp
    src/index/fts/fts_search.cpp
    src/index/fts/fts_index_build.cpp
    src/dataset/index_optimize.cpp
    src/file/data_file_reader.cpp
    src/table/deletion_vector.cpp
    src/table/base_paths.cpp
    src/table/overlays.cpp
    src/base/proto_wire.hpp
    src/table/row_ids.cpp
    src/file/data_file_writer.cpp
    src/encoding/fsst.cpp
    src/encoding/lz4_block.cpp
    src/encoding/lance_column_decoder.cpp
    src/encoding/lance_v20_decoder.cpp
    src/encoding/blob_v2_layout.cpp
    src/scan/lance_table_reader.cpp
    src/scan/read_result.cpp
    src/base/parallel.cpp
    src/encoding/repdef.cpp
    src/api/nano_lance_table_reader_c.cpp
    src/table/manifest_writer.cpp
    src/dataset/dataset.cpp
    src/table/dataset_refs.cpp
    src/table/transaction_file.cpp
    src/arrow/jsonb.cpp
    src/expr/expr.cpp
    src/arrow/arrow_slice.cpp
    src/arrow/arrow_views.cpp
    src/dataset/dataset_ops.cpp
    src/table/dataset_transaction.cpp
    src/table/dataset_operation.cpp
    src/table/commit_conflicts.cpp
    src/table/mem_wal.cpp
    src/dataset/dataset_stitcher.cpp
    src/arrow/schema_mapper.cpp
    src/encoding/encoding_choice.cpp
    src/encoding/values/bitpack.cpp
    src/encoding/values/general.cpp
    src/encoding/values/byte_stream_split.cpp
    src/encoding/values/rle.cpp
    src/encoding/values/child_block.cpp
    src/encoding/values/dictionary.cpp
    src/encoding/values/scalar_value.cpp
    src/encoding/layout/miniblock.cpp
    src/encoding/layout/full_zip.cpp
    src/encoding/layout/sparse.cpp
    src/dataset/write_session.cpp
    src/dataset/dataset_scan.cpp
    src/api/nano_lance_writer.cpp
    src/api/writer_cxx.cpp
)
# The library's own sources compile as C++23 (nanom, which reads and writes Lance's protobuf, needs
# it; nanolance_proto already does). Its public headers and API stay C++20.
target_compile_features(nanolance PUBLIC cxx_std_20 PRIVATE cxx_std_23)
target_include_directories(nanolance PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${_NANOLANCE_GEN_INCLUDE}"
    "${nanoarrow_SOURCE_DIR}/src"
)
find_package(Threads REQUIRED)
target_link_libraries(nanolance PUBLIC
    Threads::Threads
    nanolance_reader
    nanolance_proto
    nanoarrow_ipc_static
    nanoarrow_static
    "${NANOLANCE_ZSTD_TARGET}"
)
target_link_libraries(nanolance PRIVATE nanolance_nanom)
target_include_directories(nanolance PRIVATE "${NANOLANCE_PRIVATE_INCLUDE}")
if(NANOLANCE_WITH_JIEBA)
    target_compile_definitions(nanolance PRIVATE NANOLANCE_WITH_JIEBA=1)
endif()

# The AVX-512 FSST batch compressor (src/encoding/fsst_avx512.cpp, adapted from cwida/fsst; see
# THIRD-PARTY-LICENSES.md). Only GCC and Clang on x86-64 build it, and only its own translation unit gets the
# AVX-512 flags: the rest of nanolance stays baseline x86-64, and the CPU is checked at run time.
if(NOT EMSCRIPTEN AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND
   (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang"))
    target_sources(nanolance PRIVATE src/encoding/fsst_avx512.cpp)
    set_source_files_properties(src/encoding/fsst_avx512.cpp PROPERTIES
        COMPILE_OPTIONS "-mavx512f;-mavx512dq;-mpopcnt;-O1")
    target_compile_definitions(nanolance PRIVATE NANOLANCE_FSST_AVX512=1)
endif()

add_library(nanolance::nanolance ALIAS nanolance)

# liblance_c: the C API of the lance-c project (compat/lance-c/include/lance/lance.h) over nanolance,
# so code written against lance-c builds and links unchanged. Same library name and CMake targets
# (LanceC::lance_c) as lance-c's; see docs/LANCE_C_COMPAT.md.
option(NANOLANCE_BUILD_LANCE_C "Build liblance_c, lance-c's C API over nanolance" ON)
if(NANOLANCE_BUILD_LANCE_C)
    add_library(lance_c STATIC src/api/lance_c.cpp)
    target_include_directories(lance_c PRIVATE "${NANOLANCE_PRIVATE_INCLUDE}")
    target_compile_features(lance_c PUBLIC cxx_std_20)
    target_include_directories(lance_c PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/compat/lance-c/include>")
    target_link_libraries(lance_c PUBLIC nanolance)
    add_library(LanceC::lance_c ALIAS lance_c)
    add_library(LanceC::lance_c_static ALIAS lance_c)

    # lance-c's own C and C++ tests, with the drivers tools/lance_c_suite.py generates around them.
    set(NANOLANCE_LANCE_C_UPSTREAM_TESTS "" CACHE PATH
        "lance-c's tests/cpp with generated drivers (set by tools/lance_c_suite.py)")
    if(NANOLANCE_LANCE_C_UPSTREAM_TESTS)
        add_executable(lance_c_upstream_c "${NANOLANCE_LANCE_C_UPSTREAM_TESTS}/driver_c.c")
        add_executable(lance_c_upstream_cpp "${NANOLANCE_LANCE_C_UPSTREAM_TESTS}/driver_cpp.cpp")
        foreach(t lance_c_upstream_c lance_c_upstream_cpp)
            target_link_libraries(${t} PRIVATE lance_c)
            target_compile_options(${t} PRIVATE -UNDEBUG)
            set_target_properties(${t} PROPERTIES LINKER_LANGUAGE CXX)
        endforeach()
        set_target_properties(lance_c_upstream_cpp PROPERTIES CXX_STANDARD 17)
    endif()
endif()

# What lance-encoding's own tests call to read their round trips back with nanolance
# (tools/rust_suite.py). A shared library, so the whole tree must be built position independent.
option(NANOLANCE_BUILD_RUST_SHIM "Build the library tools/rust_suite.py links into lance-encoding's tests" OFF)
if(NANOLANCE_BUILD_RUST_SHIM)
    add_library(nanolance_rust_shim SHARED tests/rust_suite/nanolance_rust_shim.cpp)
    target_link_libraries(nanolance_rust_shim PRIVATE nanolance)
    # Export the shim's two functions and nothing else. The test binary links zstd and lz4 of its own
    # (Rust's zstd-sys / lz4-sys); exported copies of nanolance's -- another version -- let calls on
    # either side bind to the other's, and Lance's own compression tests crashed.
    set_target_properties(nanolance_rust_shim PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    if(NOT APPLE)
        target_link_options(nanolance_rust_shim PRIVATE -Wl,--exclude-libs,ALL -Wl,-Bsymbolic)
    endif()
endif()

# Apply our own warning policy (opt-in via NANOLANCE_WERROR) only to nanolance's targets, not to the
# FetchContent'd dependencies.
if(NANOLANCE_WARNING_FLAGS)
    target_compile_options(nanolance_proto PRIVATE ${NANOLANCE_WARNING_FLAGS})
    target_compile_options(nanolance_reader PRIVATE ${NANOLANCE_WARNING_FLAGS})
    target_compile_options(nanolance PRIVATE ${NANOLANCE_WARNING_FLAGS})
    if(TARGET lance_c)
        target_compile_options(lance_c PRIVATE ${NANOLANCE_WARNING_FLAGS})
    endif()
    # GCC 13's libstdc++ std::regex raises a false -Wmaybe-uninitialized, inlined into expr.cpp's regex
    # construction under -O2 with sanitizers. Downgrade that one warning for this file on GCC only.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set_source_files_properties(src/expr/expr.cpp PROPERTIES COMPILE_OPTIONS "-Wno-error=maybe-uninitialized")
    endif()
endif()

if(NANOLANCE_ENABLE_AVX2)
    message(STATUS "nanolance: -march=haswell enabled (NANOLANCE_ENABLE_AVX2) -- minimum CPU raised to AVX2+BMI2+FMA")
    target_compile_options(nanolance_proto PRIVATE -march=haswell)
    target_compile_options(nanolance_reader PRIVATE -march=haswell)
    target_compile_options(nanolance PRIVATE -march=haswell)
endif()
if(NOT NANOLANCE_TARGET_CLONES)
    target_compile_definitions(nanolance PRIVATE NANOLANCE_NO_TARGET_CLONES=1)
endif()

# ── libFuzzer harness over the untrusted decode path (opt-in, Clang only) ─────────────────────────
# Defined here (not in the test block) so it builds independently of NANOLANCE_BUILD_TESTS.
if(NANOLANCE_BUILD_FUZZERS)
    add_executable(nanolance_fuzz_decode tests/fuzz/fuzz_decode.cpp)
    target_compile_features(nanolance_fuzz_decode PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_decode PRIVATE nanolance)
    target_link_options(nanolance_fuzz_decode PRIVATE -fsanitize=fuzzer)

    # Repetition/definition unravelling: level streams in, list offsets out. Pure computation, so
    # it fuzzes far faster on its own than through a page.
    add_executable(nanolance_fuzz_repdef tests/fuzz/fuzz_repdef.cpp)
    target_compile_features(nanolance_fuzz_repdef PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_repdef PRIVATE nanolance)
    target_link_options(nanolance_fuzz_repdef PRIVATE -fsanitize=fuzzer)

    # The PageLayout descriptor gets its own target: libFuzzer's coverage feedback works best aimed
    # at one grammar, and descriptor bytes look nothing like a data file.
    add_executable(nanolance_fuzz_page_layout tests/fuzz/fuzz_page_layout.cpp)
    target_compile_features(nanolance_fuzz_page_layout PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_page_layout PRIVATE nanolance)
    target_link_options(nanolance_fuzz_page_layout PRIVATE -fsanitize=fuzzer)

    add_executable(nanolance_fuzz_fsst tests/fuzz/fuzz_fsst.cpp)
    target_compile_features(nanolance_fuzz_fsst PRIVATE cxx_std_23)  # nanom's FSST, via nanolance/fsst.hpp
    target_link_libraries(nanolance_fuzz_fsst PRIVATE nanolance nanolance_nanom)
    target_link_options(nanolance_fuzz_fsst PRIVATE -fsanitize=fuzzer)
    add_executable(nanolance_fuzz_fsst_encode tests/fuzz/fuzz_fsst_encode.cpp)
    target_compile_features(nanolance_fuzz_fsst_encode PRIVATE cxx_std_23)  # nanom's FSST, via nanolance/fsst.hpp
    target_link_libraries(nanolance_fuzz_fsst_encode PRIVATE nanolance nanolance_nanom)
    target_link_options(nanolance_fuzz_fsst_encode PRIVATE -fsanitize=fuzzer)

    add_executable(nanolance_fuzz_lz4 tests/fuzz/fuzz_lz4.cpp)
    target_compile_features(nanolance_fuzz_lz4 PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_lz4 PRIVATE nanolance)
    target_link_options(nanolance_fuzz_lz4 PRIVATE -fsanitize=fuzzer)

    # Page decoding itself: one real descriptor plus its buffers into decode_lance_physical_column.
    # Nothing else reaches the value decoders -- fuzz_decode stops at the column metadata.
    add_executable(nanolance_fuzz_column_decode tests/fuzz/fuzz_column_decode.cpp)
    target_compile_features(nanolance_fuzz_column_decode PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_column_decode PRIVATE nanolance)
    target_link_options(nanolance_fuzz_column_decode PRIVATE -fsanitize=fuzzer)

    add_executable(nanolance_fuzz_deletion_vector tests/fuzz/fuzz_deletion_vector.cpp)
    target_compile_features(nanolance_fuzz_deletion_vector PRIVATE cxx_std_20)
    target_link_libraries(nanolance_fuzz_deletion_vector PRIVATE nanolance)
    target_link_options(nanolance_fuzz_deletion_vector PRIVATE -fsanitize=fuzzer)
endif()

if(NANOLANCE_BUILD_TOOLS)
    add_executable(arrowipc2lance arrowipc2lance_main.cpp)
    target_include_directories(arrowipc2lance PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
    target_compile_features(arrowipc2lance PRIVATE cxx_std_20)
    target_link_libraries(arrowipc2lance PRIVATE CLI11::CLI11 nanolance)

    add_executable(nlbench tools/nlbench.cpp)
    target_compile_features(nlbench PRIVATE cxx_std_20)
    target_link_libraries(nlbench PRIVATE nanolance)

    add_executable(nlbench_index tools/nlbench_index.cpp)
    target_compile_features(nlbench_index PRIVATE cxx_std_20)
    target_link_libraries(nlbench_index PRIVATE nanolance)

    add_executable(nlbench_gendata tools/nlbench_gendata.cpp)
    target_compile_features(nlbench_gendata PRIVATE cxx_std_20)
    target_link_libraries(nlbench_gendata PRIVATE nanolance)

    add_executable(nlance2table tools/nlance2table.cpp)
    target_include_directories(nlance2table PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
    target_compile_features(nlance2table PRIVATE cxx_std_20)
    target_link_libraries(nlance2table PRIVATE CLI11::CLI11 nanolance)

    # nlance-stitch: gather/merge many free-standing worker .lance folders into one self-contained dataset
    # (Option A: relocate fragments into one data/ + write one master manifest; no column data re-encode).
    add_executable(nlance_stitch tools/nlance_stitch.cpp)
    target_include_directories(nlance_stitch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
    target_compile_features(nlance_stitch PRIVATE cxx_std_20)
    target_link_libraries(nlance_stitch PRIVATE CLI11::CLI11 nanolance)

    # Blob-fetch benchmark tooling: generate a tiled external-blob dataset, and fetch via nanolance.
    add_executable(nlance_blobgen tools/nlance_blobgen.cpp)
    target_compile_features(nlance_blobgen PRIVATE cxx_std_20)
    target_link_libraries(nlance_blobgen PRIVATE CLI11::CLI11 nanolance)

    add_executable(nlance_blobfetch tools/nlance_blobfetch.cpp)
    target_compile_features(nlance_blobfetch PRIVATE cxx_std_20)
    target_link_libraries(nlance_blobfetch PRIVATE CLI11::CLI11 nanolance)

    add_executable(nlance_pagelayout tools/nlance_pagelayout.cpp)
    target_compile_features(nlance_pagelayout PRIVATE cxx_std_20)
    target_link_libraries(nlance_pagelayout PRIVATE nanolance)
    set_target_properties(nlance_pagelayout PROPERTIES OUTPUT_NAME nlance-pagelayout)

    add_executable(nlance_info tools/nlance_info.cpp)
    target_include_directories(nlance_info PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
    target_compile_features(nlance_info PRIVATE cxx_std_20)
    target_link_libraries(nlance_info PRIVATE nanolance)

    # One CLI over the same four sources. Each is compiled a second time with
    # NANOLANCE_CLI_SUBCOMMAND, which drops its standalone main() and leaves the subcommand entry
    # point the dispatcher calls -- so `nanolance import` and `arrowipc2lance` are the same code
    # parsing the same arguments, not two grammars that can drift.
    add_executable(nanolance_cli
        tools/nanolance_main.cpp
        arrowipc2lance_main.cpp
        tools/nlance_info.cpp
        tools/nlance2table.cpp
        tools/nlance_stitch.cpp
    )
    set_target_properties(nanolance_cli PROPERTIES OUTPUT_NAME nanolance)
    target_compile_features(nanolance_cli PRIVATE cxx_std_20)
    target_compile_definitions(nanolance_cli PRIVATE NANOLANCE_CLI_SUBCOMMAND)
    target_include_directories(nanolance_cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools")
    target_link_libraries(nanolance_cli PRIVATE CLI11::CLI11 nanolance)
endif()

if(NANOLANCE_STANDALONE)
    option(NANOLANCE_BUILD_EXAMPLES "Build examples (pcapng2lance and its nanom-based tools)" ON)
else()
    option(NANOLANCE_BUILD_EXAMPLES "Build examples (pcapng2lance and its nanom-based tools)" OFF)
endif()
# The parser library nanom is NOT a dependency of nanolance itself: nanolance reads and writes Lance with nanoarrow,
# zstd and local code only. It is a dependency of the pcapng2lance example, which vendors it as a git submodule and adds
# it itself (examples/pcapng2lance/CMakeLists.txt). A plain nanolance build (library, tools, tests) needs no submodule.
# Skip (don't fail) when the submodule is absent: a plain `git clone` without --recursive is the documented way to build
# the library, and EXAMPLES defaults ON for standalone builds, so a hard error here would break the quick start in
# README.md. Same graceful-skip posture fuselance already takes when libfuse3 is missing.
if(NANOLANCE_BUILD_EXAMPLES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/pcapng2lance/extern/nanom/CMakeLists.txt")
        add_subdirectory(examples/pcapng2lance)
    else()
        message(STATUS
            "nanolance: skipping the pcapng2lance example -- its nanom submodule is not checked out. The library, "
            "tools and tests build fine without it. To build the example, run: "
            "git submodule update --init --recursive")
    endif()
endif()

# fuselance — mount a Lance blob.v2 table as a read-only FUSE filesystem. Independent of the
# NANOLANCE_BUILD_EXAMPLES toggle above because that one pulls in pcapng2lance's nanom submodule;
# fuselance needs only nanolance_reader + libfuse3, so it gets its own opt-in. Its CMakeLists skips
# itself gracefully when libfuse3 is not installed.
if(NANOLANCE_STANDALONE)
    option(NANOLANCE_BUILD_FUSE_EXAMPLE "Build the fuselance FUSE example (needs libfuse3-dev)" ON)
else()
    option(NANOLANCE_BUILD_FUSE_EXAMPLE "Build the fuselance FUSE example (needs libfuse3-dev)" OFF)
endif()
if(NANOLANCE_BUILD_FUSE_EXAMPLE)
    add_subdirectory(examples/fuselance)
endif()

# ndjson2lance -- mixed JSON-lines logs in, one Lance table per record shape out. Off by default: it
# fetches simdjson_arrow (and with it simdjson) at configure time. Independent of NANOLANCE_BUILD_EXAMPLES.
option(NANOLANCE_BUILD_NDJSON2LANCE "Build the ndjson2lance example (fetches simdjson_arrow)" OFF)
if(NANOLANCE_BUILD_NDJSON2LANCE)
    add_subdirectory(examples/ndjson2lance)
endif()

if(NOT NANOLANCE_BUILD_TESTS)
    return()
endif()

add_executable(nano_lance_proto_roundtrip_test tests/table/test_lance_minimal_pb.cpp)
target_compile_features(nano_lance_proto_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_proto_roundtrip_test PRIVATE nanolance_proto)

add_executable(nano_lance_float_text_test tests/base/test_float_text.cpp)
target_compile_features(nano_lance_float_text_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_float_text_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_writer_lifecycle_test tests/api/test_writer_lifecycle.cpp)
target_compile_features(nano_lance_writer_lifecycle_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_writer_lifecycle_test PRIVATE nanolance)

add_executable(nano_lance_commit_conflicts_test tests/table/test_commit_conflicts.cpp)
target_compile_features(nano_lance_commit_conflicts_test PRIVATE cxx_std_23)
target_include_directories(nano_lance_commit_conflicts_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_commit_conflicts_test PRIVATE nanolance)
add_test(NAME nano_lance_commit_conflicts COMMAND $<TARGET_FILE:nano_lance_commit_conflicts_test>)

add_executable(nano_lance_int128_test tests/base/test_int128.cpp)
target_compile_features(nano_lance_int128_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_int128_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_int128_test PRIVATE nanolance)

add_executable(nano_lance_row_ids_test tests/table/test_row_ids.cpp)
target_compile_features(nano_lance_row_ids_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_row_ids_test PRIVATE nanolance)

add_executable(nano_lance_blob_builder_test tests/arrow/test_blob_builder.cpp)
target_compile_features(nano_lance_blob_builder_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_blob_builder_test PRIVATE nanolance)

add_executable(nano_lance_blob_v2_external_preprocess_test tests/file/test_blob_v2_external_preprocess.cpp)
target_compile_features(nano_lance_blob_v2_external_preprocess_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_blob_v2_external_preprocess_test PRIVATE nanolance)

# Columnar blob.v2 encapsulation: producer supplies position/size columns, nanolance owns the envelope.
# (Depends only on nanolance — no soatins; the reflection stack is the example's concern, not nanolance's.)
add_executable(nano_lance_blob_v2_columnar_test tests/integration/test_blob_v2_columnar.cpp)
target_compile_features(nano_lance_blob_v2_columnar_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_blob_v2_columnar_test PRIVATE nanolance)

add_executable(nano_lance_blob_v2_uri_dictionary_test tests/integration/test_blob_v2_uri_dictionary.cpp)
target_compile_features(nano_lance_blob_v2_uri_dictionary_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_blob_v2_uri_dictionary_test PRIVATE nanolance)

add_executable(nano_lance_compression_roundtrip_test tests/integration/test_compression_roundtrip.cpp)
target_compile_features(nano_lance_compression_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_compression_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_writer_memory_test tests/api/test_writer_memory.cpp)
target_compile_features(nano_lance_writer_memory_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_writer_memory_test PRIVATE nanolance)

add_executable(nano_lance_bool_roundtrip_test tests/integration/test_bool_roundtrip.cpp)
target_compile_features(nano_lance_bool_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_bool_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_fts_tokenizer_test tests/index/test_fts_tokenizer.cpp)
target_compile_features(nano_lance_fts_tokenizer_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_fts_tokenizer_test PRIVATE nanolance)

if(TARGET lance_c)
    add_executable(nano_lance_lance_c_search_test tests/api/test_lance_c_search.cpp)
    target_compile_features(nano_lance_lance_c_search_test PRIVATE cxx_std_20)
    target_link_libraries(nano_lance_lance_c_search_test PRIVATE lance_c nanolance)
    add_test(NAME nano_lance_lance_c_search COMMAND $<TARGET_FILE:nano_lance_lance_c_search_test>
             "${CMAKE_CURRENT_BINARY_DIR}/lance_c_search_tmp")

    # Not a ctest: needs an S3 endpoint; bindings/python/tests/test_object_store.py drives it.
    add_executable(lance_c_s3_read tests/integration/lance_c_s3_read.cpp)
    target_compile_features(lance_c_s3_read PRIVATE cxx_std_20)
    target_link_libraries(lance_c_s3_read PRIVATE lance_c)

    add_executable(nano_lance_lance_c_stable_row_ids_test tests/api/test_lance_c_stable_row_ids.cpp)
    target_compile_features(nano_lance_lance_c_stable_row_ids_test PRIVATE cxx_std_20)
    target_link_libraries(nano_lance_lance_c_stable_row_ids_test PRIVATE lance_c nanolance)
    add_test(NAME nano_lance_lance_c_stable_row_ids COMMAND $<TARGET_FILE:nano_lance_lance_c_stable_row_ids_test>
             "${CMAKE_CURRENT_BINARY_DIR}/lance_c_stable_tmp")
endif()

add_executable(nano_lance_fts_multiscript_test tests/index/test_fts_multiscript.cpp)
target_compile_features(nano_lance_fts_multiscript_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_fts_multiscript_test PRIVATE nanolance)

add_executable(nano_lance_fts_fst_test tests/index/test_fts_fst.cpp)
target_compile_features(nano_lance_fts_fst_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_fts_fst_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_fts_fst_test PRIVATE nanolance)

add_executable(nano_lance_bitpacking_roundtrip_test tests/integration/test_bitpacking_roundtrip.cpp)
target_compile_features(nano_lance_bitpacking_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_bitpacking_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_writer_options_test tests/api/test_writer_options.cpp)
target_compile_features(nano_lance_writer_options_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_writer_options_test PRIVATE nanolance)

add_executable(nano_lance_writer_api_test tests/api/test_writer_api.cpp)
target_compile_features(nano_lance_writer_api_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_writer_api_test PRIVATE nanolance nanolance_reader)

add_executable(nano_lance_typed_writer_test tests/api/test_typed_writer.cpp)
target_compile_features(nano_lance_typed_writer_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_typed_writer_test PRIVATE nanolance)

add_executable(nano_lance_typed_blob_writer_test tests/integration/test_typed_blob_writer.cpp)
target_compile_features(nano_lance_typed_blob_writer_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_typed_blob_writer_test PRIVATE nanolance)

add_executable(nano_lance_constant_roundtrip_test tests/integration/test_constant_roundtrip.cpp)
target_compile_features(nano_lance_constant_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_constant_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_rle_roundtrip_test tests/integration/test_rle_roundtrip.cpp)
target_compile_features(nano_lance_rle_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_rle_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_dict_rle_roundtrip_test tests/integration/test_dict_rle_roundtrip.cpp)
target_compile_features(nano_lance_dict_rle_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_dict_rle_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_structural_default_test tests/integration/test_structural_default.cpp)
target_compile_features(nano_lance_structural_default_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_structural_default_test PRIVATE nanolance)

add_executable(nano_lance_schema_change_error_test tests/api/test_schema_change_error.cpp)
target_compile_features(nano_lance_schema_change_error_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_schema_change_error_test PRIVATE nanolance)

add_executable(nano_lance_fsl_of_fsl_write_test tests/api/test_fsl_of_fsl_write.cpp)
target_compile_features(nano_lance_fsl_of_fsl_write_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_fsl_of_fsl_write_test PRIVATE nanolance)

add_executable(nano_lance_fsl_struct_list_write_test tests/api/test_fsl_struct_list_write.cpp)
target_compile_features(nano_lance_fsl_struct_list_write_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_fsl_struct_list_write_test PRIVATE nanolance)

add_executable(nano_lance_nested_dictionary_write_refused_test tests/api/test_nested_dictionary_write_refused.cpp)
target_compile_features(nano_lance_nested_dictionary_write_refused_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_nested_dictionary_write_refused_test PRIVATE nanolance)

add_executable(nano_lance_read_safety_test tests/base/test_read_safety.cpp)
target_compile_features(nano_lance_read_safety_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_read_safety_test PRIVATE nanolance)

add_executable(nano_lance_dict_roundtrip_test tests/integration/test_dict_roundtrip.cpp)
target_compile_features(nano_lance_dict_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_dict_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_page_layout_test tests/encoding/test_page_layout.cpp)
target_link_libraries(nano_lance_page_layout_test PRIVATE nanolance)
target_compile_features(nano_lance_page_layout_test PRIVATE cxx_std_20)

add_executable(nano_lance_repdef_test tests/encoding/test_repdef.cpp)
target_link_libraries(nano_lance_repdef_test PRIVATE nanolance)
target_compile_features(nano_lance_repdef_test PRIVATE cxx_std_20)

add_executable(nano_lance_fsst_test tests/encoding/test_fsst.cpp)
target_link_libraries(nano_lance_fsst_test PRIVATE nanolance nanolance_nanom)
target_compile_features(nano_lance_fsst_test PRIVATE cxx_std_23)  # nanom's FSST, via nanolance/fsst.hpp

add_executable(nano_lance_lz4_block_test tests/encoding/test_lz4_block.cpp)
target_link_libraries(nano_lance_lz4_block_test PRIVATE nanolance)
target_compile_features(nano_lance_lz4_block_test PRIVATE cxx_std_20)

# The public C++ API, pinned: fails to compile when a documented name or signature changes.
add_executable(nano_lance_api_surface_test tests/api/api_surface.cpp)
target_compile_features(nano_lance_api_surface_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_api_surface_test PRIVATE nanolance)
add_test(NAME nano_lance_api_surface COMMAND $<TARGET_FILE:nano_lance_api_surface_test>)
set_tests_properties(nano_lance_api_surface PROPERTIES LABELS smoke)

# The C++ recipes in docs/RECIPES.md, compiled and run (tools/check_snippets.py keeps the docs equal).
add_executable(nano_lance_recipes_test tests/recipes.cpp)
target_compile_features(nano_lance_recipes_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_recipes_test PRIVATE nanolance)
add_test(NAME nano_lance_recipes COMMAND $<TARGET_FILE:nano_lance_recipes_test> "${CMAKE_CURRENT_BINARY_DIR}/recipes_tmp")
set_tests_properties(nano_lance_recipes PROPERTIES LABELS smoke)
add_executable(nano_lance_readme_quickstart_test tests/test_readme_quickstart.c)
target_link_libraries(nano_lance_readme_quickstart_test PRIVATE nanolance)
set_property(TARGET nano_lance_readme_quickstart_test PROPERTY C_STANDARD 99)

add_executable(nano_lance_null_rejection_test tests/arrow/test_null_rejection.cpp)
target_link_libraries(nano_lance_null_rejection_test PRIVATE nanolance)
target_compile_features(nano_lance_null_rejection_test PRIVATE cxx_std_20)

add_executable(nano_lance_array_accessor_test tests/arrow/test_array_accessor.cpp)
target_compile_features(nano_lance_array_accessor_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_array_accessor_test PRIVATE nanolance)

add_executable(nano_lance_schema_mapper_test tests/arrow/test_schema_mapper.cpp)
target_compile_features(nano_lance_schema_mapper_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_schema_mapper_test PRIVATE nanolance nanoarrow_ipc_static)
target_compile_definitions(nano_lance_schema_mapper_test PRIVATE
    NANO_LANCE_BLOB_V2_GOLDEN_DIR="${NANO_LANCE_BLOB_V2_GOLDEN_DIR}"
)

add_executable(nano_lance_feature_flags_test tests/api/test_feature_flags.cpp)
target_compile_features(nano_lance_feature_flags_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_feature_flags_test PRIVATE nanolance)

add_executable(nano_lance_manifest_reader_test tests/api/test_nano_lance_manifest_reader.cpp)
target_compile_features(nano_lance_manifest_reader_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_manifest_reader_test PRIVATE nanolance)
target_compile_definitions(nano_lance_manifest_reader_test PRIVATE
    NANO_LANCE_BLOB_V2_GOLDEN_DIR="${NANO_LANCE_BLOB_V2_GOLDEN_DIR}"
)

add_executable(nano_lance_writer_append_test tests/api/test_nano_lance_writer_append.cpp)
target_compile_features(nano_lance_writer_append_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_writer_append_test PRIVATE nanolance)

add_executable(nano_lance_stitch_test tests/dataset/test_dataset_stitch.cpp)
target_compile_features(nano_lance_stitch_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_stitch_test PRIVATE nanolance)

add_executable(nano_lance_data_file_reader_test tests/file/test_data_file_reader.cpp)
target_compile_features(nano_lance_data_file_reader_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_data_file_reader_test PRIVATE nanolance)

add_executable(nano_lance_table_roundtrip_test tests/integration/test_nano_lance_table_roundtrip.cpp)
target_compile_features(nano_lance_table_roundtrip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_table_roundtrip_test PRIVATE nanolance)

add_executable(nano_lance_table_stream_test tests/api/test_table_stream.cpp)
target_compile_features(nano_lance_table_stream_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_table_stream_test PRIVATE nanolance)

add_executable(nano_lance_expr_test tests/expr/test_expr.cpp)
target_compile_features(nano_lance_expr_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_expr_test PRIVATE nanolance)

add_executable(nano_lance_column_slice_test tests/encoding/test_column_slice.cpp)
target_compile_features(nano_lance_column_slice_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_column_slice_test PRIVATE nanolance)

add_executable(nano_lance_encoding_bitpack_test tests/encoding/test_bitpack.cpp)
target_compile_features(nano_lance_encoding_bitpack_test PRIVATE cxx_std_23)  # nanom's FastLanes kernels
target_link_libraries(nano_lance_encoding_bitpack_test PRIVATE nanolance nanolance_nanom)
target_include_directories(nano_lance_encoding_bitpack_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_general_test tests/encoding/test_general.cpp)
target_compile_features(nano_lance_encoding_general_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_general_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_general_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_byte_stream_split_test tests/encoding/test_byte_stream_split.cpp)
target_compile_features(nano_lance_encoding_byte_stream_split_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_byte_stream_split_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_byte_stream_split_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_scalar_value_test tests/encoding/test_scalar_value.cpp)
target_compile_features(nano_lance_encoding_scalar_value_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_scalar_value_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_scalar_value_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_rle_test tests/encoding/test_rle.cpp)
target_compile_features(nano_lance_encoding_rle_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_rle_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_rle_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_dictionary_test tests/encoding/test_dictionary.cpp)
target_compile_features(nano_lance_encoding_dictionary_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_dictionary_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_dictionary_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_unicode_test tests/base/test_unicode.cpp)
target_compile_features(nano_lance_unicode_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_unicode_test PRIVATE nanolance)
target_include_directories(nano_lance_unicode_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_miniblock_test tests/encoding/test_miniblock.cpp)
target_compile_features(nano_lance_encoding_miniblock_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_miniblock_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_miniblock_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_encoding_full_zip_test tests/encoding/test_full_zip.cpp)
target_compile_features(nano_lance_encoding_full_zip_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_full_zip_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_full_zip_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})

add_executable(nano_lance_roaring_bitmap_test tests/base/test_roaring_bitmap.cpp)
target_compile_features(nano_lance_roaring_bitmap_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_roaring_bitmap_test PRIVATE nanolance)

add_executable(nano_lance_deletion_vector_test tests/table/test_deletion_vector.cpp)
target_compile_features(nano_lance_deletion_vector_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_deletion_vector_test PRIVATE nanolance)

add_executable(nano_lance_base_paths_test tests/table/test_base_paths.cpp)
target_compile_features(nano_lance_base_paths_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_base_paths_test PRIVATE nanolance)

add_executable(nano_lance_overlays_test tests/table/test_overlays.cpp)
target_compile_features(nano_lance_overlays_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_overlays_test PRIVATE nanolance)

add_executable(nano_lance_index_location_test tests/table/test_index_location.cpp)
target_compile_features(nano_lance_index_location_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_index_location_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_index_location_test PRIVATE nanolance)

add_executable(nano_lance_index_maintenance_test tests/table/test_index_maintenance.cpp)
target_compile_features(nano_lance_index_maintenance_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_index_maintenance_test PRIVATE nanolance)

add_executable(nano_lance_dataset_operation_test tests/table/test_dataset_operation.cpp)
target_compile_features(nano_lance_dataset_operation_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_dataset_operation_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_dataset_operation_test PRIVATE nanolance)

add_executable(nano_lance_transaction_file_test tests/table/test_transaction_file.cpp)
target_compile_features(nano_lance_transaction_file_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_transaction_file_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_transaction_file_test PRIVATE nanolance)

add_executable(nano_lance_encoding_choice_test tests/encoding/test_encoding_choice.cpp)
target_compile_features(nano_lance_encoding_choice_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_encoding_choice_test PRIVATE nanolance)
target_include_directories(nano_lance_encoding_choice_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
add_executable(nano_lance_blob_v2_layout_test tests/encoding/test_blob_v2_layout.cpp)
target_compile_features(nano_lance_blob_v2_layout_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_blob_v2_layout_test PRIVATE nanolance)
add_executable(nano_lance_manifest_writer_test tests/table/test_manifest_writer.cpp)
target_compile_features(nano_lance_manifest_writer_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_manifest_writer_test PRIVATE nanolance)
add_executable(nano_lance_dataset_refs_test tests/table/test_dataset_refs.cpp)
target_compile_features(nano_lance_dataset_refs_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_dataset_refs_test PRIVATE nanolance)
add_executable(nano_lance_mem_wal_test tests/table/test_mem_wal.cpp)
target_compile_features(nano_lance_mem_wal_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_mem_wal_test PRIVATE nanolance)
add_executable(nano_lance_frag_reuse_test tests/table/test_frag_reuse.cpp)
target_compile_features(nano_lance_frag_reuse_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_frag_reuse_test PRIVATE nanolance)

add_executable(nano_lance_lance_table_reader_test tests/scan/test_lance_table_reader.cpp)
target_compile_features(nano_lance_lance_table_reader_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_lance_table_reader_test PRIVATE nanolance)

add_executable(nano_lance_read_result_test tests/scan/test_read_result.cpp)
target_compile_features(nano_lance_read_result_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_read_result_test PRIVATE nanolance)

add_executable(nano_lance_write_session_test tests/dataset/test_write_session.cpp)
target_compile_features(nano_lance_write_session_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_write_session_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_write_session_test PRIVATE nanolance)

add_executable(nano_lance_byte_source_remote_test tests/io/test_byte_source_remote.cpp)
target_compile_features(nano_lance_byte_source_remote_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_byte_source_remote_test PRIVATE nanolance nanolance_reader)

add_executable(nano_lance_external_blob_test tests/api/test_nano_lance_external_blob.cpp)
target_compile_features(nano_lance_external_blob_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_external_blob_test PRIVATE nanolance_reader)

add_executable(nano_lance_shared_cache_test tests/base/test_shared_cache.cpp)
target_compile_features(nano_lance_shared_cache_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_shared_cache_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_shared_cache_test PRIVATE nanolance)

add_executable(nano_lance_uuid_test tests/base/test_uuid.cpp)
target_compile_features(nano_lance_uuid_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_uuid_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_uuid_test PRIVATE nanolance)

add_executable(nano_lance_bytes_test tests/base/test_bytes.cpp)
target_compile_features(nano_lance_bytes_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_bytes_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_bytes_test PRIVATE nanolance)

add_executable(nano_lance_parallel_test tests/base/test_parallel.cpp)
target_compile_features(nano_lance_parallel_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_parallel_test PRIVATE nanolance)

add_executable(nano_lance_buffer_pool_test tests/base/test_buffer_pool.cpp)
target_compile_features(nano_lance_buffer_pool_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_buffer_pool_test PRIVATE nanolance)

add_executable(nano_lance_work_stats_test tests/base/test_work_stats.cpp)
target_compile_features(nano_lance_work_stats_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_work_stats_test PRIVATE nanolance)

add_executable(nano_lance_byte_sink_test tests/io/test_byte_sink.cpp)
target_compile_features(nano_lance_byte_sink_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_byte_sink_test PRIVATE nanolance nanolance_reader)

add_executable(nano_lance_external_blob_io_test tests/io/test_external_blob_io.cpp)
target_compile_features(nano_lance_external_blob_io_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_external_blob_io_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_external_blob_io_test PRIVATE nanolance_reader)

# The http(s) external-blob reader, against a local server (POSIX sockets): built where libcurl is.
if(CURL_FOUND AND NOT WIN32)
    add_executable(nano_lance_http_range_test tests/io/test_http_range.cpp)
    target_compile_features(nano_lance_http_range_test PRIVATE cxx_std_20)
    target_include_directories(nano_lance_http_range_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
    target_link_libraries(nano_lance_http_range_test PRIVATE nanolance_reader)
    add_test(NAME nano_lance_http_range COMMAND $<TARGET_FILE:nano_lance_http_range_test>)
    set_tests_properties(nano_lance_http_range PROPERTIES LABELS "smoke")
endif()

add_executable(nano_lance_arrow_owned_test tests/arrow/test_arrow_owned.cpp)
target_compile_features(nano_lance_arrow_owned_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_arrow_owned_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_arrow_owned_test PRIVATE nanolance)

add_executable(nano_lance_arrow_slice_test tests/arrow/test_arrow_slice.cpp)
target_compile_features(nano_lance_arrow_slice_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_arrow_slice_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_arrow_slice_test PRIVATE nanolance)

add_executable(nano_lance_jsonb_test tests/arrow/test_jsonb.cpp)
target_compile_features(nano_lance_jsonb_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_jsonb_test PRIVATE nanolance)

add_executable(nano_lance_bloom_filter_test tests/index/test_bloom_filter.cpp)
target_compile_features(nano_lance_bloom_filter_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_bloom_filter_test PRIVATE nanolance)
add_test(NAME nano_lance_bloom_filter COMMAND $<TARGET_FILE:nano_lance_bloom_filter_test>)
set_tests_properties(nano_lance_bloom_filter PROPERTIES LABELS "smoke")

add_executable(nano_lance_index_segment_test tests/index/test_index_segment.cpp)
target_compile_features(nano_lance_index_segment_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_index_segment_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_index_segment_test PRIVATE nanolance)
add_test(NAME nano_lance_index_segment COMMAND $<TARGET_FILE:nano_lance_index_segment_test>)
set_tests_properties(nano_lance_index_segment PROPERTIES LABELS "smoke")

add_executable(nano_lance_index_files_test tests/index/test_index_files.cpp)
target_compile_features(nano_lance_index_files_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_index_files_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_index_files_test PRIVATE nanolance)
add_test(NAME nano_lance_index_files COMMAND $<TARGET_FILE:nano_lance_index_files_test>)
set_tests_properties(nano_lance_index_files PROPERTIES LABELS "smoke")

add_executable(nano_lance_index_candidates_test tests/index/test_index_candidates.cpp)
target_compile_features(nano_lance_index_candidates_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_index_candidates_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_index_candidates_test PRIVATE nanolance)
add_test(NAME nano_lance_index_candidates COMMAND $<TARGET_FILE:nano_lance_index_candidates_test>)
set_tests_properties(nano_lance_index_candidates PROPERTIES LABELS "smoke")

add_executable(nano_lance_lance_file_writer_test tests/file/test_lance_file_writer.cpp)
target_compile_features(nano_lance_lance_file_writer_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_lance_file_writer_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_link_libraries(nano_lance_lance_file_writer_test PRIVATE nanolance)
add_test(NAME nano_lance_lance_file_writer COMMAND $<TARGET_FILE:nano_lance_lance_file_writer_test>)
set_tests_properties(nano_lance_lance_file_writer PROPERTIES LABELS "smoke")

# Lance 2.1 / 2.2 packed structs read from pylance's files (tests/generate_golden_packed_struct.py writes them).
add_executable(nano_lance_packed_struct_read_test tests/file/test_packed_struct_read.cpp)
target_compile_features(nano_lance_packed_struct_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_packed_struct_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_packed_struct_read_test PRIVATE
    NANO_LANCE_PACKED_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/packed_struct")
target_link_libraries(nano_lance_packed_struct_read_test PRIVATE nanolance)
add_test(NAME nano_lance_packed_struct_read COMMAND $<TARGET_FILE:nano_lance_packed_struct_read_test>)
set_tests_properties(nano_lance_packed_struct_read PROPERTIES LABELS "smoke")

# Lance 2.2 packed structs with variable-width children (a VariablePackedStruct page), from Lance's own encoder tests:
# the small files NANOLANCE_RUST_KEEP_PASS keeps (tests/golden/variable_packed), read whole, by range and by take.
add_executable(nano_lance_variable_packed_struct_read_test tests/file/test_variable_packed_struct_read.cpp)
target_compile_features(nano_lance_variable_packed_struct_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_variable_packed_struct_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_variable_packed_struct_read_test PRIVATE
    NANO_LANCE_VARIABLE_PACKED_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/variable_packed")
target_link_libraries(nano_lance_variable_packed_struct_read_test PRIVATE nanolance)
add_test(NAME nano_lance_variable_packed_struct_read COMMAND $<TARGET_FILE:nano_lance_variable_packed_struct_read_test>)
set_tests_properties(nano_lance_variable_packed_struct_read PROPERTIES LABELS "smoke")

# A dictionary whose indices are run-length encoded, with u8 and u16 run lengths, from Lance's own encoder test
# (tests/golden/dict_rle, written with NANOLANCE_RUST_KEEP_PASS): read whole, by range and by take.
add_executable(nano_lance_dict_rle_read_test tests/file/test_dict_rle_read.cpp)
target_compile_features(nano_lance_dict_rle_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_dict_rle_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_dict_rle_read_test PRIVATE
    NANO_LANCE_DICT_RLE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/dict_rle")
target_link_libraries(nano_lance_dict_rle_read_test PRIVATE nanolance)
add_test(NAME nano_lance_dict_rle_read COMMAND $<TARGET_FILE:nano_lance_dict_rle_read_test>)
set_tests_properties(nano_lance_dict_rle_read PROPERTIES LABELS "smoke")

# Lance 2.3 sparse pages of a map (its all-valid key layer) and of a fixed-size list of structs (its fixed-size-list
# layer), from Lance's own encoder test (tests/golden/sparse, written with NANOLANCE_RUST_KEEP_PASS).
add_executable(nano_lance_sparse_page_read_test tests/file/test_sparse_page_read.cpp)
target_compile_features(nano_lance_sparse_page_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_sparse_page_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_sparse_page_read_test PRIVATE
    NANO_LANCE_SPARSE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/sparse")
target_link_libraries(nano_lance_sparse_page_read_test PRIVATE nanolance)
add_test(NAME nano_lance_sparse_page_read COMMAND $<TARGET_FILE:nano_lance_sparse_page_read_test>)
set_tests_properties(nano_lance_sparse_page_read PROPERTIES LABELS "smoke")

# A legacy blob (`lance-encoding:blob`) in a Lance 2.1 file, read from pylance's file (tests/generate_golden_legacy_blob.py
# writes it): whole, by a row range and by a take, as the bytes of each row.
add_executable(nano_lance_legacy_blob_v21_read_test tests/file/test_legacy_blob_v21_read.cpp)
target_compile_features(nano_lance_legacy_blob_v21_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_legacy_blob_v21_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_legacy_blob_v21_read_test PRIVATE
    NANO_LANCE_LEGACY_BLOB_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/legacy_blob_v21/v21_legacy_blob.lance")
target_link_libraries(nano_lance_legacy_blob_v21_read_test PRIVATE nanolance)
add_test(NAME nano_lance_legacy_blob_v21_read COMMAND $<TARGET_FILE:nano_lance_legacy_blob_v21_read_test>)
set_tests_properties(nano_lance_legacy_blob_v21_read PROPERTIES LABELS "smoke")

# A blob v2 column in a standalone 2.2 data file pylance wrote (tests/generate_golden_blob_v2_file.py): one column for the
# struct, read as Lance describes it (kind, position, size, blob_id, blob_uri), whole and by a take.
add_executable(nano_lance_blob_v2_file_read_test tests/file/test_blob_v2_file_read.cpp)
target_compile_features(nano_lance_blob_v2_file_read_test PRIVATE cxx_std_20)
target_include_directories(nano_lance_blob_v2_file_read_test PRIVATE ${NANOLANCE_PRIVATE_INCLUDE})
target_compile_definitions(nano_lance_blob_v2_file_read_test PRIVATE
    NANO_LANCE_BLOB_V2_FILE_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/blob_v2_file/v22_blob_v2.lance")
target_link_libraries(nano_lance_blob_v2_file_read_test PRIVATE nanolance)
add_test(NAME nano_lance_blob_v2_file_read COMMAND $<TARGET_FILE:nano_lance_blob_v2_file_read_test>)
set_tests_properties(nano_lance_blob_v2_file_read PROPERTIES LABELS "smoke")

# Live S3 integration test (only with the nanos3reader provider): range GETs against a real S3-compatible
# endpoint; skips unless NANOLANCE_S3_TEST_URI (+ AWS_* env) is set. tests/s3_minio_integration.sh wires
# this up against a throwaway MinIO. The SigV4 signer vectors now live in the nanos3reader repo's own tests.
if(NANOLANCE_S3_NANOS3READER_ACTIVE)
    add_executable(nano_lance_s3_min_integration_test tests/integration/test_s3_min_integration.cpp)
    target_compile_features(nano_lance_s3_min_integration_test PRIVATE cxx_std_20)
    target_link_libraries(nano_lance_s3_min_integration_test PRIVATE nanolance_reader nanos3reader::nanos3reader)
endif()

if(NANOLANCE_BUILD_TOOLS)
    add_test(NAME app_arrowipc2lance_help COMMAND $<TARGET_FILE:arrowipc2lance> -h)
    set_tests_properties(app_arrowipc2lance_help PROPERTIES LABELS "smoke")

    add_test(NAME app_nanolance_cli COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_nanolance_cli.sh"
             $<TARGET_FILE:nanolance_cli> $<TARGET_FILE:arrowipc2lance> $<TARGET_FILE:nlance2table>
             $<TARGET_FILE:nlance_info>)
    set_tests_properties(app_nanolance_cli PROPERTIES LABELS "smoke")
    add_test(NAME app_arrowipc2lance_version COMMAND $<TARGET_FILE:arrowipc2lance> --version)
    set_tests_properties(app_arrowipc2lance_version PROPERTIES LABELS "smoke")
endif()

add_test(NAME nano_lance_proto_roundtrip COMMAND $<TARGET_FILE:nano_lance_proto_roundtrip_test>)
add_test(NAME nano_lance_float_text COMMAND $<TARGET_FILE:nano_lance_float_text_test>)
set_tests_properties(nano_lance_proto_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_writer_lifecycle COMMAND $<TARGET_FILE:nano_lance_writer_lifecycle_test>)
set_tests_properties(nano_lance_writer_lifecycle PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_int128 COMMAND $<TARGET_FILE:nano_lance_int128_test>)
add_test(NAME nano_lance_row_ids COMMAND $<TARGET_FILE:nano_lance_row_ids_test>)
add_test(NAME nano_lance_blob_builder COMMAND $<TARGET_FILE:nano_lance_blob_builder_test>)
set_tests_properties(nano_lance_blob_builder PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_blob_v2_external_preprocess COMMAND $<TARGET_FILE:nano_lance_blob_v2_external_preprocess_test>)
add_test(NAME nano_lance_blob_v2_columnar COMMAND $<TARGET_FILE:nano_lance_blob_v2_columnar_test>)
set_tests_properties(nano_lance_blob_v2_external_preprocess PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_blob_v2_uri_dictionary COMMAND $<TARGET_FILE:nano_lance_blob_v2_uri_dictionary_test>)
set_tests_properties(nano_lance_blob_v2_uri_dictionary PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_writer_memory COMMAND $<TARGET_FILE:nano_lance_writer_memory_test>)
set_tests_properties(nano_lance_writer_memory PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_compression_roundtrip COMMAND $<TARGET_FILE:nano_lance_compression_roundtrip_test>)
set_tests_properties(nano_lance_compression_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_bool_roundtrip COMMAND $<TARGET_FILE:nano_lance_bool_roundtrip_test>)
set_tests_properties(nano_lance_bool_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_writer_options COMMAND $<TARGET_FILE:nano_lance_writer_options_test>)
set_tests_properties(nano_lance_writer_options PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_writer_api COMMAND $<TARGET_FILE:nano_lance_writer_api_test>)
set_tests_properties(nano_lance_writer_api PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_typed_writer COMMAND $<TARGET_FILE:nano_lance_typed_writer_test>)
set_tests_properties(nano_lance_typed_writer PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_typed_blob_writer COMMAND $<TARGET_FILE:nano_lance_typed_blob_writer_test>)
set_tests_properties(nano_lance_typed_blob_writer PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_fts_tokenizer COMMAND $<TARGET_FILE:nano_lance_fts_tokenizer_test>
         "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/fts_tokenizer/cases.txt")
set_tests_properties(nano_lance_fts_tokenizer PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_fts_multiscript COMMAND $<TARGET_FILE:nano_lance_fts_multiscript_test>)
set_tests_properties(nano_lance_fts_multiscript PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_fts_fst COMMAND $<TARGET_FILE:nano_lance_fts_fst_test>
         "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/fts_fst")
set_tests_properties(nano_lance_fts_fst PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_bitpacking_roundtrip COMMAND $<TARGET_FILE:nano_lance_bitpacking_roundtrip_test>)
set_tests_properties(nano_lance_bitpacking_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_constant_roundtrip COMMAND $<TARGET_FILE:nano_lance_constant_roundtrip_test>)
set_tests_properties(nano_lance_constant_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_rle_roundtrip COMMAND $<TARGET_FILE:nano_lance_rle_roundtrip_test>)
set_tests_properties(nano_lance_rle_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_dict_rle_roundtrip COMMAND $<TARGET_FILE:nano_lance_dict_rle_roundtrip_test>)
set_tests_properties(nano_lance_dict_rle_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_structural_default COMMAND $<TARGET_FILE:nano_lance_structural_default_test>)
set_tests_properties(nano_lance_structural_default PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_schema_change_error COMMAND $<TARGET_FILE:nano_lance_schema_change_error_test>)
set_tests_properties(nano_lance_schema_change_error PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_fsl_of_fsl_write COMMAND $<TARGET_FILE:nano_lance_fsl_of_fsl_write_test>)
set_tests_properties(nano_lance_fsl_of_fsl_write PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_fsl_struct_list_write COMMAND $<TARGET_FILE:nano_lance_fsl_struct_list_write_test>)
set_tests_properties(nano_lance_fsl_struct_list_write PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_nested_dictionary_write_refused COMMAND $<TARGET_FILE:nano_lance_nested_dictionary_write_refused_test>)
set_tests_properties(nano_lance_nested_dictionary_write_refused PROPERTIES LABELS "smoke")

add_executable(nano_lance_packed_struct_write_refused_test tests/api/test_packed_struct_write_refused.cpp)
target_compile_features(nano_lance_packed_struct_write_refused_test PRIVATE cxx_std_20)
target_link_libraries(nano_lance_packed_struct_write_refused_test PRIVATE nanolance)
add_test(NAME nano_lance_packed_struct_write_refused COMMAND $<TARGET_FILE:nano_lance_packed_struct_write_refused_test>)
set_tests_properties(nano_lance_packed_struct_write_refused PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_read_safety COMMAND $<TARGET_FILE:nano_lance_read_safety_test>)
set_tests_properties(nano_lance_read_safety PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_dict_roundtrip COMMAND $<TARGET_FILE:nano_lance_dict_roundtrip_test>)
set_tests_properties(nano_lance_dict_roundtrip PROPERTIES LABELS "smoke")

if(TARGET nlance_pagelayout AND NANOLANCE_PYTHON)
    add_test(NAME app_pagelayout_pylance_interop_smoke
             COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_pagelayout_pylance_interop.sh"
                     "$<TARGET_FILE:nlance_pagelayout>" "${NANOLANCE_PYTHON}")
    set_tests_properties(app_pagelayout_pylance_interop_smoke PROPERTIES LABELS smoke SKIP_RETURN_CODE 77)
endif()

add_test(NAME nano_lance_page_layout
         COMMAND $<TARGET_FILE:nano_lance_page_layout_test> "${CMAKE_CURRENT_BINARY_DIR}/page_layout_probe")
set_tests_properties(nano_lance_page_layout PROPERTIES LABELS smoke)

add_test(NAME nano_lance_repdef COMMAND $<TARGET_FILE:nano_lance_repdef_test>)
set_tests_properties(nano_lance_repdef PROPERTIES LABELS smoke)

add_test(NAME nano_lance_fsst COMMAND $<TARGET_FILE:nano_lance_fsst_test>)
set_tests_properties(nano_lance_fsst PROPERTIES LABELS smoke)

add_test(NAME nano_lance_lz4_block COMMAND $<TARGET_FILE:nano_lance_lz4_block_test>)
set_tests_properties(nano_lance_lz4_block PROPERTIES LABELS smoke)

add_test(NAME nano_lance_readme_quickstart
         COMMAND $<TARGET_FILE:nano_lance_readme_quickstart_test>
                 "${CMAKE_CURRENT_BINARY_DIR}/readme_quickstart.lance")
set_tests_properties(nano_lance_readme_quickstart PROPERTIES LABELS smoke)

add_test(NAME nano_lance_null_rejection COMMAND $<TARGET_FILE:nano_lance_null_rejection_test>)
set_tests_properties(nano_lance_null_rejection PROPERTIES LABELS smoke)

add_test(NAME nano_lance_array_accessor COMMAND $<TARGET_FILE:nano_lance_array_accessor_test>)
set_tests_properties(nano_lance_array_accessor PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_schema_mapper COMMAND $<TARGET_FILE:nano_lance_schema_mapper_test>)
set_tests_properties(nano_lance_schema_mapper PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_manifest_reader COMMAND $<TARGET_FILE:nano_lance_manifest_reader_test>)
add_test(NAME nano_lance_feature_flags COMMAND $<TARGET_FILE:nano_lance_feature_flags_test>)
set_tests_properties(nano_lance_feature_flags PROPERTIES LABELS "smoke")
set_tests_properties(nano_lance_manifest_reader PROPERTIES LABELS "smoke" DEPENDS nano_lance_blob_v2_golden_generate)

add_test(NAME nano_lance_writer_append COMMAND $<TARGET_FILE:nano_lance_writer_append_test>)
set_tests_properties(nano_lance_writer_append PROPERTIES LABELS "smoke")

# Gather/stitch: merge N free-standing datasets into one master == an in-order single dataset, validated
# through the full Lance read path via nlance2table (no Python). Needs the nlance2table tool.
if(TARGET nlance2table)
    add_test(NAME nano_lance_stitch
             COMMAND $<TARGET_FILE:nano_lance_stitch_test> $<TARGET_FILE:nlance2table>)
    set_tests_properties(nano_lance_stitch PROPERTIES LABELS "smoke")
endif()

add_test(NAME nano_lance_data_file_reader COMMAND $<TARGET_FILE:nano_lance_data_file_reader_test>)
set_tests_properties(nano_lance_data_file_reader PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_table_roundtrip COMMAND $<TARGET_FILE:nano_lance_table_roundtrip_test>)
set_tests_properties(nano_lance_table_roundtrip PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_table_stream COMMAND $<TARGET_FILE:nano_lance_table_stream_test>)
set_tests_properties(nano_lance_table_stream PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_column_slice COMMAND $<TARGET_FILE:nano_lance_column_slice_test>)
add_test(NAME nano_lance_encoding_bitpack COMMAND $<TARGET_FILE:nano_lance_encoding_bitpack_test>)
set_tests_properties(nano_lance_encoding_bitpack PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_general COMMAND $<TARGET_FILE:nano_lance_encoding_general_test>)
set_tests_properties(nano_lance_encoding_general PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_byte_stream_split COMMAND $<TARGET_FILE:nano_lance_encoding_byte_stream_split_test>)
set_tests_properties(nano_lance_encoding_byte_stream_split PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_scalar_value COMMAND $<TARGET_FILE:nano_lance_encoding_scalar_value_test>)
set_tests_properties(nano_lance_encoding_scalar_value PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_rle COMMAND $<TARGET_FILE:nano_lance_encoding_rle_test>)
set_tests_properties(nano_lance_encoding_rle PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_dictionary COMMAND $<TARGET_FILE:nano_lance_encoding_dictionary_test>)
set_tests_properties(nano_lance_encoding_dictionary PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_unicode COMMAND $<TARGET_FILE:nano_lance_unicode_test>)
set_tests_properties(nano_lance_unicode PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_miniblock COMMAND $<TARGET_FILE:nano_lance_encoding_miniblock_test>)
set_tests_properties(nano_lance_encoding_miniblock PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_full_zip COMMAND $<TARGET_FILE:nano_lance_encoding_full_zip_test>)
set_tests_properties(nano_lance_encoding_full_zip PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_roaring_bitmap COMMAND $<TARGET_FILE:nano_lance_roaring_bitmap_test>)
add_test(NAME nano_lance_expr COMMAND $<TARGET_FILE:nano_lance_expr_test>)
add_test(NAME nano_lance_deletion_vector COMMAND $<TARGET_FILE:nano_lance_deletion_vector_test>)
set_tests_properties(nano_lance_deletion_vector PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_base_paths COMMAND $<TARGET_FILE:nano_lance_base_paths_test>)
set_tests_properties(nano_lance_base_paths PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_overlays COMMAND $<TARGET_FILE:nano_lance_overlays_test>)
set_tests_properties(nano_lance_overlays PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_index_location COMMAND $<TARGET_FILE:nano_lance_index_location_test>)
set_tests_properties(nano_lance_index_location PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_index_maintenance COMMAND $<TARGET_FILE:nano_lance_index_maintenance_test>)
set_tests_properties(nano_lance_index_maintenance PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_dataset_operation COMMAND $<TARGET_FILE:nano_lance_dataset_operation_test>)
set_tests_properties(nano_lance_dataset_operation PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_transaction_file COMMAND $<TARGET_FILE:nano_lance_transaction_file_test>)
set_tests_properties(nano_lance_transaction_file PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_encoding_choice COMMAND $<TARGET_FILE:nano_lance_encoding_choice_test>)
set_tests_properties(nano_lance_encoding_choice PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_blob_v2_layout COMMAND $<TARGET_FILE:nano_lance_blob_v2_layout_test>)
set_tests_properties(nano_lance_blob_v2_layout PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_manifest_writer COMMAND $<TARGET_FILE:nano_lance_manifest_writer_test>)
set_tests_properties(nano_lance_manifest_writer PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_dataset_refs COMMAND $<TARGET_FILE:nano_lance_dataset_refs_test>)
set_tests_properties(nano_lance_dataset_refs PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_mem_wal COMMAND $<TARGET_FILE:nano_lance_mem_wal_test>)
set_tests_properties(nano_lance_mem_wal PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_frag_reuse COMMAND $<TARGET_FILE:nano_lance_frag_reuse_test>)
set_tests_properties(nano_lance_frag_reuse PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_lance_table_reader COMMAND $<TARGET_FILE:nano_lance_lance_table_reader_test>)
add_test(NAME nano_lance_read_result COMMAND $<TARGET_FILE:nano_lance_read_result_test>)
set_tests_properties(nano_lance_lance_table_reader PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_write_session COMMAND $<TARGET_FILE:nano_lance_write_session_test>)
set_tests_properties(nano_lance_write_session PROPERTIES LABELS "smoke")
set_tests_properties(nano_lance_column_slice PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_byte_source_remote COMMAND $<TARGET_FILE:nano_lance_byte_source_remote_test>)
set_tests_properties(nano_lance_byte_source_remote PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_external_blob COMMAND $<TARGET_FILE:nano_lance_external_blob_test>)
set_tests_properties(nano_lance_external_blob PROPERTIES LABELS "smoke")

add_test(NAME nano_lance_shared_cache COMMAND $<TARGET_FILE:nano_lance_shared_cache_test>)
set_tests_properties(nano_lance_shared_cache PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_uuid COMMAND $<TARGET_FILE:nano_lance_uuid_test>)
set_tests_properties(nano_lance_uuid PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_bytes COMMAND $<TARGET_FILE:nano_lance_bytes_test>)
set_tests_properties(nano_lance_bytes PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_parallel COMMAND $<TARGET_FILE:nano_lance_parallel_test>)
set_tests_properties(nano_lance_parallel PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_buffer_pool COMMAND $<TARGET_FILE:nano_lance_buffer_pool_test>)
set_tests_properties(nano_lance_buffer_pool PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_work_stats COMMAND $<TARGET_FILE:nano_lance_work_stats_test>)
set_tests_properties(nano_lance_work_stats PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_byte_sink COMMAND $<TARGET_FILE:nano_lance_byte_sink_test>)
set_tests_properties(nano_lance_byte_sink PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_external_blob_io COMMAND $<TARGET_FILE:nano_lance_external_blob_io_test>)
set_tests_properties(nano_lance_external_blob_io PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_arrow_owned COMMAND $<TARGET_FILE:nano_lance_arrow_owned_test>)
set_tests_properties(nano_lance_arrow_owned PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_arrow_slice COMMAND $<TARGET_FILE:nano_lance_arrow_slice_test>)
set_tests_properties(nano_lance_arrow_slice PROPERTIES LABELS "smoke")
add_test(NAME nano_lance_jsonb COMMAND $<TARGET_FILE:nano_lance_jsonb_test>)
set_tests_properties(nano_lance_jsonb PROPERTIES LABELS "smoke")

if(NANOLANCE_S3_NANOS3READER_ACTIVE)
    # Live S3 integration: skips (CTest code 77) unless NANOLANCE_S3_TEST_URI + AWS_* env are set. Not in
    # the smoke set, so the default run never needs network or credentials.
    add_test(NAME nano_lance_s3_min_integration COMMAND $<TARGET_FILE:nano_lance_s3_min_integration_test>)
    set_tests_properties(nano_lance_s3_min_integration PROPERTIES LABELS "s3-integration" SKIP_RETURN_CODE 77)
endif()

add_test(
    NAME nano_lance_golden_python_deps
    COMMAND "${NANO_LANCE_WRITER_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_lance_v22.py" --check-only
)
set_tests_properties(nano_lance_golden_python_deps PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

add_test(
    NAME nano_lance_blob_v2_golden_python_deps
    COMMAND "${NANO_LANCE_WRITER_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_blob_v2.py" --check-only
)
set_tests_properties(nano_lance_blob_v2_golden_python_deps PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

add_test(
    NAME nano_lance_blob_v2_golden_generate
    COMMAND "${NANO_LANCE_WRITER_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_blob_v2.py"
            --output-dir "${NANO_LANCE_BLOB_V2_GOLDEN_DIR}"
)
set_tests_properties(nano_lance_blob_v2_golden_generate PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

add_test(
    NAME nano_lance_blob_v2_golden_validate
    COMMAND "${NANO_LANCE_WRITER_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_golden_blob_v2.py"
            --output-dir "${NANO_LANCE_BLOB_V2_GOLDEN_DIR}" --validate
)
set_tests_properties(nano_lance_blob_v2_golden_validate PROPERTIES
    LABELS "smoke"
    SKIP_RETURN_CODE 77
    DEPENDS nano_lance_blob_v2_golden_generate
)

if(NANOLANCE_BUILD_TOOLS)
    add_test(
        NAME app_arrowipc2lance_blob_v2_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_arrowipc2lance_blob_v2.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
                "${NANO_LANCE_BLOB_V2_GOLDEN_DIR}"
    )
    set_tests_properties(app_arrowipc2lance_blob_v2_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77 DEPENDS nano_lance_blob_v2_golden_generate)

    add_test(
        NAME app_arrowipc2lance_nonnull_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_arrowipc2lance_nonnull.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_arrowipc2lance_nonnull_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_arrowipc2lance_ignore_nullability_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_arrowipc2lance_ignore_nullability.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_arrowipc2lance_ignore_nullability_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_arrowipc2lance_inspect_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_arrowipc2lance_inspect.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_arrowipc2lance_inspect_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_arrowipc2lance_append_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_arrowipc2lance_append.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_arrowipc2lance_append_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_dict_pylance_interop_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_dict_pylance_interop.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_dict_pylance_interop_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_bss_zstd_pylance_interop_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_bss_zstd_pylance_interop.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_bss_zstd_pylance_interop_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_bool_pylance_interop_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_bool_pylance_interop.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_bool_pylance_interop_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    add_test(
        NAME app_deletion_append_pylance_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_deletion_append_pylance.sh"
                "$<TARGET_FILE:arrowipc2lance>"
                "${NANO_LANCE_WRITER_PYTHON}"
    )
    set_tests_properties(app_deletion_append_pylance_smoke PROPERTIES LABELS "smoke" SKIP_RETURN_CODE 77)

    # Negative: nlance-stitch must reject datasets with different schemas. Builds a pcapng2lance L1 table
    # and an arrowipc2lance (id/score) table and asserts the stitch fails. Lives here because it needs
    # arrowipc2lance (defined in this block) alongside pcapng2lance + nlance_stitch. Skips if pyarrow absent.
    if(TARGET pcapng2lance AND TARGET nlance_stitch)
        add_test(
            NAME pcapng2lance_stitch_schema_mismatch
            COMMAND "${NANO_LANCE_WRITER_PYTHON}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/examples/pcapng2lance/tests/test_pcapng2lance_stitch_schema_mismatch.py"
                    "$<TARGET_FILE:pcapng2lance>" "$<TARGET_FILE:nlance_stitch>" "$<TARGET_FILE:arrowipc2lance>"
                    "${CMAKE_CURRENT_SOURCE_DIR}/examples/pcapng2lance/tests/SRL_front_left_51_short.pcapng"
        )
        set_tests_properties(pcapng2lance_stitch_schema_mismatch PROPERTIES LABELS "interop" SKIP_RETURN_CODE 77)
    endif()
endif()

# The smoke tests above that run a bash script (add_test COMMAND bash ...) cannot run on Windows: the
# runner has no bash on the test path, and the scripts call POSIX tools. They stay registered on every
# platform, so the Linux and macOS test lists do not change. On WIN32 they are marked DISABLED, which ctest
# lists as "Disabled" rather than running or failing them.
if(WIN32)
    set(_nl_bash_smoke_tests
        app_nanolance_cli
        app_pagelayout_pylance_interop_smoke
        app_arrowipc2lance_blob_v2_smoke
        app_arrowipc2lance_nonnull_smoke
        app_arrowipc2lance_ignore_nullability_smoke
        app_arrowipc2lance_inspect_smoke
        app_arrowipc2lance_append_smoke
        app_dict_pylance_interop_smoke
        app_bss_zstd_pylance_interop_smoke
        app_bool_pylance_interop_smoke
        app_deletion_append_pylance_smoke)
    set_tests_properties(${_nl_bash_smoke_tests} PROPERTIES
        DISABLED TRUE)
    message(STATUS "nanolance: bash smoke tests disabled on Windows (no bash on the test path): ${_nl_bash_smoke_tests}")
endif()

# Each layer's later tests (tests/<layer>/tests.cmake), in this directory's scope so they are labelled below.
foreach(_nl_layer_dir IN ITEMS base io arrow encoding file table expr scan index dataset api integration)
    include("${CMAKE_CURRENT_SOURCE_DIR}/tests/${_nl_layer_dir}/tests.cmake")
endforeach()
# One example per layer (examples/layers/): built and run as tests, labelled example and layer:<layer>.
include("${CMAKE_CURRENT_SOURCE_DIR}/examples/layers/examples.cmake")
# Task-shaped examples (examples/tasks/): one per common job, public headers only.
include("${CMAKE_CURRENT_SOURCE_DIR}/examples/tasks/examples.cmake")
# Layer benchmarks (bench/<layer>/): built, and run with --quick as tests labelled bench and bench:<layer>.
include("${CMAKE_CURRENT_SOURCE_DIR}/bench/layers.cmake")

# Each test's layer: the folder of its source under tests/ (tests/<layer>/, src/README.md), or for an example the
# file name under examples/layers/, or for a benchmark the folder under bench/ (bench/<layer>/), as the label
# layer:<layer>, so `ctest -L layer:table` runs one layer's tests. A test whose target is not built from one (the smoke
# scripts, the app checks) is a cross-layer test, layer:integration. A benchmark test names its program in the
# NL_BENCH_TARGET property (bench/layers.cmake), since its test name does not name the target.
get_property(_nl_tests DIRECTORY PROPERTY TESTS)
foreach(_nl_test IN LISTS _nl_tests)
    set(_nl_layer integration)
    get_property(_nl_bench_target TEST ${_nl_test} PROPERTY NL_BENCH_TARGET)
    set(_nl_candidates ${_nl_test}_test ${_nl_test})
    if(_nl_bench_target)
        list(APPEND _nl_candidates ${_nl_bench_target})
    endif()
    foreach(_nl_target IN LISTS _nl_candidates)
        if(TARGET ${_nl_target})
            get_target_property(_nl_sources ${_nl_target} SOURCES)
            list(GET _nl_sources 0 _nl_first)
            if(_nl_first MATCHES "^tests/([a-z_]+)/")
                set(_nl_layer ${CMAKE_MATCH_1})
            elseif(_nl_first MATCHES "^examples/layers/([a-z_]+)\\.cpp")
                set(_nl_layer ${CMAKE_MATCH_1})
            elseif(_nl_first MATCHES "^bench/([a-z_]+)/")
                set(_nl_layer ${CMAKE_MATCH_1})
            endif()
            break()
        endif()
    endforeach()
    set_property(TEST ${_nl_test} APPEND PROPERTY LABELS "layer:${_nl_layer}")
endforeach()
