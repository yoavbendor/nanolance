// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// The compatibility profile (nanolance/compat.hpp): the default comes from NANOLANCE_COMPAT, read once (the
// expected name is argv[1]: ctest runs this with the variable unset and set to "LANCE15"); names parse in any
// case and print back; set_lance_compat changes it; a NearestQuery takes the profile current when it is made.

#include "nanolance/compat.hpp"
#include "nanolance/vector_search.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void require(bool ok, const std::string& message) {
    if (!ok) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char** argv) {
    using nano_lance::LanceCompat;
    require(argc == 2, "usage: nano_lance_compat_test <expected default>");
    LanceCompat expected{};
    require(nano_lance::parse_lance_compat(argv[1], expected), "the expected name parses");
    require(nano_lance::lance_compat() == expected, "the default comes from NANOLANCE_COMPAT");

    LanceCompat parsed = LanceCompat::Lance12;
    require(nano_lance::parse_lance_compat("Lance15", parsed) && parsed == LanceCompat::Lance15, "any case");
    require(!nano_lance::parse_lance_compat("lance13", parsed) && parsed == LanceCompat::Lance15,
            "an unknown name is refused and leaves the value");
    require(std::string(nano_lance::lance_compat_name(LanceCompat::Lance12)) == "lance12", "lance12's name");
    require(std::string(nano_lance::lance_compat_name(LanceCompat::Lance15)) == "lance15", "lance15's name");

    for (const LanceCompat c : {LanceCompat::Lance15, LanceCompat::Lance12}) {
        nano_lance::set_lance_compat(c);
        require(nano_lance::lance_compat() == c, "set_lance_compat sets it");
        const nano_lance::NearestQuery q;
        require(q.compat == c, "a query takes the current profile");
    }
    std::cout << "compat: OK\n";
    return 0;
}
