#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "opt/catalog/catalog.hpp"
#include "vec/storage/btree.hpp"
#include "vec/storage/stats.hpp"
#include "vec/storage/table.hpp"

namespace vec::catalog {

struct TableHandle {
    uint32_t value{std::numeric_limits<uint32_t>::max()};
    constexpr bool IsValid() const noexcept {
        return value != std::numeric_limits<uint32_t>::max();
    }
    constexpr auto operator<=>(const TableHandle&) const noexcept = default;
};

struct ColumnHandle {
    uint32_t value{std::numeric_limits<uint32_t>::max()};
    constexpr bool IsValid() const noexcept {
        return value != std::numeric_limits<uint32_t>::max();
    }
    constexpr auto operator<=>(const ColumnHandle&) const noexcept = default;
};

struct IndexHandle {
    uint32_t value{std::numeric_limits<uint32_t>::max()};
    constexpr bool IsValid() const noexcept {
        return value != std::numeric_limits<uint32_t>::max();
    }
    constexpr auto operator<=>(const IndexHandle&) const noexcept = default;
};

struct TableEntry {
    TableHandle handle;
    std::shared_ptr<storage::Table> table;
    storage::TableStats stats;
    bool analyzed{false};
    std::vector<ColumnHandle> column_handles;
    std::vector<IndexHandle> index_handles;
};

struct ColumnEntry {
    ColumnHandle handle;
    TableHandle table_handle;
    size_t col_index{0};
    storage::ColumnSchema schema;
};

struct IndexEntry {
    IndexHandle handle;
    TableHandle table_handle;
    std::string name;
    std::vector<ColumnHandle> key_columns;
    std::vector<bool> ascending;
    bool is_unique{false};
    std::shared_ptr<storage::BPlusTree> btree;
};

/// Engine catalog owning storage tables, statistics, and bidirectional handle <-> libopt ID
/// mappings, synced into `opt::Catalog`.
class Catalog {
public:
    Catalog() = default;

    TableHandle RegisterTable(std::shared_ptr<storage::Table> table);
    IndexHandle RegisterIndex(TableHandle table, std::string name,
                              std::vector<ColumnHandle> key_columns,
                              std::vector<bool> ascending = {}, bool is_unique = false);

    /// Runs `AnalyzeTable` on the specified table (or all tables) and syncs to `opt::Catalog`.
    void Analyze(TableHandle table);
    void AnalyzeAll();

    /// Rebuilds the internal `opt::Catalog` from current table schemas, stats, and indexes,
    /// refreshing all bidirectional handle <-> opt ID maps.
    void SyncToOptimizer();

    std::optional<TableHandle> FindTable(std::string_view name) const;
    std::optional<ColumnHandle> FindColumn(TableHandle table, std::string_view col_name) const;
    std::optional<IndexHandle> FindIndex(std::string_view name) const;

    const TableEntry& GetTable(TableHandle h) const;
    const ColumnEntry& GetColumn(ColumnHandle h) const;
    const IndexEntry& GetIndex(IndexHandle h) const;
    const storage::ColumnStats& GetColumnStats(ColumnHandle h) const;

    // Bidirectional ID mappings
    opt::TableId ToOptTableId(TableHandle h) const;
    TableHandle FromOptTableId(opt::TableId id) const;

    opt::ColumnId ToOptColumnId(ColumnHandle h) const;
    ColumnHandle FromOptColumnId(opt::ColumnId id) const;

    opt::IndexId ToOptIndexId(IndexHandle h) const;
    IndexHandle FromOptIndexId(opt::IndexId id) const;

    const opt::Catalog& OptCatalog() const noexcept { return opt_catalog_; }
    size_t TableCount() const noexcept { return tables_.size(); }

private:
    std::vector<TableEntry> tables_;
    std::vector<ColumnEntry> columns_;
    std::vector<IndexEntry> indexes_;

    std::unordered_map<std::string, TableHandle> table_by_name_;
    std::unordered_map<std::string, IndexHandle> index_by_name_;

    // Bidirectional mappings
    std::vector<opt::TableId> table_to_opt_;
    std::vector<TableHandle> opt_to_table_;

    std::vector<opt::ColumnId> col_to_opt_;
    std::vector<ColumnHandle> opt_to_col_;

    std::vector<opt::IndexId> index_to_opt_;
    std::vector<IndexHandle> opt_to_index_;

    opt::Catalog opt_catalog_;
};

}  // namespace vec::catalog
