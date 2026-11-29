#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "opt/ir/plan_node.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::exec;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

struct MiniTpch {
    Catalog cat;

    MiniTpch() {
        auto reg = std::make_shared<Table>(RegionSchema());
        reg->AppendRow({ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("ASIA")},
                        ScalarValue{StringView::MakeInline("r0")}});
        reg->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("EUROPE")},
                        ScalarValue{StringView::MakeInline("r1")}});

        auto nat = std::make_shared<Table>(NationSchema());
        nat->AppendRow({ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("INDIA")},
                        ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("n0")}});
        nat->AppendRow({ScalarValue{int64_t{20}}, ScalarValue{StringView::MakeInline("FRANCE")},
                        ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("n1")}});

        auto sup = std::make_shared<Table>(SupplierSchema());
        sup->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("S1")},
                        ScalarValue{StringView::MakeInline("Addr1")}, ScalarValue{int64_t{10}},
                        ScalarValue{StringView::MakeInline("111")}, ScalarValue{100.0},
                        ScalarValue{StringView::MakeInline("c")}});
        sup->AppendRow({ScalarValue{int64_t{2}}, ScalarValue{StringView::MakeInline("S2")},
                        ScalarValue{StringView::MakeInline("Addr2")}, ScalarValue{int64_t{20}},
                        ScalarValue{StringView::MakeInline("222")}, ScalarValue{200.0},
                        ScalarValue{StringView::MakeInline("c")}});

        auto part = std::make_shared<Table>(PartSchema());
        part->AppendRow({ScalarValue{int64_t{100}}, ScalarValue{StringView::MakeInline("P1")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("B1")},
                         ScalarValue{StringView::FromExternal("PROMO BRUSHED COPPER")},
                         ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("BOX")},
                         ScalarValue{50.0}, ScalarValue{StringView::MakeInline("c")}});
        part->AppendRow({ScalarValue{int64_t{101}}, ScalarValue{StringView::MakeInline("P2")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("B1")},
                         ScalarValue{StringView::FromExternal("STANDARD POLISHED TIN")},
                         ScalarValue{int64_t{20}}, ScalarValue{StringView::MakeInline("BAG")},
                         ScalarValue{60.0}, ScalarValue{StringView::MakeInline("c")}});

        auto cust = std::make_shared<Table>(CustomerSchema());
        cust->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("Cust#1")},
                         ScalarValue{StringView::MakeInline("AddrC1")}, ScalarValue{int64_t{10}},
                         ScalarValue{StringView::MakeInline("333")}, ScalarValue{500.0},
                         ScalarValue{StringView::MakeInline("BUILDING")},
                         ScalarValue{StringView::MakeInline("c1")}});
        cust->AppendRow({ScalarValue{int64_t{2}}, ScalarValue{StringView::MakeInline("Cust#2")},
                         ScalarValue{StringView::MakeInline("AddrC2")}, ScalarValue{int64_t{20}},
                         ScalarValue{StringView::MakeInline("444")}, ScalarValue{600.0},
                         ScalarValue{StringView::MakeInline("AUTOMOBILE")},
                         ScalarValue{StringView::MakeInline("c2")}});

        auto ord = std::make_shared<Table>(OrdersSchema());
        ord->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("O")}, ScalarValue{300.0},
                        ScalarValue{ParseDateEpochDays("1995-03-01")},
                        ScalarValue{StringView::MakeInline("1-URGENT")},
                        ScalarValue{StringView::MakeInline("Clerk#1")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o1")}});
        ord->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("O")}, ScalarValue{400.0},
                        ScalarValue{ParseDateEpochDays("1993-11-01")},
                        ScalarValue{StringView::MakeInline("2-HIGH")},
                        ScalarValue{StringView::MakeInline("Clerk#2")}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("o2")}});
        ord->AppendRow({ScalarValue{int64_t{1002}}, ScalarValue{int64_t{2}},
                        ScalarValue{StringView::MakeInline("F")}, ScalarValue{500.0},
                        ScalarValue{ParseDateEpochDays("1995-02-01")},
                        ScalarValue{StringView::MakeInline("1-URGENT")},
                        ScalarValue{StringView::MakeInline("Clerk#3")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o3")}});

        auto li = std::make_shared<Table>(LineitemSchema());
        // Row 0: order 1000 (cust 1 BUILDING, o_orderdate 1995-03-01), part 100 (PROMO), supp 1 (INDIA/ASIA), shipdate 1995-09-05
        li->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{100}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{10.0},
                       ScalarValue{1000.0}, ScalarValue{0.10}, ScalarValue{0.05},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1995-09-05")},
                       ScalarValue{ParseDateEpochDays("1995-08-01")},
                       ScalarValue{ParseDateEpochDays("1995-09-10")},
                       ScalarValue{StringView::MakeInline("NONE")},
                       ScalarValue{StringView::MakeInline("MAIL")},
                       ScalarValue{StringView::MakeInline("l0")}});
        // Row 1: order 1001 (cust 1 BUILDING, o_orderdate 1993-11-01), part 101 (STANDARD), supp 1, shipdate 1993-12-01, retflag R
        li->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{5.0},
                       ScalarValue{200.0}, ScalarValue{0.05}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("F")},
                       ScalarValue{ParseDateEpochDays("1993-12-01")},
                       ScalarValue{ParseDateEpochDays("1993-11-15")},
                       ScalarValue{ParseDateEpochDays("1993-12-10")},
                       ScalarValue{StringView::MakeInline("NONE")},
                       ScalarValue{StringView::MakeInline("SHIP")},
                       ScalarValue{StringView::MakeInline("l1")}});
        // Row 2: order 1002 (cust 2 AUTOMOBILE, o_orderdate 1995-02-01), part 101 (STANDARD), supp 2 (FRANCE/EUROPE), shipdate 1995-09-15
        li->AppendRow({ScalarValue{int64_t{1002}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{2}}, ScalarValue{int64_t{1}}, ScalarValue{8.0},
                       ScalarValue{500.0}, ScalarValue{0.00}, ScalarValue{0.04},
                       ScalarValue{StringView::MakeInline("A")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1995-09-15")},
                       ScalarValue{ParseDateEpochDays("1995-09-01")},
                       ScalarValue{ParseDateEpochDays("1995-09-20")},
                       ScalarValue{StringView::MakeInline("NONE")},
                       ScalarValue{StringView::MakeInline("AIR")},
                       ScalarValue{StringView::MakeInline("l2")}});

        cat.RegisterTable(reg);
        cat.RegisterTable(nat);
        cat.RegisterTable(sup);
        cat.RegisterTable(part);
        cat.RegisterTable(cust);
        auto ord_h = cat.RegisterTable(ord);
        cat.RegisterTable(li);
        cat.RegisterIndex(ord_h, "idx_orders_pk", {*cat.FindColumn(ord_h, "o_orderkey")}, {true},
                          true);
        cat.AnalyzeAll();
    }
};

TEST(JoinsAndIndexTest, ForcedPlanJoinAndIndexScanEquivalence) {
    MiniTpch tpch;
    auto& cat = tpch.cat;

    auto ord_h = *cat.FindTable("orders");
    auto li_h = *cat.FindTable("lineitem");
    auto idx_ord = *cat.FindIndex("idx_orders_pk");

    opt::TableId opt_ord = cat.ToOptTableId(ord_h);
    opt::TableId opt_li = cat.ToOptTableId(li_h);
    opt::IndexId opt_idx = cat.ToOptIndexId(idx_ord);

    opt::ColumnId o_okey = cat.ToOptColumnId(*cat.FindColumn(ord_h, "o_orderkey"));
    opt::ColumnId o_cust = cat.ToOptColumnId(*cat.FindColumn(ord_h, "o_custkey"));
    opt::ColumnId l_okey = cat.ToOptColumnId(*cat.FindColumn(li_h, "l_orderkey"));
    opt::ColumnId l_qty = cat.ToOptColumnId(*cat.FindColumn(li_h, "l_quantity"));

    // 1. SeqScan + Filter vs IndexScan(pushed_predicate) equivalence
    auto idx_pred = opt::ScalarExpr::MakeAnd(
        opt::ScalarExpr::MakeComp(opt::CompOp::kGe, opt::ScalarExpr::MakeCol(o_okey),
                                  opt::ScalarExpr::MakeInt(1001)),
        opt::ScalarExpr::MakeComp(opt::CompOp::kLe, opt::ScalarExpr::MakeCol(o_okey),
                                  opt::ScalarExpr::MakeInt(1002)));

    auto seq_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::SeqScan{opt_ord}, opt::GroupId{0}, opt::ExprId{0}, 1.0, 3.0, {}});
    auto flt_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Filter{idx_pred}, opt::GroupId{1}, opt::ExprId{1}, 1.0, 2.0, {seq_node}});
    auto seq_proj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Project{{o_okey, o_cust}}, opt::GroupId{2}, opt::ExprId{2}, 1.0, 2.0, {flt_node}});

    auto idx_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::IndexScan{opt_ord, opt_idx, idx_pred}, opt::GroupId{3}, opt::ExprId{3}, 1.0, 2.0, {}});
    auto idx_proj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Project{{o_okey, o_cust}}, opt::GroupId{4}, opt::ExprId{4}, 1.0, 2.0, {idx_node}});

    auto seq_res = ExecutePlan(cat, seq_proj);
    auto idx_res = ExecutePlan(cat, idx_proj);
    ASSERT_EQ(seq_res.TotalRows(), 2u);
    ASSERT_EQ(idx_res.TotalRows(), 2u);
    for (size_t r = 0; r < 2; ++r) {
        EXPECT_EQ(seq_res.GetValue(r, 0), idx_res.GetValue(r, 0));
        EXPECT_EQ(seq_res.GetValue(r, 1), idx_res.GetValue(r, 1));
    }

    // 2. HashJoin vs SortMergeJoin vs NestedLoopJoin equivalence (INNER & LEFT)
    auto join_cond =
        opt::ScalarExpr::MakeEq(opt::ScalarExpr::MakeCol(o_okey), opt::ScalarExpr::MakeCol(l_okey));

    for (opt::JoinType jtype : {opt::JoinType::kInner, opt::JoinType::kLeft}) {
        auto left_scan = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::SeqScan{opt_ord}, opt::GroupId{10}, opt::ExprId{10}, 1.0, 3.0, {}});
        auto right_scan = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::SeqScan{opt_li}, opt::GroupId{11}, opt::ExprId{11}, 1.0, 3.0, {}});

        auto hj_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::HashJoin{jtype, join_cond},
            opt::GroupId{12},
            opt::ExprId{12},
            1.0,
            3.0,
            {left_scan, right_scan}});

        auto left_sort = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::Sort{{{o_okey, true}}}, opt::GroupId{13}, opt::ExprId{13}, 1.0, 3.0, {left_scan}});
        auto right_sort = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::Sort{{{l_okey, true}}}, opt::GroupId{14}, opt::ExprId{14}, 1.0, 3.0, {right_scan}});
        auto smj_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::SortMergeJoin{jtype, join_cond, {o_okey}, {l_okey}},
            opt::GroupId{15},
            opt::ExprId{15},
            1.0,
            3.0,
            {left_sort, right_sort}});

        auto nlj_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
            opt::NestedLoopJoin{jtype, join_cond},
            opt::GroupId{16},
            opt::ExprId{16},
            1.0,
            3.0,
            {left_scan, right_scan}});

        auto wrap_proj = [&](opt::PhysicalPlanNodePtr j) {
            return std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
                opt::Project{{o_okey, l_qty}}, opt::GroupId{17}, opt::ExprId{17}, 1.0, 3.0, {j}});
        };

        auto collect_sorted = [&](const QueryResult& qr) {
            std::vector<std::pair<int64_t, double>> rows;
            for (size_t r = 0; r < qr.TotalRows(); ++r) {
                rows.emplace_back(std::get<int64_t>(qr.GetValue(r, 0)),
                                  std::get<double>(qr.GetValue(r, 1)));
            }
            std::sort(rows.begin(), rows.end());
            return rows;
        };

        auto r_hj = collect_sorted(ExecutePlan(cat, wrap_proj(hj_node)));
        auto r_smj = collect_sorted(ExecutePlan(cat, wrap_proj(smj_node)));
        auto r_nlj = collect_sorted(ExecutePlan(cat, wrap_proj(nlj_node)));

        EXPECT_EQ(r_hj, r_smj);
        EXPECT_EQ(r_hj, r_nlj);
        EXPECT_EQ(r_hj.size(), 3u);
    }
}

TEST(TpchMultiTableTest, Q3Q5Q10Q14EndToEnd) {
    MiniTpch tpch;
    QueryEngine engine(tpch.cat);

    // TPC-H Q3
    const std::string q3 =
        "SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority "
        "FROM customer, orders, lineitem "
        "WHERE c_mktsegment = 'BUILDING' "
        "  AND c_custkey = o_custkey "
        "  AND l_orderkey = o_orderkey "
        "  AND o_orderdate < DATE '1995-03-15' "
        "  AND l_shipdate > DATE '1995-03-15' "
        "GROUP BY l_orderkey, o_orderdate, o_shippriority "
        "ORDER BY revenue DESC, o_orderdate ASC "
        "LIMIT 10;";
    auto res_q3 = engine.ExecuteSql(q3);
    ASSERT_EQ(res_q3.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<int64_t>(res_q3.result.GetValue(0, 0)), 1000);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q3.result.GetValue(0, 1)), 900.0);

    // TPC-H Q5
    const std::string q5 =
        "SELECT n_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM customer, orders, lineitem, supplier, nation, region "
        "WHERE c_custkey = o_custkey "
        "  AND l_orderkey = o_orderkey "
        "  AND l_suppkey = s_suppkey "
        "  AND c_nationkey = s_nationkey "
        "  AND s_nationkey = n_nationkey "
        "  AND n_regionkey = r_regionkey "
        "  AND r_name = 'ASIA' "
        "  AND o_orderdate >= DATE '1995-01-01' "
        "  AND o_orderdate < DATE '1995-01-01' + INTERVAL '1' YEAR "
        "GROUP BY n_name "
        "ORDER BY revenue DESC;";
    auto res_q5 = engine.ExecuteSql(q5);
    ASSERT_EQ(res_q5.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<StringView>(res_q5.result.GetValue(0, 0)).ToString(), "INDIA");
    EXPECT_DOUBLE_EQ(std::get<double>(res_q5.result.GetValue(0, 1)), 900.0);

    // TPC-H Q10
    const std::string q10 =
        "SELECT c_custkey, c_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue, "
        "       c_acctbal, n_name, c_address, c_phone, c_comment "
        "FROM customer, orders, lineitem, nation "
        "WHERE c_custkey = o_custkey "
        "  AND l_orderkey = o_orderkey "
        "  AND o_orderdate >= DATE '1993-10-01' "
        "  AND o_orderdate < DATE '1993-10-01' + INTERVAL '3' MONTH "
        "  AND l_returnflag = 'R' "
        "  AND c_nationkey = n_nationkey "
        "GROUP BY c_custkey, c_name, c_acctbal, c_phone, n_name, c_address, c_comment "
        "ORDER BY revenue DESC "
        "LIMIT 20;";
    auto res_q10 = engine.ExecuteSql(q10);
    ASSERT_EQ(res_q10.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<int64_t>(res_q10.result.GetValue(0, 0)), 1);
    EXPECT_DOUBLE_EQ(std::get<double>(res_q10.result.GetValue(0, 2)), 190.0);

    // TPC-H Q14
    const std::string q14 =
        "SELECT 100.00 * SUM(CASE WHEN p_type LIKE 'PROMO%' "
        "                         THEN l_extendedprice * (1 - l_discount) "
        "                         ELSE 0 END) / SUM(l_extendedprice * (1 - l_discount)) AS promo_revenue "
        "FROM lineitem, part "
        "WHERE l_partkey = p_partkey "
        "  AND l_shipdate >= DATE '1995-09-01' "
        "  AND l_shipdate < DATE '1995-09-01' + INTERVAL '1' MONTH;";
    auto res_q14 = engine.ExecuteSql(q14);
    ASSERT_EQ(res_q14.result.TotalRows(), 1u);
    // Row 0 (promo): 900.0; Row 2 (standard): 500.0 => 100 * 900 / 1400 = 64.285714...
    EXPECT_NEAR(std::get<double>(res_q14.result.GetValue(0, 0)), 100.0 * 900.0 / 1400.0, 1e-6);
}

}  // namespace
