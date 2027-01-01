// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

// Which Lance release nanolance behaves as where Lance releases differ in behaviour (not in format): the
// compatibility profile of notes/LANCE_CATCHUP_PLAN.md section 3. It decides only what nanolance does on
// its own initiative; what a dataset already holds is read, and kept, whatever the profile.
//
// Today it selects the IVF probe budget of a vector search (Lance 15 calibrated it for every index type
// and distance), the default HNSW beam (Lance 15: at least 256), IVF_RQ's dot estimator, and for a JSON index
// whether its target type is recorded and an array or object path refused. Filters: where a NaN sorts (Lance 15:
// above +inf, whatever its sign bit), a decimal column against a fractional literal (Lance 15 compares exactly,
// Lance 12 refuses), and projection types (timestamp differences, literal typing). And one format: a new ZoneMap
// is version 1 (Lance 15; Lance 12 refuses it), else version 0. The default stays Lance 12 until a major
// release says otherwise.

#include <string_view>

namespace nano_lance {

enum class LanceCompat {
    Lance12,  ///< pylance 12.0.0, the default
    Lance15,  ///< pylance / lancedb built on Lance 15
};

/// The process-wide profile: set_lance_compat's, else the environment variable NANOLANCE_COMPAT
/// ("lance12" or "lance15"; read once), else Lance12. Reads and writes are safe from any thread.
LanceCompat lance_compat();

/// Sets the process-wide profile; a search already running keeps the one it started with.
void set_lance_compat(LanceCompat compat);

/// "lance12" / "lance15" (any case). False for anything else.
bool parse_lance_compat(std::string_view name, LanceCompat& out);

/// "lance12" or "lance15".
const char* lance_compat_name(LanceCompat compat);

}  // namespace nano_lance
