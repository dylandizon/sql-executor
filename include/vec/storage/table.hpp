#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

#include "vec/vector/data_chunk.hpp"
#include "vec/vector/memory.hpp"
#include "vec/vector/types.hpp"
#include "vec/vector/validity_mask.hpp"

namespace vec::storage {

#ifndef VEC_ROW_GROUP_SIZE
#define VEC_ROW_GROUP_SIZE 65536
#endif
inline constexpr size_t kRowGroupSize = VEC_ROW_GROUP_SIZE;

/// Logical column types supported at ingestion/schema level.
/// DATE folds to physical INT64 (epoch days); DECIMAL maps to FLOAT64 (or scaled INT64).
enum class LogicalType : uint8_t {
    kInt64 = 0,
    kFloat64 = 1,
    kString = 2,
    kBool = 3,
    kDate = 4,
    kDecimal = 5,
};

constexpr vector::DataType ToPhysicalType(LogicalType lt) noexcept {
    switch (lt) {
        case LogicalType::kInt64:
        case LogicalType::kDate:
            return vector::DataType::kInt64;
        case LogicalType::kFloat64:
            return vector::DataType::kFloat64;
        case LogicalType::kDecimal:
#ifdef VEC_SQL_DECIMAL_AS_INT64
            return vector::DataType::kInt64;
#else
            return vector::DataType::kFloat64;
#endif
        case LogicalType::kString:
            return vector::DataType::kString;
        case LogicalType::kBool:
            return vector::DataType::kBool;
    }
    return vector::DataType::kInt64;
}

struct ColumnSchema {
    std::string name;
    LogicalType logical_type{LogicalType::kInt64};

    constexpr vector::DataType PhysicalType() const noexcept {
        return ToPhysicalType(logical_type);
    }
};

struct TableSchema {
    std::string table_name;
    std::vector<ColumnSchema> columns;

    int FindColumnIndex(std::string_view name) const noexcept {
        for (size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].name == name) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
};

/// Per-column, per-RowGroup min/max/null_count metadata for Zone Map pruning.
struct ZoneMap {
    uint64_t null_count{0};
    uint64_t value_count{0};
    bool has_min_max{false};
    int64_t min_i64{0};
    int64_t max_i64{0};
    double min_f64{0.0};
    double max_f64{0.0};
    std::string min_str;
    std::string max_str;

    void UpdateNull() noexcept { ++null_count; }
    void UpdateInt64(int64_t v) noexcept;
    void UpdateFloat64(double v) noexcept;
    void UpdateBool(bool v) noexcept;
    void UpdateString(std::string_view v);

    /// Returns true if the entire RowGroup can be skipped for `col < val` or `col > val`, etc.
    bool MayContainInt64Range(int64_t lo, int64_t hi) const noexcept;
    bool MayContainFloat64Range(double lo, double hi) const noexcept;
};

struct ColumnStorage {
    vector::DataType type;
    vector::AlignedBuffer buffer;
    vector::ValidityMask validity;
    ZoneMap zone_map;

    ColumnStorage(vector::DataType t, size_t capacity)
        : type(t),
          buffer(capacity * vector::DataTypeSize(t), std::pmr::get_default_resource(),
                 vector::kCacheLineAlignment),
          validity(capacity) {}
};

/// Horizontal partition of up to kRowGroupSize (65,536) rows stored in 64-byte-aligned
/// columnar buffers with per-column ValidityMask, ZoneMap, and a local string arena.
class RowGroup {
public:
    explicit RowGroup(const TableSchema& schema, size_t capacity = kRowGroupSize);

    size_t RowCount() const noexcept { return row_count_; }
    size_t Capacity() const noexcept { return capacity_; }
    bool IsFull() const noexcept { return row_count_ >= capacity_; }
    size_t ColumnCount() const noexcept { return columns_.size(); }

    void SetRowCount(size_t count) noexcept { row_count_ = count; }
    std::pmr::memory_resource* StringArena() noexcept { return &string_arena_; }

    ColumnStorage& Column(size_t col_idx) noexcept { return columns_[col_idx]; }
    const ColumnStorage& Column(size_t col_idx) const noexcept { return columns_[col_idx]; }

    /// Appends a single cell value at `row_count_` (caller advances row_count_ via CommitRow()).
    void WriteCell(size_t col_idx, size_t row_idx, std::string_view raw_text, LogicalType ltype);
    void WriteNull(size_t col_idx, size_t row_idx);
    void WriteValue(size_t col_idx, size_t row_idx, const vector::ScalarValue& val);

    /// Reads up to `count` rows starting at `start_row` for `col_indices` into `out`.
    void ReadChunk(size_t start_row, size_t count, const std::vector<size_t>& col_indices,
                   vector::DataChunk& out) const;

    /// Late-materialization helper: reads only `sel[0..sel_count)` offsets relative to `start_row`
    /// for a single column `col_idx` into `dst`.
    void ReadSelectedColumn(size_t start_row, size_t col_idx, const vector::SelectionVector& sel,
                            size_t sel_count, vector::ColumnVector& dst) const;

private:
    size_t capacity_{kRowGroupSize};
    size_t row_count_{0};
    std::vector<ColumnStorage> columns_;
    std::pmr::monotonic_buffer_resource string_arena_;
};

/// In-memory columnar table composed of RowGroups.
class Table {
public:
    explicit Table(TableSchema schema);

    const std::string& Name() const noexcept { return schema_.table_name; }
    const TableSchema& Schema() const noexcept { return schema_; }
    uint64_t RowCount() const noexcept { return total_rows_; }
    size_t RowGroupCount() const noexcept { return row_groups_.size(); }

    const RowGroup& GetRowGroup(size_t idx) const noexcept { return *row_groups_[idx]; }
    RowGroup& GetRowGroup(size_t idx) noexcept { return *row_groups_[idx]; }

    void AppendRowGroup(std::unique_ptr<RowGroup> rg);

    /// Appends a single row of ScalarValues (creating a new RowGroup when full).
    void AppendRow(const std::vector<vector::ScalarValue>& values);

    /// Saves table schema, row groups, validity bitmaps, zone maps, and strings to `.col`.
    void SaveSnapshot(const std::string& path) const;

    /// Loads a table from a `.col` binary snapshot.
    static std::shared_ptr<Table> LoadSnapshot(const std::string& path);

private:
    TableSchema schema_;
    std::vector<std::unique_ptr<RowGroup>> row_groups_;
    uint64_t total_rows_{0};
};

}  // namespace vec::storage
