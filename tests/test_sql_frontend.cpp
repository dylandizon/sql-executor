#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"
#include "vec/sql/parser.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

std::shared_ptr<Table> BuildSampleLineitem(size_t n) {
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
            ScalarValue{static_cast<int64_t>(i + 1)},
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

TEST(SqlFrontendTest, ParserAndDesugaringBetweenInHavingLimit) {
    auto tbl = BuildSampleLineitem(200);
    Catalog cat;
    cat.RegisterTable(tbl);
    cat.AnalyzeAll();

    QueryEngine engine(cat);

    // IN + BETWEEN + ORDER BY + LIMIT
    const std::string sql =
        "SELECT l_returnflag, COUNT(*) AS cnt "
        "FROM lineitem "
        "WHERE l_returnflag IN ('A', 'R') AND l_quantity BETWEEN 10 AND 30 "
        "GROUP BY l_returnflag "
        "HAVING COUNT(*) > 0 "
        "ORDER BY l_returnflag DESC "
        "LIMIT 2;";

    auto res = engine.ExecuteSql(sql);
    ASSERT_EQ(res.result.TotalRows(), 2u);
    EXPECT_EQ(std::get<StringView>(res.result.GetValue(0, 0)).ToString(), "R");
    EXPECT_EQ(std::get<StringView>(res.result.GetValue(1, 0)).ToString(), "A");
    EXPECT_GT(std::get<int64_t>(res.result.GetValue(0, 1)), 0);
}

TEST(SqlFrontendTest, TpchQ6ExactMatch) {
    constexpr size_t kRows = 5000;
    auto tbl = BuildSampleLineitem(kRows);
    Catalog cat;
    cat.RegisterTable(tbl);
    cat.AnalyzeAll();

    QueryEngine engine(cat);

    const std::string q6 =
        "SELECT SUM(l_extendedprice * l_discount) AS revenue "
        "FROM lineitem "
        "WHERE l_shipdate >= DATE '1994-01-01' "
        "  AND l_shipdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
        "  AND l_discount BETWEEN 0.06 - 0.01 AND 0.06 + 0.01 "
        "  AND l_quantity < 24;";

    auto res = engine.ExecuteSql(q6);
    ASSERT_EQ(res.result.TotalRows(), 1u);
    ASSERT_EQ(res.column_names[0], "revenue");

    // Compute exact reference
    const int64_t d_start = ParseDateEpochDays("1994-01-01");
    const int64_t d_end = ParseDateEpochDays("1995-01-01");
    double ref_revenue = 0.0;
    const int64_t base_date = ParseDateEpochDays("1993-01-01");
    for (size_t i = 0; i < kRows; ++i) {
        const double qty = static_cast<double>((i % 50) + 1);
        const double price = qty * 100.0 + static_cast<double>(i % 97);
        const double disc = static_cast<double>(i % 11) * 0.01;
        const int64_t shipdate = base_date + static_cast<int64_t>((i * 7) % 2300);
        if (shipdate >= d_start && shipdate < d_end && disc >= (0.06 - 0.01) &&
            disc <= (0.06 + 0.01) && qty < 24.0) {
            ref_revenue += price * disc;
        }
    }

    const double actual_revenue = std::get<double>(res.result.GetValue(0, 0));
    EXPECT_NEAR(actual_revenue, ref_revenue, 1e-6);
}

TEST(SqlFrontendTest, TpchQ1ExactMatch) {
    constexpr size_t kRows = 5000;
    auto tbl = BuildSampleLineitem(kRows);
    Catalog cat;
    cat.RegisterTable(tbl);
    cat.AnalyzeAll();

    QueryEngine engine(cat);

    const std::string q1 =
        "SELECT "
        "  l_returnflag, "
        "  l_linestatus, "
        "  SUM(l_quantity) AS sum_qty, "
        "  SUM(l_extendedprice) AS sum_base_price, "
        "  SUM(l_extendedprice * (1 - l_discount)) AS sum_disc_price, "
        "  SUM(l_extendedprice * (1 - l_discount) * (1 + l_tax)) AS sum_charge, "
        "  AVG(l_quantity) AS avg_qty, "
        "  AVG(l_extendedprice) AS avg_price, "
        "  AVG(l_discount) AS avg_disc, "
        "  COUNT(*) AS count_order "
        "FROM lineitem "
        "WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90' DAY "
        "GROUP BY l_returnflag, l_linestatus "
        "ORDER BY l_returnflag, l_linestatus;";

    auto res = engine.ExecuteSql(q1);

    struct RefGroup {
        double sum_qty{0}, sum_base{0}, sum_disc{0}, sum_charge{0}, sum_d{0};
        int64_t cnt{0};
    };
    std::map<std::pair<std::string, std::string>, RefGroup> ref;
    const int64_t cutoff = ParseDateEpochDays("1998-12-01") - 90;
    const int64_t base_date = ParseDateEpochDays("1993-01-01");
    for (size_t i = 0; i < kRows; ++i) {
        const int64_t shipdate = base_date + static_cast<int64_t>((i * 7) % 2300);
        if (shipdate > cutoff) continue;
        const double qty = static_cast<double>((i % 50) + 1);
        const double price = qty * 100.0 + static_cast<double>(i % 97);
        const double disc = static_cast<double>(i % 11) * 0.01;
        const double tax = static_cast<double>(i % 9) * 0.01;
        const std::string rf = (i % 3 == 0) ? "A" : ((i % 3 == 1) ? "N" : "R");
        const std::string ls = (i % 2 == 0) ? "F" : "O";

        auto& g = ref[{rf, ls}];
        g.sum_qty += qty;
        g.sum_base += price;
        g.sum_disc += price * (1.0 - disc);
        g.sum_charge += price * (1.0 - disc) * (1.0 + tax);
        g.sum_d += disc;
        ++g.cnt;
    }

    ASSERT_EQ(res.result.TotalRows(), ref.size());
    size_t row_idx = 0;
    for (const auto& [key, g] : ref) {
        EXPECT_EQ(std::get<StringView>(res.result.GetValue(row_idx, 0)).ToString(), key.first);
        EXPECT_EQ(std::get<StringView>(res.result.GetValue(row_idx, 1)).ToString(), key.second);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 2)), g.sum_qty, 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 3)), g.sum_base, 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 4)), g.sum_disc, 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 5)), g.sum_charge, 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 6)),
                    g.sum_qty / static_cast<double>(g.cnt), 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 7)),
                    g.sum_base / static_cast<double>(g.cnt), 1e-6);
        EXPECT_NEAR(std::get<double>(res.result.GetValue(row_idx, 8)),
                    g.sum_d / static_cast<double>(g.cnt), 1e-6);
        EXPECT_EQ(std::get<int64_t>(res.result.GetValue(row_idx, 9)), g.cnt);
        ++row_idx;
    }
}

}  // namespace
