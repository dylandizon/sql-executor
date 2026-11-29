#include "vec/catalog/catalog.hpp"

#include <algorithm>
#include <stdexcept>

namespace vec::catalog {

TableHandle Catalog::RegisterTable(std::shared_ptr<storage::Table> table) {
    if (!table) {
        throw std::invalid_argument("Cannot register null table");
    }
    if (table_by_name_.contains(table->Name())) {
        throw std::invalid_argument("Duplicate table registration: " + table->Name());
    }

    TableHandle th{static_cast<uint32_t>(tables_.size())};
    TableEntry entry;
    entry.handle = th;
    entry.table = std::move(table);
    entry.stats.row_count = entry.table->RowCount();
    entry.stats.columns.resize(entry.table->Schema().columns.size());
    for (auto& cs : entry.stats.columns) {
        cs.row_count = entry.table->RowCount();
        cs.ndv = std::max<uint64_t>(1, entry.table->RowCount());
    }

    const auto& cols = entry.table->Schema().columns;
    entry.column_handles.reserve(cols.size());
    for (size_t i = 0; i < cols.size(); ++i) {
        ColumnHandle ch{static_cast<uint32_t>(columns_.size())};
        columns_.push_back(ColumnEntry{ch, th, i, cols[i]});
        entry.column_handles.push_back(ch);
    }

    table_by_name_.emplace(entry.table->Name(), th);
    tables_.push_back(std::move(entry));

    SyncToOptimizer();
    return th;
}

IndexHandle Catalog::RegisterIndex(TableHandle table, std::string name,
                                   std::vector<ColumnHandle> key_columns,
                                   std::vector<bool> ascending, bool is_unique) {
    if (table.value >= tables_.size()) {
        throw std::out_of_range("Invalid TableHandle");
    }
    if (index_by_name_.contains(name)) {
        throw std::invalid_argument("Duplicate index name: " + name);
    }
    if (ascending.empty()) {
        ascending.assign(key_columns.size(), true);
    }
    if (ascending.size() != key_columns.size()) {
        throw std::invalid_argument("Index ascending flags must match key_columns size");
    }

    IndexHandle ih{static_cast<uint32_t>(indexes_.size())};
    auto btree = std::make_shared<storage::BPlusTree>();
    if (!key_columns.empty()) {
        const auto& key_col = GetColumn(key_columns[0]);
        const auto phys = key_col.schema.PhysicalType();
        if (phys == vector::DataType::kInt64 || phys == vector::DataType::kBool) {
            btree->BuildFromTable(*tables_[table.value].table, key_col.col_index);
        }
    }
    IndexEntry entry{ih, table, name, std::move(key_columns), std::move(ascending), is_unique,
                     std::move(btree)};
    index_by_name_.emplace(std::move(name), ih);
    indexes_.push_back(std::move(entry));
    tables_[table.value].index_handles.push_back(ih);

    SyncToOptimizer();
    return ih;
}

void Catalog::Analyze(TableHandle table) {
    if (table.value >= tables_.size()) {
        throw std::out_of_range("Invalid TableHandle");
    }
    auto& entry = tables_[table.value];
    entry.stats = storage::AnalyzeTable(*entry.table);
    entry.analyzed = true;
    SyncToOptimizer();
}

void Catalog::AnalyzeAll() {
    for (auto& entry : tables_) {
        entry.stats = storage::AnalyzeTable(*entry.table);
        entry.analyzed = true;
    }
    SyncToOptimizer();
}

void Catalog::SyncToOptimizer() {
    opt::Catalog next_opt;
    table_to_opt_.assign(tables_.size(), opt::TableId::Invalid());
    opt_to_table_.assign(tables_.size(), TableHandle{});
    col_to_opt_.assign(columns_.size(), opt::ColumnId::Invalid());
    opt_to_col_.assign(columns_.size(), ColumnHandle{});
    index_to_opt_.assign(indexes_.size(), opt::IndexId::Invalid());
    opt_to_index_.assign(indexes_.size(), IndexHandle{});

    for (const auto& tentry : tables_) {
        const uint64_t row_count = tentry.table->RowCount();
        opt::TableId opt_tid = next_opt.AddTable(tentry.table->Name(), row_count);
        table_to_opt_[tentry.handle.value] = opt_tid;
        opt_to_table_[opt_tid.value] = tentry.handle;

        for (size_t i = 0; i < tentry.column_handles.size(); ++i) {
            const ColumnHandle ch = tentry.column_handles[i];
            const auto& centry = columns_[ch.value];
            const auto& cstats = tentry.stats.columns[i];

            opt::ColumnStats opt_stats;
            opt_stats.ndv = std::max<uint64_t>(1, cstats.ndv);
            opt_stats.min_value = cstats.has_min_max ? cstats.min_value : 0.0;
            opt_stats.max_value = cstats.has_min_max ? cstats.max_value : 0.0;
            opt_stats.null_fraction = cstats.NullFraction();

            opt::ColumnId opt_cid = next_opt.AddColumn(
                opt_tid, centry.schema.name,
                vector::ToOptDataType(centry.schema.PhysicalType()), opt_stats);
            col_to_opt_[ch.value] = opt_cid;
            opt_to_col_[opt_cid.value] = ch;
        }
    }

    for (const auto& ientry : indexes_) {
        const opt::TableId opt_tid = table_to_opt_[ientry.table_handle.value];
        std::vector<opt::SortKey> keys;
        keys.reserve(ientry.key_columns.size());
        for (size_t i = 0; i < ientry.key_columns.size(); ++i) {
            keys.push_back(opt::SortKey{col_to_opt_[ientry.key_columns[i].value],
                                        ientry.ascending[i]});
        }
        opt::IndexId opt_iid =
            next_opt.AddIndex(opt_tid, ientry.name, std::move(keys), ientry.is_unique);
        index_to_opt_[ientry.handle.value] = opt_iid;
        opt_to_index_[opt_iid.value] = ientry.handle;
    }

    opt_catalog_ = std::move(next_opt);
}

std::optional<TableHandle> Catalog::FindTable(std::string_view name) const {
    auto it = table_by_name_.find(std::string(name));
    if (it == table_by_name_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<ColumnHandle> Catalog::FindColumn(TableHandle table, std::string_view col_name) const {
    if (table.value >= tables_.size()) {
        return std::nullopt;
    }
    for (ColumnHandle ch : tables_[table.value].column_handles) {
        if (columns_[ch.value].schema.name == col_name) {
            return ch;
        }
    }
    return std::nullopt;
}

std::optional<IndexHandle> Catalog::FindIndex(std::string_view name) const {
    auto it = index_by_name_.find(std::string(name));
    if (it == index_by_name_.end()) {
        return std::nullopt;
    }
    return it->second;
}

const TableEntry& Catalog::GetTable(TableHandle h) const {
    if (h.value >= tables_.size()) {
        throw std::out_of_range("Invalid TableHandle");
    }
    return tables_[h.value];
}

const ColumnEntry& Catalog::GetColumn(ColumnHandle h) const {
    if (h.value >= columns_.size()) {
        throw std::out_of_range("Invalid ColumnHandle");
    }
    return columns_[h.value];
}

const IndexEntry& Catalog::GetIndex(IndexHandle h) const {
    if (h.value >= indexes_.size()) {
        throw std::out_of_range("Invalid IndexHandle");
    }
    return indexes_[h.value];
}

const storage::ColumnStats& Catalog::GetColumnStats(ColumnHandle h) const {
    const auto& ce = GetColumn(h);
    return tables_[ce.table_handle.value].stats.columns[ce.col_index];
}

opt::TableId Catalog::ToOptTableId(TableHandle h) const {
    return table_to_opt_.at(h.value);
}

TableHandle Catalog::FromOptTableId(opt::TableId id) const {
    return opt_to_table_.at(id.value);
}

opt::ColumnId Catalog::ToOptColumnId(ColumnHandle h) const {
    return col_to_opt_.at(h.value);
}

ColumnHandle Catalog::FromOptColumnId(opt::ColumnId id) const {
    return opt_to_col_.at(id.value);
}

opt::IndexId Catalog::ToOptIndexId(IndexHandle h) const {
    return index_to_opt_.at(h.value);
}

IndexHandle Catalog::FromOptIndexId(opt::IndexId id) const {
    return opt_to_index_.at(id.value);
}

}  // namespace vec::catalog
