#include "vec/catalog/catalog_bridge.hpp"

#include <iomanip>
#include <sstream>
#include <variant>

#include "opt/ir/operators.hpp"

namespace vec::catalog {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

void FormatNode(const opt::PhysicalPlanNodePtr& node, const opt::Catalog* catalog, int indent,
                std::ostringstream& out) {
    if (!node) {
        return;
    }

    out << std::string(static_cast<size_t>(indent) * 2, ' ');

    std::visit(
        Overloaded{
            [&](const opt::SeqScan& op) {
                out << "SeqScan(";
                if (catalog) {
                    out << catalog->GetTable(op.table_id).name;
                } else {
                    out << "table#" << op.table_id;
                }
                out << ")";
            },
            [&](const opt::IndexScan& op) {
                out << "IndexScan(";
                if (catalog) {
                    out << catalog->GetTable(op.table_id).name << ", "
                        << catalog->GetIndex(op.index_id).name;
                } else {
                    out << "table#" << op.table_id << ", index#" << op.index_id;
                }
                out << ")";
            },
            [&](const opt::Filter& op) {
                out << "Filter(" << (op.predicate ? op.predicate->ToString(catalog) : "true")
                    << ")";
            },
            [&](const opt::Project& op) {
                out << "Project([";
                for (size_t i = 0; i < op.projections.size(); ++i) {
                    if (i > 0) {
                        out << ", ";
                    }
                    if (catalog) {
                        out << catalog->GetQualifiedColumnName(op.projections[i]);
                    } else {
                        out << "col#" << op.projections[i];
                    }
                }
                out << "])";
            },
            [&](const opt::HashJoin& op) {
                out << "HashJoin("
                    << (op.join_type == opt::JoinType::kInner ? "INNER" : "LEFT");
                if (op.condition) {
                    out << ", " << op.condition->ToString(catalog);
                }
                out << ")";
            },
            [&](const opt::SortMergeJoin& op) {
                out << "SortMergeJoin("
                    << (op.join_type == opt::JoinType::kInner ? "INNER" : "LEFT") << ")";
            },
            [&](const opt::NestedLoopJoin& op) {
                out << "NestedLoopJoin("
                    << (op.join_type == opt::JoinType::kInner ? "INNER" : "LEFT") << ")";
            },
            [&](const opt::HashAggregate& op) {
                out << "HashAggregate(groups=" << op.group_by_cols.size()
                    << ", aggs=" << op.agg_exprs.size() << ")";
            },
            [&](const opt::StreamAggregate& op) {
                out << "StreamAggregate(groups=" << op.group_by_cols.size()
                    << ", aggs=" << op.agg_exprs.size() << ")";
            },
            [&](const opt::Sort& op) {
                out << "Sort(keys=" << op.sort_keys.size() << ")";
            },
        },
        node->op);

    out << " [rows=" << std::fixed << std::setprecision(1) << node->estimated_rows
        << ", cost=" << std::setprecision(2) << node->cost << "]\n";

    for (const auto& child : node->children) {
        FormatNode(child, catalog, indent + 1, out);
    }
}

}  // namespace

std::string FormatPhysicalPlan(const opt::PhysicalPlanNodePtr& plan,
                               const opt::Catalog* catalog) {
    std::ostringstream out;
    FormatNode(plan, catalog, 0, out);
    return out.str();
}

}  // namespace vec::catalog
