// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor
//
// ReadResult: columns by name over several batches, struct offsets, nulls, every accepted type, the errors,
// and ownership (release once, moves).

#include "nanolance/read_result.hpp"

#include <nanoarrow/nanoarrow.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

// struct<id: int64, score: double, name: string, big: uint64>, `n` rows from `first`; every 3rd score is null.
static bool make_batch(std::int64_t first, std::int64_t n, ArrowSchema* schema, ArrowArray* batch) {
    ArrowSchemaInit(schema);
    if (ArrowSchemaSetTypeStruct(schema, 4) != NANOARROW_OK) return false;
    const ArrowType types[] = {NANOARROW_TYPE_INT64, NANOARROW_TYPE_DOUBLE, NANOARROW_TYPE_STRING,
                               NANOARROW_TYPE_UINT64};
    const char* names[] = {"id", "score", "name", "big"};
    for (int c = 0; c < 4; ++c) {
        if (ArrowSchemaSetType(schema->children[c], types[c]) != NANOARROW_OK ||
            ArrowSchemaSetName(schema->children[c], names[c]) != NANOARROW_OK)
            return false;
    }
    if (ArrowArrayInitFromSchema(batch, schema, nullptr) != NANOARROW_OK || ArrowArrayStartAppending(batch) != NANOARROW_OK)
        return false;
    for (std::int64_t i = first; i < first + n; ++i) {
        const std::string name = "row" + std::to_string(i);
        bool ok = ArrowArrayAppendInt(batch->children[0], i) == NANOARROW_OK;
        ok = ok && (i % 3 == 0 ? ArrowArrayAppendNull(batch->children[1], 1)
                               : ArrowArrayAppendDouble(batch->children[1], double(i) / 2)) == NANOARROW_OK;
        ok = ok && ArrowArrayAppendString(batch->children[2], ArrowCharView(name.c_str())) == NANOARROW_OK;
        ok = ok && ArrowArrayAppendUInt(batch->children[3], std::uint64_t(i)) == NANOARROW_OK;
        ok = ok && ArrowArrayFinishElement(batch) == NANOARROW_OK;
        if (!ok) return false;
    }
    return ArrowArrayFinishBuildingDefault(batch, nullptr) == NANOARROW_OK;
}

// Two batches, rows 0..9 and 10..14; the second is read from row 2 on (a struct offset), so 10, 11 drop.
static bool make_result(nano_lance::ReadResult& r) {
    ArrowSchema second_schema{};
    r.batches.resize(2);
    if (!make_batch(0, 10, &r.schema, &r.batches[0]) || !make_batch(10, 5, &second_schema, &r.batches[1]))
        return false;
    second_schema.release(&second_schema);
    r.batches[1].offset = 2;
    r.batches[1].length = 3;
    return true;
}

static void test_columns() {
    nano_lance::ReadResult r;
    CHECK(make_result(r));
    CHECK(r.num_rows() == 13);
    CHECK(r.column_index("name") == 2);
    CHECK(r.column_index("missing") == -1);

    std::string error;
    std::vector<std::int64_t> ids;
    CHECK(r.int64_column("id", ids, error));
    CHECK(ids.size() == 13 && ids[0] == 0 && ids[9] == 9 && ids[10] == 12 && ids[12] == 14);

    std::vector<std::string> names;
    CHECK(r.string_column("name", names, error));
    CHECK(names.size() == 13 && names[1] == "row1" && names[10] == "row12");

    std::vector<std::int64_t> big;
    CHECK(r.int64_column("big", big, error) && big == ids);
}

static void test_nulls() {
    nano_lance::ReadResult r;
    CHECK(make_result(r));
    std::string error;
    std::vector<double> scores;
    CHECK(!r.double_column("score", scores, error));  // row 0 is null and no mask was given
    CHECK(error.find("null at row 0") != std::string::npos);

    scores.clear();
    std::vector<bool> nulls;
    CHECK(r.double_column("score", scores, error, &nulls));
    CHECK(scores.size() == 13 && nulls.size() == 13);
    CHECK(nulls[0] && scores[0] == 0.0);
    CHECK(!nulls[1] && scores[1] == 0.5);
    CHECK(nulls[10] && !nulls[11] && scores[11] == 6.5);  // rows 12 (null) and 13
}

static void test_errors() {
    nano_lance::ReadResult r;
    CHECK(make_result(r));
    std::string error;
    std::vector<std::int64_t> ints;
    std::vector<std::string> strings;
    CHECK(!r.int64_column("nope", ints, error) && error.find("no column named 'nope'") != std::string::npos);
    CHECK(!r.int64_column("name", ints, error) && error.find("not an integer") != std::string::npos);
    CHECK(!r.string_column("id", strings, error) && error.find("not a string") != std::string::npos);

    nano_lance::ReadResult empty;
    CHECK(empty.num_rows() == 0 && empty.column_index("id") == -1);
    CHECK(!empty.int64_column("id", ints, error));
}

static void test_uint64_overflow() {
    nano_lance::ReadResult r;
    r.batches.resize(1);
    ArrowSchemaInit(&r.schema);
    CHECK(ArrowSchemaSetTypeStruct(&r.schema, 1) == NANOARROW_OK);
    CHECK(ArrowSchemaSetType(r.schema.children[0], NANOARROW_TYPE_UINT64) == NANOARROW_OK);
    CHECK(ArrowSchemaSetName(r.schema.children[0], "u") == NANOARROW_OK);
    ArrowArray& b = r.batches[0];
    CHECK(ArrowArrayInitFromSchema(&b, &r.schema, nullptr) == NANOARROW_OK);
    CHECK(ArrowArrayStartAppending(&b) == NANOARROW_OK);
    CHECK(ArrowArrayAppendUInt(b.children[0], UINT64_MAX) == NANOARROW_OK && ArrowArrayFinishElement(&b) == NANOARROW_OK);
    CHECK(ArrowArrayFinishBuildingDefault(&b, nullptr) == NANOARROW_OK);
    std::string error;
    std::vector<std::int64_t> out;
    CHECK(!r.int64_column("u", out, error) && error.find("more than an int64") != std::string::npos);
}

static void test_ownership() {
    nano_lance::ReadResult a;
    CHECK(make_result(a));
    nano_lance::ReadResult b(std::move(a));
    CHECK(a.batches.empty() && a.schema.release == nullptr && b.num_rows() == 13);
    nano_lance::ReadResult c;
    c = std::move(b);
    CHECK(c.num_rows() == 13 && b.batches.empty());
    c.reset();
    CHECK(c.num_rows() == 0 && c.schema.release == nullptr);
    CHECK(make_result(c));  // filled again after a reset
    CHECK(c.num_rows() == 13);
}

int main() {
    test_columns();
    test_nulls();
    test_errors();
    test_uint64_overflow();
    test_ownership();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("read_result: ok");
    return 0;
}
