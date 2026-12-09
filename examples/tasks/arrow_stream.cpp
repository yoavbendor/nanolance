// SPDX-License-Identifier: Apache-2.0
// Arrow C streams, out and in: a dataset is exported as an ArrowArrayStream (what DuckDB, Polars,
// pyarrow or Arrow C++ consume), read one fragment at a time so it never has to fit in memory, and
// each batch is written to a second dataset as it arrives. The copy is checked row for row.
//
// Run: ctest --test-dir build -R nano_lance_example_task_arrow_stream --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/typed_writer.hpp"
#include "nanolance/writer.hpp"

#include <span>

namespace tw = nano_lance::typed;
using Events = tw::schema<tw::column<std::int64_t, "seq">, tw::column<double, "value">>;

int main() {
    example::ScratchDir dir("nanolance_example_arrow_stream");
    const auto source = dir.path / "source.lance", copy = dir.path / "copy.lance";

    // A source with 4 fragments (each commit of this writer session appends one).
    {
        tw::writer<Events> w(source.c_str());
        for (int f = 0; f < 4; ++f) {
            std::vector<std::int64_t> seq;
            std::vector<double> value;
            for (int i = 0; i < 2500; ++i) {
                seq.push_back(f * 2500 + i);
                value.push_back(seq.back() * 0.5);
            }
            if (!w.write_batch(std::span(seq), std::span(value)) || !w.commit())
                return example::fail("write source", w.last_error());
        }
    }

    // Out: open the dataset as a stream and hand it over as an ArrowArrayStream.
    nano_lance::LanceTableStream table;
    ArrowSchema schema{};
    std::string error;
    if (!nano_lance::LanceTableStream::open(source, nullptr, schema, table, error)) return example::fail("open", error);
    ArrowArrayStream stream{};
    ArrowSchema stream_schema;
    ArrowSchemaDeepCopy(&schema, &stream_schema);
    nano_lance::lance_table_stream_export(std::move(table), std::move(stream_schema), stream);

    // In: any Arrow consumer would pull from `stream` the same way. Here each batch goes to a Writer.
    nano_lance::Writer writer;
    if (!writer.open(copy)) return example::fail("open copy", writer.error());
    ArrowSchema pulled_schema{};
    if (stream.get_schema(&stream, &pulled_schema) != 0) return example::fail("get_schema");
    std::size_t batches = 0;
    for (;;) {
        ArrowArray batch{};
        if (stream.get_next(&stream, &batch) != 0) return example::fail("get_next", stream.get_last_error(&stream));
        if (batch.release == nullptr) break;  // end of stream
        const bool ok = writer.write_batch(&batch, &pulled_schema);
        batch.release(&batch);  // write_batch copied it
        if (!ok) return example::fail("write copy", writer.error());
        ++batches;
    }
    stream.release(&stream);
    pulled_schema.release(&pulled_schema);
    schema.release(&schema);
    if (!writer.commit()) return example::fail("commit copy", writer.error());

    nano_lance::ReadResult a, b;
    if (!nano_lance::lance_table_read_dataset(source, a.schema, a.batches, error) ||
        !nano_lance::lance_table_read_dataset(copy, b.schema, b.batches, error))
        return example::fail("read back", error);
    if (a.num_rows() != 10000 || example::ints(a, "seq") != example::ints(b, "seq")) return example::fail("the copy differs from the source");
    std::printf("streamed %zu batches, 10000 rows, copied row for row\n", batches);
    return 0;
}
