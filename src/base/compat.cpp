// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "nanolance/compat.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <string>

namespace nano_lance {
namespace {

// -1: not decided yet (the environment is read on first use), else a LanceCompat.
std::atomic<int> g_compat{-1};

LanceCompat from_environment() {
    LanceCompat out = LanceCompat::Lance12;
    const char* value = std::getenv("NANOLANCE_COMPAT");  // NOLINT(concurrency-mt-unsafe): read once
    if (value != nullptr) {
        (void)parse_lance_compat(value, out);
    }
    return out;
}

}  // namespace

LanceCompat lance_compat() {
    int current = g_compat.load(std::memory_order_acquire);
    if (current < 0) {
        int expected = -1;
        const int decided = static_cast<int>(from_environment());
        current = g_compat.compare_exchange_strong(expected, decided, std::memory_order_acq_rel) ? decided : expected;
    }
    return static_cast<LanceCompat>(current);
}

void set_lance_compat(LanceCompat compat) { g_compat.store(static_cast<int>(compat), std::memory_order_release); }

bool parse_lance_compat(std::string_view name, LanceCompat& out) {
    std::string lower(name);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "lance12") {
        out = LanceCompat::Lance12;
        return true;
    }
    if (lower == "lance15") {
        out = LanceCompat::Lance15;
        return true;
    }
    return false;
}

const char* lance_compat_name(LanceCompat compat) { return compat == LanceCompat::Lance15 ? "lance15" : "lance12"; }

}  // namespace nano_lance
