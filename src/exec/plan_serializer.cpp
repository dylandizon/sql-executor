#include "vec/exec/plan_serializer.hpp"

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <variant>

#include "opt/ir/operators.hpp"
#include "opt/ir/scalar_expr.hpp"

namespace vec::exec {

namespace {

using json = nlohmann::json;

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

json ScalarExprToJson(const opt::ScalarExprPtr& expr) {
    if (!expr) return nullptr;
    return std::visit(
        Overloaded{
            [](const opt::ColumnRefExpr& e) -> json {
                return {{"kind", "col"}, {"column_id", e.column_id.value}};
            },
            [](const opt::LiteralExpr& e) -> json {
                return std::visit(
                    Overloaded{
                        [](int64_t v) -> json {
                            return {{"kind", "lit"}, {"type", "int64"}, {"value", v}};
                        },
                        [](double v) -> json {
                            return {{"kind", "lit"}, {"type", "float64"}, {"value", v}};
                        },
                        [](const std::string& v) -> json {
                            return {{"kind", "lit"}, {"type", "string"}, {"value", v}};
                        },
                        [](bool v) -> json {
                            return {{"kind", "lit"}, {"type", "bool"}, {"value", v}};
                        },
                    },
                    e.value);
            },
            [](const opt::ComparisonExpr& e) -> json {
                return {{"kind", "cmp"},
                        {"op", static_cast<uint8_t>(e.op)},
                        {"left", ScalarExprToJson(e.left)},
                        {"right", ScalarExprToJson(e.right)}};
            },
            [](const opt::LogicalBoolExpr& e) -> json {
                return {{"kind", "bool"},
                        {"op", static_cast<uint8_t>(e.op)},
                        {"left", ScalarExprToJson(e.left)},
                        {"right", ScalarExprToJson(e.right)}};
            },
            [](const opt::BinaryArithExpr& e) -> json {
                return {{"kind", "arith"},
                        {"op", static_cast<uint8_t>(e.op)},
                        {"left", ScalarExprToJson(e.left)},
                        {"right", ScalarExprToJson(e.right)}};
            },
            [](const opt::IsNullExpr& e) -> json {
                return {{"kind", "is_null"},
                        {"is_not_null", e.is_not_null},
                        {"child", ScalarExprToJson(e.child)}};
            },
        },
        expr->node);
}

opt::ScalarExprPtr JsonToScalarExpr(const json& j) {
    if (j.is_null()) return nullptr;
    const std::string kind = j.at("kind").get<std::string>();
    if (kind == "col") {
        return opt::ScalarExpr::MakeCol(opt::ColumnId{j.at("column_id").get<uint32_t>()});
    }
    if (kind == "lit") {
        const std::string t = j.at("type").get<std::string>();
        if (t == "int64") return opt::ScalarExpr::MakeInt(j.at("value").get<int64_t>());
        if (t == "float64") return opt::ScalarExpr::MakeFloat(j.at("value").get<double>());
        if (t == "string") return opt::ScalarExpr::MakeString(j.at("value").get<std::string>());
        if (t == "bool") return opt::ScalarExpr::MakeBool(j.at("value").get<bool>());
        throw std::runtime_error("Unknown literal type in plan JSON: " + t);
    }
    if (kind == "cmp") {
        return opt::ScalarExpr::MakeComp(static_cast<opt::CompOp>(j.at("op").get<uint8_t>()),
                                         JsonToScalarExpr(j.at("left")),
                                         JsonToScalarExpr(j.at("right")));
    }
    if (kind == "bool") {
        return opt::ScalarExpr::MakeBoolOp(static_cast<opt::BoolOp>(j.at("op").get<uint8_t>()),
                                           JsonToScalarExpr(j.at("left")),
                                           JsonToScalarExpr(j.at("right")));
    }
    if (kind == "arith") {
        return opt::ScalarExpr::MakeArith(static_cast<opt::ArithOp>(j.at("op").get<uint8_t>()),
                                          JsonToScalarExpr(j.at("left")),
                                          JsonToScalarExpr(j.at("right")));
    }
    if (kind == "is_null") {
        return opt::ScalarExpr::MakeIsNull(JsonToScalarExpr(j.at("child")),
                                           j.at("is_not_null").get<bool>());
    }
    throw std::runtime_error("Unknown ScalarExpr kind in plan JSON: " + kind);
}

json AggExprsToJson(const std::vector<opt::AggExpr>& aggs) {
    json arr = json::array();
    for (const auto& a : aggs) {
        arr.push_back({{"func", static_cast<uint8_t>(a.func)},
                       {"input_col", a.input_col.value},
                       {"output_col", a.output_col.value}});
    }
    return arr;
}

std::vector<opt::AggExpr> JsonToAggExprs(const json& arr) {
    std::vector<opt::AggExpr> out;
    for (const auto& a : arr) {
        out.push_back(opt::AggExpr{static_cast<opt::AggFuncType>(a.at("func").get<uint8_t>()),
                                   opt::ColumnId{a.at("input_col").get<uint32_t>()},
                                   opt::ColumnId{a.at("output_col").get<uint32_t>()}});
    }
    return out;
}

json PlanNodeToJson(const opt::PhysicalPlanNodePtr& node) {
    if (!node) return nullptr;
    json j;
    j["group_id"] = node->group_id.value;
    j["expr_id"] = node->expr_id.value;
    j["cost"] = node->cost;
    j["estimated_rows"] = node->estimated_rows;

    std::visit(
        Overloaded{
            [&](const opt::SeqScan& op) {
                j["op"] = "SeqScan";
                j["table_id"] = op.table_id.value;
            },
            [&](const opt::IndexScan& op) {
                j["op"] = "IndexScan";
                j["table_id"] = op.table_id.value;
                j["index_id"] = op.index_id.value;
                j["pushed_predicate"] = ScalarExprToJson(op.pushed_predicate);
            },
            [&](const opt::Filter& op) {
                j["op"] = "Filter";
                j["predicate"] = ScalarExprToJson(op.predicate);
            },
            [&](const opt::Project& op) {
                j["op"] = "Project";
                json cols = json::array();
                for (auto c : op.projections) cols.push_back(c.value);
                j["projections"] = std::move(cols);
            },
            [&](const opt::HashJoin& op) {
                j["op"] = "HashJoin";
                j["join_type"] = static_cast<uint8_t>(op.join_type);
                j["condition"] = ScalarExprToJson(op.condition);
            },
            [&](const opt::SortMergeJoin& op) {
                j["op"] = "SortMergeJoin";
                j["join_type"] = static_cast<uint8_t>(op.join_type);
                j["condition"] = ScalarExprToJson(op.condition);
                json lk = json::array(), rk = json::array();
                for (auto c : op.left_keys) lk.push_back(c.value);
                for (auto c : op.right_keys) rk.push_back(c.value);
                j["left_keys"] = std::move(lk);
                j["right_keys"] = std::move(rk);
            },
            [&](const opt::NestedLoopJoin& op) {
                j["op"] = "NestedLoopJoin";
                j["join_type"] = static_cast<uint8_t>(op.join_type);
                j["condition"] = ScalarExprToJson(op.condition);
            },
            [&](const opt::HashAggregate& op) {
                j["op"] = "HashAggregate";
                json gb = json::array();
                for (auto c : op.group_by_cols) gb.push_back(c.value);
                j["group_by_cols"] = std::move(gb);
                j["agg_exprs"] = AggExprsToJson(op.agg_exprs);
            },
            [&](const opt::StreamAggregate& op) {
                j["op"] = "StreamAggregate";
                json gb = json::array();
                for (auto c : op.group_by_cols) gb.push_back(c.value);
                j["group_by_cols"] = std::move(gb);
                j["agg_exprs"] = AggExprsToJson(op.agg_exprs);
            },
            [&](const opt::Sort& op) {
                j["op"] = "Sort";
                json sk = json::array();
                for (const auto& k : op.sort_keys) {
                    sk.push_back({{"column_id", k.column_id.value}, {"ascending", k.ascending}});
                }
                j["sort_keys"] = std::move(sk);
            },
        },
        node->op);

    json ch = json::array();
    for (const auto& c : node->children) {
        ch.push_back(PlanNodeToJson(c));
    }
    j["children"] = std::move(ch);
    return j;
}

opt::PhysicalPlanNodePtr JsonToPlanNode(const json& j) {
    if (j.is_null()) return nullptr;
    const std::string op_name = j.at("op").get<std::string>();

    opt::PhysicalOp op = [&]() -> opt::PhysicalOp {
        if (op_name == "SeqScan") {
            return opt::SeqScan{opt::TableId{j.at("table_id").get<uint32_t>()}};
        }
        if (op_name == "IndexScan") {
            return opt::IndexScan{opt::TableId{j.at("table_id").get<uint32_t>()},
                                  opt::IndexId{j.at("index_id").get<uint32_t>()},
                                  JsonToScalarExpr(j.at("pushed_predicate"))};
        }
        if (op_name == "Filter") {
            return opt::Filter{JsonToScalarExpr(j.at("predicate"))};
        }
        if (op_name == "Project") {
            std::vector<opt::ColumnId> cols;
            for (const auto& v : j.at("projections")) cols.push_back(opt::ColumnId{v.get<uint32_t>()});
            return opt::Project{std::move(cols)};
        }
        if (op_name == "HashJoin") {
            return opt::HashJoin{static_cast<opt::JoinType>(j.at("join_type").get<uint8_t>()),
                                 JsonToScalarExpr(j.at("condition"))};
        }
        if (op_name == "SortMergeJoin") {
            std::vector<opt::ColumnId> lk, rk;
            for (const auto& v : j.at("left_keys")) lk.push_back(opt::ColumnId{v.get<uint32_t>()});
            for (const auto& v : j.at("right_keys")) rk.push_back(opt::ColumnId{v.get<uint32_t>()});
            return opt::SortMergeJoin{
                static_cast<opt::JoinType>(j.at("join_type").get<uint8_t>()),
                JsonToScalarExpr(j.at("condition")), std::move(lk), std::move(rk)};
        }
        if (op_name == "NestedLoopJoin") {
            return opt::NestedLoopJoin{
                static_cast<opt::JoinType>(j.at("join_type").get<uint8_t>()),
                JsonToScalarExpr(j.at("condition"))};
        }
        if (op_name == "HashAggregate") {
            std::vector<opt::ColumnId> gb;
            for (const auto& v : j.at("group_by_cols")) gb.push_back(opt::ColumnId{v.get<uint32_t>()});
            return opt::HashAggregate{std::move(gb), JsonToAggExprs(j.at("agg_exprs"))};
        }
        if (op_name == "StreamAggregate") {
            std::vector<opt::ColumnId> gb;
            for (const auto& v : j.at("group_by_cols")) gb.push_back(opt::ColumnId{v.get<uint32_t>()});
            return opt::StreamAggregate{std::move(gb), JsonToAggExprs(j.at("agg_exprs"))};
        }
        if (op_name == "Sort") {
            std::vector<opt::SortKey> keys;
            for (const auto& k : j.at("sort_keys")) {
                keys.push_back(opt::SortKey{opt::ColumnId{k.at("column_id").get<uint32_t>()},
                                            k.at("ascending").get<bool>()});
            }
            return opt::Sort{std::move(keys)};
        }
        throw std::runtime_error("Unknown PhysicalOp in plan JSON: " + op_name);
    }();

    std::vector<opt::PhysicalPlanNodePtr> children;
    for (const auto& c : j.at("children")) {
        children.push_back(JsonToPlanNode(c));
    }

    return std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        std::move(op),
        opt::GroupId{j.value("group_id", 0u)},
        opt::ExprId{j.value("expr_id", 0u)},
        j.value("cost", 0.0),
        j.value("estimated_rows", 0.0),
        std::move(children),
    });
}

}  // namespace

std::string SerializePhysicalPlanJson(const opt::PhysicalPlanNodePtr& plan,
                                      const std::vector<std::string>& output_names,
                                      std::optional<size_t> limit) {
    json root;
    root["version"] = 1;
    root["plan"] = PlanNodeToJson(plan);
    root["output_names"] = output_names;
    if (limit.has_value()) {
        root["limit"] = *limit;
    } else {
        root["limit"] = nullptr;
    }
    return root.dump(2);
}

DeserializedPlan DeserializePhysicalPlanJson(const std::string& json_str) {
    json root = json::parse(json_str);
    DeserializedPlan out;
    out.plan = JsonToPlanNode(root.at("plan"));
    if (root.contains("output_names") && root["output_names"].is_array()) {
        out.output_names = root["output_names"].get<std::vector<std::string>>();
    }
    if (root.contains("limit") && !root["limit"].is_null()) {
        out.limit = root["limit"].get<size_t>();
    }
    return out;
}

}  // namespace vec::exec
