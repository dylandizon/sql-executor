#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "vec/catalog/catalog.hpp"
#include "vec/cli/cli_runner.hpp"
#include "vec/sql/tpch_benchmark.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::cli;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

struct FullMiniTpchFixture {
    Catalog cat;

    FullMiniTpchFixture() {
        auto reg = std::make_shared<Table>(RegionSchema());
        reg->AppendRow({ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("ASIA")},
                        ScalarValue{StringView::MakeInline("r")}});

        auto nat = std::make_shared<Table>(NationSchema());
        nat->AppendRow({ScalarValue{int64_t{10}}, ScalarValue{StringView::MakeInline("INDIA")},
                        ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("n")}});

        auto sup = std::make_shared<Table>(SupplierSchema());
        sup->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("S1")},
                        ScalarValue{StringView::MakeInline("A1")}, ScalarValue{int64_t{10}},
                        ScalarValue{StringView::MakeInline("111")}, ScalarValue{100.0},
                        ScalarValue{StringView::MakeInline("c")}});

        auto part = std::make_shared<Table>(PartSchema());
        part->AppendRow({ScalarValue{int64_t{100}},
                         ScalarValue{StringView::FromExternal("forest green steel")},
                         ScalarValue{StringView::MakeInline("M1")},
                         ScalarValue{StringView::MakeInline("Brand#12")},
                         ScalarValue{StringView::FromExternal("PROMO COPPER")},
                         ScalarValue{int64_t{3}}, ScalarValue{StringView::MakeInline("SM CASE")},
                         ScalarValue{50.0}, ScalarValue{StringView::MakeInline("c")}});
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
        // Order 1000: 1994-05-01 (Q3, Q9, Q12, Q18)
        ord->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("O")}, ScalarValue{5000.0},
                        ScalarValue{ParseDateEpochDays("1994-05-01")},
                        ScalarValue{StringView::MakeInline("1-URGENT")},
                        ScalarValue{StringView::MakeInline("Clerk#1")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o1")}});
        // Order 1001: 1995-06-01 (Q5)
        ord->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("F")}, ScalarValue{2000.0},
                        ScalarValue{ParseDateEpochDays("1995-06-01")},
                        ScalarValue{StringView::MakeInline("5-LOW")},
                        ScalarValue{StringView::MakeInline("Clerk#2")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o2")}});
        // Order 1002: 1993-11-01 (Q10)
        ord->AppendRow({ScalarValue{int64_t{1002}}, ScalarValue{int64_t{1}},
                        ScalarValue{StringView::MakeInline("F")}, ScalarValue{1000.0},
                        ScalarValue{ParseDateEpochDays("1993-11-01")},
                        ScalarValue{StringView::MakeInline("2-HIGH")},
                        ScalarValue{StringView::MakeInline("Clerk#3")}, ScalarValue{int64_t{0}},
                        ScalarValue{StringView::MakeInline("o3")}});

        auto li = std::make_shared<Table>(LineitemSchema());
        // Q6, Q9, Q12, Q19 (disc=0.06, qty=5, ship=1994-03-01)
        li->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{100}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{5.0},
                       ScalarValue{1000.0}, ScalarValue{0.06}, ScalarValue{0.05},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1994-03-01")},
                       ScalarValue{ParseDateEpochDays("1994-04-01")},
                       ScalarValue{ParseDateEpochDays("1994-05-01")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("MAIL")},
                       ScalarValue{StringView::MakeInline("l0")}});
        // Q18 (order 1000 total qty = 305 > 300), Q3 (shipdate 1995-09-15 > 1995-03-15), Q14 (PROMO)
        li->AppendRow({ScalarValue{int64_t{1000}}, ScalarValue{int64_t{100}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{2}}, ScalarValue{300.0},
                       ScalarValue{2000.0}, ScalarValue{0.05}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("O")},
                       ScalarValue{ParseDateEpochDays("1995-09-15")},
                       ScalarValue{ParseDateEpochDays("1995-09-20")},
                       ScalarValue{ParseDateEpochDays("1995-09-25")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("AIR")},
                       ScalarValue{StringView::MakeInline("l1")}});
        // Q5 (order 1001) & Q12 (SHIP, 1994-07-01)
        li->AppendRow({ScalarValue{int64_t{1001}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{15.0},
                       ScalarValue{500.0}, ScalarValue{0.00}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("A")},
                       ScalarValue{StringView::MakeInline("F")},
                       ScalarValue{ParseDateEpochDays("1994-05-01")},
                       ScalarValue{ParseDateEpochDays("1994-06-01")},
                       ScalarValue{ParseDateEpochDays("1994-07-01")},
                       ScalarValue{StringView::FromExternal("DELIVER IN PERSON")},
                       ScalarValue{StringView::MakeInline("SHIP")},
                       ScalarValue{StringView::MakeInline("l2")}});
        // Q10 (order 1002, returnflag 'R')
        li->AppendRow({ScalarValue{int64_t{1002}}, ScalarValue{int64_t{101}},
                       ScalarValue{int64_t{1}}, ScalarValue{int64_t{1}}, ScalarValue{10.0},
                       ScalarValue{400.0}, ScalarValue{0.10}, ScalarValue{0.02},
                       ScalarValue{StringView::MakeInline("R")},
                       ScalarValue{StringView::MakeInline("F")},
                       ScalarValue{ParseDateEpochDays("1993-11-15")},
                       ScalarValue{ParseDateEpochDays("1993-12-01")},
                       ScalarValue{ParseDateEpochDays("1993-12-15")},
                       ScalarValue{StringView::MakeInline("NONE")},
                       ScalarValue{StringView::MakeInline("AIR")},
                       ScalarValue{StringView::MakeInline("l3")}});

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

TEST(CliRunnerTest, ExplainAnalyzeDumpAndReplayPlan) {
    FullMiniTpchFixture fix;
    CliRunner runner(fix.cat);

    // 1. .explain_analyze
    std::ostringstream out_ea;
    ASSERT_TRUE(runner.HandleLine(
        ".explain_analyze SELECT SUM(l_extendedprice * l_discount) AS rev FROM lineitem WHERE l_quantity < 24;",
        out_ea));
    EXPECT_NE(out_ea.str().find("EXPLAIN ANALYZE"), std::string::npos);
    EXPECT_NE(out_ea.str().find("actual_rows="), std::string::npos);

    // 2. Direct SQL execution output
    std::ostringstream out_sql;
    const std::string sql =
        "SELECT l_returnflag, COUNT(*) AS cnt FROM lineitem GROUP BY l_returnflag ORDER BY l_returnflag;";
    ASSERT_TRUE(runner.HandleLine(sql, out_sql));

    // 3. .dump_plan <file> <sql>
    const auto tmp_path =
        std::filesystem::temp_directory_path() / "vec_sql_test_dump_plan.json";
    std::filesystem::remove(tmp_path);

    std::ostringstream out_dump;
    ASSERT_TRUE(runner.HandleLine(".dump_plan \"" + tmp_path.string() + "\" " + sql, out_dump));
    EXPECT_NE(out_dump.str().find("Wrote plan JSON"), std::string::npos);
    ASSERT_TRUE(std::filesystem::exists(tmp_path));

    // Verify file contains valid JSON
    {
        std::ifstream ifs(tmp_path);
        const auto parsed = nlohmann::json::parse(ifs);
        EXPECT_TRUE(parsed.contains("plan"));
    }

    // 4. .replay_plan <file>
    std::ostringstream out_replay;
    ASSERT_TRUE(runner.HandleLine(".replay_plan \"" + tmp_path.string() + "\"", out_replay));
    EXPECT_EQ(out_replay.str(), out_sql.str());

    std::filesystem::remove(tmp_path);
}

TEST(CliRunnerTest, BenchmarkTpchAll10Queries) {
    FullMiniTpchFixture fix;
    CliRunner runner(fix.cat);

    std::ostringstream out;
    ASSERT_TRUE(runner.HandleLine(".benchmark tpch", out));

    const std::string table = out.str();
    EXPECT_NE(table.find("10/10 queries passed"), std::string::npos) << table;
    for (const char* qname : {"Q1", "Q3", "Q5", "Q6", "Q9", "Q10", "Q12", "Q14", "Q18", "Q19"}) {
        EXPECT_NE(table.find(qname), std::string::npos) << "Missing " << qname << " in:\n" << table;
    }
    EXPECT_EQ(table.find("FAIL"), std::string::npos) << table;
}

}  // namespace
