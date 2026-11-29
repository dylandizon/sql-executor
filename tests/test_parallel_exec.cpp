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

    auto reg = std::make_shared<Table>(RegionSchema());
    reg->AppendRow({ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("ASIA")},
                    ScalarValue{StringView::MakeInline("r0")}});
    auto nat = std::make_shared<Table>(NationSchema());
    nat->AppendRow({ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("INDIA")},
                    ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("n0")}});
    auto sup = std::make_shared<Table>(SupplierSchema());
    for (int64_t s = 1; s <= 50; ++s) {
        sup->AppendRow({ScalarValue{s}, ScalarValue{StringView::MakeInline("S")},
                        ScalarValue{StringView::MakeInline("Addr")}, ScalarValue{int64_t{10}},
                        ScalarValue{StringView::MakeInline("111")}, ScalarValue{100.0},
                        ScalarValue{StringView::MakeInline("c")}});
    }
    auto part = std::make_shared<Table>(PartSchema());
    for (int64_t p = 1; p <= 200; ++p) {
        part->AppendRow({ScalarValue{p}, ScalarValue{StringView::MakeInline("P")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("B1")},
                         ScalarValue{StringView::FromExternal(
                             (p % 2 == 0) ? "PROMO BRUSHED COPPER" : "STANDARD POLISHED TIN")},
                         ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("BOX")},
                         ScalarValue{50.0}, ScalarValue{StringView::MakeInline("c")}});
    }
    auto cust = std::make_shared<Table>(CustomerSchema());
    for (int64_t c = 1; c <= 101; ++c) {
        cust->AppendRow({ScalarValue{c}, ScalarValue{StringView::MakeInline("Cust")},
                         ScalarValue{StringView::MakeInline("AddrC")}, ScalarValue{int64_t{10}},
                         ScalarValue{StringView::MakeInline("333")}, ScalarValue{500.0},
                         ScalarValue{StringView::MakeInline("BUILDING")},
                         ScalarValue{StringView::MakeInline("c")}});
    }
    cat.RegisterTable(reg);
    cat.RegisterTable(nat);
    cat.RegisterTable(sup);
    cat.RegisterTable(part);
    cat.RegisterTable(cust);
    cat.AnalyzeAll();

    const std::string q3 =
        "SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority "
        "FROM customer, orders, lineitem "
        "WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey AND l_orderkey = o_orderkey "
        "  AND o_orderdate < DATE '1995-03-15' AND l_shipdate > DATE '1995-03-15' "
        "GROUP BY l_orderkey, o_orderdate, o_shippriority "
        "ORDER BY revenue DESC, o_orderdate ASC LIMIT 10;";

    const std::string q5 =
        "SELECT n_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM customer, orders, lineitem, supplier, nation, region "
        "WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey AND l_suppkey = s_suppkey "
        "  AND c_nationkey = s_nationkey AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey "
        "  AND r_name = 'ASIA' AND o_orderdate >= DATE '1995-01-01' "
        "  AND o_orderdate < DATE '1995-01-01' + INTERVAL '1' YEAR "
        "GROUP BY n_name ORDER BY revenue DESC;";

    const std::string q10 =
        "SELECT c_custkey, c_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM customer, orders, lineitem, nation "
        "WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey "
        "  AND o_orderdate >= DATE '1995-01-01' AND o_orderdate < DATE '1995-04-01' "
        "  AND l_returnflag = 'R' AND c_nationkey = n_nationkey "
        "GROUP BY c_custkey, c_name ORDER BY revenue DESC LIMIT 10;";

    const std::string q14 =
        "SELECT 100.00 * SUM(CASE WHEN p_type LIKE 'PROMO%' "
        "                         THEN l_extendedprice * (1 - l_discount) ELSE 0 END) "
        "       / SUM(l_extendedprice * (1 - l_discount)) AS promo_revenue "
        "FROM lineitem, part "
        "WHERE l_partkey = p_partkey AND l_shipdate >= DATE '1995-09-01' "
        "  AND l_shipdate < DATE '1995-09-01' + INTERVAL '1' MONTH;";

    // Baseline 1 thread
    engine.SetNumThreads(1);
    auto ref_q1 = engine.ExecuteSql(q1);
    auto ref_q6 = engine.ExecuteSql(q6);
    auto ref_join = engine.ExecuteSql(join_q);
    auto ref_q3 = engine.ExecuteSql(q3);
    auto ref_q5 = engine.ExecuteSql(q5);
    auto ref_q10 = engine.ExecuteSql(q10);
    auto ref_q14 = engine.ExecuteSql(q14);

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

        auto r_q3 = engine.ExecuteSql(q3);
        ASSERT_EQ(r_q3.result.TotalRows(), ref_q3.result.TotalRows());
        for (size_t r = 0; r < ref_q3.result.TotalRows(); ++r) {
            EXPECT_EQ(r_q3.result.GetValue(r, 0), ref_q3.result.GetValue(r, 0));
            EXPECT_NEAR(std::get<double>(r_q3.result.GetValue(r, 1)),
                        std::get<double>(ref_q3.result.GetValue(r, 1)), 1e-4);
        }

        auto r_q5 = engine.ExecuteSql(q5);
        ASSERT_EQ(r_q5.result.TotalRows(), ref_q5.result.TotalRows());
        for (size_t r = 0; r < ref_q5.result.TotalRows(); ++r) {
            EXPECT_EQ(r_q5.result.GetValue(r, 0), ref_q5.result.GetValue(r, 0));
            EXPECT_NEAR(std::get<double>(r_q5.result.GetValue(r, 1)),
                        std::get<double>(ref_q5.result.GetValue(r, 1)), 1e-4);
        }

        auto r_q10 = engine.ExecuteSql(q10);
        ASSERT_EQ(r_q10.result.TotalRows(), ref_q10.result.TotalRows());
        for (size_t r = 0; r < ref_q10.result.TotalRows(); ++r) {
            EXPECT_EQ(r_q10.result.GetValue(r, 0), ref_q10.result.GetValue(r, 0));
            EXPECT_NEAR(std::get<double>(r_q10.result.GetValue(r, 2)),
                        std::get<double>(ref_q10.result.GetValue(r, 2)), 1e-4);
        }

        auto r_q14 = engine.ExecuteSql(q14);
        ASSERT_EQ(r_q14.result.TotalRows(), 1u);
        EXPECT_NEAR(std::get<double>(r_q14.result.GetValue(0, 0)),
                    std::get<double>(ref_q14.result.GetValue(0, 0)), 1e-4);
    }
}

}  // namespace
