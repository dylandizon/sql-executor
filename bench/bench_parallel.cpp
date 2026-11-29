#include <benchmark/benchmark.h>

#include <memory>
#include <string>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

struct ParallelBenchFixture {
    Catalog cat;

    ParallelBenchFixture() {
        // 2,000,000 rows (~31 RowGroups, ~122 morsels)
        constexpr size_t kRows = 2000000;
        auto tbl = std::make_shared<Table>(LineitemSchema());
        const int64_t base_date = ParseDateEpochDays("1993-01-01");

        // Build RowGroups directly for fast fixture setup
        size_t remaining = kRows;
        size_t idx = 0;
        while (remaining > 0) {
            const size_t rg_rows = std::min(kRowGroupSize, remaining);
            auto rg = std::make_unique<RowGroup>(LineitemSchema(), rg_rows);
            for (size_t r = 0; r < rg_rows; ++r, ++idx) {
                const double qty = static_cast<double>((idx % 50) + 1);
                const double price = qty * 100.0 + static_cast<double>(idx % 97);
                const double disc = static_cast<double>(idx % 11) * 0.01;
                const double tax = static_cast<double>(idx % 9) * 0.01;
                const int64_t shipdate = base_date + static_cast<int64_t>((idx * 7) % 2300);

                rg->WriteValue(0, r, ScalarValue{static_cast<int64_t>(idx + 1)});
                rg->WriteValue(1, r, ScalarValue{static_cast<int64_t>((idx % 200) + 1)});
                rg->WriteValue(2, r, ScalarValue{static_cast<int64_t>((idx % 50) + 1)});
                rg->WriteValue(3, r, ScalarValue{static_cast<int64_t>((idx % 4) + 1)});
                rg->WriteValue(4, r, ScalarValue{qty});
                rg->WriteValue(5, r, ScalarValue{price});
                rg->WriteValue(6, r, ScalarValue{disc});
                rg->WriteValue(7, r, ScalarValue{tax});
                rg->WriteValue(8, r,
                               ScalarValue{StringView::MakeInline((idx % 3 == 0) ? "A" : ((idx % 3 == 1) ? "N" : "R"))});
                rg->WriteValue(9, r,
                               ScalarValue{StringView::MakeInline((idx % 2 == 0) ? "F" : "O")});
                rg->WriteValue(10, r, ScalarValue{shipdate});
                rg->WriteValue(11, r, ScalarValue{shipdate + 5});
                rg->WriteValue(12, r, ScalarValue{shipdate + 10});
                rg->WriteValue(13, r, ScalarValue{StringView::MakeInline("NONE")});
                rg->WriteValue(14, r, ScalarValue{StringView::MakeInline("MAIL")});
                rg->WriteValue(15, r, ScalarValue{StringView::MakeInline("c")});
            }
            rg->SetRowCount(rg_rows);
            tbl->AppendRowGroup(std::move(rg));
            remaining -= rg_rows;
        }
        cat.RegisterTable(tbl);
        cat.AnalyzeAll();
    }
};

ParallelBenchFixture& GetFixture() {
    static ParallelBenchFixture f;
    return f;
}

static void BM_ParallelQ6(benchmark::State& state) {
    auto& fix = GetFixture();
    QueryEngine engine(fix.cat, static_cast<size_t>(state.range(0)));
    const std::string q6 =
        "SELECT SUM(l_extendedprice * l_discount) AS revenue "
        "FROM lineitem "
        "WHERE l_shipdate >= DATE '1994-01-01' "
        "  AND l_shipdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
        "  AND l_discount BETWEEN 0.05 AND 0.07 "
        "  AND l_quantity < 24;";

    for (auto _ : state) {
        auto res = engine.ExecuteSql(q6);
        benchmark::DoNotOptimize(res);
    }
}

static void BM_ParallelQ1(benchmark::State& state) {
    auto& fix = GetFixture();
    QueryEngine engine(fix.cat, static_cast<size_t>(state.range(0)));
    const std::string q1 =
        "SELECT l_returnflag, l_linestatus, SUM(l_quantity) AS sum_qty, "
        "       SUM(l_extendedprice * (1 - l_discount)) AS sum_disc, COUNT(*) AS cnt "
        "FROM lineitem "
        "WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90' DAY "
        "GROUP BY l_returnflag, l_linestatus "
        "ORDER BY l_returnflag, l_linestatus;";

    for (auto _ : state) {
        auto res = engine.ExecuteSql(q1);
        benchmark::DoNotOptimize(res);
    }
}

BENCHMARK(BM_ParallelQ6)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->UseRealTime();
BENCHMARK(BM_ParallelQ1)->Arg(1)->Arg(2)->Arg(4)->Arg(8)->UseRealTime();

}  // namespace
