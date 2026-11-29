#include "vec/sql/binder.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "opt/ir/plan_builder.hpp"
#include "vec/expr/expr_evaluator.hpp"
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
                return ContainsAggregate(e.when_cond) || ContainsAggregate(e.then_expr) ||
                       ContainsAggregate(e.else_expr);
            },
        },
        expr->node);
}

bool ContainsCaseOrLike(const ExprPtr& expr) {
    if (!expr) return false;
    return std::visit(
        Overloaded{
            [](const LiteralAst&) { return false; },
            [](const DateLiteralAst&) { return false; },
            [](const IntervalLiteralAst&) { return false; },
            [](const ColumnRefAst&) { return false; },
            [](const UnaryExprAst& e) { return ContainsCaseOrLike(e.child); },
            [](const BinaryExprAst& e) {
                return ContainsCaseOrLike(e.left) || ContainsCaseOrLike(e.right);
            },
            [](const BetweenExprAst& e) {
                return ContainsCaseOrLike(e.expr) || ContainsCaseOrLike(e.low) ||
                       ContainsCaseOrLike(e.high);
            },
            [](const InListExprAst& e) {
                if (ContainsCaseOrLike(e.expr)) return true;
                for (const auto& v : e.values) {
                    if (ContainsCaseOrLike(v)) return true;
                }
                return false;
            },
            [](const IsNullExprAst& e) { return ContainsCaseOrLike(e.child); },
            [](const FunctionCallAst&) { return false; },
            [](const LikeExprAst&) { return true; },
            [](const CaseExprAst&) { return true; },
        },
        expr->node);
}

bool MatchLikePattern(std::string_view text, std::string_view pattern) {
    size_t ti = 0, pi = 0;
    size_t star_p = std::string_view::npos, star_t = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() && (pattern[pi] == '_' || pattern[pi] == text[ti])) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '%') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%') ++pi;
    return pi == pattern.size();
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
                throw std::runtime_error("LIKE is currently supported inside CASE WHEN");
            },
            [&](const CaseExprAst&) -> opt::ScalarExprPtr {
                throw std::runtime_error("CASE is currently supported inside aggregates");
            },
        },
        expr->node);
}

BoundQuery Binder::Bind(const SelectStatement& stmt) {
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

    // Register all joined table scopes first so WHERE can be bound if comma-joins exist
    std::vector<std::pair<opt::TableId, std::vector<opt::ColumnId>>> join_tables;
    for (const auto& jc : stmt.joins) {
        join_tables.push_back(register_table_scope(jc.right));
    }

    std::vector<opt::ScalarExprPtr> remaining_where;
    if (stmt.where) {
        SplitAndConjuncts(BindExpr(stmt.where), remaining_where);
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
            // Comma-join: extract predicates from WHERE connecting bound_cols and rcol_set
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

        auto bind_case_pre_agg = [&](const CaseExprAst& ce) -> ComputedCol {
            const auto* like_ast = std::get_if<LikeExprAst>(&ce.when_cond->node);
            if (!like_ast) {
                throw std::runtime_error("CASE WHEN currently requires LIKE condition");
            }
            const auto* like_col_ast = std::get_if<ColumnRefAst>(&like_ast->expr->node);
            if (!like_col_ast) {
                throw std::runtime_error("LIKE requires column reference");
            }
            opt::ColumnId str_col = ResolveColumn(*like_col_ast).opt_id;
            std::string pattern = like_ast->pattern;
            bool negated = like_ast->negated;

            opt::ScalarExprPtr then_expr = BindExpr(ce.then_expr);
            opt::ScalarExprPtr else_expr = BindExpr(ce.else_expr);

            std::set<opt::ColumnId> ref_set{str_col};
            if (then_expr) then_expr->CollectColumns(ref_set);
            if (else_expr) else_expr->CollectColumns(ref_set);

            opt::ColumnId synth_id{next_synth_id_++};
            ComputedCol cc;
            cc.col_id = synth_id;
            cc.referenced_cols.assign(ref_set.begin(), ref_set.end());
            cc.custom_type = vector::DataType::kFloat64;
            cc.custom_eval = [str_col, pattern, negated, then_expr, else_expr](
                                 const std::vector<opt::ColumnId>& cols,
                                 const std::vector<vector::DataType>& types,
                                 const vector::DataChunk& in, vector::ColumnVector& out_vec) {
                size_t str_idx = 0;
                for (size_t i = 0; i < cols.size(); ++i) {
                    if (cols[i] == str_col) {
                        str_idx = i;
                        break;
                    }
                }
                expr::ExprEvaluator then_eval(expr::CompiledExpr::Compile(then_expr, cols, types));
                expr::ExprEvaluator else_eval(expr::CompiledExpr::Compile(else_expr, cols, types));
                vector::ColumnVector then_vec(vector::DataType::kFloat64, in.Capacity());
                vector::ColumnVector else_vec(vector::DataType::kFloat64, in.Capacity());
                then_eval.Evaluate(in, then_vec);
                else_eval.Evaluate(in, else_vec);

                out_vec.Reset();
                double* dst = out_vec.MutableData<double>();
                const auto* sdata = in.Column(str_idx).Data<vector::StringView>();
                const size_t n = in.Size();
                for (size_t r = 0; r < n; ++r) {
                    bool m = in.Column(str_idx).IsValid(r) &&
                             MatchLikePattern(sdata[r].ToStringView(), pattern);
                    if (negated) m = !m;
                    const auto& src = m ? then_vec : else_vec;
                    if (!src.IsValid(r)) {
                        out_vec.Validity().SetInvalid(r);
                    } else if (src.Type() == vector::DataType::kInt64) {
                        dst[r] = static_cast<double>(src.Data<int64_t>()[r]);
                    } else {
                        dst[r] = src.Data<double>()[r];
                    }
                }
            };
            return cc;
        };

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
