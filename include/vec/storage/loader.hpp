#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vec/storage/table.hpp"

namespace vec::storage {

/// TPC-H table schemas for all 8 benchmark tables.
TableSchema NationSchema();
TableSchema RegionSchema();
TableSchema PartSchema();
TableSchema SupplierSchema();
TableSchema PartSuppSchema();
TableSchema CustomerSchema();
TableSchema OrdersSchema();
TableSchema LineitemSchema();
std::vector<TableSchema> AllTpchSchemas();

/// Loads a delimited text file (e.g., TPC-H `.tbl` with `|` or `.csv` with `,`)
/// in parallel across `num_threads` (0 = hardware_concurrency).
std::shared_ptr<Table> LoadDelimitedFile(const std::string& path, const TableSchema& schema,
                                         char delimiter = '|', bool has_header = false,
                                         size_t num_threads = 0);

/// Convenience wrapper for pipe-delimited TPC-H `.tbl` files.
inline std::shared_ptr<Table> LoadTbl(const std::string& path, const TableSchema& schema,
                                      size_t num_threads = 0) {
    return LoadDelimitedFile(path, schema, '|', false, num_threads);
}

/// Convenience wrapper for CSV files.
inline std::shared_ptr<Table> LoadCsv(const std::string& path, const TableSchema& schema,
                                      bool has_header = true, size_t num_threads = 0) {
    return LoadDelimitedFile(path, schema, ',', has_header, num_threads);
}

/// Loads all present TPC-H `.tbl` files from `dir_path` into a map keyed by table name.
std::unordered_map<std::string, std::shared_ptr<Table>> LoadTpchDirectory(
    const std::string& dir_path, size_t num_threads = 0);

}  // namespace vec::storage
