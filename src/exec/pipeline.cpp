#include "vec/exec/pipeline.hpp"

#include <algorithm>
#include <cassert>
#include <stdexcept>

#include "vec/exec/thread_pool.hpp"
#include "vec/vector/memory.hpp"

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

std::unique_ptr<SinkOperator> ResultCollectorSink::CreateLocalSink() const {
    return std::make_unique<ResultCollectorSink>(result_.column_ids, result_.column_types, limit_);
}

void ResultCollectorSink::MergeLocalSink(SinkOperator& local) {
    auto& other = static_cast<ResultCollectorSink&>(local);
    for (auto& chunk : other.result_.chunks) {
        if (LimitReached()) {
            break;
        }
        Consume(*chunk);
    }
}

namespace {

void RunWorkerLoop(SourceOperator& src, std::vector<std::unique_ptr<PushOperator>>& ops,
                   SinkOperator& sink, ResultCollectorSink* collector) {
    vector::DataChunk chunk;
    chunk.Initialize(src.OutputTypes());

    std::vector<vector::DataChunk> stage_chunks(ops.size());
    for (size_t i = 0; i < ops.size(); ++i) {
        stage_chunks[i].Initialize(ops[i]->OutputTypes());
    }

    while (src.NextChunk(chunk)) {
        if (chunk.Empty()) {
            continue;
        }
        vector::DataChunk* cur = &chunk;
        for (size_t i = 0; i < ops.size(); ++i) {
            stage_chunks[i].Reset();
            ops[i]->Execute(*cur, stage_chunks[i]);
            cur = &stage_chunks[i];
            if (cur->Empty()) {
                break;
            }
        }
        if (!cur->Empty()) {
            sink.Consume(*cur);
            if (collector != nullptr && collector->LimitReached()) {
                break;
            }
        }
        chunk.Reset();
    }
}

bool CanRunParallel(const Pipeline& pipe, size_t num_threads) {
    if (num_threads <= 1 || !pipe.source || !pipe.sink) {
        return false;
    }
    if (!pipe.source->SupportsParallel() || !pipe.sink->SupportsParallel()) {
        return false;
    }
    for (const auto& op : pipe.operators) {
        if (!op->Clone()) {
            return false;
        }
    }
    return true;
}

void RunSinglePipeline(const std::shared_ptr<Pipeline>& pipe, ResultCollectorSink* collector,
                       ThreadPool* pool, size_t num_threads) {
    for (const auto& dep : pipe->dependencies) {
        RunSinglePipeline(dep, nullptr, pool, num_threads);
    }

    if (pool != nullptr && CanRunParallel(*pipe, num_threads)) {
        std::vector<std::unique_ptr<SourceOperator>> worker_sources(num_threads);
        std::vector<std::vector<std::unique_ptr<PushOperator>>> worker_ops(num_threads);
        std::vector<std::unique_ptr<SinkOperator>> local_sinks(num_threads);

        for (size_t t = 0; t < num_threads; ++t) {
            worker_sources[t] = pipe->source->CreateWorkerSource();
            worker_ops[t].reserve(pipe->operators.size());
            for (const auto& op : pipe->operators) {
                worker_ops[t].push_back(op->Clone());
            }
            local_sinks[t] = pipe->sink->CreateLocalSink();
        }

        pool->ParallelRun(num_threads, [&](size_t tid) {
            auto* local_col = dynamic_cast<ResultCollectorSink*>(local_sinks[tid].get());
            RunWorkerLoop(*worker_sources[tid], worker_ops[tid], *local_sinks[tid],
                          collector ? local_col : nullptr);
            local_sinks[tid]->Finalize();
            vector::ThreadArena::Current().Reset();
        });

        for (size_t t = 0; t < num_threads; ++t) {
            pipe->sink->MergeLocalSink(*local_sinks[t]);
        }
        pipe->sink->Finalize();
        return;
    }

    RunWorkerLoop(*pipe->source, pipe->operators, *pipe->sink, collector);
    pipe->sink->Finalize();
}

}  // namespace

void PipelineExecutor::Execute(const std::shared_ptr<Pipeline>& root_pipeline,
                               ResultCollectorSink* collector, size_t num_threads) {
    if (num_threads == 0) {
        num_threads = std::max<size_t>(1, std::thread::hardware_concurrency());
    }
    std::unique_ptr<ThreadPool> pool;
    if (num_threads > 1) {
        pool = std::make_unique<ThreadPool>(num_threads);
    }
    RunSinglePipeline(root_pipeline, collector, pool.get(), num_threads);
}

}  // namespace vec::exec
