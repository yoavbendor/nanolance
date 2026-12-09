// SPDX-License-Identifier: Apache-2.0
// Vector search: 5000 embeddings, the exact nearest neighbours of a query, then an IVF_PQ index and
// the same query answered through it. Searches return row addresses; take_rows turns them into the
// rows' `doc_id`. The example checks the index's recall against the exact answer.
//
// Run: ctest --test-dir build -R nano_lance_example_task_vector_search --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/vector_search.hpp"
#include "nanolance/writer.hpp"

#include <algorithm>
#include <random>
#include <set>

constexpr int kDim = 32;

// id int64 and emb fixed_size_list<float, kDim>, built with nanoarrow.
static bool write_embeddings(const std::filesystem::path& path, const std::vector<float>& values, int n) {
    ArrowSchema schema;
    ArrowSchemaInit(&schema);
    bool ok = ArrowSchemaSetTypeStruct(&schema, 2) == NANOARROW_OK &&
              ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_INT64) == NANOARROW_OK &&
              ArrowSchemaSetName(schema.children[0], "doc_id") == NANOARROW_OK &&
              ArrowSchemaSetTypeFixedSize(schema.children[1], NANOARROW_TYPE_FIXED_SIZE_LIST, kDim) == NANOARROW_OK &&
              ArrowSchemaSetType(schema.children[1]->children[0], NANOARROW_TYPE_FLOAT) == NANOARROW_OK &&
              ArrowSchemaSetName(schema.children[1], "emb") == NANOARROW_OK;
    ArrowArray batch{};
    ok = ok && ArrowArrayInitFromSchema(&batch, &schema, nullptr) == NANOARROW_OK &&
         ArrowArrayStartAppending(&batch) == NANOARROW_OK;
    for (int i = 0; ok && i < n; ++i) {
        ok = ArrowArrayAppendInt(batch.children[0], 9000 + i) == NANOARROW_OK;
        for (int d = 0; ok && d < kDim; ++d)
            ok = ArrowArrayAppendDouble(batch.children[1]->children[0], values[std::size_t(i * kDim + d)]) == NANOARROW_OK;
        ok = ok && ArrowArrayFinishElement(batch.children[1]) == NANOARROW_OK &&
             ArrowArrayFinishElement(&batch) == NANOARROW_OK;
    }
    ok = ok && ArrowArrayFinishBuildingDefault(&batch, nullptr) == NANOARROW_OK;
    nano_lance::Writer writer;
    ok = ok && writer.open(path) && writer.write_batch(&batch, &schema) && writer.commit();
    if (batch.release) batch.release(&batch);
    schema.release(&schema);
    return ok;
}

// Row addresses -> doc_id, in the order of `addresses` (nearest first).
static std::vector<std::int64_t> doc_ids(const std::filesystem::path& path, const std::vector<std::uint64_t>& addresses) {
    std::vector<std::uint64_t> sorted = addresses;  // take_rows wants them ascending
    std::sort(sorted.begin(), sorted.end());
    const std::vector<std::string> columns = {"doc_id"};
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    nano_lance::ReadResult r;
    std::string error;
    if (!nano_lance::lance_dataset_take_rows(path, request, sorted, r.schema, r.batches, error)) return {};
    const auto ids = example::ints(r, "doc_id");
    std::vector<std::int64_t> out;
    for (auto a : addresses)
        out.push_back(ids[std::size_t(std::lower_bound(sorted.begin(), sorted.end(), a) - sorted.begin())]);
    return out;
}

int main() {
    example::ScratchDir dir("nanolance_example_vector_search");
    const auto path = dir.path / "docs.lance";
    constexpr int n = 5000;
    std::mt19937 rng(7);
    std::normal_distribution<float> g;
    std::vector<float> values(std::size_t(n * kDim));
    for (auto& v : values) v = g(rng);
    if (!write_embeddings(path, values, n)) return example::fail("write");

    std::vector<float> query(kDim);
    for (auto& v : query) v = g(rng);
    nano_lance::NearestQuery q;
    q.column = "emb";
    q.key = query;
    q.k = 10;
    q.use_index = false;  // exact
    nano_lance::NearestResult exact;
    std::string error;
    if (!nano_lance::dataset_nearest(path, q, exact, error)) return example::fail("exact search", error);
    const auto exact_ids = doc_ids(path, exact.row_ids);

    nano_lance::VectorIndexOptions options;
    options.type = "IVF_PQ";
    options.metric = nano_lance::VectorMetric::L2;
    options.num_partitions = 16;
    options.num_sub_vectors = 8;  // divides the dimension, 32
    std::uint64_t version = 0;
    if (!nano_lance::dataset_create_vector_index(path, "emb", options, version, error))
        return example::fail("create index", error);
    q.use_index = true;
    q.minimum_nprobes = 8;
    q.refine_factor = 10;
    nano_lance::NearestResult approx;
    if (!nano_lance::dataset_nearest(path, q, approx, error)) return example::fail("indexed search", error);
    const auto approx_ids = doc_ids(path, approx.row_ids);

    const std::set<std::int64_t> truth(exact_ids.begin(), exact_ids.end());
    int found = 0;
    for (auto id : approx_ids) found += int(truth.count(id));
    if (exact_ids.size() != 10 || approx_ids.size() != 10 || found < 7)
        return example::fail("recall@10 of the IVF_PQ search is " + std::to_string(found));
    std::printf("nearest doc %lld at distance %.3f; IVF_PQ found %d of the exact 10\n", (long long)exact_ids[0],
                exact.distances[0], found);
    return 0;
}
