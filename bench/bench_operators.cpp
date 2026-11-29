#include <benchmark/benchmark.h>

#include <algorithm>
#include <memory>
#include <string>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"
#include "vec/sql/tpch_benchmark.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

struct TpchBenchFixture {
    Catalog cat;

    TpchBenchFixture() {
        auto reg = std::make_shared<Table>(RegionSchema());
        const char* regions[] = {"AFRICA", "AMERICA", "ASIA", "EUROPE", "MIDDLE EAST"};
        for (int64_t i = 0; i < 5; ++i) {
            reg->AppendRow({ScalarValue{i}, ScalarValue{StringView::FromExternal(regions[i])},
                            ScalarValue{StringView::MakeInline("r")}});
        }

        auto nat = std::make_shared<Table>(NationSchema());
        for (int64_t i = 0; i < 25; ++i) {
            const std::string name = (i == 10) ? "INDIA" : ("NATION_" + std::to_string(i));
            nat->AppendRow({ScalarValue{i}, ScalarValue{StringView::FromExternal(name)},
                            ScalarValue{i % 5}, ScalarValue{StringView::MakeInline("n")}});
        }

        auto sup = std::make_shared<Table>(SupplierSchema());
        for (int64_t i = 1; i <= 200; ++i) {
            sup->AppendRow({ScalarValue{i}, ScalarValue{StringView::MakeInline("Supp")},
                            ScalarValue{StringView::MakeInline("Addr")},
                            ScalarValue{i % 25}, ScalarValue{StringView::MakeInline("111")},
                            ScalarValue{100.0}, ScalarValue{StringView::MakeInline("c")}});
        }

        auto part = std::make_shared<Table>(PartSchema());
        for (int64_t i = 1; i <= 1000; ++i) {
            const bool is_green = (i % 10 == 0);
            const bool is_promo = (i % 5 == 0);
            part->AppendRow({ScalarValue{i},
                             ScalarValue{StringView::FromExternal(is_green ? "forest green steel"
                                                                           : "crimson red tin")},
                             ScalarValue{StringView::MakeInline("M1")},
                             ScalarValue{StringView::MakeInline(is_promo ? "Brand#12" : "Brand#23")},
                             ScalarValue{StringView::FromExternal(is_promo ? "PROMO COPPER"
                                                                           : "STANDARD TIN")},
                             ScalarValue{int64_t{(i % 15) + 1}},
                             ScalarValue{StringView::MakeInline(is_promo ? "SM CASE" : "MED BOX")},
                             ScalarValue{50.0}, ScalarValue{StringView::MakeInline("c")}});
        }

        auto ps = std::make_shared<Table>(PartSuppSchema());
        for (int64_t i = 1; i <= 1000; ++i) {
            ps->AppendRow({ScalarValue{i}, ScalarValue{(i % 200) + 1}, ScalarValue{int64_t{50}},
                           ScalarValue{10.0 + static_cast<double>(i % 20)},
                           ScalarValue{StringView::MakeInline("ps")}});
        }

        auto cust = std::make_shared<Table>(CustomerSchema());
        for (int64_t i = 1; i <= 1000; ++i) {
            cust->AppendRow({ScalarValue{i}, ScalarValue{StringView::MakeInline("Cust")},
                             ScalarValue{StringView::MakeInline("Addr")},
                             ScalarValue{i % 25}, ScalarValue{StringView::MakeInline("111")},
                             ScalarValue{500.0},
                             ScalarValue{StringView::MakeInline((i % 2 == 0) ? "BUILDING"
                                                                             : "AUTOMOBILE")},
                             ScalarValue{StringView::MakeInline("c")}});
        }

        const int64_t base_date = ParseDateEpochDays("1993-01-01");
        auto ord = std::make_shared<Table>(OrdersSchema());
        for (int64_t i = 1; i <= 10000; ++i) {
            const int64_t odate = base_date + ((i * 7) % 1500);
            ord->AppendRow({ScalarValue{i}, ScalarValue{(i % 1000) + 1},
                            ScalarValue{StringView::MakeInline((i % 2 == 0) ? "F" : "O")},
                            ScalarValue{1000.0 + static_cast<double>(i % 5000)},
                            ScalarValue{odate},
                            ScalarValue{StringView::MakeInline((i % 3 == 0) ? "1-URGENT"
                                                                            : "5-LOW")},
                            ScalarValue{StringView::MakeInline("Clerk#1")}, ScalarValue{int64_t{0}},
                            ScalarValue{StringView::MakeInline("o")}});
        }

        constexpr size_t kLineitemRows = 50000;
        auto li = std::make_shared<Table>(LineitemSchema());
        size_t remaining = kLineitemRows;
        size_t idx = 0;
        while (remaining > 0) {
            const size_t rg_rows = std::min(kRowGroupSize, remaining);
            auto rg = std::make_unique<RowGroup>(LineitemSchema(), rg_rows);
            for (size_t r = 0; r < rg_rows; ++r, ++idx) {
                const int64_t orderkey = static_cast<int64_t>((idx % 10000) + 1);
                const int64_t partkey = static_cast<int64_t>((idx % 1000) + 1);
                const int64_t suppkey = static_cast<int64_t>((partkey % 200) + 1);
                const double qty = (idx % 100 == 0) ? 310.0 : static_cast<double>((idx % 50) + 1);
                const double price = qty * 100.0;
                const double disc = static_cast<double>(idx % 11) * 0.01;
                const int64_t shipdate = base_date + static_cast<int64_t>((idx * 7) % 2300);

                rg->WriteValue(0, r, ScalarValue{orderkey});
                rg->WriteValue(1, r, ScalarValue{partkey});
                rg->WriteValue(2, r, ScalarValue{suppkey});
                rg->WriteValue(3, r, ScalarValue{static_cast<int64_t>((idx % 4) + 1)});
                rg->WriteValue(4, r, ScalarValue{qty});
                rg->WriteValue(5, r, ScalarValue{price});
                rg->WriteValue(6, r, ScalarValue{disc});
                rg->WriteValue(7, r, ScalarValue{0.04});
                rg->WriteValue(8, r,
                               ScalarValue{StringView::MakeInline((idx % 3 == 0) ? "A"
                                                                                 : ((idx % 3 == 1)
                                                                                        ? "N"
                                                                                        : "R"))});
                rg->WriteValue(9, r,
                               ScalarValue{StringView::MakeInline((idx % 2 == 0) ? "F" : "O")});
                rg->WriteValue(10, r, ScalarValue{shipdate});
                rg->WriteValue(11, r, ScalarValue{shipdate + 5});
                rg->WriteValue(12, r, ScalarValue{shipdate + 10});
                rg->WriteValue(13, r, ScalarValue{StringView::FromExternal("DELIVER IN PERSON")});
                rg->WriteValue(14, r,
                               ScalarValue{StringView::MakeInline((idx % 2 == 0) ? "MAIL" : "AIR")});
                rg->WriteValue(15, r, ScalarValue{StringView::MakeInline("c")});
            }
            rg->SetRowCount(rg_rows);
            li->AppendRowGroup(std::move(rg));
            remaining -= rg_rows;
        }

        cat.RegisterTable(reg);
        cat.RegisterTable(nat);
        cat.RegisterTable(sup);
        cat.RegisterTable(part);
        cat.RegisterTable(ps);
        cat.RegisterTable(cust);
        cat.RegisterTable(ord);
        cat.RegisterTable(li);
        cat.AnalyzeAll();
    }
};

TpchBenchFixture& GetTpchFixture() {
    static TpchBenchFixture f;
    return f;
}

static void BM_Filter(benchmark::State& state) {
    auto& fix = GetTpchFixture();
    QueryEngine engine(fix.cat, 1);
    const std::string sql =
        "SELECT l_orderkey, l_extendedprice FROM lineitem WHERE l_quantity < " +
        std::to_string(state.range(0)) + ";";
    const std::string plan_json = engine.DumpPlanJson(sql);

    for (auto _ : state) {
        auto res = engine.ExecutePlanJson(plan_json);
        benchmark::DoNotOptimize(res);
    }
}
BENCHMARK(BM_Filter)->Arg(5)->Arg(25)->Arg(45);

static void BM_HashJoin(benchmark::State& state) {
    auto& fix = GetTpchFixture();
    QueryEngine engine(fix.cat, static_cast<size_t>(state.range(0)));
    const std::string plan_json = engine.DumpPlanJson(
        "SELECT o_orderkey, l_extendedprice FROM orders, lineitem WHERE o_orderkey = l_orderkey;");

    for (auto _ : state) {
        auto res = engine.ExecutePlanJson(plan_json);
        benchmark::DoNotOptimize(res);
    }
}
BENCHMARK(BM_HashJoin)->Arg(1)->Arg(4);

static void BM_HashAggregate(benchmark::State& state) {
    auto& fix = GetTpchFixture();
    QueryEngine engine(fix.cat, static_cast<size_t>(state.range(0)));
    const std::string plan_json = engine.DumpPlanJson(
        "SELECT l_returnflag, l_linestatus, SUM(l_extendedprice) AS sum_price, "
        "COUNT(l_orderkey) AS cnt FROM lineitem GROUP BY l_returnflag, l_linestatus;");

    for (auto _ : state) {
        auto res = engine.ExecutePlanJson(plan_json);
        benchmark::DoNotOptimize(res);
    }
}
BENCHMARK(BM_HashAggregate)->Arg(1)->Arg(4);

static void BM_TpchQuery(benchmark::State& state) {
    auto& fix = GetTpchFixture();
    const size_t q_idx = static_cast<size_t>(state.range(0));
    const auto& queries = GetTpchQueries();
    const auto& q = queries.at(q_idx);
    state.SetLabel(q.name);

    QueryEngine engine(fix.cat, 1);
    for (auto _ : state) {
        auto qr = engine.ExecuteSql(q.sql);
        benchmark::DoNotOptimize(qr);
    }
}
BENCHMARK(BM_TpchQuery)->DenseRange(0, 9, 1);

}  // namespace
