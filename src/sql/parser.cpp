#include "vec/sql/parser.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace vec::sql {

namespace {
std::string ToUpper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
}  // namespace

const Token& Parser::Peek(size_t offset) const noexcept {
    const size_t idx = std::min(pos_ + offset, tokens_.size() - 1);
    return tokens_[idx];
}

bool Parser::Match(TokenType type) noexcept {
    if (Peek().type == type) {
        ++pos_;
        return true;
    }
    return false;
}

const Token& Parser::Expect(TokenType type, const char* msg) {
    if (Peek().type != type) {
        throw std::runtime_error(std::string("SQL syntax error: ") + msg + " (got '" +
                                 Peek().text + "')");
    }
    return tokens_[pos_++];
}

bool Parser::AtEnd() const noexcept { return Peek().type == TokenType::kEof; }

SelectStatement Parser::ParseSelect() {
    SelectStatement stmt;
    Expect(TokenType::kSelect, "expected SELECT");

    // SELECT list
    do {
        SelectItem item;
        if (Match(TokenType::kStar)) {
            item.is_star = true;
        } else {
            item.expr = ParseExpr();
            if (Match(TokenType::kAs)) {
                item.alias = Expect(TokenType::kIdentifier, "expected alias after AS").text;
            } else if (Peek().type == TokenType::kIdentifier) {
                // Implicit alias (only if not a clause keyword, which lexer already tags)
                item.alias = tokens_[pos_++].text;
            }
        }
        stmt.select_list.push_back(std::move(item));
    } while (Match(TokenType::kComma));

    // FROM
    Expect(TokenType::kFrom, "expected FROM");
    stmt.from = ParseTableRef();

    // Optional JOINs (also comma-joins)
    while (true) {
        if (Match(TokenType::kComma)) {
            JoinClause jc;
            jc.is_left = false;
            jc.right = ParseTableRef();
            stmt.joins.push_back(std::move(jc));
        } else if (Peek().type == TokenType::kJoin || Peek().type == TokenType::kInner ||
                   Peek().type == TokenType::kLeft) {
            JoinClause jc;
            if (Match(TokenType::kLeft)) {
                jc.is_left = true;
            } else {
                Match(TokenType::kInner);
            }
            Expect(TokenType::kJoin, "expected JOIN");
            jc.right = ParseTableRef();
            Expect(TokenType::kOn, "expected ON after JOIN");
            jc.condition = ParseExpr();
            stmt.joins.push_back(std::move(jc));
        } else {
            break;
        }
    }

    // WHERE
    if (Match(TokenType::kWhere)) {
        stmt.where = ParseExpr();
    }

    // GROUP BY
    if (Match(TokenType::kGroup)) {
        Expect(TokenType::kBy, "expected BY after GROUP");
        do {
            stmt.group_by.push_back(ParseExpr());
        } while (Match(TokenType::kComma));
    }

    // HAVING
    if (Match(TokenType::kHaving)) {
        stmt.having = ParseExpr();
    }

    // ORDER BY
    if (Match(TokenType::kOrder)) {
        Expect(TokenType::kBy, "expected BY after ORDER");
        do {
            OrderByItem ob;
            ob.expr = ParseExpr();
            if (Match(TokenType::kDesc)) {
                ob.ascending = false;
            } else {
                Match(TokenType::kAsc);
                ob.ascending = true;
            }
            stmt.order_by.push_back(std::move(ob));
        } while (Match(TokenType::kComma));
    }

    // LIMIT
    if (Match(TokenType::kLimit)) {
        const auto& tok = Expect(TokenType::kIntLiteral, "expected integer after LIMIT");
        stmt.limit = static_cast<size_t>(std::stoull(tok.text));
    }

    return stmt;
}

TableRef Parser::ParseTableRef() {
    TableRef ref;
    if (Match(TokenType::kLParen)) {
        auto sub = std::make_shared<SelectStatement>(ParseSelect());
        Expect(TokenType::kRParen, "expected ')' after derived table subquery");
        ref.subquery = std::move(sub);
        if (Match(TokenType::kAs)) {
            ref.alias = Expect(TokenType::kIdentifier, "expected alias after AS").text;
        } else if (Peek().type == TokenType::kIdentifier) {
            ref.alias = tokens_[pos_++].text;
        }
        ref.name = ref.alias.value_or("__subquery");
        return ref;
    }
    ref.name = Expect(TokenType::kIdentifier, "expected table name").text;
    if (Match(TokenType::kAs)) {
        ref.alias = Expect(TokenType::kIdentifier, "expected table alias").text;
    } else if (Peek().type == TokenType::kIdentifier) {
        ref.alias = tokens_[pos_++].text;
    }
    return ref;
}

ExprPtr Parser::ParseExpr() { return ParseOr(); }

ExprPtr Parser::ParseOr() {
    auto left = ParseAnd();
    while (Match(TokenType::kOr)) {
        auto right = ParseAnd();
        left = std::make_shared<Expr>(Expr{BinaryExprAst{BinaryOp::kOr, left, right}});
    }
    return left;
}

ExprPtr Parser::ParseAnd() {
    auto left = ParseNot();
    while (Match(TokenType::kAnd)) {
        auto right = ParseNot();
        left = std::make_shared<Expr>(Expr{BinaryExprAst{BinaryOp::kAnd, left, right}});
    }
    return left;
}

ExprPtr Parser::ParseNot() {
    if (Match(TokenType::kNot)) {
        return std::make_shared<Expr>(Expr{UnaryExprAst{UnaryOp::kNot, ParseNot()}});
    }
    return ParseComparison();
}

ExprPtr Parser::ParseComparison() {
    auto left = ParseAdditive();

    // IS [NOT] NULL
    if (Match(TokenType::kIs)) {
        const bool is_not = Match(TokenType::kNot);
        Expect(TokenType::kNull, "expected NULL after IS [NOT]");
        return std::make_shared<Expr>(Expr{IsNullExprAst{left, is_not}});
    }

    bool negated = false;
    if (Peek().type == TokenType::kNot &&
        (Peek(1).type == TokenType::kBetween || Peek(1).type == TokenType::kIn ||
         Peek(1).type == TokenType::kLike)) {
        Match(TokenType::kNot);
        negated = true;
    }

    if (Match(TokenType::kLike)) {
        const auto& pat = Expect(TokenType::kStringLiteral, "expected pattern string after LIKE");
        return std::make_shared<Expr>(Expr{LikeExprAst{left, pat.text, negated}});
    }

    if (Match(TokenType::kBetween)) {
        auto low = ParseAdditive();
        Expect(TokenType::kAnd, "expected AND in BETWEEN");
        auto high = ParseAdditive();
        return std::make_shared<Expr>(Expr{BetweenExprAst{left, low, high, negated}});
    }

    if (Match(TokenType::kIn)) {
        Expect(TokenType::kLParen, "expected '(' after IN");
        if (Peek().type == TokenType::kSelect) {
            auto sub = std::make_shared<SelectStatement>(ParseSelect());
            Expect(TokenType::kRParen, "expected ')' after IN subquery");
            return std::make_shared<Expr>(Expr{InSubqueryExprAst{left, std::move(sub), negated}});
        }
        std::vector<ExprPtr> vals;
        do {
            vals.push_back(ParseExpr());
        } while (Match(TokenType::kComma));
        Expect(TokenType::kRParen, "expected ')' after IN list");
        return std::make_shared<Expr>(Expr{InListExprAst{left, std::move(vals), negated}});
    }

    BinaryOp op;
    bool is_cmp = true;
    switch (Peek().type) {
        case TokenType::kEq: op = BinaryOp::kEq; break;
        case TokenType::kNe: op = BinaryOp::kNe; break;
        case TokenType::kLt: op = BinaryOp::kLt; break;
        case TokenType::kLe: op = BinaryOp::kLe; break;
        case TokenType::kGt: op = BinaryOp::kGt; break;
        case TokenType::kGe: op = BinaryOp::kGe; break;
        default: is_cmp = false; break;
    }
    if (is_cmp) {
        ++pos_;
        auto right = ParseAdditive();
        return std::make_shared<Expr>(Expr{BinaryExprAst{op, left, right}});
    }

    return left;
}

ExprPtr Parser::ParseAdditive() {
    auto left = ParseMultiplicative();
    while (Peek().type == TokenType::kPlus || Peek().type == TokenType::kMinus) {
        const BinaryOp op =
            (tokens_[pos_++].type == TokenType::kPlus) ? BinaryOp::kAdd : BinaryOp::kSub;
        auto right = ParseMultiplicative();
        left = std::make_shared<Expr>(Expr{BinaryExprAst{op, left, right}});
    }
    return left;
}

ExprPtr Parser::ParseMultiplicative() {
    auto left = ParseUnary();
    while (Peek().type == TokenType::kStar || Peek().type == TokenType::kSlash) {
        const BinaryOp op =
            (tokens_[pos_++].type == TokenType::kStar) ? BinaryOp::kMul : BinaryOp::kDiv;
        auto right = ParseUnary();
        left = std::make_shared<Expr>(Expr{BinaryExprAst{op, left, right}});
    }
    return left;
}

ExprPtr Parser::ParseUnary() {
    if (Match(TokenType::kMinus)) {
        return std::make_shared<Expr>(Expr{UnaryExprAst{UnaryOp::kNeg, ParseUnary()}});
    }
    if (Match(TokenType::kPlus)) {
        return ParseUnary();
    }
    return ParsePrimary();
}

ExprPtr Parser::ParsePrimary() {
    if (Match(TokenType::kLParen)) {
        auto inner = ParseExpr();
        Expect(TokenType::kRParen, "expected ')'");
        return inner;
    }
    if (Peek().type == TokenType::kIntLiteral) {
        int64_t v = std::stoll(tokens_[pos_++].text);
        return std::make_shared<Expr>(Expr{LiteralAst{v}});
    }
    if (Peek().type == TokenType::kFloatLiteral) {
        double v = std::stod(tokens_[pos_++].text);
        return std::make_shared<Expr>(Expr{LiteralAst{v}});
    }
    if (Peek().type == TokenType::kStringLiteral) {
        std::string v = tokens_[pos_++].text;
        return std::make_shared<Expr>(Expr{LiteralAst{std::move(v)}});
    }
    if (Match(TokenType::kTrue)) {
        return std::make_shared<Expr>(Expr{LiteralAst{true}});
    }
    if (Match(TokenType::kFalse)) {
        return std::make_shared<Expr>(Expr{LiteralAst{false}});
    }
    if (Match(TokenType::kCase)) {
        CaseExprAst ce;
        while (Match(TokenType::kWhen)) {
            auto when_cond = ParseExpr();
            Expect(TokenType::kThen, "expected THEN after WHEN condition");
            auto then_expr = ParseExpr();
            ce.branches.push_back({std::move(when_cond), std::move(then_expr)});
        }
        if (ce.branches.empty()) {
            throw std::runtime_error("Expected at least one WHEN in CASE");
        }
        if (Match(TokenType::kElse)) {
            ce.else_expr = ParseExpr();
        } else {
            ce.else_expr = std::make_shared<Expr>(Expr{LiteralAst{int64_t{0}}});
        }
        Expect(TokenType::kEnd, "expected END after CASE");
        return std::make_shared<Expr>(Expr{std::move(ce)});
    }
    if (Match(TokenType::kExtract)) {
        Expect(TokenType::kLParen, "expected '(' after EXTRACT");
        IntervalUnit unit = IntervalUnit::kYear;
        if (Match(TokenType::kYear)) {
            unit = IntervalUnit::kYear;
        } else if (Match(TokenType::kMonth)) {
            unit = IntervalUnit::kMonth;
        } else if (Match(TokenType::kDay)) {
            unit = IntervalUnit::kDay;
        } else {
            throw std::runtime_error("Expected YEAR, MONTH, or DAY in EXTRACT");
        }
        Expect(TokenType::kFrom, "expected FROM in EXTRACT");
        auto child = ParseExpr();
        Expect(TokenType::kRParen, "expected ')' after EXTRACT");
        return std::make_shared<Expr>(Expr{ExtractExprAst{unit, std::move(child)}});
    }
    if (Match(TokenType::kDate)) {
        const auto& tok = Expect(TokenType::kStringLiteral, "expected date string after DATE");
        return std::make_shared<Expr>(Expr{DateLiteralAst{tok.text}});
    }
    if (Match(TokenType::kInterval)) {
        const auto& tok =
            Expect(TokenType::kStringLiteral, "expected interval string after INTERVAL");
        int64_t cnt = std::stoll(tok.text);
        IntervalUnit unit = IntervalUnit::kDay;
        if (Match(TokenType::kDay)) {
            unit = IntervalUnit::kDay;
        } else if (Match(TokenType::kMonth)) {
            unit = IntervalUnit::kMonth;
        } else if (Match(TokenType::kYear)) {
            unit = IntervalUnit::kYear;
        } else {
            throw std::runtime_error("Expected DAY, MONTH, or YEAR after INTERVAL '...'");
        }
        return std::make_shared<Expr>(Expr{IntervalLiteralAst{cnt, unit}});
    }
    if (Peek().type == TokenType::kIdentifier) {
        std::string name = tokens_[pos_++].text;
        if (Match(TokenType::kLParen)) {
            FunctionCallAst fn;
            fn.name = ToUpper(std::move(name));
            if (Match(TokenType::kStar)) {
                fn.is_star = true;
            } else if (Peek().type != TokenType::kRParen) {
                do {
                    fn.args.push_back(ParseExpr());
                } while (Match(TokenType::kComma));
            }
            Expect(TokenType::kRParen, "expected ')' after function arguments");
            return std::make_shared<Expr>(Expr{std::move(fn)});
        }
        if (Match(TokenType::kDot)) {
            std::string col = Expect(TokenType::kIdentifier, "expected column name after '.'").text;
            return std::make_shared<Expr>(Expr{ColumnRefAst{std::move(name), std::move(col)}});
        }
        return std::make_shared<Expr>(Expr{ColumnRefAst{std::nullopt, std::move(name)}});
    }

    throw std::runtime_error("Unexpected token in expression: '" + Peek().text + "'");
}

SelectStatement ParseSql(std::string_view sql) {
    Parser parser(Tokenize(sql));
    auto stmt = parser.ParseSelect();
    parser.Match(TokenType::kSemicolon);
    if (!parser.AtEnd()) {
        throw std::runtime_error("Unexpected trailing token in SQL: " + parser.Peek().text);
    }
    return stmt;
}

}  // namespace vec::sql
