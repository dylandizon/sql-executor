#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace vec::sql {

struct Expr;
using ExprPtr = std::shared_ptr<Expr>;
struct SelectStatement;

struct LiteralAst {
    std::variant<int64_t, double, std::string, bool> value;
};

struct DateLiteralAst {
    std::string date_str;  // YYYY-MM-DD
};

enum class IntervalUnit : uint8_t { kDay, kMonth, kYear };

struct IntervalLiteralAst {
    int64_t count{0};
    IntervalUnit unit{IntervalUnit::kDay};
};

struct ColumnRefAst {
    std::optional<std::string> table;
    std::string column;
};

enum class UnaryOp : uint8_t { kNeg, kNot };

struct UnaryExprAst {
    UnaryOp op;
    ExprPtr child;
};

enum class BinaryOp : uint8_t {
    kAdd,
    kSub,
    kMul,
    kDiv,
    kEq,
    kNe,
    kLt,
    kLe,
    kGt,
    kGe,
    kAnd,
    kOr,
};

struct BinaryExprAst {
    BinaryOp op;
    ExprPtr left;
    ExprPtr right;
};

struct BetweenExprAst {
    ExprPtr expr;
    ExprPtr low;
    ExprPtr high;
    bool negated{false};
};

struct InListExprAst {
    ExprPtr expr;
    std::vector<ExprPtr> values;
    bool negated{false};
};

struct IsNullExprAst {
    ExprPtr child;
    bool is_not_null{false};
};

struct FunctionCallAst {
    std::string name;  // COUNT, SUM, MIN, MAX, AVG
    std::vector<ExprPtr> args;
    bool is_star{false};
};

struct LikeExprAst {
    ExprPtr expr;
    std::string pattern;
    bool negated{false};
};

struct CaseBranch {
    ExprPtr when_cond;
    ExprPtr then_expr;
};

struct CaseExprAst {
    std::vector<CaseBranch> branches;
    ExprPtr else_expr;
};

struct ExtractExprAst {
    IntervalUnit unit{IntervalUnit::kYear};
    ExprPtr child;
};

struct InSubqueryExprAst {
    ExprPtr expr;
    std::shared_ptr<SelectStatement> subquery;
    bool negated{false};
};

struct Expr {
    std::variant<LiteralAst, DateLiteralAst, IntervalLiteralAst, ColumnRefAst, UnaryExprAst,
                 BinaryExprAst, BetweenExprAst, InListExprAst, IsNullExprAst, FunctionCallAst,
                 LikeExprAst, CaseExprAst, ExtractExprAst, InSubqueryExprAst>
        node;
};

struct SelectItem {
    ExprPtr expr;
    std::optional<std::string> alias;
    bool is_star{false};
};

struct TableRef {
    std::string name;
    std::optional<std::string> alias;
    std::shared_ptr<SelectStatement> subquery;
};

struct JoinClause {
    bool is_left{false};
    TableRef right;
    ExprPtr condition;
};

struct OrderByItem {
    ExprPtr expr;
    bool ascending{true};
};

struct SelectStatement {
    std::vector<SelectItem> select_list;
    TableRef from;
    std::vector<JoinClause> joins;
    ExprPtr where;
    std::vector<ExprPtr> group_by;
    ExprPtr having;
    std::vector<OrderByItem> order_by;
    std::optional<size_t> limit;
};

}  // namespace vec::sql
