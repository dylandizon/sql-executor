#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

using namespace vec::catalog;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

namespace {

std::shared_ptr<Table> BuildLineitem(size_t n_rows) {
    auto tbl = std::make_shared<Table>(LineitemSchema());
    const int64_t base_date = ParseDateEpochDays("1993-01-01");
    size_t remaining = n_rows;
    size_t idx = 0;
    while (remaining > 0) {
        const size_t rg_rows = std::min(kRowGroupSize, remaining);
        auto rg = std::make_unique<RowGroup>(LineitemSchema(), rg_rows);
        for (size_t r = 0; r < rg_rows; ++r, ++idx) {
            const int64_t okey = static_cast<int64_t>((idx / 4) + 1);
            const double qty = static_cast<double>((idx % 50) + 1);
            const double price = qty * 100.0;
            const double disc = static_cast<double>(idx % 11) * 0.01;
            const int64_t shipdate = base_date + static_cast<int64_t>((idx * 7) % 2300);

            rg->WriteValue(0, r, ScalarValue{okey});
            rg->WriteValue(1, r, ScalarValue{static_cast<int64_t>((idx % 200000) + 1)});
            rg->WriteValue(2, r, ScalarValue{static_cast<int64_t>((idx % 10000) + 1)});
            rg->WriteValue(3, r, ScalarValue{static_cast<int64_t>((idx % 4) + 1)});
            rg->WriteValue(4, r, ScalarValue{qty});
            rg->WriteValue(5, r, ScalarValue{price});
            rg->WriteValue(6, r, ScalarValue{disc});
            rg->WriteValue(7, r, ScalarValue{0.04});
            rg->WriteValue(8, r,
                           ScalarValue{StringView::MakeInline(
                               (idx % 3 == 0) ? "A" : ((idx % 3 == 1) ? "N" : "R"))});
            rg->WriteValue(9, r, ScalarValue{StringView::MakeInline((idx % 2 == 0) ? "F" : "O")});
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
    return tbl;
}

std::shared_ptr<Table> BuildOrders(size_t n_rows) {
    auto tbl = std::make_shared<Table>(OrdersSchema());
    const int64_t base_date = ParseDateEpochDays("1993-01-01");
    size_t remaining = n_rows;
    size_t idx = 0;
    while (remaining > 0) {
        const size_t rg_rows = std::min(kRowGroupSize, remaining);
        auto rg = std::make_unique<RowGroup>(OrdersSchema(), rg_rows);
        for (size_t r = 0; r < rg_rows; ++r, ++idx) {
            const int64_t odate = base_date + static_cast<int64_t>((idx * 7) % 1500);
            rg->WriteValue(0, r, ScalarValue{static_cast<int64_t>(idx + 1)});
            rg->WriteValue(1, r, ScalarValue{static_cast<int64_t>((idx % 150000) + 1)});
            rg->WriteValue(2, r, ScalarValue{StringView::MakeInline((idx % 2 == 0) ? "F" : "O")});
            rg->WriteValue(3, r, ScalarValue{1000.0 + static_cast<double>(idx % 5000)});
            rg->WriteValue(4, r, ScalarValue{odate});
            rg->WriteValue(5, r, ScalarValue{StringView::MakeInline("1-URGENT")});
            rg->WriteValue(6, r, ScalarValue{StringView::MakeInline("Clerk#1")});
            rg->WriteValue(7, r, ScalarValue{int64_t{0}});
            rg->WriteValue(8, r, ScalarValue{StringView::MakeInline("o")});
        }
        rg->SetRowCount(rg_rows);
        tbl->AppendRowGroup(std::move(rg));
        remaining -= rg_rows;
    }
    return tbl;
}

std::shared_ptr<Table> BuildCustomer(size_t n_rows) {
    auto tbl = std::make_shared<Table>(CustomerSchema());
    size_t remaining = n_rows;
    size_t idx = 0;
    while (remaining > 0) {
        const size_t rg_rows = std::min(kRowGroupSize, remaining);
        auto rg = std::make_unique<RowGroup>(CustomerSchema(), rg_rows);
        for (size_t r = 0; r < rg_rows; ++r, ++idx) {
            rg->WriteValue(0, r, ScalarValue{static_cast<int64_t>(idx + 1)});
            rg->WriteValue(1, r, ScalarValue{StringView::MakeInline("Cust")});
            rg->WriteValue(2, r, ScalarValue{StringView::MakeInline("Addr")});
            rg->WriteValue(3, r, ScalarValue{static_cast<int64_t>(idx % 25)});
            rg->WriteValue(4, r, ScalarValue{StringView::MakeInline("111")});
            rg->WriteValue(5, r, ScalarValue{500.0});
            rg->WriteValue(6, r,
                           ScalarValue{StringView::MakeInline(
                               (idx % 5 == 0) ? "BUILDING" : "AUTOMOBILE")});
            rg->WriteValue(7, r, ScalarValue{StringView::MakeInline("c")});
        }
        rg->SetRowCount(rg_rows);
        tbl->AppendRowGroup(std::move(rg));
        remaining -= rg_rows;
    }
    return tbl;
}

void BuildFullSf1Catalog(Catalog& cat) {
    auto reg = std::make_shared<Table>(RegionSchema());
    const char* regions[] = {"AFRICA", "AMERICA", "ASIA", "EUROPE", "MIDDLE EAST"};
    for (int64_t i = 0; i < 5; ++i) {
        reg->AppendRow({ScalarValue{i}, ScalarValue{StringView::FromExternal(regions[i])},
                        ScalarValue{StringView::MakeInline("r")}});
    }

    auto nat = std::make_shared<Table>(NationSchema());
    for (int64_t i = 0; i < 25; ++i) {
        const std::string name = "NATION_" + std::to_string(i);
        nat->AppendRow({ScalarValue{i}, ScalarValue{StringView::FromExternal(name)},
                        ScalarValue{i % 5}, ScalarValue{StringView::MakeInline("n")}});
    }

    auto sup = std::make_shared<Table>(SupplierSchema());
    for (int64_t i = 1; i <= 10000; ++i) {
        sup->AppendRow({ScalarValue{i}, ScalarValue{StringView::MakeInline("Supp")},
                        ScalarValue{StringView::MakeInline("Addr")}, ScalarValue{i % 25},
                        ScalarValue{StringView::MakeInline("111")}, ScalarValue{100.0},
                        ScalarValue{StringView::MakeInline("c")}});
    }

    cat.RegisterTable(reg);
    cat.RegisterTable(nat);
    cat.RegisterTable(sup);
    cat.RegisterTable(BuildCustomer(150000));
    cat.RegisterTable(BuildOrders(1500000));
    cat.RegisterTable(BuildLineitem(6000000));
    cat.AnalyzeAll();
}

double MeasureQueryMs(const QueryEngine& engine, const std::string& sql, size_t runs = 3) {
    auto warm = engine.ExecuteSql(sql);
    (void)warm;
    std::vector<double> times;
    times.reserve(runs);
    for (size_t i = 0; i < runs; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        auto res = engine.ExecuteSql(sql);
        const auto t1 = std::chrono::steady_clock::now();
        (void)res;
        times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(times.begin(), times.end());
    return times[0];  // min latency across runs
}

}  // namespace

int main() {
    const std::string q6 =
        "SELECT SUM(l_extendedprice * l_discount) AS revenue "
        "FROM lineitem "
        "WHERE l_shipdate >= DATE '1994-01-01' "
        "  AND l_shipdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
        "  AND l_discount BETWEEN 0.05 AND 0.07 "
        "  AND l_quantity < 24;";

    const std::string q1 =
        "SELECT l_returnflag, l_linestatus, "
        "SUM(l_quantity) AS sum_qty, SUM(l_extendedprice) AS sum_base_price, "
        "SUM(l_extendedprice * (1 - l_discount)) AS sum_disc_price, "
        "SUM(l_extendedprice * (1 - l_discount) * (1 + l_tax)) AS sum_charge, "
        "AVG(l_quantity) AS avg_qty, AVG(l_extendedprice) AS avg_price, "
        "AVG(l_discount) AS avg_disc, COUNT(*) AS count_order "
        "FROM lineitem "
        "WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90' DAY "
        "GROUP BY l_returnflag, l_linestatus "
        "ORDER BY l_returnflag, l_linestatus;";

    const std::string q3 =
        "SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, "
        "o_orderdate, o_shippriority "
        "FROM customer, orders, lineitem "
        "WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey "
        "  AND l_orderkey = o_orderkey "
        "  AND o_orderdate < DATE '1995-03-15' AND l_shipdate > DATE '1995-03-15' "
        "GROUP BY l_orderkey, o_orderdate, o_shippriority "
        "ORDER BY revenue DESC, o_orderdate ASC LIMIT 10;";

    const std::string q5 =
        "SELECT n_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM customer, orders, lineitem, supplier, nation, region "
        "WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey "
        "  AND l_suppkey = s_suppkey AND c_nationkey = s_nationkey "
        "  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey "
        "  AND r_name = 'ASIA' "
        "  AND o_orderdate >= DATE '1995-01-01' "
        "  AND o_orderdate < DATE '1995-01-01' + INTERVAL '1' YEAR "
        "GROUP BY n_name ORDER BY revenue DESC;";

    std::cout << "Building SF=1 TPC-H dataset (6M lineitem, 1.5M orders, 150K customer)...\n";
    Catalog sf1_cat;
    BuildFullSf1Catalog(sf1_cat);

    std::cout << "\n=== SF=1 Single-Core Targets ===\n";
    struct Target {
        std::string name;
        std::string sql;
        double target_ms;
    };
    const std::vector<Target> targets = {
        {"Q6", q6, 25.0},
        {"Q1", q1, 80.0},
        {"Q3", q3, 150.0},
        {"Q5", q5, 150.0},
    };

    QueryEngine eng1(sf1_cat, 1);
    for (const auto& t : targets) {
        const double ms = MeasureQueryMs(eng1, t.sql);
        const bool met = ms <= t.target_ms;
        std::cout << t.name << ": " << std::fixed << std::setprecision(2) << ms
                  << " ms (target < " << t.target_ms << " ms) -> " << (met ? "MET" : "MISS")
                  << "\n";
        if (!met) {
            std::cout << eng1.ExplainAnalyzeSql(t.sql) << "\n";
        }
    }

    std::cout << "\n=== SF=1 Multi-Core Scaling (1, 2, 4, 8 threads) ===\n";
    for (const auto& t : targets) {
        std::cout << t.name << ":";
        for (size_t th : {size_t{1}, size_t{2}, size_t{4}, size_t{8}}) {
            QueryEngine eng(sf1_cat, th);
            std::cout << "  " << th << "T=" << std::fixed << std::setprecision(2)
                      << MeasureQueryMs(eng, t.sql) << "ms";
        }
        std::cout << "\n";
    }

    // Free SF=1 before building SF=5 (30M lineitem) for large-scale multi-core scaling
    // (Full SF=10 lineitem at 60M x 16 cols requires ~9.6 GiB, exceeding 7.6 GiB WSL RAM)
    {
        Catalog empty;
        sf1_cat = std::move(empty);
    }

    std::cout << "\nBuilding SF=5 lineitem (30M rows) for large-scale multi-core scaling...\n";
    Catalog sf5_cat;
    sf5_cat.RegisterTable(BuildLineitem(30000000));
    sf5_cat.AnalyzeAll();

    std::cout << "\n=== SF=5 (30M rows) Multi-Core Scaling (1, 2, 4, 8 threads) ===\n";
    for (const auto& [qname, qsql] : std::vector<std::pair<std::string, std::string>>{{"Q6", q6}, {"Q1", q1}}) {
        std::cout << qname << ":";
        for (size_t th : {size_t{1}, size_t{2}, size_t{4}, size_t{8}}) {
            QueryEngine eng(sf5_cat, th);
            std::cout << "  " << th << "T=" << std::fixed << std::setprecision(2)
                      << MeasureQueryMs(eng, qsql) << "ms";
        }
        std::cout << "\n";
    }

    return 0;
}
