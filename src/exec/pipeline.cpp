#include "vec/exec/pipeline.hpp"

#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace vec::exec {

vector::ScalarValue QueryResult::GetValue(size_t row, size_t col) const {
    size_t offset = row;
    for (const auto& chunk : chunks) {
        if (offset < chunk->Size()) {
            return chunk->Column(col).GetValue(offset);
        }
        offset -= chunk->Size();
    }
    throw std::out_of_range("QueryResult::GetValue row out of range");
}

ResultCollectorSink::ResultCollectorSink(std::vector<opt::ColumnId> col_ids,
                                         std::vector<vector::DataType> col_types,
                                         std::optional<size_t> limit)
    : limit_(limit) {
    result_.column_ids = std::move(col_ids);
    result_.column_types = std::move(col_types);
}

void ResultCollectorSink::Consume(vector::DataChunk& input) {
    if (input.Empty() || LimitReached()) {
        return;
    }
    size_t rows_to_take = input.Size();
    if (limit_.has_value()) {
        rows_to_take = std::min(rows_to_take, *limit_ - collected_rows_);
    }
    if (rows_to_take == 0) {
        return;
    }

    auto out = std::make_unique<vector::DataChunk>();
    out->Initialize(result_.column_types, std::max(rows_to_take, vector::kVectorSize));

    if (rows_to_take < input.Size()) {
        // Slice or copy only the first rows_to_take rows
        vector::SelectionVector sel;
        if (input.HasSelection()) {
            for (size_t i = 0; i < rows_to_take; ++i) {
                sel.SetIndex(i, input.Selection()[i]);
            }
        } else {
            sel.ResetIdentity(rows_to_take);
        }
        sel.SetCount(rows_to_take);
        for (size_t c = 0; c < input.ColumnCount(); ++c) {
            input.Column(c).CopyTo(out->Column(c), &sel, rows_to_take);
        }
        out->SetCardinality(rows_to_take);
    } else {
        input.CopyTo(*out);
    }

    collected_rows_ += rows_to_take;
    result_.chunks.push_back(std::move(out));
}

namespace {

void RunSinglePipeline(const std::shared_ptr<Pipeline>& pipe, ResultCollectorSink* collector) {
    for (const auto& dep : pipe->dependencies) {
        RunSinglePipeline(dep, nullptr);
    }

    vector::DataChunk chunk;
    chunk.Initialize(pipe->source->OutputTypes());

    std::vector<vector::DataChunk> stage_chunks(pipe->operators.size());
    for (size_t i = 0; i < pipe->operators.size(); ++i) {
        stage_chunks[i].Initialize(pipe->operators[i]->OutputTypes());
    }

    while (pipe->source->NextChunk(chunk)) {
        if (chunk.Empty()) {
            continue;
        }
        vector::DataChunk* cur = &chunk;
        for (size_t i = 0; i < pipe->operators.size(); ++i) {
            stage_chunks[i].Reset();
            pipe->operators[i]->Execute(*cur, stage_chunks[i]);
            cur = &stage_chunks[i];
            if (cur->Empty()) {
                break;
            }
        }
        if (!cur->Empty()) {
            pipe->sink->Consume(*cur);
            if (collector != nullptr && collector->LimitReached()) {
                break;
            }
        }
        chunk.Reset();
    }

    pipe->sink->Finalize();
}

}  // namespace

void PipelineExecutor::Execute(const std::shared_ptr<Pipeline>& root_pipeline,
                               ResultCollectorSink* collector) {
    RunSinglePipeline(root_pipeline, collector);
}

}  // namespace vec::exec
