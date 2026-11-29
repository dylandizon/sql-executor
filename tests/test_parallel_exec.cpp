#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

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

std::shared_ptr<Table> BuildMultiRowGroupLineitem(size_t n) {
    auto tbl = std::make_shared<Table>(LineitemSchema());
    const int64_t base_date = ParseDateEpochDays("1993-01-01");
    for (size_t i = 0; i < n; ++i) {
        const double qty = static_cast<double>((i % 50) + 1);
        const double price = qty * 100.0 + static_cast<double>(i % 97);
        const double disc = static_cast<double>(i % 11) * 0.01;
        const double tax = static_cast<double>(i % 9) * 0.01;
        const std::string rf = (i % 3 == 0) ? "A" : ((i % 3 == 1) ? "N" : "R");
        const std::string ls = (i % 2 == 0) ? "F" : "O";
        const int64_t shipdate = base_date + static_cast<int64_t>((i * 7) % 2300);

        tbl->AppendRow({
            ScalarValue{static_cast<int64_t>((i % 1000) + 1)},
            ScalarValue{static_cast<int64_t>((i % 200) + 1)},
            ScalarValue{static_cast<int64_t>((i % 50) + 1)},
            ScalarValue{static_cast<int64_t>((i % 4) + 1)},
            ScalarValue{qty},
            ScalarValue{price},
            ScalarValue{disc},
            ScalarValue{tax},
            ScalarValue{StringView::MakeInline(rf)},
            ScalarValue{StringView::MakeInline(ls)},
            ScalarValue{shipdate},
            ScalarValue{shipdate + 5},
            ScalarValue{shipdate + 10},
            ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
            ScalarValue{StringView::MakeInline((i % 2 == 0) ? "MAIL" : "SHIP")},
            ScalarValue{StringView::MakeInline("comment")},
        });
    }
    return tbl;
}

TEST(ParallelExecTest, IdenticalResultsAcrossThreadCounts) {
    // 80,000 rows -> spans 2 RowGroups and 5 morsels (16,384 rows/morsel)
    constexpr size_t kRows = 80000;
    auto li = BuildMultiRowGroupLineitem(kRows);

    auto ord = std::make_shared<Table>(OrdersSchema());
    for (int64_t k = 1; k <= 1000; ++k) {
        ord->AppendRow({
            ScalarValue{k},
            ScalarValue{(k % 100) + 1},
            ScalarValue{StringView::MakeInline("O")},
            ScalarValue{1000.0},
            ScalarValue{ParseDateEpochDays("1995-03-01")},
            ScalarValue{StringView::MakeInline("1-URGENT")},
            ScalarValue{StringView::MakeInline("Clerk#1")},
            ScalarValue{int64_t{0}},
            ScalarValue{StringView::MakeInline("o")},
        });
    }

    Catalog cat;
    cat.RegisterTable(li);
    cat.RegisterTable(ord);
    cat.AnalyzeAll();

    QueryEngine engine(cat);

    const std::string q1 =
        "SELECT l_returnflag, l_linestatus, SUM(l_quantity) AS sum_qty, "
        "       SUM(l_extendedprice * (1 - l_discount)) AS sum_disc, COUNT(*) AS cnt "
        "FROM lineitem "
        "WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90' DAY "
        "GROUP BY l_returnflag, l_linestatus "
        "ORDER BY l_returnflag, l_linestatus;";

    const std::string q6 =
        "SELECT SUM(l_extendedprice * l_discount) AS revenue "
        "FROM lineitem "
        "WHERE l_shipdate >= DATE '1994-01-01' "
        "  AND l_shipdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
        "  AND l_discount BETWEEN 0.05 AND 0.07 "
        "  AND l_quantity < 24;";

    const std::string join_q =
        "SELECT o_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS rev "
        "FROM orders, lineitem "
        "WHERE o_orderkey = l_orderkey AND l_quantity < 10 "
        "GROUP BY o_orderkey "
        "ORDER BY rev DESC, o_orderkey ASC "
        "LIMIT 10;";

    // Baseline 1 thread
    engine.SetNumThreads(1);
    auto ref_q1 = engine.ExecuteSql(q1);
    auto ref_q6 = engine.ExecuteSql(q6);
    auto ref_join = engine.ExecuteSql(join_q);

    for (size_t threads : {size_t{2}, size_t{4}, size_t{8}}) {
        engine.SetNumThreads(threads);

        auto r_q1 = engine.ExecuteSql(q1);
        ASSERT_EQ(r_q1.result.TotalRows(), ref_q1.result.TotalRows()) << "threads=" << threads;
        for (size_t r = 0; r < ref_q1.result.TotalRows(); ++r) {
            EXPECT_EQ(r_q1.result.GetValue(r, 0), ref_q1.result.GetValue(r, 0));
            EXPECT_EQ(r_q1.result.GetValue(r, 1), ref_q1.result.GetValue(r, 1));
            EXPECT_NEAR(std::get<double>(r_q1.result.GetValue(r, 2)),
                        std::get<double>(ref_q1.result.GetValue(r, 2)), 1e-6);
            EXPECT_NEAR(std::get<double>(r_q1.result.GetValue(r, 3)),
                        std::get<double>(ref_q1.result.GetValue(r, 3)), 1e-4);
            EXPECT_EQ(r_q1.result.GetValue(r, 4), ref_q1.result.GetValue(r, 4));
        }

        auto r_q6 = engine.ExecuteSql(q6);
        ASSERT_EQ(r_q6.result.TotalRows(), 1u);
        EXPECT_NEAR(std::get<double>(r_q6.result.GetValue(0, 0)),
                    std::get<double>(ref_q6.result.GetValue(0, 0)), 1e-4);

        auto r_join = engine.ExecuteSql(join_q);
        ASSERT_EQ(r_join.result.TotalRows(), ref_join.result.TotalRows()) << "threads=" << threads;
        for (size_t r = 0; r < ref_join.result.TotalRows(); ++r) {
            EXPECT_EQ(r_join.result.GetValue(r, 0), ref_join.result.GetValue(r, 0));
            EXPECT_NEAR(std::get<double>(r_join.result.GetValue(r, 1)),
                        std::get<double>(ref_join.result.GetValue(r, 1)), 1e-4);
        }
    }
}

}  // namespace
