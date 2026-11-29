#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include "opt/common/types.hpp"
#include "vec/exec/telemetry.hpp"
#include "vec/vector/data_chunk.hpp"
#include "vec/vector/types.hpp"

namespace vec::exec {

/// Materialized query output holding owned DataChunks and output column metadata.
struct QueryResult {
    std::vector<opt::ColumnId> column_ids;
    std::vector<vector::DataType> column_types;
    std::vector<std::unique_ptr<vector::DataChunk>> chunks;

    size_t TotalRows() const noexcept {
        size_t total = 0;
        for (const auto& c : chunks) {
            total += c->Size();
        }
        return total;
    }

    vector::ScalarValue GetValue(size_t row, size_t col) const;
};

/// Pull-based source at the head of a pipeline (e.g., SeqScan, HashAggregateSource, SortSource).
class SourceOperator {
public:
    virtual ~SourceOperator() = default;
    virtual const std::vector<opt::ColumnId>& OutputColumns() const noexcept = 0;
    virtual const std::vector<vector::DataType>& OutputTypes() const noexcept = 0;
    virtual bool NextChunk(vector::DataChunk& out) = 0;

    /// Parallel morsel support: if true, CreateWorkerSource() returns a thread-safe worker
    /// source sharing the same underlying morsel dispatcher.
    virtual bool SupportsParallel() const noexcept { return false; }
    virtual std::unique_ptr<SourceOperator> CreateWorkerSource() { return nullptr; }

    void SetMetrics(std::shared_ptr<OperatorMetrics> m) noexcept { metrics_ = std::move(m); }
    const std::shared_ptr<OperatorMetrics>& Metrics() const noexcept { return metrics_; }

protected:
    std::shared_ptr<OperatorMetrics> metrics_;
};

/// Stateless/streaming push operator inside a pipeline (e.g., Filter, Project).
class PushOperator {
public:
    virtual ~PushOperator() = default;
    virtual const std::vector<opt::ColumnId>& OutputColumns() const noexcept = 0;
    virtual const std::vector<vector::DataType>& OutputTypes() const noexcept = 0;
    virtual void Execute(vector::DataChunk& input, vector::DataChunk& output) = 0;

    /// Returns a thread-local clone with independent scratch buffers.
    virtual std::unique_ptr<PushOperator> Clone() const { return nullptr; }

    void SetMetrics(std::shared_ptr<OperatorMetrics> m) noexcept { metrics_ = std::move(m); }
    const std::shared_ptr<OperatorMetrics>& Metrics() const noexcept { return metrics_; }

protected:
    std::shared_ptr<OperatorMetrics> metrics_;
};

/// Pipeline breaker / sink at the tail of a pipeline (e.g., HashAggregate, Sort, ResultCollector).
class SinkOperator {
public:
    virtual ~SinkOperator() = default;
    virtual void Consume(vector::DataChunk& input) = 0;
    virtual void Finalize() = 0;
    virtual std::unique_ptr<SourceOperator> CreateSource() { return nullptr; }

    /// Parallel sink support: create thread-local sinks and merge them after workers finish.
    virtual bool SupportsParallel() const noexcept { return false; }
    virtual std::unique_ptr<SinkOperator> CreateLocalSink() const { return nullptr; }
    virtual void MergeLocalSink(SinkOperator& /*local*/) {}

    void SetMetrics(std::shared_ptr<OperatorMetrics> m) noexcept { metrics_ = std::move(m); }
    const std::shared_ptr<OperatorMetrics>& Metrics() const noexcept { return metrics_; }

protected:
    std::shared_ptr<OperatorMetrics> metrics_;
};

/// Terminal sink collecting output chunks into a QueryResult, with optional LIMIT.
class ResultCollectorSink final : public SinkOperator {
public:
    ResultCollectorSink(std::vector<opt::ColumnId> col_ids,
                        std::vector<vector::DataType> col_types,
                        std::optional<size_t> limit = std::nullopt);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override {}

    bool SupportsParallel() const noexcept override { return true; }
    std::unique_ptr<SinkOperator> CreateLocalSink() const override;
    void MergeLocalSink(SinkOperator& local) override;

    bool LimitReached() const noexcept {
        return limit_.has_value() && collected_rows_ >= *limit_;
    }

    QueryResult TakeResult() { return std::move(result_); }

private:
    QueryResult result_;
    std::optional<size_t> limit_;
    size_t collected_rows_{0};
};

/// Linear execution pipeline: Source -> [PushOperator...] -> Sink,
/// with upstream dependency pipelines that must finish before Source runs.
struct Pipeline {
    std::unique_ptr<SourceOperator> source;
    std::vector<std::unique_ptr<PushOperator>> operators;
    std::shared_ptr<SinkOperator> sink;
    std::vector<std::shared_ptr<Pipeline>> dependencies;
};

/// Morsel-driven pipeline DAG executor (single-threaded when num_threads == 1).
class PipelineExecutor {
public:
    static void Execute(const std::shared_ptr<Pipeline>& root_pipeline,
                        ResultCollectorSink* collector = nullptr,
                        size_t num_threads = 1);
};

}  // namespace vec::exec
