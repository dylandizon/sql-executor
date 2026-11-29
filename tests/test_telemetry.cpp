#include <gtest/gtest.h>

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

TEST(TelemetryTest, ExplainAnalyzeSingleAndMultiThread) {
    auto tbl = std::make_shared<Table>(LineitemSchema());
    constexpr size_t kRows = 70000;  // 2 RowGroups, 5 morsels
    const int64_t d_1994 = ParseDateEpochDays("1994-06-01");
    for (size_t i = 0; i < kRows; ++i) {
        tbl->AppendRow({
            ScalarValue{static_cast<int64_t>(i + 1)},
            ScalarValue{static_cast<int64_t>((i % 100) + 1)},
            ScalarValue{static_cast<int64_t>((i % 50) + 1)},
            ScalarValue{int64_t{1}},
            ScalarValue{static_cast<double>((i % 50) + 1)},
            ScalarValue{1000.0},
            ScalarValue{0.06},
            ScalarValue{0.02},
            ScalarValue{StringView::MakeInline((i % 2 == 0) ? "A" : "R")},
            ScalarValue{StringView::MakeInline("O")},
            ScalarValue{d_1994},
            ScalarValue{d_1994 + 5},
            ScalarValue{d_1994 + 10},
            ScalarValue{StringView::MakeInline("NONE")},
            ScalarValue{StringView::MakeInline("MAIL")},
            ScalarValue{StringView::MakeInline("c")},
        });
    }

    Catalog cat;
    cat.RegisterTable(tbl);
    cat.AnalyzeAll();

    QueryEngine engine(cat);
    const std::string sql =
        "SELECT l_returnflag, SUM(l_extendedprice * l_discount) AS rev "
        "FROM lineitem "
        "WHERE l_quantity < 26 "
        "GROUP BY l_returnflag "
        "ORDER BY l_returnflag;";

    for (size_t threads : {size_t{1}, size_t{4}}) {
        engine.SetNumThreads(threads);
        std::string report = engine.ExplainAnalyzeSql(sql);
        EXPECT_NE(report.find("== EXPLAIN ANALYZE =="), std::string::npos);
        EXPECT_NE(report.find("Total Execution Time:"), std::string::npos);
        EXPECT_NE(report.find("actual_rows=70000"), std::string::npos) << report;
        EXPECT_NE(report.find("actual_rows=2"), std::string::npos) << report;
        EXPECT_NE(report.find("morsels=5"), std::string::npos) << report;
        EXPECT_NE(report.find("rg_skipped=0"), std::string::npos) << report;
        EXPECT_NE(report.find("path="), std::string::npos) << report;
    }
}

}  // namespace
