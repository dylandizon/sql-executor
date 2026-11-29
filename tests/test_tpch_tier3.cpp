#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "vec/catalog/catalog.hpp"
#include "vec/expr/like_ops.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::expr;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

TEST(LikeOpsTest, PrefixSuffixContainsAndGeneral) {
    auto p_pref = CompiledLikePattern::Compile("PROMO%");
    EXPECT_EQ(p_pref.kind, LikePatternKind::kPrefix);
    EXPECT_TRUE(p_pref.MatchView(StringView::FromExternal("PROMO BRUSHED COPPER")));
    EXPECT_FALSE(p_pref.MatchView(StringView::MakeInline("STANDARD")));

    auto p_suf = CompiledLikePattern::Compile("%COPPER");
    EXPECT_EQ(p_suf.kind, LikePatternKind::kSuffix);
    EXPECT_TRUE(p_suf.MatchView(StringView::FromExternal("PROMO BRUSHED COPPER")));
    EXPECT_FALSE(p_suf.MatchView(StringView::FromExternal("COPPER BRUSHED")));

    auto p_con = CompiledLikePattern::Compile("%green%");
    EXPECT_EQ(p_con.kind, LikePatternKind::kContains);
    EXPECT_TRUE(p_con.MatchView(StringView::FromExternal("almond antique burnished green")));
    EXPECT_FALSE(p_con.MatchView(StringView::FromExternal("almond antique burnished red")));

    auto p_gen = CompiledLikePattern::Compile("B_a%#1_");
    EXPECT_EQ(p_gen.kind, LikePatternKind::kGeneral);
    EXPECT_TRUE(p_gen.Match("Brand#12"));
    EXPECT_FALSE(p_gen.Match("Brand#123"));
}

struct Tier3Fixture {
    Catalog cat;

    Tier3Fixture() {
        auto nat = std::make_shared<Table>(NationSchema());
        nat->AppendRow({ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("INDIA")},
                        ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("n")}});

        auto sup = std::make_shared<Table>(SupplierSchema());
        sup->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("S1")},
                        ScalarValue{StringView::MakeInline("A1")}, ScalarValue{int64_t{10}},
                        ScalarValue{StringView::MakeInline("111")}, ScalarValue{100.0},
                        ScalarValue{StringView::MakeInline("c")}});

        auto part = std::make_shared<Table>(PartSchema());
        // Part 100: green, Brand#12, SM CASE, size 3
        part->AppendRow({ScalarValue{int64_t{100}},
                         ScalarValue{StringView::FromExternal("forest green steel")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("Brand#12")},
                         ScalarValue{StringView::FromExternal("PROMO COPPER")},
                         ScalarValue{int64_t{3}}, ScalarValue{StringView::MakeInline("SM CASE")},
                         ScalarValue{50.0}, ScalarValue{StringView::MakeInline("c")}});
        // Part 101: red, Brand#23, MED BOX, size 7
        part->AppendRow({ScalarValue{int64_t{101}},
                         ScalarValue{StringView::FromExternal("crimson red tin")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("Brand#23")},
                         ScalarValue{StringView::FromExternal("STANDARD TIN")},
                         ScalarValue{int64_t{7}}, ScalarValue{StringView::MakeInline("MED BOX")},
                         ScalarValue{60.0}, ScalarValue{StringView::MakeInline("c")}});

        auto ps = std::make_shared<Table>(PartSuppSchema());
        ps->AppendRow({ScalarValue{int64_t{100}}, ScalarValue{int64_t{1}}, ScalarValue{int64_t{50}},
                       ScalarValue{10.0}, ScalarValue{StringView::MakeInline("ps1")}});
        ps->AppendRow({ScalarValue{int64_t{101}}, ScalarValue{int64_t{1}}, ScalarValue{int64_t{50}},
                       ScalarValue{20.0}, ScalarValue{StringView::MakeInline("ps2")}});

        auto cust = std::make_shared<Table>(CustomerSchema());
        cust->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("Customer#1")},
                         ScalarValue{StringView::MakeInline("Addr1")}, ScalarValue{int64_t{10}},
                         ScalarValue{StringView::MakeInline("111")}, ScalarValue{500.0},
                         ScalarValue{StringView::MakeInline("BUILDING")},
                         ScalarValue{StringView::MakeInline("c")}});

        auto ord = std::make_shared<Table>(OrdersSchema());
        ord->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("O")}, ScalarValue{5000.0},
                        ScalarValue{ParseDateEpochDays("1994-05-01")},
                        ScalarValue{StringView::MakeInline("1-URGENT")},
                        ScalarValue{StringView::MakeInline("Clerk#1")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o1")}});
        ord->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("F")}, ScalarValue{2000.0},
                        ScalarValue{ParseDateEpochDays("1994-06-01")},
                        ScalarValue{StringView::MakeInline("5-LOW")},
                        ScalarValue{StringView::MakeInline("Clerk#2")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o2")}});

        auto li = std::make_shared<Table>(LineitemSchema());
        // Order 1000, part 100 (green, Brand#12, SM CASE, size 3), qty 5, price 1000, disc 0.10 -> 900, ps_cost 10*5=50 => profit 850
        // Also qualifies Q12 (MAIL, ship 1994-03-01 < commit 1994-04-01 < receipt 1994-05-01, 1-URGENT -> high_line_count)
        // Also qualifies Q19 (Brand#12, SM CASE, qty 5 in [1..11], size 3 in [1..5], AIR, DELIVER IN PERSON)
        li->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{100}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{5.0},
                       ScalarValue{1000.0}, ScalarValue{0.10}, ScalarValue{0.05},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1994-03-01")},
                       ScalarValue{ParseDateEpochDays("1994-04-01")},
                       ScalarValue{ParseDateEpochDays("1994-05-01")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("AIR")},
                       ScalarValue{StringView::MakeInline("l0")}});
        // Order 1000, part 101 (red, Brand#23, MED BOX, size 7), qty 300 (so order 1000 total qty = 305 > 300 for Q18!)
        // Qualifies Q12 (MAIL, 1994-05-15 in 1994, 1-URGENT -> high)
        li->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{2}}, ScalarValue{300.0},
                       ScalarValue{2000.0}, ScalarValue{0.05}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1994-03-10")},
                       ScalarValue{ParseDateEpochDays("1994-04-10")},
                       ScalarValue{ParseDateEpochDays("1994-05-15")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("MAIL")},
                       ScalarValue{StringView::MakeInline("l1")}});
        // Order 1001, part 101, qty 15, price 500, disc 0.00 -> 500
        // Qualifies Q12 (SHIP, 1994-07-01 in 1994, 5-LOW -> low)
        // Qualifies Q19 (Brand#23, MED BOX, qty 15 in [10..20], size 7 in [1..10], AIR, DELIVER IN PERSON)
        li->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{15.0},
                       ScalarValue{500.0}, ScalarValue{0.00}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("A")},
                       ScalarValue{StringView::MakeInline("F")},
                       ScalarValue{ParseDateEpochDays("1994-05-01")},
                       ScalarValue{ParseDateEpochDays("1994-06-01")},
                       ScalarValue{ParseDateEpochDays("1994-07-01")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("AIR")},
                       ScalarValue{StringView::MakeInline("l2")}});
        li->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{2}}, ScalarValue{10.0},
                       ScalarValue{400.0}, ScalarValue{0.00}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("A")},
                       ScalarValue{StringView::MakeInline("F")},
                       ScalarValue{ParseDateEpochDays("1994-05-01")},
                       ScalarValue{ParseDateEpochDays("1994-06-01")},
                       ScalarValue{ParseDateEpochDays("1994-07-01")},
                       ScalarValue{StringView::MakeInline("NONE")},
                       ScalarValue{StringView::MakeInline("SHIP")},
                       ScalarValue{StringView::MakeInline("l3")}});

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

TEST(TpchTier3Test, Q9Q12Q18Q19EndToEnd) {
    Tier3Fixture fix;
    QueryEngine engine(fix.cat, 4);

    // TPC-H Q9
    const std::string q9 =
        "SELECT nation, o_year, SUM(amount) AS sum_profit "
        "FROM ("
        "  SELECT n_name AS nation, EXTRACT(YEAR FROM o_orderdate) AS o_year, "
        "         l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity AS amount "
        "  FROM part, supplier, lineitem, partsupp, orders, nation "
        "  WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey AND ps_partkey = l_partkey "
        "    AND p_partkey = l_partkey AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey "
        "    AND p_name LIKE '%green%'"
        ") AS profit "
        "GROUP BY nation, o_year "
        "ORDER BY nation, o_year DESC;";
    auto res_q9 = engine.ExecuteSql(q9);
    ASSERT_EQ(res_q9.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<StringView>(res_q9.result.GetValue(0, 0)).ToString(), "INDIA");
    EXPECT_EQ(std::get<int64_t>(res_q9.result.GetValue(0, 1)), 1994);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q9.result.GetValue(0, 2)), 850.0);

    // TPC-H Q12
    const std::string q12 =
        "SELECT l_shipmode, "
        "  SUM(CASE WHEN o_orderpriority = '1-URGENT' OR o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END) AS high_line_count, "
        "  SUM(CASE WHEN o_orderpriority <> '1-URGENT' AND o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END) AS low_line_count "
        "FROM orders, lineitem "
        "WHERE o_orderkey = l_orderkey "
        "  AND l_shipmode IN ('MAIL', 'SHIP') "
        "  AND l_commitdate < l_receiptdate "
        "  AND l_shipdate < l_commitdate "
        "  AND l_receiptdate >= DATE '1994-01-01' "
        "  AND l_receiptdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
        "GROUP BY l_shipmode "
        "ORDER BY l_shipmode;";
    auto res_q12 = engine.ExecuteSql(q12);
    ASSERT_EQ(res_q12.result.TotalRows(), 2u);
    EXPECT_EQ(std::get<StringView>(res_q12.result.GetValue(0, 0)).ToString(), "MAIL");
    EXPECT_DOUBLE_EQ(std::get<double>(res_q12.result.GetValue(0, 1)), 1.0);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q12.result.GetValue(0, 2)), 0.0);
    EXPECT_EQ(std::get<StringView>(res_q12.result.GetValue(1, 0)).ToString(), "SHIP");
    EXPECT_DOUBLE_EQ(std::get<double>(res_q12.result.GetValue(1, 1)), 0.0);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q12.result.GetValue(1, 2)), 1.0);

    // TPC-H Q18
    const std::string q18 =
        "SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, SUM(l_quantity) AS sum_qty "
        "FROM customer, orders, lineitem "
        "WHERE o_orderkey IN (SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING SUM(l_quantity) > 300) "
        "  AND c_custkey = o_custkey "
        "  AND o_orderkey = l_orderkey "
        "GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice "
        "ORDER BY o_totalprice DESC, o_orderdate "
        "LIMIT 100;";
    auto res_q18 = engine.ExecuteSql(q18);
    ASSERT_EQ(res_q18.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<int64_t>(res_q18.result.GetValue(0, 2)), 1000);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q18.result.GetValue(0, 5)), 305.0);

    // TPC-H Q19
    const std::string q19 =
        "SELECT SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM lineitem, part "
        "WHERE (p_partkey = l_partkey AND p_brand = 'Brand#12' "
        "       AND p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') "
        "       AND l_quantity >= 1 AND l_quantity <= 1 + 10 "
        "       AND p_size BETWEEN 1 AND 5 "
        "       AND l_shipmode IN ('AIR', 'AIR REG') "
        "       AND l_shipinstruct = 'DELIVER IN PERSON') "
        "   OR (p_partkey = l_partkey AND p_brand = 'Brand#23' "
        "       AND p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') "
        "       AND l_quantity >= 10 AND l_quantity <= 10 + 10 "
        "       AND p_size BETWEEN 1 AND 10 "
        "       AND l_shipmode IN ('AIR', 'AIR REG') "
        "       AND l_shipinstruct = 'DELIVER IN PERSON') "
        "   OR (p_partkey = l_partkey AND p_brand = 'Brand#34' "
        "       AND p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') "
        "       AND l_quantity >= 20 AND l_quantity <= 20 + 10 "
        "       AND p_size BETWEEN 1 AND 15 "
        "       AND l_shipmode IN ('AIR', 'AIR REG') "
        "       AND l_shipinstruct = 'DELIVER IN PERSON');";
    auto res_q19 = engine.ExecuteSql(q19);
    ASSERT_EQ(res_q19.result.TotalRows(), 1u);
    // 900.0 + 500.0 = 1400.0
    EXPECT_DOUBLE_EQ(std::get<double>(res_q19.result.GetValue(0, 0)), 1400.0);
}

}  // namespace
