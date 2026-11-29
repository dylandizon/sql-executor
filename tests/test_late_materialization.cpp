#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/table.hpp"
#include "vec/vector/types.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

TEST(LateMaterializationTest, SelectedColumnReadWithNullsAndStrings) {
    TableSchema schema;
    schema.table_name = "lm_tbl";
    schema.columns = {
        {"id", LogicalType::kInt64},
        {"score", LogicalType::kFloat64},
        {"tag", LogicalType::kString},
    };
    RowGroup rg(schema, 64);
    for (size_t i = 0; i < 20; ++i) {
        rg.WriteValue(0, i, ScalarValue{static_cast<int64_t>(i * 10)});
        if (i % 4 == 0) {
            rg.WriteNull(1, i);
        } else {
            rg.WriteValue(1, i, ScalarValue{static_cast<double>(i) * 2.5});
        }
        const std::string s = "tag_" + std::to_string(i);
        rg.WriteValue(2, i, ScalarValue{StringView::FromExternal(s)});
    }
    rg.SetRowCount(20);

    SelectionVector sel;
    sel.MutableData()[0] = 2;
    sel.MutableData()[1] = 4;  // NULL score
    sel.MutableData()[2] = 15;

    ColumnVector col_id(DataType::kInt64, 64);
    ColumnVector col_score(DataType::kFloat64, 64);
    ColumnVector col_tag(DataType::kString, 64);

    rg.ReadSelectedColumn(0, 0, sel, 3, col_id);
    rg.ReadSelectedColumn(0, 1, sel, 3, col_score);
    rg.ReadSelectedColumn(0, 2, sel, 3, col_tag);

    EXPECT_EQ(std::get<int64_t>(col_id.GetValue(0)), 20);
    EXPECT_EQ(std::get<int64_t>(col_id.GetValue(1)), 40);
    EXPECT_EQ(std::get<int64_t>(col_id.GetValue(2)), 150);

    EXPECT_DOUBLE_EQ(std::get<double>(col_score.GetValue(0)), 5.0);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(col_score.GetValue(1)));
    EXPECT_DOUBLE_EQ(std::get<double>(col_score.GetValue(2)), 37.5);

    EXPECT_EQ(std::get<StringView>(col_tag.GetValue(0)).ToString(), "tag_2");
    EXPECT_EQ(std::get<StringView>(col_tag.GetValue(1)).ToString(), "tag_4");
    EXPECT_EQ(std::get<StringView>(col_tag.GetValue(2)).ToString(), "tag_15");
}

TEST(LateMaterializationTest, SelectiveScanFilterProjectSingleAndMultiThread) {
    TableSchema schema;
    schema.table_name = "wide_tbl";
    schema.columns = {
        {"k", LogicalType::kInt64},
        {"p1", LogicalType::kFloat64},
        {"p2", LogicalType::kString},
        {"p3", LogicalType::kInt64},
    };
    auto tbl = std::make_shared<Table>(schema);
    constexpr size_t kRows = 5000;
    for (size_t i = 0; i < kRows; ++i) {
        const std::string s = "payload_" + std::to_string(i);
        ScalarValue p1_val = (i % 10 == 0) ? ScalarValue{std::monostate{}}
                                           : ScalarValue{static_cast<double>(i) * 0.5};
        tbl->AppendRow({
            ScalarValue{static_cast<int64_t>(i)},
            p1_val,
            ScalarValue{StringView::FromExternal(s)},
            ScalarValue{static_cast<int64_t>(i * 3)},
        });
    }

    Catalog cat;
    cat.RegisterTable(tbl);
    cat.AnalyzeAll();

    const std::string sql =
        "SELECT k, p1, p2, p3 FROM wide_tbl WHERE k >= 4900 AND k < 4950 ORDER BY k;";

    for (size_t threads : {size_t{1}, size_t{4}}) {
        QueryEngine engine(cat, threads);
        auto res = engine.ExecuteSql(sql);
        ASSERT_EQ(res.result.TotalRows(), 50u);
        for (size_t r = 0; r < 50; ++r) {
            const int64_t expected_k = 4900 + static_cast<int64_t>(r);
            EXPECT_EQ(std::get<int64_t>(res.result.GetValue(r, 0)), expected_k);
            if (expected_k % 10 == 0) {
                EXPECT_TRUE(std::holds_alternative<std::monostate>(res.result.GetValue(r, 1)));
            } else {
                EXPECT_DOUBLE_EQ(std::get<double>(res.result.GetValue(r, 1)),
                                 static_cast<double>(expected_k) * 0.5);
            }
            EXPECT_EQ(std::get<StringView>(res.result.GetValue(r, 2)).ToString(),
                      "payload_" + std::to_string(expected_k));
            EXPECT_EQ(std::get<int64_t>(res.result.GetValue(r, 3)), expected_k * 3);
        }
    }
}

}  // namespace
