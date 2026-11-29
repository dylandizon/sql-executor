#include "vec/storage/loader.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace vec::storage {

TableSchema NationSchema() {
    return {"nation",
            {
                {"n_nationkey", LogicalType::kInt64},
                {"n_name", LogicalType::kString},
                {"n_regionkey", LogicalType::kInt64},
                {"n_comment", LogicalType::kString},
            }};
}

TableSchema RegionSchema() {
    return {"region",
            {
                {"r_regionkey", LogicalType::kInt64},
                {"r_name", LogicalType::kString},
                {"r_comment", LogicalType::kString},
            }};
}

TableSchema PartSchema() {
    return {"part",
            {
                {"p_partkey", LogicalType::kInt64},
                {"p_name", LogicalType::kString},
                {"p_mfgr", LogicalType::kString},
                {"p_brand", LogicalType::kString},
                {"p_type", LogicalType::kString},
                {"p_size", LogicalType::kInt64},
                {"p_container", LogicalType::kString},
                {"p_retailprice", LogicalType::kDecimal},
                {"p_comment", LogicalType::kString},
            }};
}

TableSchema SupplierSchema() {
    return {"supplier",
            {
                {"s_suppkey", LogicalType::kInt64},
                {"s_name", LogicalType::kString},
                {"s_address", LogicalType::kString},
                {"s_nationkey", LogicalType::kInt64},
                {"s_phone", LogicalType::kString},
                {"s_acctbal", LogicalType::kDecimal},
                {"s_comment", LogicalType::kString},
            }};
}

TableSchema PartSuppSchema() {
    return {"partsupp",
            {
                {"ps_partkey", LogicalType::kInt64},
                {"ps_suppkey", LogicalType::kInt64},
                {"ps_availqty", LogicalType::kInt64},
                {"ps_supplycost", LogicalType::kDecimal},
                {"ps_comment", LogicalType::kString},
            }};
}

TableSchema CustomerSchema() {
    return {"customer",
            {
                {"c_custkey", LogicalType::kInt64},
                {"c_name", LogicalType::kString},
                {"c_address", LogicalType::kString},
                {"c_nationkey", LogicalType::kInt64},
                {"c_phone", LogicalType::kString},
                {"c_acctbal", LogicalType::kDecimal},
                {"c_mktsegment", LogicalType::kString},
                {"c_comment", LogicalType::kString},
            }};
}

TableSchema OrdersSchema() {
    return {"orders",
            {
                {"o_orderkey", LogicalType::kInt64},
                {"o_custkey", LogicalType::kInt64},
                {"o_orderstatus", LogicalType::kString},
                {"o_totalprice", LogicalType::kDecimal},
                {"o_orderdate", LogicalType::kDate},
                {"o_orderpriority", LogicalType::kString},
                {"o_clerk", LogicalType::kString},
                {"o_shippriority", LogicalType::kInt64},
                {"o_comment", LogicalType::kString},
            }};
}

TableSchema LineitemSchema() {
    return {"lineitem",
            {
                {"l_orderkey", LogicalType::kInt64},
                {"l_partkey", LogicalType::kInt64},
                {"l_suppkey", LogicalType::kInt64},
                {"l_linenumber", LogicalType::kInt64},
                {"l_quantity", LogicalType::kDecimal},
                {"l_extendedprice", LogicalType::kDecimal},
                {"l_discount", LogicalType::kDecimal},
                {"l_tax", LogicalType::kDecimal},
                {"l_returnflag", LogicalType::kString},
                {"l_linestatus", LogicalType::kString},
                {"l_shipdate", LogicalType::kDate},
                {"l_commitdate", LogicalType::kDate},
                {"l_receiptdate", LogicalType::kDate},
                {"l_shipinstruct", LogicalType::kString},
                {"l_shipmode", LogicalType::kString},
                {"l_comment", LogicalType::kString},
            }};
}

std::vector<TableSchema> AllTpchSchemas() {
    return {NationSchema(), RegionSchema(),   PartSchema(),   SupplierSchema(),
            PartSuppSchema(), CustomerSchema(), OrdersSchema(), LineitemSchema()};
}

namespace {

void ParseLineIntoRowGroup(std::string_view line, char delimiter, const TableSchema& schema,
                           std::vector<std::unique_ptr<RowGroup>>& local_rgs) {
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    if (line.empty()) {
        return;
    }

    if (local_rgs.empty() || local_rgs.back()->IsFull()) {
        local_rgs.push_back(std::make_unique<RowGroup>(schema, kRowGroupSize));
    }
    auto& rg = *local_rgs.back();
    const size_t row_idx = rg.RowCount();
    const size_t ncols = schema.columns.size();

    size_t pos = 0;
    for (size_t c = 0; c < ncols; ++c) {
        size_t next = line.find(delimiter, pos);
        std::string_view field;
        if (next == std::string_view::npos) {
            field = line.substr(pos);
            pos = line.size();
        } else {
            field = line.substr(pos, next - pos);
            pos = next + 1;
        }
        rg.WriteCell(c, row_idx, field, schema.columns[c].logical_type);
    }
    rg.SetRowCount(row_idx + 1);
}

}  // namespace

std::shared_ptr<Table> LoadDelimitedFile(const std::string& path, const TableSchema& schema,
                                         char delimiter, bool has_header, size_t num_threads) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("Failed to open delimited file: " + path);
    }
    const std::streamsize file_size = in.tellg();
    in.seekg(0, std::ios::beg);

    std::string content(static_cast<size_t>(file_size), '\0');
    if (file_size > 0 && !in.read(content.data(), file_size)) {
        throw std::runtime_error("Failed to read delimited file: " + path);
    }

    auto table = std::make_shared<Table>(schema);
    if (content.empty()) {
        return table;
    }

    size_t start_offset = 0;
    if (has_header) {
        size_t nl = content.find('\n');
        if (nl == std::string::npos) {
            return table;
        }
        start_offset = nl + 1;
    }

    if (start_offset >= content.size()) {
        return table;
    }

    if (num_threads == 0) {
        num_threads = std::max<size_t>(1, std::thread::hardware_concurrency());
    }
    const size_t remaining = content.size() - start_offset;
    // Avoid spawning many threads for tiny files.
    if (remaining < 64 * 1024) {
        num_threads = 1;
    } else {
        num_threads = std::min(num_threads, remaining / (32 * 1024) + 1);
    }

    std::vector<size_t> boundaries(num_threads + 1);
    boundaries[0] = start_offset;
    boundaries[num_threads] = content.size();
    for (size_t t = 1; t < num_threads; ++t) {
        size_t guess = start_offset + (remaining * t) / num_threads;
        if (guess <= boundaries[t - 1]) {
            boundaries[t] = boundaries[t - 1];
            continue;
        }
        size_t nl = content.find('\n', guess);
        boundaries[t] = (nl == std::string::npos) ? content.size() : (nl + 1);
    }

    std::vector<std::vector<std::unique_ptr<RowGroup>>> per_thread_rgs(num_threads);
    std::vector<std::thread> workers;
    workers.reserve(num_threads);

    auto process_slice = [&](size_t tid) {
        const size_t beg = boundaries[tid];
        const size_t end = boundaries[tid + 1];
        if (beg >= end) {
            return;
        }
        std::string_view sv(content.data() + beg, end - beg);
        size_t pos = 0;
        while (pos < sv.size()) {
            size_t nl = sv.find('\n', pos);
            if (nl == std::string_view::npos) {
                ParseLineIntoRowGroup(sv.substr(pos), delimiter, schema, per_thread_rgs[tid]);
                break;
            }
            ParseLineIntoRowGroup(sv.substr(pos, nl - pos), delimiter, schema, per_thread_rgs[tid]);
            pos = nl + 1;
        }
    };

    if (num_threads == 1) {
        process_slice(0);
    } else {
        for (size_t t = 0; t < num_threads; ++t) {
            workers.emplace_back(process_slice, t);
        }
        for (auto& w : workers) {
            w.join();
        }
    }

    for (auto& rgs : per_thread_rgs) {
        for (auto& rg : rgs) {
            if (rg->RowCount() > 0) {
                table->AppendRowGroup(std::move(rg));
            }
        }
    }
    return table;
}

std::unordered_map<std::string, std::shared_ptr<Table>> LoadTpchDirectory(
    const std::string& dir_path, size_t num_threads) {
    namespace fs = std::filesystem;
    std::unordered_map<std::string, std::shared_ptr<Table>> tables;
    const fs::path base(dir_path);

    for (const auto& schema : AllTpchSchemas()) {
        fs::path file_path = base / (schema.table_name + ".tbl");
        if (fs::exists(file_path)) {
            tables.emplace(schema.table_name,
                           LoadTbl(file_path.string(), schema, num_threads));
        }
    }
    return tables;
}

}  // namespace vec::storage
