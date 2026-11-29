#include "vec/sql/lexer.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_map>

namespace vec::sql {

namespace {

std::string ToUpperAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

TokenType KeywordOrIdent(std::string_view text) {
    static const std::unordered_map<std::string, TokenType> kKeywords = {
        {"SELECT", TokenType::kSelect}, {"FROM", TokenType::kFrom},
        {"WHERE", TokenType::kWhere},   {"GROUP", TokenType::kGroup},
        {"BY", TokenType::kBy},         {"HAVING", TokenType::kHaving},
        {"ORDER", TokenType::kOrder},   {"ASC", TokenType::kAsc},
        {"DESC", TokenType::kDesc},     {"LIMIT", TokenType::kLimit},
        {"AS", TokenType::kAs},         {"AND", TokenType::kAnd},
        {"OR", TokenType::kOr},         {"NOT", TokenType::kNot},
        {"IS", TokenType::kIs},         {"NULL", TokenType::kNull},
        {"BETWEEN", TokenType::kBetween}, {"IN", TokenType::kIn},
        {"DATE", TokenType::kDate},     {"INTERVAL", TokenType::kInterval},
        {"DAY", TokenType::kDay},       {"MONTH", TokenType::kMonth},
        {"YEAR", TokenType::kYear},     {"TRUE", TokenType::kTrue},
        {"FALSE", TokenType::kFalse},   {"JOIN", TokenType::kJoin},
        {"INNER", TokenType::kInner},   {"LEFT", TokenType::kLeft},
        {"ON", TokenType::kOn},         {"CASE", TokenType::kCase},
        {"WHEN", TokenType::kWhen},     {"THEN", TokenType::kThen},
        {"ELSE", TokenType::kElse},     {"END", TokenType::kEnd},
        {"LIKE", TokenType::kLike},     {"EXTRACT", TokenType::kExtract},
    };
    auto it = kKeywords.find(ToUpperAscii(text));
    return (it != kKeywords.end()) ? it->second : TokenType::kIdentifier;
}

}  // namespace

std::vector<Token> Tokenize(std::string_view sql) {
    std::vector<Token> tokens;
    size_t i = 0;
    const size_t n = sql.size();

    while (i < n) {
        const char c = sql[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        // Line comment --
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            i += 2;
            while (i < n && sql[i] != '\n') ++i;
            continue;
        }
        // String literal '...'
        if (c == '\'') {
            const size_t start = i++;
            std::string val;
            while (i < n) {
                if (sql[i] == '\'' && i + 1 < n && sql[i + 1] == '\'') {
                    val.push_back('\'');
                    i += 2;
                } else if (sql[i] == '\'') {
                    ++i;
                    break;
                } else {
                    val.push_back(sql[i++]);
                }
            }
            tokens.push_back({TokenType::kStringLiteral, std::move(val), start});
            continue;
        }
        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c))) {
            const size_t start = i;
            bool is_float = false;
            while (i < n && std::isdigit(static_cast<unsigned char>(sql[i]))) ++i;
            if (i < n && sql[i] == '.') {
                is_float = true;
                ++i;
                while (i < n && std::isdigit(static_cast<unsigned char>(sql[i]))) ++i;
            }
            tokens.push_back({is_float ? TokenType::kFloatLiteral : TokenType::kIntLiteral,
                              std::string(sql.substr(start, i - start)), start});
            continue;
        }
        // Identifiers / Keywords
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const size_t start = i;
            while (i < n &&
                   (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_')) {
                ++i;
            }
            std::string_view word = sql.substr(start, i - start);
            TokenType tt = KeywordOrIdent(word);
            tokens.push_back({tt, std::string(word), start});
            continue;
        }
        // Two-char operators
        if (i + 1 < n) {
            std::string_view two = sql.substr(i, 2);
            if (two == "!=" || two == "<>") {
                tokens.push_back({TokenType::kNe, std::string(two), i});
                i += 2;
                continue;
            }
            if (two == "<=") {
                tokens.push_back({TokenType::kLe, std::string(two), i});
                i += 2;
                continue;
            }
            if (two == ">=") {
                tokens.push_back({TokenType::kGe, std::string(two), i});
                i += 2;
                continue;
            }
        }
        // Single-char tokens
        const size_t start = i++;
        switch (c) {
            case ',': tokens.push_back({TokenType::kComma, ",", start}); break;
            case '.': tokens.push_back({TokenType::kDot, ".", start}); break;
            case ';': tokens.push_back({TokenType::kSemicolon, ";", start}); break;
            case '(': tokens.push_back({TokenType::kLParen, "(", start}); break;
            case ')': tokens.push_back({TokenType::kRParen, ")", start}); break;
            case '+': tokens.push_back({TokenType::kPlus, "+", start}); break;
            case '-': tokens.push_back({TokenType::kMinus, "-", start}); break;
            case '*': tokens.push_back({TokenType::kStar, "*", start}); break;
            case '/': tokens.push_back({TokenType::kSlash, "/", start}); break;
            case '=': tokens.push_back({TokenType::kEq, "=", start}); break;
            case '<': tokens.push_back({TokenType::kLt, "<", start}); break;
            case '>': tokens.push_back({TokenType::kGt, ">", start}); break;
            default:
                throw std::runtime_error(std::string("Unexpected character in SQL: ") + c);
        }
    }

    tokens.push_back({TokenType::kEof, "", n});
    return tokens;
}

}  // namespace vec::sql
