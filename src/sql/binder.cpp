#include "vec/sql/binder.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/expr/expr_evaluator.hpp"
#include "vec/expr/like_ops.hpp"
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
            [](const LikeExprAst& e) { return ContainsAggregate(e.expr); },
            [](const CaseExprAst& e) {
                for (const auto& b : e.branches) {
                    if (ContainsAggregate(b.when_cond) || ContainsAggregate(b.then_expr)) {
                        return true;
                    }
                }
                return ContainsAggregate(e.else_expr);
            },
            [](const ExtractExprAst& e) { return ContainsAggregate(e.child); },
            [](const InSubqueryExprAst& e) { return ContainsAggregate(e.expr); },
        },
        expr->node);
}

ExprPtr SubstituteAliases(const ExprPtr& expr,
                          const std::unordered_map<std::string, ExprPtr>& alias_map) {
    if (!expr) return nullptr;
    return std::visit(
        Overloaded{
            [&](const ColumnRefAst& cr) -> ExprPtr {
                if (!cr.table.has_value()) {
                    auto it = alias_map.find(ToLowerAscii(cr.column));
                    if (it != alias_map.end()) return it->second;
                }
                return expr;
            },
            [&](const UnaryExprAst& u) -> ExprPtr {
                return std::make_shared<Expr>(
                    Expr{UnaryExprAst{u.op, SubstituteAliases(u.child, alias_map)}});
            },
            [&](const BinaryExprAst& b) -> ExprPtr {
                return std::make_shared<Expr>(Expr{BinaryExprAst{
                    b.op, SubstituteAliases(b.left, alias_map),
                    SubstituteAliases(b.right, alias_map)}});
            },
            [&](const BetweenExprAst& bw) -> ExprPtr {
                return std::make_shared<Expr>(Expr{BetweenExprAst{
                    SubstituteAliases(bw.expr, alias_map), SubstituteAliases(bw.low, alias_map),
                    SubstituteAliases(bw.high, alias_map), bw.negated}});
            },
            [&](const InListExprAst& in) -> ExprPtr {
                std::vector<ExprPtr> vals;
                for (const auto& v : in.values) vals.push_back(SubstituteAliases(v, alias_map));
                return std::make_shared<Expr>(Expr{InListExprAst{
                    SubstituteAliases(in.expr, alias_map), std::move(vals), in.negated}});
            },
            [&](const IsNullExprAst& isn) -> ExprPtr {
                return std::make_shared<Expr>(
                    Expr{IsNullExprAst{SubstituteAliases(isn.child, alias_map), isn.is_not_null}});
            },
            [&](const FunctionCallAst& fn) -> ExprPtr {
                FunctionCallAst out_fn{fn.name, {}, fn.is_star};
                for (const auto& a : fn.args) out_fn.args.push_back(SubstituteAliases(a, alias_map));
                return std::make_shared<Expr>(Expr{std::move(out_fn)});
            },
            [&](const LikeExprAst& lk) -> ExprPtr {
                return std::make_shared<Expr>(Expr{LikeExprAst{
                    SubstituteAliases(lk.expr, alias_map), lk.pattern, lk.negated}});
            },
            [&](const CaseExprAst& ce) -> ExprPtr {
                CaseExprAst out_ce;
                for (const auto& b : ce.branches) {
                    out_ce.branches.push_back({SubstituteAliases(b.when_cond, alias_map),
                                               SubstituteAliases(b.then_expr, alias_map)});
                }
                out_ce.else_expr = SubstituteAliases(ce.else_expr, alias_map);
                return std::make_shared<Expr>(Expr{std::move(out_ce)});
            },
            [&](const ExtractExprAst& ex) -> ExprPtr {
                return std::make_shared<Expr>(
                    Expr{ExtractExprAst{ex.unit, SubstituteAliases(ex.child, alias_map)}});
            },
            [&](const auto&) -> ExprPtr { return expr; },
        },
        expr->node);
}

SelectStatement FlattenDerivedFrom(const SelectStatement& outer) {
    if (!outer.from.subquery) {
        return outer;
    }
    const SelectStatement& inner = *outer.from.subquery;
    if (!inner.group_by.empty() || inner.having || inner.limit.has_value()) {
        throw std::runtime_error("Derived table with GROUP BY / HAVING / LIMIT is unsupported");
    }

    std::unordered_map<std::string, ExprPtr> alias_map;
    for (const auto& item : inner.select_list) {
        if (item.is_star) continue;
        std::string name;
        if (item.alias.has_value()) {
            name = *item.alias;
        } else if (const auto* cr = std::get_if<ColumnRefAst>(&item.expr->node)) {
            name = cr->column;
        }
        if (!name.empty()) {
            alias_map[ToLowerAscii(name)] = item.expr;
        }
    }

    SelectStatement flat;
    flat.from = inner.from;
    flat.joins = inner.joins;
    if (!outer.joins.empty()) {
        flat.joins.insert(flat.joins.end(), outer.joins.begin(), outer.joins.end());
    }

    for (const auto& item : outer.select_list) {
        if (item.is_star) {
            flat.select_list.push_back(item);
        } else {
            flat.select_list.push_back(
                SelectItem{SubstituteAliases(item.expr, alias_map), item.alias, false});
        }
    }

    ExprPtr outer_where = outer.where ? SubstituteAliases(outer.where, alias_map) : nullptr;
    if (inner.where && outer_where) {
        flat.where = std::make_shared<Expr>(
            Expr{BinaryExprAst{BinaryOp::kAnd, inner.where, outer_where}});
    } else {
        flat.where = inner.where ? inner.where : outer_where;
    }

    for (const auto& g : outer.group_by) {
        flat.group_by.push_back(SubstituteAliases(g, alias_map));
    }
    flat.having = outer.having ? SubstituteAliases(outer.having, alias_map) : nullptr;
    for (const auto& ob : outer.order_by) {
        flat.order_by.push_back(
            OrderByItem{SubstituteAliases(ob.expr, alias_map), ob.ascending});
    }
    flat.limit = outer.limit;
    return flat;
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
        case IntervalUnit::kDay: return base_days + sign * iv.count;
        case IntervalUnit::kMonth: return AddMonthsEpochDays(base_days, sign * iv.count);
        case IntervalUnit::kYear: return AddMonthsEpochDays(base_days, sign * iv.count * 12);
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

void SplitAndConjuncts(const opt::ScalarExprPtr& expr, std::vector<opt::ScalarExprPtr>& out) {
    if (!expr) return;
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&expr->node)) {
        if (b->op == opt::BoolOp::kAnd) {
            SplitAndConjuncts(b->left, out);
            SplitAndConjuncts(b->right, out);
            return;
        }
    }
    out.push_back(expr);
}

void SplitOrDisjuncts(const opt::ScalarExprPtr& expr, std::vector<opt::ScalarExprPtr>& out) {
    if (!expr) return;
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&expr->node)) {
        if (b->op == opt::BoolOp::kOr) {
            SplitOrDisjuncts(b->left, out);
            SplitOrDisjuncts(b->right, out);
            return;
        }
    }
    out.push_back(expr);
}

/// Factors out any common equi-join condition `colA = colB` that appears in EVERY OR branch
/// (e.g., TPC-H Q19's `(p_partkey = l_partkey AND ...) OR (p_partkey = l_partkey AND ...) ...`).
void ExtractCommonJoinFactorsFromOr(const opt::ScalarExprPtr& or_expr,
                                    std::vector<opt::ScalarExprPtr>& out_factors) {
    std::vector<opt::ScalarExprPtr> branches;
    SplitOrDisjuncts(or_expr, branches);
    if (branches.size() < 2) return;

    std::vector<opt::ScalarExprPtr> first_conjs;
    SplitAndConjuncts(branches[0], first_conjs);
    for (const auto& cand : first_conjs) {
        const auto* cmp = std::get_if<opt::ComparisonExpr>(&cand->node);
        if (!cmp || cmp->op != opt::CompOp::kEq) continue;
        if (!std::holds_alternative<opt::ColumnRefExpr>(cmp->left->node) ||
            !std::holds_alternative<opt::ColumnRefExpr>(cmp->right->node)) {
            continue;
        }
        bool in_all = true;
        for (size_t i = 1; i < branches.size(); ++i) {
            std::vector<opt::ScalarExprPtr> b_conjs;
            SplitAndConjuncts(branches[i], b_conjs);
            bool found = false;
            for (const auto& bc : b_conjs) {
                if (opt::ScalarExprEqual(cand, bc)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                in_all = false;
                break;
            }
        }
        if (in_all) {
            out_factors.push_back(cand);
        }
    }
}

opt::ScalarExprPtr JoinConjuncts(const std::vector<opt::ScalarExprPtr>& exprs) {
    if (exprs.empty()) return nullptr;
    opt::ScalarExprPtr acc = exprs[0];
    for (size_t i = 1; i < exprs.size(); ++i) {
        acc = opt::ScalarExpr::MakeAnd(acc, exprs[i]);
    }
    return acc;
}

}  // namespace

const Binder::ColBinding& Binder::ResolveColumn(const ColumnRefAst& ref) const {
    const std::string target_col = ToLowerAscii(ref.column);
    const std::optional<std::string> target_tbl =
        ref.table.has_value() ? std::optional<std::string>(ToLowerAscii(*ref.table))
                              : std::nullopt;

    const ColBinding* match = nullptr;
    for (const auto& b : scope_) {
        if (ToLowerAscii(b.col_name) != target_col) continue;
        if (target_tbl.has_value() && ToLowerAscii(b.table_alias) != *target_tbl) continue;
        if (match != nullptr) {
            throw std::runtime_error("Ambiguous column reference: " + ref.column);
        }
        match = &b;
    }
    if (!match) {
        throw std::runtime_error("Unknown column: " + ref.column);
    }
    return *match;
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

    int64_t date_days = 0;
    if (TryEvalConstDate(expr, date_days)) {
        return opt::ScalarExpr::MakeInt(date_days);
    }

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
            [&](const LikeExprAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("LIKE must be handled in WHERE or CASE WHEN");
            },
            [&](const CaseExprAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("CASE must be handled inside aggregates or SELECT");
            },
            [&](const ExtractExprAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("EXTRACT must be handled in SELECT / GROUP BY / aggregates");
            },
            [&](const InSubqueryExprAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("IN (SELECT ...) must be handled in top-level WHERE");
            },
        },
        expr->node);
}

BoundQuery Binder::Bind(const SelectStatement& raw_stmt) {
    SelectStatement stmt = FlattenDerivedFrom(raw_stmt);
    scope_.clear();

    auto register_table_scope = [&](const TableRef& ref) -> std::pair<opt::TableId, std::vector<opt::ColumnId>> {
        auto th_opt = catalog_.FindTable(ref.name);
        if (!th_opt.has_value()) {
            throw std::runtime_error("Unknown table: " + ref.name);
        }
        const auto& tentry = catalog_.GetTable(*th_opt);
        std::string alias = ref.alias.value_or(ref.name);
        std::vector<opt::ColumnId> tcols;
        for (auto ch : tentry.column_handles) {
            const auto& ce = catalog_.GetColumn(ch);
            opt::ColumnId opt_cid = catalog_.ToOptColumnId(ch);
            scope_.push_back(ColBinding{opt_cid, ce.schema.logical_type, ce.schema.PhysicalType(),
                                        alias, ce.schema.name, alias + "." + ce.schema.name});
            tcols.push_back(opt_cid);
        }
        return {catalog_.ToOptTableId(*th_opt), std::move(tcols)};
    };

    opt::PlanBuilder builder(catalog_.OptCatalog());
    auto [first_tid, first_cols] = register_table_scope(stmt.from);
    opt::LogicalPlanNodePtr plan = builder.Scan(first_tid);

    std::unordered_set<opt::ColumnId> bound_cols(first_cols.begin(), first_cols.end());

    std::vector<std::pair<opt::TableId, std::vector<opt::ColumnId>>> join_tables;
    for (const auto& jc : stmt.joins) {
        join_tables.push_back(register_table_scope(jc.right));
    }

    BoundQuery out;
    out.limit = stmt.limit;

    // Extract LIKE and IN (SELECT ...) conjuncts from WHERE before calling BindExpr
    std::vector<ExprPtr> ast_where_conjs;
    if (stmt.where) {
        std::function<void(const ExprPtr&)> split_ast_and = [&](const ExprPtr& e) {
            if (!e) return;
            if (const auto* b = std::get_if<BinaryExprAst>(&e->node)) {
                if (b->op == BinaryOp::kAnd) {
                    split_ast_and(b->left);
                    split_ast_and(b->right);
                    return;
                }
            }
            ast_where_conjs.push_back(e);
        };
        split_ast_and(stmt.where);
    }

    std::vector<opt::ScalarExprPtr> remaining_where;
    for (const auto& wc : ast_where_conjs) {
        if (const auto* lk = std::get_if<LikeExprAst>(&wc->node)) {
            const auto* cr = std::get_if<ColumnRefAst>(&lk->expr->node);
            if (!cr) throw std::runtime_error("LIKE requires column reference");
            opt::ColumnId cid = ResolveColumn(*cr).opt_id;
            auto compiled_pat = expr::CompiledLikePattern::Compile(lk->pattern);
            bool negated = lk->negated;
            exec::PostJoinFilter pjf;
            pjf.referenced_cols = {cid};
            pjf.fn = [cid, compiled_pat, negated](
                         const std::vector<opt::ColumnId>& cols,
                         const std::vector<vector::DataType>&,
                         const vector::DataChunk& in, vector::SelectionVector& out_sel) -> size_t {
                size_t col_idx = 0;
                for (size_t i = 0; i < cols.size(); ++i) {
                    if (cols[i] == cid) {
                        col_idx = i;
                        break;
                    }
                }
                return expr::FilterLikeColumn(in.Column(col_idx), in.Size(), compiled_pat, negated,
                                              out_sel);
            };
            out.post_join_filters.push_back(std::move(pjf));
            continue;
        }

        if (const auto* in_sub = std::get_if<InSubqueryExprAst>(&wc->node)) {
            const auto* cr = std::get_if<ColumnRefAst>(&in_sub->expr->node);
            if (!cr) throw std::runtime_error("IN (SELECT ...) requires column reference");
            const auto& col_b = ResolveColumn(*cr);
            opt::ColumnId cid = col_b.opt_id;
            bool negated = in_sub->negated;

            // Execute uncorrelated subquery
            Binder sub_binder(catalog_);
            auto sub_bound = sub_binder.Bind(*in_sub->subquery);
            opt::Optimizer sub_opt(catalog_.OptCatalog());
            auto sub_opt_res = sub_opt.Optimize(sub_bound.logical_plan, sub_bound.required_props);
            exec::LoweringHooks sub_hooks;
            for (const auto& pa : sub_bound.pre_agg_exprs) {
                sub_hooks.pre_agg_exprs.push_back(
                    {pa.col_id, pa.expr, pa.custom_eval, pa.referenced_cols, pa.custom_type});
            }
            sub_hooks.post_join_filters = sub_bound.post_join_filters;
            sub_hooks.having_pred = sub_bound.having_pred;
            sub_hooks.post_project_exprs = sub_bound.post_project_exprs;
            sub_hooks.post_project_col_ids = sub_bound.post_project_col_ids;
            auto sub_qr = exec::ExecutePlan(catalog_, sub_opt_res.best_plan, sub_bound.limit,
                                            sub_hooks, 1);

            auto int_set = std::make_shared<std::unordered_set<int64_t>>();
            auto str_set = std::make_shared<std::unordered_set<std::string>>();
            for (size_t r = 0; r < sub_qr.TotalRows(); ++r) {
                auto v = sub_qr.GetValue(r, 0);
                if (std::holds_alternative<int64_t>(v)) {
                    int_set->insert(std::get<int64_t>(v));
                } else if (std::holds_alternative<vector::StringView>(v)) {
                    str_set->insert(std::get<vector::StringView>(v).ToString());
                }
            }

            exec::PostJoinFilter pjf;
            pjf.referenced_cols = {cid};
            pjf.fn = [cid, int_set, str_set, negated](
                         const std::vector<opt::ColumnId>& cols,
                         const std::vector<vector::DataType>& types,
                         const vector::DataChunk& in, vector::SelectionVector& out_sel) -> size_t {
                size_t col_idx = 0;
                for (size_t i = 0; i < cols.size(); ++i) {
                    if (cols[i] == cid) {
                        col_idx = i;
                        break;
                    }
                }
                uint16_t* dst = out_sel.MutableData();
                size_t matched = 0;
                const auto& col = in.Column(col_idx);
                if (types[col_idx] == vector::DataType::kInt64) {
                    const int64_t* vals = col.Data<int64_t>();
                    for (size_t r = 0; r < in.Size(); ++r) {
                        if (!col.IsValid(r)) continue;
                        bool hit = int_set->contains(vals[r]);
                        if (negated) hit = !hit;
                        if (hit) dst[matched++] = static_cast<uint16_t>(r);
                    }
                } else {
                    const auto* vals = col.Data<vector::StringView>();
                    for (size_t r = 0; r < in.Size(); ++r) {
                        if (!col.IsValid(r)) continue;
                        bool hit = str_set->contains(vals[r].ToString());
                        if (negated) hit = !hit;
                        if (hit) dst[matched++] = static_cast<uint16_t>(r);
                    }
                }
                out_sel.SetCount(matched);
                return matched;
            };
            out.post_join_filters.push_back(std::move(pjf));
            continue;
        }

        auto bound_wc = BindExpr(wc);
        SplitAndConjuncts(bound_wc, remaining_where);
        // Extract common join-key factors from OR predicates (e.g., TPC-H Q19)
        if (!stmt.joins.empty()) {
            ExtractCommonJoinFactorsFromOr(bound_wc, remaining_where);
        }
    }

    for (size_t i = 0; i < stmt.joins.size(); ++i) {
        const auto& jc = stmt.joins[i];
        const auto& [rtid, rcols] = join_tables[i];
        std::unordered_set<opt::ColumnId> rcol_set(rcols.begin(), rcols.end());
        auto right_scan = builder.Scan(rtid);

        opt::ScalarExprPtr join_cond;
        if (jc.condition) {
            join_cond = BindExpr(jc.condition);
        } else {
            std::vector<opt::ScalarExprPtr> extracted;
            std::vector<opt::ScalarExprPtr> kept;
            for (const auto& w : remaining_where) {
                std::set<opt::ColumnId> wcols;
                w->CollectColumns(wcols);
                bool touches_left = false;
                bool touches_right = false;
                bool all_known = true;
                for (opt::ColumnId c : wcols) {
                    if (bound_cols.contains(c)) {
                        touches_left = true;
                    } else if (rcol_set.contains(c)) {
                        touches_right = true;
                    } else {
                        all_known = false;
                    }
                }
                if (all_known && touches_left && touches_right) {
                    extracted.push_back(w);
                } else {
                    kept.push_back(w);
                }
            }
            remaining_where = std::move(kept);
            join_cond = JoinConjuncts(extracted);
        }

        plan = builder.Join(plan, right_scan, join_cond,
                            jc.is_left ? opt::JoinType::kLeft : opt::JoinType::kInner);
        bound_cols.insert(rcols.begin(), rcols.end());
    }

    if (!remaining_where.empty()) {
        plan = builder.Filter(plan, JoinConjuncts(remaining_where));
    }

    bool has_agg = !stmt.group_by.empty() || stmt.having != nullptr;
    for (const auto& item : stmt.select_list) {
        if (!item.is_star && ContainsAggregate(item.expr)) {
            has_agg = true;
            break;
        }
    }

    // Helper for EXTRACT(YEAR/MONTH/DAY FROM col)
    auto bind_extract_pre_agg = [&](const ExtractExprAst& ex) -> ComputedCol {
        const auto* cr = std::get_if<ColumnRefAst>(&ex.child->node);
        if (!cr) throw std::runtime_error("EXTRACT requires column reference");
        opt::ColumnId date_col = ResolveColumn(*cr).opt_id;
        IntervalUnit unit = ex.unit;
        opt::ColumnId synth_id{next_synth_id_++};
        ComputedCol cc;
        cc.col_id = synth_id;
        cc.referenced_cols = {date_col};
        cc.custom_type = vector::DataType::kInt64;
        cc.custom_eval = [date_col, unit](const std::vector<opt::ColumnId>& cols,
                                          const std::vector<vector::DataType>&,
                                          const vector::DataChunk& in,
                                          vector::ColumnVector& out_vec) {
            size_t col_idx = 0;
            for (size_t i = 0; i < cols.size(); ++i) {
                if (cols[i] == date_col) {
                    col_idx = i;
                    break;
                }
            }
            out_vec.Reset();
            const int64_t* days = in.Column(col_idx).Data<int64_t>();
            int64_t* dst = out_vec.MutableData<int64_t>();
            for (size_t r = 0; r < in.Size(); ++r) {
                if (!in.Column(col_idx).IsValid(r)) {
                    out_vec.Validity().SetInvalid(r);
                    continue;
                }
                int64_t y = 0;
                unsigned m = 0;
                unsigned d = 0;
                storage::CivilFromDays(days[r], y, m, d);
                if (unit == IntervalUnit::kYear) {
                    dst[r] = y;
                } else if (unit == IntervalUnit::kMonth) {
                    dst[r] = static_cast<int64_t>(m);
                } else {
                    dst[r] = static_cast<int64_t>(d);
                }
            }
        };
        return cc;
    };

    // Generalized CASE WHEN ... THEN ... ELSE ... END evaluator
    auto bind_case_pre_agg = [&](const CaseExprAst& ce) -> ComputedCol {
        struct CompiledBranch {
            bool is_like{false};
            opt::ColumnId like_col;
            expr::CompiledLikePattern like_pat;
            bool like_negated{false};
            opt::ScalarExprPtr when_expr;
            opt::ScalarExprPtr then_expr;
        };
        std::vector<CompiledBranch> branches;
        std::set<opt::ColumnId> ref_set;

        for (const auto& b : ce.branches) {
            CompiledBranch cb;
            if (const auto* lk = std::get_if<LikeExprAst>(&b.when_cond->node)) {
                const auto* cr = std::get_if<ColumnRefAst>(&lk->expr->node);
                if (!cr) throw std::runtime_error("LIKE requires column reference");
                cb.is_like = true;
                cb.like_col = ResolveColumn(*cr).opt_id;
                cb.like_pat = expr::CompiledLikePattern::Compile(lk->pattern);
                cb.like_negated = lk->negated;
                ref_set.insert(cb.like_col);
            } else {
                cb.is_like = false;
                cb.when_expr = BindExpr(b.when_cond);
                cb.when_expr->CollectColumns(ref_set);
            }
            cb.then_expr = BindExpr(b.then_expr);
            cb.then_expr->CollectColumns(ref_set);
            branches.push_back(std::move(cb));
        }

        opt::ScalarExprPtr else_expr = BindExpr(ce.else_expr);
        else_expr->CollectColumns(ref_set);

        opt::ColumnId synth_id{next_synth_id_++};
        ComputedCol cc;
        cc.col_id = synth_id;
        cc.referenced_cols.assign(ref_set.begin(), ref_set.end());
        cc.custom_type = vector::DataType::kFloat64;
        cc.custom_eval = [branches, else_expr](const std::vector<opt::ColumnId>& cols,
                                               const std::vector<vector::DataType>& types,
                                               const vector::DataChunk& in,
                                               vector::ColumnVector& out_vec) {
            const size_t n = in.Size();
            out_vec.Reset();
            double* dst = out_vec.MutableData<double>();

            // Evaluate else_expr into else_vec
            expr::ExprEvaluator else_eval(expr::CompiledExpr::Compile(else_expr, cols, types));
            vector::ColumnVector else_vec(else_expr ? expr::CompiledExpr::Compile(else_expr, cols, types).ResultType()
                                                    : vector::DataType::kFloat64,
                                          in.Capacity());
            else_eval.Evaluate(in, else_vec);
            for (size_t r = 0; r < n; ++r) {
                if (!else_vec.IsValid(r)) {
                    out_vec.Validity().SetInvalid(r);
                } else if (else_vec.Type() == vector::DataType::kInt64) {
                    dst[r] = static_cast<double>(else_vec.Data<int64_t>()[r]);
                } else {
                    dst[r] = else_vec.Data<double>()[r];
                }
            }

            // Apply branches in reverse order so first matching branch wins
            std::vector<bool> matched_row(n, false);
            for (const auto& br : branches) {
                vector::SelectionVector sel(in.Capacity());
                size_t mcnt = 0;
                if (br.is_like) {
                    size_t str_idx = 0;
                    for (size_t i = 0; i < cols.size(); ++i) {
                        if (cols[i] == br.like_col) {
                            str_idx = i;
                            break;
                        }
                    }
                    mcnt = expr::FilterLikeColumn(in.Column(str_idx), n, br.like_pat,
                                                  br.like_negated, sel);
                } else {
                    expr::ExprEvaluator weval(
                        expr::CompiledExpr::Compile(br.when_expr, cols, types));
                    mcnt = weval.EvaluateFilter(in, sel);
                }

                auto compiled_then = expr::CompiledExpr::Compile(br.then_expr, cols, types);
                expr::ExprEvaluator teval(compiled_then);
                vector::ColumnVector then_vec(compiled_then.ResultType(), in.Capacity());
                teval.Evaluate(in, then_vec);

                for (size_t k = 0; k < mcnt; ++k) {
                    const uint16_t r = sel[k];
                    if (matched_row[r]) continue;
                    matched_row[r] = true;
                    if (!then_vec.IsValid(r)) {
                        out_vec.Validity().SetInvalid(r);
                    } else {
                        out_vec.Validity().SetValid(r, true);
                        dst[r] = (then_vec.Type() == vector::DataType::kInt64)
                                     ? static_cast<double>(then_vec.Data<int64_t>()[r])
                                     : then_vec.Data<double>()[r];
                    }
                }
            }
        };
        return cc;
    };

    if (has_agg) {
        std::vector<opt::ColumnId> group_by_cols;
        std::unordered_map<std::string, opt::ColumnId> alias_to_col;
        bool has_computed_group_by = false;

        for (const auto& gexpr : stmt.group_by) {
            if (const auto* cr = std::get_if<ColumnRefAst>(&gexpr->node)) {
                const auto& b = ResolveColumn(*cr);
                group_by_cols.push_back(b.opt_id);
                alias_to_col[ToLowerAscii(cr->column)] = b.opt_id;
            } else if (const auto* ex = std::get_if<ExtractExprAst>(&gexpr->node)) {
                has_computed_group_by = true;
                auto cc = bind_extract_pre_agg(*ex);
                group_by_cols.push_back(cc.col_id);
                out.pre_agg_exprs.push_back(std::move(cc));
            } else {
                throw std::runtime_error("GROUP BY supports column references or EXTRACT(...)");
            }
        }

        std::vector<opt::AggExpr> agg_exprs;

        std::function<opt::ScalarExprPtr(const ExprPtr&)> bind_post_agg =
            [&](const ExprPtr& e) -> opt::ScalarExprPtr {
            if (const auto* fn = std::get_if<FunctionCallAst>(&e->node)) {
                opt::AggFuncType ftype = ParseAggFunc(fn->name);
                opt::ColumnId input_col;
                if (fn->is_star) {
                    if (ftype != opt::AggFuncType::kCount) {
                        throw std::runtime_error("'*' is only valid with COUNT(*)");
                    }
                    input_col = scope_.at(0).opt_id;
                } else {
                    if (fn->args.size() != 1) {
                        throw std::runtime_error("Aggregate expects 1 argument");
                    }
                    if (const auto* cr = std::get_if<ColumnRefAst>(&fn->args[0]->node)) {
                        input_col = ResolveColumn(*cr).opt_id;
                    } else if (const auto* ce = std::get_if<CaseExprAst>(&fn->args[0]->node)) {
                        auto cc = bind_case_pre_agg(*ce);
                        input_col = cc.col_id;
                        out.pre_agg_exprs.push_back(std::move(cc));
                    } else if (const auto* ex = std::get_if<ExtractExprAst>(&fn->args[0]->node)) {
                        auto cc = bind_extract_pre_agg(*ex);
                        input_col = cc.col_id;
                        out.pre_agg_exprs.push_back(std::move(cc));
                    } else {
                        opt::ColumnId synth_in{next_synth_id_++};
                        out.pre_agg_exprs.push_back(
                            ComputedCol{synth_in, BindExpr(fn->args[0]), nullptr, {},
                                        vector::DataType::kFloat64});
                        input_col = synth_in;
                    }
                }
                opt::ColumnId out_col{next_synth_id_++};
                agg_exprs.push_back(opt::AggExpr{ftype, input_col, out_col});
                return opt::ScalarExpr::MakeCol(out_col);
            }
            if (const auto* ex = std::get_if<ExtractExprAst>(&e->node)) {
                // Match against pre_agg EXTRACT if present in GROUP BY
                for (const auto& pa : out.pre_agg_exprs) {
                    if (pa.custom_type == vector::DataType::kInt64 && !pa.referenced_cols.empty()) {
                        if (const auto* cr = std::get_if<ColumnRefAst>(&ex->child->node)) {
                            if (pa.referenced_cols[0] == ResolveColumn(*cr).opt_id) {
                                return opt::ScalarExpr::MakeCol(pa.col_id);
                            }
                        }
                    }
                }
                auto cc = bind_extract_pre_agg(*ex);
                opt::ColumnId cid = cc.col_id;
                out.pre_agg_exprs.push_back(std::move(cc));
                return opt::ScalarExpr::MakeCol(cid);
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

        if (has_computed_group_by) {
            exec::FallbackAggregate fa;
            fa.group_by_cols = std::move(group_by_cols);
            fa.agg_exprs = std::move(agg_exprs);
            for (const auto& ob : stmt.order_by) {
                auto ob_expr = bind_post_agg(ob.expr);
                const auto* cr = std::get_if<opt::ColumnRefExpr>(&ob_expr->node);
                if (!cr) {
                    throw std::runtime_error("ORDER BY requires a column or alias reference");
                }
                fa.sort_keys.push_back(opt::SortKey{cr->column_id, ob.ascending});
            }
            out.fallback_agg = std::move(fa);
        } else {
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
        }
    } else {
        std::vector<opt::ColumnId> needed_proj;
        bool need_post_exprs = false;
        std::unordered_map<std::string, opt::ColumnId> alias_to_col;

        for (const auto& item : stmt.select_list) {
            if (item.is_star) {
                for (const auto& b : scope_) {
                    needed_proj.push_back(b.opt_id);
                    out.output_names.push_back(b.col_name);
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
