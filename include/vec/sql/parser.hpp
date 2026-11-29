#pragma once

#include <string_view>
#include <vector>

#include "vec/sql/ast.hpp"
#include "vec/sql/lexer.hpp"

namespace vec::sql {

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

    SelectStatement ParseSelect();

    friend SelectStatement ParseSql(std::string_view sql);

private:
    const Token& Peek(size_t offset = 0) const noexcept;
    bool Match(TokenType type) noexcept;
    const Token& Expect(TokenType type, const char* msg);
    bool AtEnd() const noexcept;

    ExprPtr ParseExpr();
    ExprPtr ParseOr();
    ExprPtr ParseAnd();
    ExprPtr ParseNot();
    ExprPtr ParseComparison();
    ExprPtr ParseAdditive();
    ExprPtr ParseMultiplicative();
    ExprPtr ParseUnary();
    ExprPtr ParsePrimary();

    TableRef ParseTableRef();

    std::vector<Token> tokens_;
    size_t pos_{0};
};

SelectStatement ParseSql(std::string_view sql);

}  // namespace vec::sql
