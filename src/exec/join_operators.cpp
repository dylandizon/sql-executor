#include "vec/exec/join_operators.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "vec/storage/stats.hpp"

namespace vec::exec {

namespace {

uint64_t HashScalar(const vector::ScalarValue& val) noexcept {
    if (std::holds_alternative<std::monostate>(val)) {
        return 0;
    }
    if (std::holds_alternative<int64_t>(val)) {
        return storage::HyperLogLog::HashInt64(std::get<int64_t>(val));
    }
    if (std::holds_alternative<double>(val)) {
        return storage::HyperLogLog::HashFloat64(std::get<double>(val));
    }
    if (std::holds_alternative<bool>(val)) {
        return storage::HyperLogLog::HashInt64(std::get<bool>(val) ? 1 : 0);
    }
    return storage::HyperLogLog::HashString(std::get<vector::StringView>(val).ToStringView());
}

bool HasNullKey(const std::vector<vector::ScalarValue>& keys) noexcept {
    for (const auto& k : keys) {
        if (std::holds_alternative<std::monostate>(k)) return true;
    }
    return false;
}

int CompareJoinKeys(const vector::ScalarValue& a, const vector::ScalarValue& b) noexcept {
    const bool a_null = std::holds_alternative<std::monostate>(a);
    const bool b_null = std::holds_alternative<std::monostate>(b);
    if (a_null || b_null) {
        return a_null ? (b_null ? 0 : 1) : -1;
    }
    if (std::holds_alternative<int64_t>(a)) {
        const auto va = std::get<int64_t>(a);
        const auto vb = std::get<int64_t>(b);
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if (std::holds_alternative<double>(a)) {
        const auto va = std::get<double>(a);
        const auto vb = std::get<double>(b);
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if (std::holds_alternative<bool>(a)) {
        const auto va = std::get<bool>(a);
        const auto vb = std::get<bool>(b);
        return (va == vb) ? 0 : (va ? 1 : -1);
    }
    const auto cmp = std::get<vector::StringView>(a) <=> std::get<vector::StringView>(b);
    if (cmp < 0) return -1;
    if (cmp > 0) return 1;
    return 0;
}

int CompareKeyVectors(const std::vector<vector::ScalarValue>& left_keys,
                      const std::vector<vector::ScalarValue>& right_keys) noexcept {
    for (size_t i = 0; i < left_keys.size(); ++i) {
        const int c = CompareJoinKeys(left_keys[i], right_keys[i]);
        if (c != 0) return c;
    }
    return 0;
}

void ExtractBoundsFromExpr(const opt::ScalarExprPtr& expr, int64_t& lo, bool& lo_incl, int64_t& hi,
                           bool& hi_incl, bool& has_lo, bool& has_hi) {
    if (!expr) return;
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&expr->node)) {
        if (b->op == opt::BoolOp::kAnd) {
            ExtractBoundsFromExpr(b->left, lo, lo_incl, hi, hi_incl, has_lo, has_hi);
            ExtractBoundsFromExpr(b->right, lo, lo_incl, hi, hi_incl, has_lo, has_hi);
        }
        return;
    }
    if (const auto* cmp = std::get_if<opt::ComparisonExpr>(&expr->node)) {
        const auto* col = std::get_if<opt::ColumnRefExpr>(&cmp->left->node);
        const auto* lit = std::get_if<opt::LiteralExpr>(&cmp->right->node);
        if (col && lit && std::holds_alternative<int64_t>(lit->value)) {
            const int64_t v = std::get<int64_t>(lit->value);
            switch (cmp->op) {
                case opt::CompOp::kEq:
                    lo = hi = v;
                    lo_incl = hi_incl = true;
                    has_lo = has_hi = true;
                    break;
                case opt::CompOp::kGt:
                    if (!has_lo || v > lo) { lo = v; lo_incl = false; has_lo = true; }
                    break;
                case opt::CompOp::kGe:
                    if (!has_lo || v >= lo) { lo = v; lo_incl = true; has_lo = true; }
                    break;
                case opt::CompOp::kLt:
                    if (!has_hi || v < hi) { hi = v; hi_incl = false; has_hi = true; }
                    break;
                case opt::CompOp::kLe:
                    if (!has_hi || v <= hi) { hi = v; hi_incl = true; has_hi = true; }
                    break;
                default:
                    break;
            }
        }
    }
}

void EmitJoinedRow(vector::DataChunk& out, size_t out_row, const vector::DataChunk& left,
                   size_t left_row, const std::vector<vector::ScalarValue>* right_row,
                   size_t right_ncols) {
    const size_t lcols = left.ColumnCount();
    for (size_t c = 0; c < lcols; ++c) {
        out.Column(c).SetValue(out_row, left.Column(c).GetValue(left_row));
    }
    if (right_row != nullptr) {
        for (size_t c = 0; c < right_ncols; ++c) {
            out.Column(lcols + c).SetValue(out_row, (*right_row)[c]);
        }
    } else {
        for (size_t c = 0; c < right_ncols; ++c) {
            out.Column(lcols + c).SetValue(out_row, std::monostate{});
        }
    }
}

void FilterEvalChunk(expr::ExprEvaluator* eval, vector::DataChunk& out,
                     vector::SelectionVector& sel) {
    if (!eval || out.Empty()) return;
    const size_t matched = eval->EvaluateFilter(out, sel);
    if (matched < out.Size()) {
        for (size_t c = 0; c < out.ColumnCount(); ++c) {
            out.Column(c).Compact(sel, matched);
        }
        out.SetCardinality(matched);
    }
}

}  // namespace

// ============================================================================
// PipelineSourceAdapter
// ============================================================================

PipelineSourceAdapter::PipelineSourceAdapter(std::unique_ptr<SourceOperator> source,
                                             std::vector<std::unique_ptr<PushOperator>> operators)
    : source_(std::move(source)), operators_(std::move(operators)) {
    if (operators_.empty()) {
        output_cols_ = source_->OutputColumns();
        output_types_ = source_->OutputTypes();
    } else {
        output_cols_ = operators_.back()->OutputColumns();
        output_types_ = operators_.back()->OutputTypes();
    }
    src_chunk_.Initialize(source_->OutputTypes());
    stage_chunks_.resize(operators_.size());
    for (size_t i = 0; i < operators_.size(); ++i) {
        stage_chunks_[i].Initialize(operators_[i]->OutputTypes());
    }
}

bool PipelineSourceAdapter::SupportsParallel() const noexcept {
    if (!source_ || !source_->SupportsParallel()) {
        return false;
    }
    for (const auto& op : operators_) {
        if (!op->Clone()) {
            return false;
        }
    }
    return true;
}

std::unique_ptr<SourceOperator> PipelineSourceAdapter::CreateWorkerSource() {
    std::vector<std::unique_ptr<PushOperator>> cloned_ops;
    cloned_ops.reserve(operators_.size());
    for (const auto& op : operators_) {
        cloned_ops.push_back(op->Clone());
    }
    return std::make_unique<PipelineSourceAdapter>(source_->CreateWorkerSource(),
                                                   std::move(cloned_ops));
}

bool PipelineSourceAdapter::NextChunk(vector::DataChunk& out) {
    while (source_->NextChunk(src_chunk_)) {
        if (src_chunk_.Empty()) continue;
        vector::DataChunk* cur = &src_chunk_;
        for (size_t i = 0; i < operators_.size(); ++i) {
            stage_chunks_[i].Reset();
            operators_[i]->Execute(*cur, stage_chunks_[i]);
            cur = &stage_chunks_[i];
            if (cur->Empty()) break;
        }
        if (!cur->Empty()) {
            cur->CopyTo(out);
            src_chunk_.Reset();
            return true;
        }
        src_chunk_.Reset();
    }
    return false;
}

// ============================================================================
// IndexScanSource
// ============================================================================

IndexScanSource::IndexScanSource(std::shared_ptr<storage::Table> table,
                                 std::shared_ptr<storage::BPlusTree> btree,
                                 size_t /*index_table_col_idx*/,
                                 std::vector<size_t> col_indices,
                                 std::vector<opt::ColumnId> output_cols,
                                 opt::ScalarExprPtr pushed_predicate)
    : table_(std::move(table)),
      col_indices_(std::move(col_indices)),
      output_cols_(std::move(output_cols)) {
    output_types_.reserve(col_indices_.size());
    for (size_t idx : col_indices_) {
        output_types_.push_back(table_->Schema().columns.at(idx).PhysicalType());
    }

    int64_t lo = std::numeric_limits<int64_t>::min();
    int64_t hi = std::numeric_limits<int64_t>::max();
    bool lo_incl = true;
    bool hi_incl = true;
    bool has_lo = false;
    bool has_hi = false;
    ExtractBoundsFromExpr(pushed_predicate, lo, lo_incl, hi, hi_incl, has_lo, has_hi);

    if (btree) {
        btree->RangeLookup(lo, lo_incl, hi, hi_incl, matched_row_ids_);
    }

    if (pushed_predicate) {
        residual_filter_ = std::make_unique<expr::ExprEvaluator>(
            expr::CompiledExpr::Compile(pushed_predicate, output_cols_, output_types_));
        scratch_chunk_.Initialize(output_types_);
    }
}

bool IndexScanSource::NextChunk(vector::DataChunk& out) {
    while (cursor_ < matched_row_ids_.size()) {
        const size_t n = std::min(vector::kVectorSize, matched_row_ids_.size() - cursor_);
        vector::DataChunk& target = residual_filter_ ? scratch_chunk_ : out;
        target.Reset();

        // Late materialization: gather only referenced columns from RowIds
        for (size_t c = 0; c < col_indices_.size(); ++c) {
            const size_t tcol = col_indices_[c];
            auto& dst_col = target.Column(c);
            const auto phys = output_types_[c];

            for (size_t r = 0; r < n; ++r) {
                const auto rid = matched_row_ids_[cursor_ + r];
                const auto& src_col = table_->GetRowGroup(rid.rg_idx).Column(tcol);
                if (!src_col.validity.IsValid(rid.row_idx)) {
                    dst_col.Validity().SetInvalid(r);
                    continue;
                }
                switch (phys) {
                    case vector::DataType::kInt64:
                        dst_col.MutableData<int64_t>()[r] =
                            src_col.buffer.As<int64_t>()[rid.row_idx];
                        break;
                    case vector::DataType::kFloat64:
                        dst_col.MutableData<double>()[r] =
                            src_col.buffer.As<double>()[rid.row_idx];
                        break;
                    case vector::DataType::kBool:
                        dst_col.MutableData<uint8_t>()[r] =
                            src_col.buffer.As<uint8_t>()[rid.row_idx];
                        break;
                    case vector::DataType::kString:
                        dst_col.MutableData<vector::StringView>()[r] =
                            src_col.buffer.As<vector::StringView>()[rid.row_idx];
                        break;
                }
            }
        }
        target.SetCardinality(n);
        cursor_ += n;

        if (residual_filter_) {
            const size_t matched = residual_filter_->EvaluateFilter(target, filter_sel_);
            if (matched == 0) {
                continue;
            }
            out.Reset();
            for (size_t c = 0; c < target.ColumnCount(); ++c) {
                target.Column(c).CopyTo(out.Column(c), &filter_sel_, matched);
            }
            out.SetCardinality(matched);
        }
        return true;
    }
    return false;
}

// ============================================================================
// MaterializeSink
// ============================================================================

MaterializeSink::MaterializeSink(std::vector<opt::ColumnId> cols,
                                 std::vector<vector::DataType> types)
    : cols_(std::move(cols)),
      types_(std::move(types)),
      string_arena_(std::make_shared<std::pmr::monotonic_buffer_resource>(64 * 1024)) {}

void MaterializeSink::Consume(vector::DataChunk& input) {
    if (input.Empty()) return;
    input.Flatten();
    const size_t n = input.Size();
    const size_t ncols = input.ColumnCount();
    rows_.reserve(rows_.size() + n);
    for (size_t r = 0; r < n; ++r) {
        std::vector<vector::ScalarValue> row;
        row.reserve(ncols);
        for (size_t c = 0; c < ncols; ++c) {
            auto v = input.Column(c).GetValue(r);
            if (std::holds_alternative<vector::StringView>(v)) {
                v = vector::StringView::FromString(std::get<vector::StringView>(v).ToStringView(),
                                                   string_arena_.get());
            }
            row.push_back(std::move(v));
        }
        rows_.push_back(std::move(row));
    }
}

// ============================================================================
// HashJoinBuildSink
// ============================================================================

HashJoinBuildSink::HashJoinBuildSink(std::vector<opt::ColumnId> build_cols,
                                     std::vector<vector::DataType> build_types,
                                     std::vector<size_t> build_key_indices)
    : cols_(std::move(build_cols)),
      types_(std::move(build_types)),
      key_indices_(std::move(build_key_indices)),
      string_arena_(std::make_shared<std::pmr::monotonic_buffer_resource>(64 * 1024)) {}

void HashJoinBuildSink::Consume(vector::DataChunk& input) {
    if (input.Empty()) return;
    input.Flatten();
    const size_t n = input.Size();
    const size_t ncols = input.ColumnCount();
    rows_.reserve(rows_.size() + n);
    row_hashes_.reserve(row_hashes_.size() + n);

    for (size_t r = 0; r < n; ++r) {
        std::vector<vector::ScalarValue> row;
        row.reserve(ncols);
        for (size_t c = 0; c < ncols; ++c) {
            auto v = input.Column(c).GetValue(r);
            if (std::holds_alternative<vector::StringView>(v)) {
                v = vector::StringView::FromString(std::get<vector::StringView>(v).ToStringView(),
                                                   string_arena_.get());
            }
            row.push_back(std::move(v));
        }
        uint64_t h = 0;
        for (size_t k : key_indices_) {
            uint64_t kh = HashScalar(row[k]);
            h ^= kh + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        }
        rows_.push_back(std::move(row));
        row_hashes_.push_back(h);
    }
}

std::unique_ptr<SinkOperator> HashJoinBuildSink::CreateLocalSink() const {
    return std::make_unique<HashJoinBuildSink>(cols_, types_, key_indices_);
}

void HashJoinBuildSink::MergeLocalSink(SinkOperator& local) {
    auto& other = static_cast<HashJoinBuildSink&>(local);
    if (other.rows_.empty()) return;
    extra_arenas_.push_back(other.string_arena_);
    rows_.insert(rows_.end(), std::make_move_iterator(other.rows_.begin()),
                 std::make_move_iterator(other.rows_.end()));
    row_hashes_.insert(row_hashes_.end(), other.row_hashes_.begin(), other.row_hashes_.end());
    other.rows_.clear();
    other.row_hashes_.clear();
}

void HashJoinBuildSink::Finalize() {
    const size_t n = rows_.size();
    size_t cap = std::bit_ceil(std::max<size_t>(16, n * 2));
    shift_ = 64 - static_cast<unsigned>(std::countr_zero(cap));
    head_.assign(cap, std::numeric_limits<size_t>::max());
    next_.assign(n, std::numeric_limits<size_t>::max());

    for (size_t i = 0; i < n; ++i) {
        bool has_null = false;
        for (size_t k : key_indices_) {
            if (std::holds_alternative<std::monostate>(rows_[i][k])) {
                has_null = true;
                break;
            }
        }
        if (has_null) continue;
        const size_t slot = HashSlot(row_hashes_[i]);
        next_[i] = head_[slot];
        head_[slot] = i;
    }
}

size_t HashJoinBuildSink::ProbeRow(const std::vector<vector::ScalarValue>& probe_keys,
                                   std::vector<size_t>& out_matches) const {
    out_matches.clear();
    if (rows_.empty() || HasNullKey(probe_keys)) {
        return 0;
    }
    uint64_t h = 0;
    for (const auto& k : probe_keys) {
        uint64_t kh = HashScalar(k);
        h ^= kh + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }
    const size_t slot = HashSlot(h);
    for (size_t idx = head_[slot]; idx != std::numeric_limits<size_t>::max(); idx = next_[idx]) {
        if (row_hashes_[idx] != h) continue;
        bool eq = true;
        for (size_t i = 0; i < key_indices_.size(); ++i) {
            if (CompareJoinKeys(probe_keys[i], rows_[idx][key_indices_[i]]) != 0) {
                eq = false;
                break;
            }
        }
        if (eq) {
            out_matches.push_back(idx);
        }
    }
    return out_matches.size();
}

uint64_t HashJoinBuildSink::ComputeChunkRowHash(const vector::DataChunk& chunk, size_t row,
                                                const std::vector<size_t>& key_cols,
                                                bool& out_has_null) {
    uint64_t h = 0;
    out_has_null = false;
    for (size_t kc : key_cols) {
        const auto& col = chunk.Column(kc);
        if (!col.IsValid(row)) {
            out_has_null = true;
            return 0;
        }
        uint64_t kh = 0;
        if (col.Type() == vector::DataType::kInt64) {
            const int64_t v = col.Data<int64_t>()[row];
            kh = storage::HyperLogLog::HashInt64(v);
        } else {
            kh = HashScalar(col.GetValue(row));
        }
        h ^= kh + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }
    return h;
}

size_t HashJoinBuildSink::ProbeChunkRowWithHash(const vector::DataChunk& chunk, size_t row,
                                                const std::vector<size_t>& key_cols,
                                                uint64_t hash,
                                                std::vector<size_t>& out_matches) const {
    out_matches.clear();
    if (rows_.empty()) {
        return 0;
    }
    const size_t slot = HashSlot(hash);
    for (size_t idx = head_[slot]; idx != std::numeric_limits<size_t>::max(); idx = next_[idx]) {
        if (row_hashes_[idx] != hash) continue;
        bool eq = true;
        for (size_t i = 0; i < key_cols.size(); ++i) {
            const auto& col = chunk.Column(key_cols[i]);
            if (col.Type() == vector::DataType::kInt64) {
                const auto* b_ptr = std::get_if<int64_t>(&rows_[idx][key_indices_[i]]);
                if (!b_ptr || *b_ptr != col.Data<int64_t>()[row]) {
                    eq = false;
                    break;
                }
            } else if (CompareJoinKeys(col.GetValue(row), rows_[idx][key_indices_[i]]) != 0) {
                eq = false;
                break;
            }
        }
        if (eq) {
            out_matches.push_back(idx);
        }
    }
    return out_matches.size();
}

// ============================================================================
// HashJoinSource
// ============================================================================

HashJoinSource::HashJoinSource(std::unique_ptr<SourceOperator> probe_source,
                               std::shared_ptr<HashJoinBuildSink> build_sink,
                               opt::JoinType join_type, std::vector<size_t> probe_key_indices,
                               opt::ScalarExprPtr residual_condition)
    : probe_source_(std::move(probe_source)),
      build_sink_(std::move(build_sink)),
      join_type_(join_type),
      probe_key_indices_(std::move(probe_key_indices)), residual_condition_(residual_condition) {
    output_cols_ = probe_source_->OutputColumns();
    output_types_ = probe_source_->OutputTypes();
    const auto& bcols = build_sink_->Columns();
    const auto& btypes = build_sink_->Types();
    output_cols_.insert(output_cols_.end(), bcols.begin(), bcols.end());
    output_types_.insert(output_types_.end(), btypes.begin(), btypes.end());

    probe_chunk_.Initialize(probe_source_->OutputTypes());
    if (residual_condition_) {
        residual_eval_ = std::make_unique<expr::ExprEvaluator>(
            expr::CompiledExpr::Compile(residual_condition_, output_cols_, output_types_));
    }
}

std::unique_ptr<SourceOperator> HashJoinSource::CreateWorkerSource() {
    auto w = std::make_unique<HashJoinSource>(probe_source_->CreateWorkerSource(), build_sink_,
                                              join_type_, probe_key_indices_, residual_condition_);
    w->SetMetrics(metrics_);
    return w;
}

bool HashJoinSource::NextChunk(vector::DataChunk& out) {
    out.Reset();
    size_t out_row = 0;
    const size_t right_ncols = build_sink_->Columns().size();
    const auto& build_rows = build_sink_->Rows();
    constexpr size_t kPrefetchDist = 8;

    while (out_row < vector::kVectorSize) {
        if (probe_row_ >= probe_chunk_.Size()) {
            probe_chunk_.Reset();
            if (!probe_source_->NextChunk(probe_chunk_)) {
                break;
            }
            probe_chunk_.Flatten();
            const size_t psize = probe_chunk_.Size();
            probe_hashes_.resize(psize);
            probe_has_null_.resize(psize);
            for (size_t r = 0; r < psize; ++r) {
                bool is_null = false;
                probe_hashes_[r] = HashJoinBuildSink::ComputeChunkRowHash(
                    probe_chunk_, r, probe_key_indices_, is_null);
                probe_has_null_[r] = is_null ? 1 : 0;
            }
            const size_t warm_prefetch = std::min(kPrefetchDist, psize);
            for (size_t r = 0; r < warm_prefetch; ++r) {
                if (!probe_has_null_[r]) {
                    build_sink_->PrefetchSlot(probe_hashes_[r]);
                }
            }
            probe_row_ = 0;
            match_cursor_ = 0;
            current_matches_.clear();
        }

        if (match_cursor_ == 0 && current_matches_.empty()) {
            const size_t pf_idx = probe_row_ + kPrefetchDist;
            if (pf_idx < probe_chunk_.Size() && !probe_has_null_[pf_idx]) {
                build_sink_->PrefetchSlot(probe_hashes_[pf_idx]);
            }
            if (!probe_has_null_[probe_row_]) {
                build_sink_->ProbeChunkRowWithHash(probe_chunk_, probe_row_, probe_key_indices_,
                                                   probe_hashes_[probe_row_], current_matches_);
            }
            if (current_matches_.empty()) {
                if (join_type_ == opt::JoinType::kLeft) {
                    EmitJoinedRow(out, out_row++, probe_chunk_, probe_row_, nullptr, right_ncols);
                }
                ++probe_row_;
                continue;
            }
        }

        while (match_cursor_ < current_matches_.size() && out_row < vector::kVectorSize) {
            const size_t b_idx = current_matches_[match_cursor_++];
            EmitJoinedRow(out, out_row++, probe_chunk_, probe_row_, &build_rows[b_idx],
                          right_ncols);
        }

        if (match_cursor_ >= current_matches_.size()) {
            current_matches_.clear();
            match_cursor_ = 0;
            ++probe_row_;
        }
    }

    if (out_row == 0) {
        return false;
    }
    out.SetCardinality(out_row);
    FilterEvalChunk(residual_eval_.get(), out, eval_sel_);
    return true;
}

// ============================================================================
// SortMergeJoinSource
// ============================================================================

SortMergeJoinSource::SortMergeJoinSource(std::unique_ptr<SourceOperator> left_source,
                                         std::shared_ptr<MaterializeSink> right_sink,
                                         opt::JoinType join_type,
                                         std::vector<size_t> left_key_indices,
                                         std::vector<size_t> right_key_indices,
                                         opt::ScalarExprPtr residual_condition)
    : left_source_(std::move(left_source)),
      right_sink_(std::move(right_sink)),
      join_type_(join_type),
      left_key_indices_(std::move(left_key_indices)),
      right_key_indices_(std::move(right_key_indices)) {
    output_cols_ = left_source_->OutputColumns();
    output_types_ = left_source_->OutputTypes();
    const auto& rcols = right_sink_->Columns();
    const auto& rtypes = right_sink_->Types();
    output_cols_.insert(output_cols_.end(), rcols.begin(), rcols.end());
    output_types_.insert(output_types_.end(), rtypes.begin(), rtypes.end());

    left_chunk_.Initialize(left_source_->OutputTypes());
    if (residual_condition) {
        residual_eval_ = std::make_unique<expr::ExprEvaluator>(
            expr::CompiledExpr::Compile(residual_condition, output_cols_, output_types_));
    }
}

bool SortMergeJoinSource::NextChunk(vector::DataChunk& out) {
    out.Reset();
    size_t out_row = 0;
    const auto& rrows = right_sink_->Rows();
    const size_t right_ncols = right_sink_->Columns().size();

    std::vector<vector::ScalarValue> lkeys(left_key_indices_.size());
    std::vector<vector::ScalarValue> rkeys(right_key_indices_.size());

    auto get_right_keys = [&](size_t ridx) {
        for (size_t i = 0; i < right_key_indices_.size(); ++i) {
            rkeys[i] = rrows[ridx][right_key_indices_[i]];
        }
    };

    while (out_row < vector::kVectorSize) {
        if (left_row_ >= left_chunk_.Size()) {
            left_chunk_.Reset();
            if (!left_source_->NextChunk(left_chunk_)) {
                break;
            }
            left_chunk_.Flatten();
            left_row_ = 0;
            in_run_ = false;
            left_matched_any_ = false;
        }

        if (in_run_) {
            while (right_match_idx_ < run_end_ && out_row < vector::kVectorSize) {
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, &rrows[right_match_idx_++],
                              right_ncols);
            }
            if (right_match_idx_ >= run_end_) {
                in_run_ = false;
                ++left_row_;
                // Peek if next left row has the same key -> rewind to run_start_!
                if (left_row_ < left_chunk_.Size()) {
                    for (size_t i = 0; i < left_key_indices_.size(); ++i) {
                        lkeys[i] = left_chunk_.Column(left_key_indices_[i]).GetValue(left_row_);
                    }
                    get_right_keys(run_start_);
                    if (!HasNullKey(lkeys) && CompareKeyVectors(lkeys, rkeys) == 0) {
                        in_run_ = true;
                        right_match_idx_ = run_start_;
                    }
                }
            }
            continue;
        }

        for (size_t i = 0; i < left_key_indices_.size(); ++i) {
            lkeys[i] = left_chunk_.Column(left_key_indices_[i]).GetValue(left_row_);
        }

        if (HasNullKey(lkeys)) {
            if (join_type_ == opt::JoinType::kLeft) {
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, nullptr, right_ncols);
            }
            ++left_row_;
            continue;
        }

        while (right_cursor_ < rrows.size()) {
            get_right_keys(right_cursor_);
            if (HasNullKey(rkeys)) {
                ++right_cursor_;
                continue;
            }
            const int cmp = CompareKeyVectors(lkeys, rkeys);
            if (cmp > 0) {
                ++right_cursor_;
            } else {
                break;
            }
        }

        if (right_cursor_ >= rrows.size()) {
            if (join_type_ == opt::JoinType::kLeft) {
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, nullptr, right_ncols);
            }
            ++left_row_;
            continue;
        }

        get_right_keys(right_cursor_);
        const int cmp = CompareKeyVectors(lkeys, rkeys);
        if (cmp < 0) {
            if (join_type_ == opt::JoinType::kLeft) {
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, nullptr, right_ncols);
            }
            ++left_row_;
            continue;
        }

        // Match! Find duplicate run [run_start_, run_end_) in right
        run_start_ = right_cursor_;
        run_end_ = right_cursor_ + 1;
        while (run_end_ < rrows.size()) {
            get_right_keys(run_end_);
            if (HasNullKey(rkeys) || CompareKeyVectors(lkeys, rkeys) != 0) break;
            ++run_end_;
        }
        right_cursor_ = run_end_;
        right_match_idx_ = run_start_;
        in_run_ = true;
    }

    if (out_row == 0) {
        return false;
    }
    out.SetCardinality(out_row);
    FilterEvalChunk(residual_eval_.get(), out, eval_sel_);
    return true;
}

// ============================================================================
// NestedLoopJoinSource
// ============================================================================

NestedLoopJoinSource::NestedLoopJoinSource(std::unique_ptr<SourceOperator> left_source,
                                           std::shared_ptr<MaterializeSink> right_sink,
                                           opt::JoinType join_type, opt::ScalarExprPtr condition)
    : left_source_(std::move(left_source)),
      right_sink_(std::move(right_sink)),
      join_type_(join_type) {
    output_cols_ = left_source_->OutputColumns();
    output_types_ = left_source_->OutputTypes();
    const auto& rcols = right_sink_->Columns();
    const auto& rtypes = right_sink_->Types();
    output_cols_.insert(output_cols_.end(), rcols.begin(), rcols.end());
    output_types_.insert(output_types_.end(), rtypes.begin(), rtypes.end());

    left_chunk_.Initialize(left_source_->OutputTypes());
    if (condition) {
        cond_eval_ = std::make_unique<expr::ExprEvaluator>(
            expr::CompiledExpr::Compile(condition, output_cols_, output_types_));
        eval_chunk_.Initialize(output_types_, 1);
    }
}

bool NestedLoopJoinSource::NextChunk(vector::DataChunk& out) {
    out.Reset();
    size_t out_row = 0;
    const auto& rrows = right_sink_->Rows();
    const size_t right_ncols = right_sink_->Columns().size();

    while (out_row < vector::kVectorSize) {
        if (left_row_ >= left_chunk_.Size()) {
            left_chunk_.Reset();
            if (!left_source_->NextChunk(left_chunk_)) {
                break;
            }
            left_chunk_.Flatten();
            left_row_ = 0;
            right_row_ = 0;
            left_matched_ = false;
        }

        if (rrows.empty()) {
            if (join_type_ == opt::JoinType::kLeft) {
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, nullptr, right_ncols);
            }
            ++left_row_;
            continue;
        }

        while (right_row_ < rrows.size() && out_row < vector::kVectorSize) {
            bool match = true;
            if (cond_eval_) {
                eval_chunk_.Reset();
                EmitJoinedRow(eval_chunk_, 0, left_chunk_, left_row_, &rrows[right_row_],
                              right_ncols);
                eval_chunk_.SetCardinality(1);
                match = (cond_eval_->EvaluateFilter(eval_chunk_, eval_sel_) == 1);
            }
            if (match) {
                left_matched_ = true;
                EmitJoinedRow(out, out_row++, left_chunk_, left_row_, &rrows[right_row_],
                              right_ncols);
            }
            ++right_row_;
        }

        if (right_row_ >= rrows.size()) {
            if (!left_matched_ && join_type_ == opt::JoinType::kLeft) {
                if (out_row < vector::kVectorSize) {
                    EmitJoinedRow(out, out_row++, left_chunk_, left_row_, nullptr, right_ncols);
                    ++left_row_;
                    right_row_ = 0;
                    left_matched_ = false;
                }
            } else {
                ++left_row_;
                right_row_ = 0;
                left_matched_ = false;
            }
        }
    }

    if (out_row == 0) {
        return false;
    }
    out.SetCardinality(out_row);
    return true;
}

}  // namespace vec::exec
