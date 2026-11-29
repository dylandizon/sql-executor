#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace vec::sql {

enum class TokenType : uint16_t {
    kEof = 0,
    kIdentifier,
    kIntLiteral,
    kFloatLiteral,
    kStringLiteral,

    // Keywords
    kSelect,
    kFrom,
    kWhere,
    kGroup,
    kBy,
    kHaving,
    kOrder,
    kAsc,
    kDesc,
    kLimit,
    kAs,
    kAnd,
    kOr,
    kNot,
    kIs,
    kNull,
    kBetween,
    kIn,
    kDate,
    kInterval,
    kDay,
    kMonth,
    kYear,
    kTrue,
    kFalse,
    kJoin,
    kInner,
    kLeft,
    kOn,
    kCase,
    kWhen,
    kThen,
    kElse,
    kEnd,
    kLike,
    kExtract,

    // Punctuation & Operators
    kComma,
    kDot,
    kSemicolon,
    kLParen,
    kRParen,
    kPlus,
    kMinus,
    kStar,
    kSlash,
    kEq,
    kNe,
    kLt,
    kLe,
    kGt,
    kGe,
};

struct Token {
    TokenType type{TokenType::kEof};
    std::string text;
    size_t pos{0};
};

std::vector<Token> Tokenize(std::string_view sql);

}  // namespace vec::sql
