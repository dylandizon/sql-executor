#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/stats.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::storage;
using namespace vec::vector;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& name) {
        path = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST(StorageTypesUtilTest, DateAndDecimalParsing) {
    EXPECT_EQ(ParseDateEpochDays("1970-01-01"), 0);
    EXPECT_EQ(ParseDateEpochDays("1970-01-02"), 1);
    EXPECT_EQ(ParseDateEpochDays("1998-09-02"), DaysFromCivil(1998, 9, 2));
    EXPECT_EQ(FormatEpochDays(ParseDateEpochDays("1998-09-02")), "1998-09-02");
    EXPECT_EQ(FormatEpochDays(0), "1970-01-01");

    EXPECT_EQ(ParseScaledDecimal("123.45", 2), 12345);
    EXPECT_EQ(ParseScaledDecimal("-0.05", 2), -5);
    EXPECT_EQ(ParseScaledDecimal("42", 2), 4200);
}

TEST(StorageTableTest, MultiRowGroupZoneMapsReadChunkAndSnapshot) {
    TempDir tmp("vec_sql_test_snapshot");
    const auto snap_path = (tmp.path / "test.col").string();

    TableSchema schema{"events",
                       {
                           {"id", LogicalType::kInt64},
                           {"val", LogicalType::kFloat64},
                           {"flag", LogicalType::kBool},
                           {"tag", LogicalType::kString},
                           {"dt", LogicalType::kDate},
                       }};
    auto table = std::make_shared<Table>(schema);

    // Insert 70,000 rows (> kRowGroupSize = 65,536) to span 2 RowGroups
    constexpr size_t kRows = 70000;
    for (size_t i = 0; i < kRows; ++i) {
        ScalarValue v_float = (i % 100 == 0) ? ScalarValue{std::monostate{}}
                                             : ScalarValue{static_cast<double>(i) * 0.25};
        std::string tag_str = (i % 2 == 0) ? "short" : ("long_tag_payload_" + std::to_string(i));
        table->AppendRow({
            ScalarValue{static_cast<int64_t>(i)},
            v_float,
            ScalarValue{(i % 3) == 0},
            ScalarValue{StringView::FromExternal(tag_str)},
            ScalarValue{DaysFromCivil(1995, 1, 1) + static_cast<int64_t>(i % 365)},
        });
    }

    EXPECT_EQ(table->RowCount(), kRows);
    EXPECT_EQ(table->RowGroupCount(), 2u);
    EXPECT_EQ(table->GetRowGroup(0).RowCount(), kRowGroupSize);
    EXPECT_EQ(table->GetRowGroup(1).RowCount(), kRows - kRowGroupSize);

    // Zone map checks
    const auto& zm0 = table->GetRowGroup(0).Column(0).zone_map;
    const auto& zm1 = table->GetRowGroup(1).Column(0).zone_map;
    EXPECT_EQ(zm0.min_i64, 0);
    EXPECT_EQ(zm0.max_i64, static_cast<int64_t>(kRowGroupSize - 1));
    EXPECT_EQ(zm1.min_i64, static_cast<int64_t>(kRowGroupSize));
    EXPECT_EQ(zm1.max_i64, static_cast<int64_t>(kRows - 1));
    EXPECT_FALSE(zm0.MayContainInt64Range(66000, 70000));
    EXPECT_TRUE(zm1.MayContainInt64Range(66000, 70000));

    // ReadChunk from RowGroup 1
    DataChunk chunk;
    chunk.Initialize({DataType::kInt64, DataType::kString});
    table->GetRowGroup(1).ReadChunk(10, 5, {0, 3}, chunk);
    EXPECT_EQ(chunk.Size(), 5u);
    EXPECT_EQ(std::get<int64_t>(chunk.Column(0).GetValue(0)),
              static_cast<int64_t>(kRowGroupSize + 10));
    EXPECT_EQ(std::get<StringView>(chunk.Column(1).GetValue(1)).ToString(),
              "long_tag_payload_" + std::to_string(kRowGroupSize + 11));

    // Snapshot round-trip
    table->SaveSnapshot(snap_path);
    auto loaded = Table::LoadSnapshot(snap_path);
    ASSERT_EQ(loaded->RowCount(), kRows);
    ASSERT_EQ(loaded->RowGroupCount(), 2u);
    EXPECT_EQ(loaded->GetRowGroup(0).Column(1).zone_map.null_count,
              table->GetRowGroup(0).Column(1).zone_map.null_count);

    DataChunk orig_chunk, loaded_chunk;
    orig_chunk.Initialize({DataType::kInt64, DataType::kFloat64, DataType::kBool, DataType::kString,
                           DataType::kInt64});
    loaded_chunk.Initialize({DataType::kInt64, DataType::kFloat64, DataType::kBool, DataType::kString,
                             DataType::kInt64});
    table->GetRowGroup(1).ReadChunk(0, 128, {0, 1, 2, 3, 4}, orig_chunk);
    loaded->GetRowGroup(1).ReadChunk(0, 128, {0, 1, 2, 3, 4}, loaded_chunk);

    for (size_t r = 0; r < 128; ++r) {
        EXPECT_EQ(loaded_chunk.Column(0).GetValue(r), orig_chunk.Column(0).GetValue(r));
        EXPECT_EQ(loaded_chunk.Column(1).IsValid(r), orig_chunk.Column(1).IsValid(r));
        if (orig_chunk.Column(1).IsValid(r)) {
            EXPECT_DOUBLE_EQ(std::get<double>(loaded_chunk.Column(1).GetValue(r)),
                             std::get<double>(orig_chunk.Column(1).GetValue(r)));
        }
        EXPECT_EQ(loaded_chunk.Column(2).GetValue(r), orig_chunk.Column(2).GetValue(r));
        EXPECT_EQ(std::get<StringView>(loaded_chunk.Column(3).GetValue(r)).ToStringView(),
                  std::get<StringView>(orig_chunk.Column(3).GetValue(r)).ToStringView());
        EXPECT_EQ(loaded_chunk.Column(4).GetValue(r), orig_chunk.Column(4).GetValue(r));
    }
}

TEST(StorageLoaderTest, ParallelTblAndCsvLoadAndAnalyze) {
    TempDir tmp("vec_sql_test_loader");
    const auto tbl_path = (tmp.path / "lineitem.tbl").string();
    const auto csv_path = (tmp.path / "nation.csv").string();

    // Write 5,000 synthetic lineitem rows (> 64KB to trigger multi-threaded load)
    constexpr size_t kLineitemRows = 5000;
    {
        std::ofstream out(tbl_path, std::ios::binary);
        for (size_t i = 1; i <= kLineitemRows; ++i) {
            out << i << "|" << (i % 200 + 1) << "|" << (i % 50 + 1) << "|" << (i % 4 + 1) << "|"
                << (i % 50 + 1) << ".00|" << (1000.0 + static_cast<double>(i)) << "|0.05|0.02|"
                << ((i % 2 == 0) ? "R" : "A") << "|" << ((i % 3 == 0) ? "F" : "O")
                << "|1995-03-15|1995-04-01|1995-04-10|DELIVER IN PERSON|MAIL|comment_" << i
                << "|\n";
        }
    }

    auto lineitem = LoadTbl(tbl_path, LineitemSchema(), 4);
    EXPECT_EQ(lineitem->RowCount(), kLineitemRows);

    auto stats = AnalyzeTable(*lineitem);
    EXPECT_EQ(stats.row_count, kLineitemRows);
    EXPECT_EQ(stats.columns[0].ndv, kLineitemRows);  // l_orderkey: 5000 exact (< 16384)
    EXPECT_EQ(stats.columns[8].ndv, 2u);             // l_returnflag: {"R", "A"}
    EXPECT_EQ(stats.columns[9].ndv, 2u);             // l_linestatus: {"F", "O"}

    // CSV with header
    {
        std::ofstream out(csv_path, std::ios::binary);
        out << "n_nationkey,n_name,n_regionkey,n_comment\n";
        out << "0,ALGERIA,0,haggle. carefully final deposits\n";
        out << "1,ARGENTINA,1,al foxes promise slyly\n";
    }
    auto nation = LoadCsv(csv_path, NationSchema(), true, 2);
    EXPECT_EQ(nation->RowCount(), 2u);

    // LoadTpchDirectory
    auto dir_tables = LoadTpchDirectory(tmp.path.string(), 2);
    EXPECT_TRUE(dir_tables.contains("lineitem"));
    EXPECT_EQ(dir_tables["lineitem"]->RowCount(), kLineitemRows);
}

TEST(StorageStatsTest, HyperLogLogAccuracy) {
    TableSchema schema{"hll_test", {{"k", LogicalType::kInt64}}};
    auto table = std::make_shared<Table>(schema);
    constexpr size_t kDistinct = 30000;
    for (size_t i = 0; i < kDistinct; ++i) {
        table->AppendRow({ScalarValue{static_cast<int64_t>(i)}});
    }
    auto stats = AnalyzeTable(*table);
    EXPECT_EQ(stats.row_count, kDistinct);
    // HLL++ with p=12 (~0.65% std error) should be well within 5% of 30,000
    const double rel_err =
        std::abs(static_cast<double>(stats.columns[0].ndv) - static_cast<double>(kDistinct)) /
        static_cast<double>(kDistinct);
    EXPECT_LT(rel_err, 0.05);
}

TEST(CatalogTest, BidirectionalSyncAndOptimizerIntegration) {
    vec::catalog::Catalog cat;

    auto nation_tbl = std::make_shared<Table>(NationSchema());
    nation_tbl->AppendRow({ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("ALGERIA")},
                           ScalarValue{int64_t{0}}, ScalarValue{StringView::MakeInline("c0")}});
    nation_tbl->AppendRow({ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("BRAZIL")},
                           ScalarValue{int64_t{1}}, ScalarValue{StringView::MakeInline("c1")}});

    auto th = cat.RegisterTable(nation_tbl);
    auto col_nkey = cat.FindColumn(th, "n_nationkey");
    auto col_rkey = cat.FindColumn(th, "n_regionkey");
    ASSERT_TRUE(col_nkey.has_value());
    ASSERT_TRUE(col_rkey.has_value());

    auto ih = cat.RegisterIndex(th, "idx_nation_pk", {*col_nkey}, {true}, true);
    cat.AnalyzeAll();

    EXPECT_EQ(cat.GetColumnStats(*col_nkey).ndv, 2u);
    EXPECT_EQ(cat.FromOptTableId(cat.ToOptTableId(th)), th);
    EXPECT_EQ(cat.FromOptColumnId(cat.ToOptColumnId(*col_nkey)), *col_nkey);
    EXPECT_EQ(cat.FromOptIndexId(cat.ToOptIndexId(ih)), ih);

    // Run libopt Optimizer against the synced opt::Catalog
    opt::PlanBuilder builder(cat.OptCatalog());
    auto scan = builder.Scan(cat.ToOptTableId(th));
    auto pred = opt::ScalarExpr::MakeEq(
        opt::ScalarExpr::MakeCol(cat.ToOptColumnId(*col_nkey)), opt::ScalarExpr::MakeInt(1));
    auto plan = builder.Project(builder.Filter(scan, pred),
                                {cat.ToOptColumnId(*col_nkey), cat.ToOptColumnId(*col_rkey)});

    opt::Optimizer optimizer(cat.OptCatalog());
    auto res = optimizer.Optimize(plan);
    ASSERT_NE(res.best_plan, nullptr);
    EXPECT_GT(res.total_cost, 0.0);
}

}  // namespace
