#include "vec/storage/table.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include "vec/storage/types_util.hpp"

namespace vec::storage {

namespace {
constexpr char kSnapshotMagic[8] = {'V', 'E', 'C', 'C', 'O', 'L', '0', '1'};

template <typename T>
void WritePod(std::ofstream& out, const T& val) {
    out.write(reinterpret_cast<const char*>(&val), sizeof(T));
}

template <typename T>
T ReadPod(std::ifstream& in) {
    T val{};
    if (!in.read(reinterpret_cast<char*>(&val), sizeof(T))) {
        throw std::runtime_error("Unexpected EOF while reading .col snapshot");
    }
    return val;
}

void WriteString(std::ofstream& out, std::string_view sv) {
    const uint32_t len = static_cast<uint32_t>(sv.size());
    WritePod(out, len);
    if (len > 0) {
        out.write(sv.data(), len);
    }
}

std::string ReadString(std::ifstream& in) {
    const uint32_t len = ReadPod<uint32_t>(in);
    std::string s(len, '\0');
    if (len > 0 && !in.read(s.data(), len)) {
        throw std::runtime_error("Unexpected EOF while reading string from .col snapshot");
    }
    return s;
}
}  // namespace

void ZoneMap::UpdateInt64(int64_t v) noexcept {
    ++value_count;
    if (!has_min_max) {
        has_min_max = true;
        min_i64 = max_i64 = v;
        min_f64 = max_f64 = static_cast<double>(v);
    } else {
        min_i64 = std::min(min_i64, v);
        max_i64 = std::max(max_i64, v);
        min_f64 = static_cast<double>(min_i64);
        max_f64 = static_cast<double>(max_i64);
    }
}

void ZoneMap::UpdateFloat64(double v) noexcept {
    ++value_count;
    if (!has_min_max) {
        has_min_max = true;
        min_f64 = max_f64 = v;
    } else {
        min_f64 = std::min(min_f64, v);
        max_f64 = std::max(max_f64, v);
    }
}

void ZoneMap::UpdateBool(bool v) noexcept {
    UpdateInt64(v ? 1 : 0);
}

void ZoneMap::UpdateString(std::string_view v) {
    ++value_count;
    if (!has_min_max) {
        has_min_max = true;
        min_str.assign(v);
        max_str.assign(v);
    } else {
        if (v < min_str) {
            min_str.assign(v);
        }
        if (v > max_str) {
            max_str.assign(v);
        }
    }
}

bool ZoneMap::MayContainInt64Range(int64_t lo, int64_t hi) const noexcept {
    if (!has_min_max) {
        return false;
    }
    return !(max_i64 < lo || min_i64 > hi);
}

bool ZoneMap::MayContainFloat64Range(double lo, double hi) const noexcept {
    if (!has_min_max) {
        return false;
    }
    return !(max_f64 < lo || min_f64 > hi);
}

RowGroup::RowGroup(const TableSchema& schema, size_t capacity)
    : capacity_(capacity), string_arena_(64 * 1024) {
    columns_.reserve(schema.columns.size());
    for (const auto& col : schema.columns) {
        columns_.emplace_back(col.PhysicalType(), capacity_);
    }
}

void RowGroup::WriteNull(size_t col_idx, size_t row_idx) {
    auto& col = columns_[col_idx];
    col.validity.SetInvalid(row_idx);
    col.zone_map.UpdateNull();
}

void RowGroup::WriteValue(size_t col_idx, size_t row_idx, const vector::ScalarValue& val) {
    auto& col = columns_[col_idx];
    if (std::holds_alternative<std::monostate>(val)) {
        WriteNull(col_idx, row_idx);
        return;
    }
    col.validity.SetValid(row_idx, true);
    switch (col.type) {
        case vector::DataType::kInt64: {
            const int64_t v = std::get<int64_t>(val);
            col.buffer.As<int64_t>()[row_idx] = v;
            col.zone_map.UpdateInt64(v);
            break;
        }
        case vector::DataType::kFloat64: {
            const double v = std::get<double>(val);
            col.buffer.As<double>()[row_idx] = v;
            col.zone_map.UpdateFloat64(v);
            break;
        }
        case vector::DataType::kBool: {
            const bool v = std::get<bool>(val);
            col.buffer.As<uint8_t>()[row_idx] = v ? 1 : 0;
            col.zone_map.UpdateBool(v);
            break;
        }
        case vector::DataType::kString: {
            const auto& sv = std::get<vector::StringView>(val);
            vector::StringView stored = vector::StringView::FromString(sv.ToStringView(), &string_arena_);
            col.buffer.As<vector::StringView>()[row_idx] = stored;
            col.zone_map.UpdateString(stored.ToStringView());
            break;
        }
    }
}

void RowGroup::WriteCell(size_t col_idx, size_t row_idx, std::string_view raw_text,
                         LogicalType ltype) {
    auto& col = columns_[col_idx];
    if (raw_text.empty() && ltype != LogicalType::kString) {
        WriteNull(col_idx, row_idx);
        return;
    }
    col.validity.SetValid(row_idx, true);
    switch (ltype) {
        case LogicalType::kInt64: {
            const int64_t v = ParseInt64(raw_text);
            col.buffer.As<int64_t>()[row_idx] = v;
            col.zone_map.UpdateInt64(v);
            break;
        }
        case LogicalType::kDate: {
            const int64_t days = ParseDateEpochDays(raw_text);
            col.buffer.As<int64_t>()[row_idx] = days;
            col.zone_map.UpdateInt64(days);
            break;
        }
        case LogicalType::kFloat64: {
            const double v = ParseFloat64(raw_text);
            col.buffer.As<double>()[row_idx] = v;
            col.zone_map.UpdateFloat64(v);
            break;
        }
        case LogicalType::kDecimal: {
#ifdef VEC_SQL_DECIMAL_AS_INT64
            const int64_t v = ParseScaledDecimal(raw_text, 2);
            col.buffer.As<int64_t>()[row_idx] = v;
            col.zone_map.UpdateInt64(v);
#else
            const double v = ParseFloat64(raw_text);
            col.buffer.As<double>()[row_idx] = v;
            col.zone_map.UpdateFloat64(v);
#endif
            break;
        }
        case LogicalType::kBool: {
            const bool v = (raw_text == "true" || raw_text == "TRUE" || raw_text == "1" ||
                            raw_text == "t" || raw_text == "T");
            col.buffer.As<uint8_t>()[row_idx] = v ? 1 : 0;
            col.zone_map.UpdateBool(v);
            break;
        }
        case LogicalType::kString: {
            vector::StringView sv = vector::StringView::FromString(raw_text, &string_arena_);
            col.buffer.As<vector::StringView>()[row_idx] = sv;
            col.zone_map.UpdateString(raw_text);
            break;
        }
    }
}

void RowGroup::ReadChunk(size_t start_row, size_t count, const std::vector<size_t>& col_indices,
                         vector::DataChunk& out) const {
    assert(start_row + count <= row_count_);
    assert(out.ColumnCount() == col_indices.size());

    for (size_t i = 0; i < col_indices.size(); ++i) {
        const auto& src = columns_[col_indices[i]];
        auto& dst = out.Column(i);
        dst.Reset();
        const size_t elem_size = vector::DataTypeSize(src.type);
        if (count > 0) {
            std::memcpy(dst.MutableRawData(), src.buffer.Data() + start_row * elem_size,
                        count * elem_size);
        }
        if (src.validity.IsAllValid()) {
            dst.Validity().SetAllValid();
        } else {
            for (size_t r = 0; r < count; ++r) {
                dst.Validity().SetValid(r, src.validity.IsValid(start_row + r));
            }
        }
    }
    out.SetCardinality(count);
}

void RowGroup::ReadSelectedColumn(size_t start_row, size_t col_idx,
                                  const vector::SelectionVector& sel, size_t sel_count,
                                  vector::ColumnVector& dst) const {
    const auto& src = columns_[col_idx];
    dst.Reset();
    if (sel_count == 0) return;

    const size_t elem_size = vector::DataTypeSize(src.type);
    const std::byte* src_bytes = src.buffer.Data() + start_row * elem_size;
    std::byte* dst_bytes = dst.MutableRawData();
    const uint16_t* indices = sel.Data();

    if (src.validity.IsAllValid()) {
        dst.Validity().SetAllValid();
        switch (elem_size) {
            case 8: {
                const auto* s = reinterpret_cast<const uint64_t*>(src_bytes);
                auto* d = reinterpret_cast<uint64_t*>(dst_bytes);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            case 16: {
                const auto* s = reinterpret_cast<const vector::StringView*>(src_bytes);
                auto* d = reinterpret_cast<vector::StringView*>(dst_bytes);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            case 1: {
                const auto* s = reinterpret_cast<const uint8_t*>(src_bytes);
                auto* d = reinterpret_cast<uint8_t*>(dst_bytes);
                for (size_t i = 0; i < sel_count; ++i) d[i] = s[indices[i]];
                break;
            }
            default: {
                for (size_t i = 0; i < sel_count; ++i) {
                    std::memcpy(dst_bytes + i * elem_size,
                                src_bytes + static_cast<size_t>(indices[i]) * elem_size, elem_size);
                }
                break;
            }
        }
    } else {
        for (size_t i = 0; i < sel_count; ++i) {
            const uint16_t row_off = indices[i];
            if (!src.validity.IsValid(start_row + row_off)) {
                dst.Validity().SetInvalid(i);
            } else {
                std::memcpy(dst_bytes + i * elem_size,
                            src_bytes + static_cast<size_t>(row_off) * elem_size, elem_size);
            }
        }
    }
}

Table::Table(TableSchema schema) : schema_(std::move(schema)) {}

void Table::AppendRowGroup(std::unique_ptr<RowGroup> rg) {
    total_rows_ += rg->RowCount();
    row_groups_.push_back(std::move(rg));
}

void Table::AppendRow(const std::vector<vector::ScalarValue>& values) {
    assert(values.size() == schema_.columns.size());
    if (row_groups_.empty() || row_groups_.back()->IsFull()) {
        row_groups_.push_back(std::make_unique<RowGroup>(schema_, kRowGroupSize));
    }
    auto& rg = *row_groups_.back();
    const size_t r = rg.RowCount();
    for (size_t c = 0; c < values.size(); ++c) {
        rg.WriteValue(c, r, values[c]);
    }
    rg.SetRowCount(r + 1);
    ++total_rows_;
}

void Table::SaveSnapshot(const std::string& path) const {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Failed to open snapshot for writing: " + path);
    }

    out.write(kSnapshotMagic, sizeof(kSnapshotMagic));
    WriteString(out, schema_.table_name);
    WritePod<uint32_t>(out, static_cast<uint32_t>(schema_.columns.size()));
    for (const auto& col : schema_.columns) {
        WriteString(out, col.name);
        WritePod<uint8_t>(out, static_cast<uint8_t>(col.logical_type));
    }

    WritePod<uint64_t>(out, total_rows_);
    WritePod<uint32_t>(out, static_cast<uint32_t>(row_groups_.size()));

    for (const auto& rg : row_groups_) {
        const uint64_t rc = rg->RowCount();
        WritePod<uint64_t>(out, rc);

        for (size_t c = 0; c < rg->ColumnCount(); ++c) {
            const auto& col = rg->Column(c);
            const uint8_t all_valid = col.validity.IsAllValid() ? 1 : 0;
            WritePod<uint8_t>(out, all_valid);
            if (!all_valid) {
                const size_t words = vector::ValidityMask::WordCount(rc);
                // Copy bit-by-bit or word-by-word: ValidityMask::Data() is const-safe if
                // all_valid == false.
                for (size_t w = 0; w < words; ++w) {
                    WritePod<uint64_t>(out, col.validity.Data()[w]);
                }
            }

            // Write ZoneMap
            WritePod<uint64_t>(out, col.zone_map.null_count);
            WritePod<uint64_t>(out, col.zone_map.value_count);
            WritePod<uint8_t>(out, col.zone_map.has_min_max ? 1 : 0);
            WritePod<int64_t>(out, col.zone_map.min_i64);
            WritePod<int64_t>(out, col.zone_map.max_i64);
            WritePod<double>(out, col.zone_map.min_f64);
            WritePod<double>(out, col.zone_map.max_f64);
            WriteString(out, col.zone_map.min_str);
            WriteString(out, col.zone_map.max_str);

            // Write column data
            if (col.type == vector::DataType::kString) {
                const auto* views = col.buffer.As<vector::StringView>();
                for (uint64_t r = 0; r < rc; ++r) {
                    if (col.validity.IsValid(r)) {
                        WriteString(out, views[r].ToStringView());
                    }
                }
            } else {
                const size_t bytes = rc * vector::DataTypeSize(col.type);
                if (bytes > 0) {
                    out.write(reinterpret_cast<const char*>(col.buffer.Data()),
                              static_cast<std::streamsize>(bytes));
                }
            }
        }
    }
    if (!out.good()) {
        throw std::runtime_error("I/O error while writing snapshot: " + path);
    }
}

std::shared_ptr<Table> Table::LoadSnapshot(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("Failed to open snapshot for reading: " + path);
    }

    char magic[8]{};
    if (!in.read(magic, sizeof(magic)) ||
        std::memcmp(magic, kSnapshotMagic, sizeof(kSnapshotMagic)) != 0) {
        throw std::runtime_error("Invalid .col snapshot magic header: " + path);
    }

    TableSchema schema;
    schema.table_name = ReadString(in);
    const uint32_t num_cols = ReadPod<uint32_t>(in);
    schema.columns.reserve(num_cols);
    for (uint32_t i = 0; i < num_cols; ++i) {
        ColumnSchema cs;
        cs.name = ReadString(in);
        cs.logical_type = static_cast<LogicalType>(ReadPod<uint8_t>(in));
        schema.columns.push_back(std::move(cs));
    }

    auto table = std::make_shared<Table>(schema);
    const uint64_t expected_total = ReadPod<uint64_t>(in);
    const uint32_t num_rgs = ReadPod<uint32_t>(in);

    for (uint32_t g = 0; g < num_rgs; ++g) {
        const uint64_t rc = ReadPod<uint64_t>(in);
        auto rg = std::make_unique<RowGroup>(schema, std::max<size_t>(rc, kRowGroupSize));
        rg->SetRowCount(rc);

        for (size_t c = 0; c < num_cols; ++c) {
            auto& col = rg->Column(c);
            const uint8_t all_valid = ReadPod<uint8_t>(in);
            if (all_valid) {
                col.validity.SetAllValid();
            } else {
                const size_t words = vector::ValidityMask::WordCount(rc);
                uint64_t* dst_words = col.validity.MutableData();
                for (size_t w = 0; w < words; ++w) {
                    dst_words[w] = ReadPod<uint64_t>(in);
                }
            }

            col.zone_map.null_count = ReadPod<uint64_t>(in);
            col.zone_map.value_count = ReadPod<uint64_t>(in);
            col.zone_map.has_min_max = (ReadPod<uint8_t>(in) != 0);
            col.zone_map.min_i64 = ReadPod<int64_t>(in);
            col.zone_map.max_i64 = ReadPod<int64_t>(in);
            col.zone_map.min_f64 = ReadPod<double>(in);
            col.zone_map.max_f64 = ReadPod<double>(in);
            col.zone_map.min_str = ReadString(in);
            col.zone_map.max_str = ReadString(in);

            if (col.type == vector::DataType::kString) {
                auto* views = col.buffer.As<vector::StringView>();
                for (uint64_t r = 0; r < rc; ++r) {
                    if (col.validity.IsValid(r)) {
                        std::string s = ReadString(in);
                        views[r] = vector::StringView::FromString(s, rg->StringArena());
                    }
                }
            } else {
                const size_t bytes = rc * vector::DataTypeSize(col.type);
                if (bytes > 0 && !in.read(reinterpret_cast<char*>(col.buffer.Data()),
                                          static_cast<std::streamsize>(bytes))) {
                    throw std::runtime_error("Unexpected EOF reading column buffer");
                }
            }
        }
        table->AppendRowGroup(std::move(rg));
    }

    if (table->RowCount() != expected_total) {
        throw std::runtime_error("Snapshot row count mismatch");
    }
    return table;
}

}  // namespace vec::storage
