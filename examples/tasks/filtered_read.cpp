// SPDX-License-Identifier: Apache-2.0
// Filtered read: sensor readings, and the question "which sensors ran hot, and how hot?", answered by
// a scan that decodes only the columns asked for and only the rows the SQL filter keeps.
//
// Run: ctest --test-dir build -R nano_lance_example_task_filtered_read --output-on-failure

#include "example.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/typed_writer.hpp"

#include <map>
#include <span>
#include <string_view>

namespace tw = nano_lance::typed;
using Readings = tw::schema<tw::column<std::int64_t, "ts">, tw::column<std::string_view, "sensor">,
                            tw::column<double, "celsius">, tw::column<std::int64_t, "status">>;

int main() {
    example::ScratchDir dir("nanolance_example_filtered_read");
    const auto path = dir.path / "readings.lance";
    const std::vector<std::string_view> names = {"boiler", "intake", "exhaust", "pump"};

    std::vector<std::int64_t> ts, status;
    std::vector<std::string_view> sensor;
    std::vector<double> celsius;
    std::map<std::string, int> expected_hot;  // computed here, to check the read against
    for (int i = 0; i < 10000; ++i) {
        ts.push_back(1'700'000'000 + i);
        sensor.push_back(names[std::size_t(i % 4)]);
        celsius.push_back(20.0 + (i * 37 % 1000) / 10.0);  // 20.0 .. 119.9
        status.push_back(i % 50 == 0 ? 1 : 0);             // 1 = sensor fault
        if (celsius.back() > 110.0 && status.back() == 0) ++expected_hot[std::string(sensor.back())];
    }
    {
        tw::writer<Readings> w(path.c_str());
        if (!w.write_batch(std::span(ts), std::span(sensor), std::span(celsius), std::span(status)) || !w.commit())
            return example::fail("write", w.last_error());
    }

    // Only two columns are decoded, and only the rows the filter keeps come back.
    const std::vector<std::string> columns = {"sensor", "ts"};
    const std::string filter = "celsius > 110.0 AND status = 0 AND sensor IN ('boiler', 'exhaust', 'intake', 'pump')";
    nano_lance::LanceScanRequest request;
    request.columns = &columns;
    request.filter = &filter;
    nano_lance::ReadResult hot;
    std::string error;
    if (!nano_lance::lance_dataset_scan(path, request, hot.schema, hot.batches, error))
        return example::fail("scan", error);

    std::map<std::string, int> got;
    for (const auto& s : example::strings(hot, "sensor")) ++got[s];
    for (const auto& [name, n] : expected_hot) std::printf("want %s %d got %d\n", name.c_str(), n, got[name]);
    if (got != expected_hot) return example::fail("the filtered read does not match the data");
    for (const auto& [name, n] : got) std::printf("%-8s ran hot %d times\n", name.c_str(), n);
    std::printf("%zu of 10000 rows matched\n", hot.num_rows());
    return 0;
}
