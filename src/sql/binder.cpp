#include "vec/sql/binder.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_map>

#include "opt/ir/plan_builder.hpp"
#include "vec/storage/types_util.hpp"

namespace vec::sql {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool ContainsAggregate(const ExprPtr& expr) {
    if (!expr) return false;
    return std::visit(
        Overloaded{
            [](const LiteralAst&) { return false; },
            [](const DateLiteralAst&) { return false; },
            [](const IntervalLiteralAst&) { return false; },
            [](const ColumnRefAst&) { return false; },
            [](const UnaryExprAst& e) { return ContainsAggregate(e.child); },
            [](const BinaryExprAst& e) {
                return ContainsAggregate(e.left) || ContainsAggregate(e.right);
            },
            [](const BetweenExprAst& e) {
                return ContainsAggregate(e.expr) || ContainsAggregate(e.low) ||
                       ContainsAggregate(e.high);
            },
            [](const InListExprAst& e) {
                if (ContainsAggregate(e.expr)) return true;
                for (const auto& v : e.values) {
                    if (ContainsAggregate(v)) return true;
                }
                return false;
            },
            [](const IsNullExprAst& e) { return ContainsAggregate(e.child); },
            [](const FunctionCallAst&) { return true; },
        },
        expr->node);
}

int64_t AddMonthsEpochDays(int64_t epoch_days, int64_t months) {
    int64_t y = 0;
    unsigned m = 0;
    unsigned d = 0;
    storage::CivilFromDays(epoch_days, y, m, d);

    int64_t total_months = y * 12 + static_cast<int64_t>(m - 1) + months;
    int64_t new_y = total_months >= 0 ? (total_months / 12) : ((total_months - 11) / 12);
    unsigned new_m = static_cast<unsigned>(total_months - new_y * 12) + 1;

    static constexpr unsigned kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    unsigned max_d = kDaysInMonth[new_m - 1];
    if (new_m == 2 && ((new_y % 4 == 0 && new_y % 100 != 0) || (new_y % 400 == 0))) {
        max_d = 29;
    }
    unsigned new_d = std::min(d, max_d);
    return storage::DaysFromCivil(new_y, new_m, new_d);
}

int64_t ApplyInterval(int64_t base_days, const IntervalLiteralAst& iv, bool add) {
    const int64_t sign = add ? 1 : -1;
    switch (iv.unit) {
        case IntervalUnit::kDay:
            return base_days + sign * iv.count;
        case IntervalUnit::kMonth:
            return AddMonthsEpochDays(base_days, sign * iv.count);
        case IntervalUnit::kYear:
            return AddMonthsEpochDays(base_days, sign * iv.count * 12);
    }
    return base_days;
}

opt::CompOp InvertComp(opt::CompOp op) noexcept {
    switch (op) {
        case opt::CompOp::kEq: return opt::CompOp::kNe;
        case opt::CompOp::kNe: return opt::CompOp::kEq;
        case opt::CompOp::kLt: return opt::CompOp::kGe;
        case opt::CompOp::kLe: return opt::CompOp::kGt;
        case opt::CompOp::kGt: return opt::CompOp::kLe;
        case opt::CompOp::kGe: return opt::CompOp::kLt;
    }
    return op;
}

opt::ScalarExprPtr NegateBoolExpr(const opt::ScalarExprPtr& e) {
    if (const auto* cmp = std::get_if<opt::ComparisonExpr>(&e->node)) {
        return opt::ScalarExpr::MakeComp(InvertComp(cmp->op), cmp->left, cmp->right);
    }
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&e->node)) {
        const auto inv_op = (b->op == opt::BoolOp::kAnd) ? opt::BoolOp::kOr : opt::BoolOp::kAnd;
        return opt::ScalarExpr::MakeBoolOp(inv_op, NegateBoolExpr(b->left),
                                           NegateBoolExpr(b->right));
    }
    if (const auto* isn = std::get_if<opt::IsNullExpr>(&e->node)) {
        return opt::ScalarExpr::MakeIsNull(isn->child, !isn->is_not_null);
    }
    throw std::runtime_error("Unsupported NOT expression target");
}

opt::AggFuncType ParseAggFunc(const std::string& name) {
    if (name == "COUNT") return opt::AggFuncType::kCount;
    if (name == "SUM") return opt::AggFuncType::kSum;
    if (name == "MIN") return opt::AggFuncType::kMin;
    if (name == "MAX") return opt::AggFuncType::kMax;
    if (name == "AVG") return opt::AggFuncType::kAvg;
    throw std::runtime_error("Unsupported SQL function: " + name);
}

std::string InferExprName(const ExprPtr& expr) {
    if (!expr) return "col";
    if (const auto* cr = std::get_if<ColumnRefAst>(&expr->node)) {
        return cr->column;
    }
    if (const auto* fn = std::get_if<FunctionCallAst>(&expr->node)) {
        return ToLowerAscii(fn->name);
    }
    return "expr";
}

}  // namespace

const Binder::ColBinding& Binder::ResolveColumn(const ColumnRefAst& ref) const {
    const std::string target = ToLowerAscii(ref.column);
    if (ref.table.has_value()) {
        if (ToLowerAscii(*ref.table) != ToLowerAscii(table_alias_)) {
            throw std::runtime_error("Unknown table/alias: " + *ref.table);
        }
    }
    for (const auto& [name, binding] : scope_) {
        if (ToLowerAscii(name) == target) {
            return binding;
        }
    }
    throw std::runtime_error("Unknown column: " + ref.column);
}

bool Binder::TryEvalConstDate(const ExprPtr& expr, int64_t& out_days) const {
    if (!expr) return false;
    if (const auto* d = std::get_if<DateLiteralAst>(&expr->node)) {
        out_days = storage::ParseDateEpochDays(d->date_str);
        return true;
    }
    if (const auto* bin = std::get_if<BinaryExprAst>(&expr->node)) {
        if (bin->op == BinaryOp::kAdd || bin->op == BinaryOp::kSub) {
            int64_t base = 0;
            if (TryEvalConstDate(bin->left, base)) {
                if (const auto* iv = std::get_if<IntervalLiteralAst>(&bin->right->node)) {
                    out_days = ApplyInterval(base, *iv, bin->op == BinaryOp::kAdd);
                    return true;
                }
            }
        }
    }
    return false;
}

bool Binder::TryEvalConstNumeric(const ExprPtr& expr, double& out_val, bool& is_int) const {
    if (!expr) return false;
    if (const auto* lit = std::get_if<LiteralAst>(&expr->node)) {
        if (std::holds_alternative<int64_t>(lit->value)) {
            is_int = true;
            out_val = static_cast<double>(std::get<int64_t>(lit->value));
            return true;
        }
        if (std::holds_alternative<double>(lit->value)) {
            is_int = false;
            out_val = std::get<double>(lit->value);
            return true;
        }
        return false;
    }
    if (const auto* un = std::get_if<UnaryExprAst>(&expr->node)) {
        if (un->op == UnaryOp::kNeg && TryEvalConstNumeric(un->child, out_val, is_int)) {
            out_val = -out_val;
            return true;
        }
        return false;
    }
    if (const auto* bin = std::get_if<BinaryExprAst>(&expr->node)) {
        double l = 0.0, r = 0.0;
        bool li = false, ri = false;
        if (TryEvalConstNumeric(bin->left, l, li) && TryEvalConstNumeric(bin->right, r, ri)) {
            is_int = li && ri && (bin->op != BinaryOp::kDiv);
            switch (bin->op) {
                case BinaryOp::kAdd: out_val = l + r; return true;
                case BinaryOp::kSub: out_val = l - r; return true;
                case BinaryOp::kMul: out_val = l * r; return true;
                case BinaryOp::kDiv:
                    if (r == 0.0) return false;
                    out_val = l / r;
                    return true;
                default: return false;
            }
        }
    }
    return false;
}

opt::ScalarExprPtr Binder::BindExpr(const ExprPtr& expr) {
    if (!expr) return nullptr;

    // Constant-fold DATE / DATE +/- INTERVAL
    int64_t date_days = 0;
    if (TryEvalConstDate(expr, date_days)) {
        return opt::ScalarExpr::MakeInt(date_days);
    }

    // Constant-fold pure numeric literal expressions (e.g., 0.06 - 0.01)
    double num_val = 0.0;
    bool is_int = false;
    if (TryEvalConstNumeric(expr, num_val, is_int)) {
        if (is_int) {
            return opt::ScalarExpr::MakeInt(static_cast<int64_t>(num_val));
        }
        return opt::ScalarExpr::MakeFloat(num_val);
    }

    return std::visit(
        Overloaded{
            [&](const LiteralAst& lit) -> opt::ScalarExprPtr {
                return std::visit(
                    Overloaded{
                        [](int64_t v) { return opt::ScalarExpr::MakeInt(v); },
                        [](double v) { return opt::ScalarExpr::MakeFloat(v); },
                        [](const std::string& v) { return opt::ScalarExpr::MakeString(v); },
                        [](bool v) { return opt::ScalarExpr::MakeBool(v); },
                    },
                    lit.value);
            },
            [&](const DateLiteralAst& d) -> opt::ScalarExprPtr {
                return opt::ScalarExpr::MakeInt(storage::ParseDateEpochDays(d.date_str));
            },
            [&](const IntervalLiteralAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("Standalone INTERVAL without DATE is unsupported");
            },
            [&](const ColumnRefAst& ref) -> opt::ScalarExprPtr {
                return opt::ScalarExpr::MakeCol(ResolveColumn(ref).opt_id);
            },
            [&](const UnaryExprAst& un) -> opt::ScalarExprPtr {
                if (un.op == UnaryOp::kNot) {
                    return NegateBoolExpr(BindExpr(un.child));
                }
                return opt::ScalarExpr::MakeArith(
                    opt::ArithOp::kSub, opt::ScalarExpr::MakeInt(0), BindExpr(un.child));
            },
            [&](const BinaryExprAst& bin) -> opt::ScalarExprPtr {
                auto l = BindExpr(bin.left);
                auto r = BindExpr(bin.right);
                switch (bin.op) {
                    case BinaryOp::kAdd: return opt::ScalarExpr::MakeArith(opt::ArithOp::kAdd, l, r);
                    case BinaryOp::kSub: return opt::ScalarExpr::MakeArith(opt::ArithOp::kSub, l, r);
                    case BinaryOp::kMul: return opt::ScalarExpr::MakeArith(opt::ArithOp::kMul, l, r);
                    case BinaryOp::kDiv: return opt::ScalarExpr::MakeArith(opt::ArithOp::kDiv, l, r);
                    case BinaryOp::kEq: return opt::ScalarExpr::MakeComp(opt::CompOp::kEq, l, r);
                    case BinaryOp::kNe: return opt::ScalarExpr::MakeComp(opt::CompOp::kNe, l, r);
                    case BinaryOp::kLt: return opt::ScalarExpr::MakeComp(opt::CompOp::kLt, l, r);
                    case BinaryOp::kLe: return opt::ScalarExpr::MakeComp(opt::CompOp::kLe, l, r);
                    case BinaryOp::kGt: return opt::ScalarExpr::MakeComp(opt::CompOp::kGt, l, r);
                    case BinaryOp::kGe: return opt::ScalarExpr::MakeComp(opt::CompOp::kGe, l, r);
                    case BinaryOp::kAnd: return opt::ScalarExpr::MakeAnd(l, r);
                    case BinaryOp::kOr: return opt::ScalarExpr::MakeOr(l, r);
                }
                return nullptr;
            },
            [&](const BetweenExprAst& bw) -> opt::ScalarExprPtr {
                auto x = BindExpr(bw.expr);
                auto lo = BindExpr(bw.low);
                auto hi = BindExpr(bw.high);
                if (!bw.negated) {
                    return opt::ScalarExpr::MakeAnd(
                        opt::ScalarExpr::MakeComp(opt::CompOp::kGe, x, lo),
                        opt::ScalarExpr::MakeComp(opt::CompOp::kLe, x, hi));
                }
                return opt::ScalarExpr::MakeOr(
                    opt::ScalarExpr::MakeComp(opt::CompOp::kLt, x, lo),
                    opt::ScalarExpr::MakeComp(opt::CompOp::kGt, x, hi));
            },
            [&](const InListExprAst& in) -> opt::ScalarExprPtr {
                auto x = BindExpr(in.expr);
                if (in.values.empty()) {
                    return opt::ScalarExpr::MakeBool(in.negated);
                }
                const auto cmp_op = in.negated ? opt::CompOp::kNe : opt::CompOp::kEq;
                const auto bool_op = in.negated ? opt::BoolOp::kAnd : opt::BoolOp::kOr;
                opt::ScalarExprPtr acc = opt::ScalarExpr::MakeComp(cmp_op, x, BindExpr(in.values[0]));
                for (size_t i = 1; i < in.values.size(); ++i) {
                    auto next = opt::ScalarExpr::MakeComp(cmp_op, x, BindExpr(in.values[i]));
                    acc = opt::ScalarExpr::MakeBoolOp(bool_op, acc, next);
                }
                return acc;
            },
            [&](const IsNullExprAst& isn) -> opt::ScalarExprPtr {
                return opt::ScalarExpr::MakeIsNull(BindExpr(isn.child), isn.is_not_null);
            },
            [&](const FunctionCallAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("Aggregate function not allowed in this context");
            },
        },
        expr->node);
}

BoundQuery Binder::Bind(const SelectStatement& stmt) {
    if (!stmt.joins.empty()) {
        throw std::runtime_error("Multi-table JOINs are scheduled for Milestone 7");
    }

    auto th_opt = catalog_.FindTable(stmt.from.name);
    if (!th_opt.has_value()) {
        // Case-insensitive fallback
        throw std::runtime_error("Unknown table: " + stmt.from.name);
    }
    const auto& tentry = catalog_.GetTable(*th_opt);
    table_alias_ = stmt.from.alias.value_or(stmt.from.name);

    scope_.clear();
    for (auto ch : tentry.column_handles) {
        const auto& ce = catalog_.GetColumn(ch);
        opt::ColumnId opt_cid = catalog_.ToOptColumnId(ch);
        scope_.emplace_back(ce.schema.name,
                            ColBinding{opt_cid, ce.schema.logical_type, ce.schema.PhysicalType(),
                                       table_alias_ + "." + ce.schema.name});
    }

    opt::PlanBuilder builder(catalog_.OptCatalog());
    opt::LogicalPlanNodePtr plan = builder.Scan(catalog_.ToOptTableId(*th_opt));

    if (stmt.where) {
        plan = builder.Filter(plan, BindExpr(stmt.where));
    }

    bool has_agg = !stmt.group_by.empty() || stmt.having != nullptr;
    for (const auto& item : stmt.select_list) {
        if (!item.is_star && ContainsAggregate(item.expr)) {
            has_agg = true;
            break;
        }
    }

    BoundQuery out;
    out.limit = stmt.limit;

    if (has_agg) {
        std::vector<opt::ColumnId> group_by_cols;
        std::unordered_map<std::string, opt::ColumnId> alias_to_col;

        for (const auto& gexpr : stmt.group_by) {
            const auto* cr = std::get_if<ColumnRefAst>(&gexpr->node);
            if (!cr) {
                throw std::runtime_error("GROUP BY currently supports column references only");
            }
            const auto& b = ResolveColumn(*cr);
            group_by_cols.push_back(b.opt_id);
            alias_to_col[ToLowerAscii(cr->column)] = b.opt_id;
        }

        std::vector<opt::AggExpr> agg_exprs;

        // Helper to bind post-aggregate expressions (replacing FunctionCallAst with output_col)
        std::function<opt::ScalarExprPtr(const ExprPtr&)> bind_post_agg =
            [&](const ExprPtr& e) -> opt::ScalarExprPtr {
            if (const auto* fn = std::get_if<FunctionCallAst>(&e->node)) {
                opt::AggFuncType ftype = ParseAggFunc(fn->name);
                opt::ColumnId input_col;
                if (fn->is_star) {
                    if (ftype != opt::AggFuncType::kCount) {
                        throw std::runtime_error("'*' is only valid with COUNT(*)");
                    }
                    input_col = scope_.at(0).second.opt_id;
                } else {
                    if (fn->args.size() != 1) {
                        throw std::runtime_error("Aggregate expects 1 argument");
                    }
                    if (const auto* cr = std::get_if<ColumnRefAst>(&fn->args[0]->node)) {
                        input_col = ResolveColumn(*cr).opt_id;
                    } else {
                        opt::ColumnId synth_in{next_synth_id_++};
                        out.pre_agg_exprs.push_back({synth_in, BindExpr(fn->args[0])});
                        input_col = synth_in;
                    }
                }
                opt::ColumnId out_col{next_synth_id_++};
                agg_exprs.push_back(opt::AggExpr{ftype, input_col, out_col});
                return opt::ScalarExpr::MakeCol(out_col);
            }
            if (const auto* cr = std::get_if<ColumnRefAst>(&e->node)) {
                auto it = alias_to_col.find(ToLowerAscii(cr->column));
                if (it != alias_to_col.end()) {
                    return opt::ScalarExpr::MakeCol(it->second);
                }
                return opt::ScalarExpr::MakeCol(ResolveColumn(*cr).opt_id);
            }
            if (const auto* bin = std::get_if<BinaryExprAst>(&e->node)) {
                auto l = bind_post_agg(bin->left);
                auto r = bind_post_agg(bin->right);
                switch (bin->op) {
                    case BinaryOp::kAdd: return opt::ScalarExpr::MakeArith(opt::ArithOp::kAdd, l, r);
                    case BinaryOp::kSub: return opt::ScalarExpr::MakeArith(opt::ArithOp::kSub, l, r);
                    case BinaryOp::kMul: return opt::ScalarExpr::MakeArith(opt::ArithOp::kMul, l, r);
                    case BinaryOp::kDiv: return opt::ScalarExpr::MakeArith(opt::ArithOp::kDiv, l, r);
                    case BinaryOp::kEq: return opt::ScalarExpr::MakeComp(opt::CompOp::kEq, l, r);
                    case BinaryOp::kNe: return opt::ScalarExpr::MakeComp(opt::CompOp::kNe, l, r);
                    case BinaryOp::kLt: return opt::ScalarExpr::MakeComp(opt::CompOp::kLt, l, r);
                    case BinaryOp::kLe: return opt::ScalarExpr::MakeComp(opt::CompOp::kLe, l, r);
                    case BinaryOp::kGt: return opt::ScalarExpr::MakeComp(opt::CompOp::kGt, l, r);
                    case BinaryOp::kGe: return opt::ScalarExpr::MakeComp(opt::CompOp::kGe, l, r);
                    case BinaryOp::kAnd: return opt::ScalarExpr::MakeAnd(l, r);
                    case BinaryOp::kOr: return opt::ScalarExpr::MakeOr(l, r);
                }
            }
            return BindExpr(e);
        };

        for (const auto& item : stmt.select_list) {
            if (item.is_star) {
                throw std::runtime_error("SELECT * not supported with GROUP BY / aggregates");
            }
            auto bound_item = bind_post_agg(item.expr);
            std::string out_name = item.alias.value_or(InferExprName(item.expr));
            out.output_names.push_back(out_name);

            opt::ColumnId item_cid{next_synth_id_++};
            if (const auto* col_ref = std::get_if<opt::ColumnRefExpr>(&bound_item->node)) {
                item_cid = col_ref->column_id;
            }
            if (item.alias.has_value()) {
                alias_to_col[ToLowerAscii(*item.alias)] = item_cid;
            }
            out.post_project_exprs.push_back(bound_item);
            out.post_project_col_ids.push_back(item_cid);
        }

        if (stmt.having) {
            out.having_pred = bind_post_agg(stmt.having);
        }

        plan = builder.Aggregate(plan, group_by_cols, std::move(agg_exprs));

        for (const auto& ob : stmt.order_by) {
            auto ob_expr = bind_post_agg(ob.expr);
            const auto* cr = std::get_if<opt::ColumnRefExpr>(&ob_expr->node);
            if (!cr) {
                throw std::runtime_error("ORDER BY requires a column or alias reference");
            }
            out.required_props.sort_order.push_back(opt::SortSpec{
                cr->column_id,
                ob.ascending ? opt::SortDirection::kAsc : opt::SortDirection::kDesc});
        }
    } else {
        // Non-aggregate query
        std::vector<opt::ColumnId> needed_proj;
        bool need_post_exprs = false;
        std::unordered_map<std::string, opt::ColumnId> alias_to_col;

        for (const auto& item : stmt.select_list) {
            if (item.is_star) {
                for (const auto& [name, b] : scope_) {
                    needed_proj.push_back(b.opt_id);
                    out.output_names.push_back(name);
                    out.post_project_exprs.push_back(opt::ScalarExpr::MakeCol(b.opt_id));
                    out.post_project_col_ids.push_back(b.opt_id);
                }
            } else {
                auto bound = BindExpr(item.expr);
                std::string out_name = item.alias.value_or(InferExprName(item.expr));
                out.output_names.push_back(out_name);
                if (const auto* cr = std::get_if<opt::ColumnRefExpr>(&bound->node)) {
                    needed_proj.push_back(cr->column_id);
                    out.post_project_exprs.push_back(bound);
                    out.post_project_col_ids.push_back(cr->column_id);
                    if (item.alias.has_value()) {
                        alias_to_col[ToLowerAscii(*item.alias)] = cr->column_id;
                    }
                } else {
                    need_post_exprs = true;
                    opt::ColumnId synth{next_synth_id_++};
                    out.post_project_exprs.push_back(bound);
                    out.post_project_col_ids.push_back(synth);
                }
            }
        }

        if (!need_post_exprs) {
            out.post_project_exprs.clear();
            out.post_project_col_ids.clear();
            plan = builder.Project(plan, std::move(needed_proj));
        }

        for (const auto& ob : stmt.order_by) {
            opt::ColumnId ob_cid;
            if (const auto* cr = std::get_if<ColumnRefAst>(&ob.expr->node)) {
                auto it = alias_to_col.find(ToLowerAscii(cr->column));
                ob_cid = (it != alias_to_col.end()) ? it->second : ResolveColumn(*cr).opt_id;
            } else {
                throw std::runtime_error("ORDER BY requires a column or alias reference");
            }
            out.required_props.sort_order.push_back(opt::SortSpec{
                ob_cid, ob.ascending ? opt::SortDirection::kAsc : opt::SortDirection::kDesc});
        }
    }

    out.logical_plan = std::move(plan);
    return out;
}

}  // namespace vec::sql
