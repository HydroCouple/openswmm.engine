// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      MathExpr.cpp
 * @brief     Shunting-yard parser + stack evaluator.
 * @ingroup engine_math
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "MathExpr.hpp"
#include <cmath>
#include <stack>
#include <cctype>
#include <algorithm>
#include <unordered_map>

namespace openswmm {
namespace mathexpr {

// ============================================================================
// Operator precedence
// ============================================================================

/**
 * @brief Return infix binding strength; larger values bind more tightly.
 * @param[in] t Token kind to classify.
 * @return Precedence 1..4 for operators, or zero for other kinds.
 */
static int precedence(TokenType t) {
    switch (t) {
    case TokenType::ADD:
    case TokenType::SUB:
        return 1;
    case TokenType::MUL:
    case TokenType::DIV:
        return 2;
    case TokenType::POW:
        return 3;
    case TokenType::NEG:
        return 4;
    default:
        return 0;
    }
}

/**
 * @brief Apply the parser's numeric built-in-function classification.
 * @param[in] t Token kind to classify.
 * @return True when t has ordinal >= FUNC_ABS. This numeric test also
 * includes COMMA, whose ordinal lies between built-in function tokens.
 */
static bool isFunction(TokenType t) {
    return static_cast<int>(t) >= static_cast<int>(TokenType::FUNC_ABS);
}

/**
 * @brief Test whether a token denotes an arithmetic binary operator or negation.
 * @param[in] t Token kind to classify.
 * @return True when the stated token classification holds.
 */
static bool isOperator(TokenType t) {
    return t == TokenType::ADD || t == TokenType::SUB || t == TokenType::MUL ||
           t == TokenType::DIV || t == TokenType::POW || t == TokenType::NEG;
}

/**
 * @brief Test whether an operator associates from right to left.
 * @param[in] t Token kind to classify.
 * @return True when the stated token classification holds.
 */
static bool isRightAssoc(TokenType t) {
    return t == TokenType::POW || t == TokenType::NEG;
}

// ============================================================================
// Tokenizer
// ============================================================================

static const std::unordered_map<std::string, TokenType> func_map = {
    {"abs", TokenType::FUNC_ABS},   {"sgn", TokenType::FUNC_SGN},
    {"sqrt", TokenType::FUNC_SQRT}, {"log", TokenType::FUNC_LOG},
    {"exp", TokenType::FUNC_EXP},   {"sin", TokenType::FUNC_SIN},
    {"cos", TokenType::FUNC_COS},   {"tan", TokenType::FUNC_TAN},
    {"asin", TokenType::FUNC_ASIN}, {"acos", TokenType::FUNC_ACOS},
    {"atan", TokenType::FUNC_ATAN}, {"step", TokenType::FUNC_STEP},
    {"min", TokenType::FUNC_MIN},   {"max", TokenType::FUNC_MAX},
    {"cot", TokenType::FUNC_COT},   {"sinh", TokenType::FUNC_SINH},
    {"cosh", TokenType::FUNC_COSH}, {"tanh", TokenType::FUNC_TANH},
    {"coth", TokenType::FUNC_COTH}, {"log10", TokenType::FUNC_LOG10},
    {"acot", TokenType::FUNC_ACOT},
};

// Contract: openswmm::mathexpr::function_names.
const std::vector<std::string>& function_names() {
    // Ordered by TokenType value (declaration order of the FUNC_* enumerators),
    // so the list is stable across runs regardless of unordered_map layout.
    static const std::vector<std::string> names = [] {
        std::vector<std::pair<int, std::string>> byType;
        for (const auto& kv : func_map)
            byType.emplace_back(static_cast<int>(kv.second), kv.first);
        std::sort(byType.begin(), byType.end());
        std::vector<std::string> out;
        for (const auto& p : byType)
            out.push_back(p.second);
        return out;
    }();
    return names;
}

/**
 * @brief Convert expression text into numeric, variable and operator tokens.
 * @param[in] s Text to scan; built-in names are case-insensitive.
 * @return Newly owned token vector in input order; unrecognized characters
 * are skipped and unary minus is classified from the preceding token.
 * @throws std::invalid_argument A scanned numeric token cannot be parsed.
 * @throws std::out_of_range A scanned number exceeds stod's range.
 * @note Does not check balanced parentheses or operand counts.
 */
static std::vector<Token> tokenize(const std::string& s) {
    std::vector<Token> tokens;
    size_t i = 0;
    while (i < s.size()) {
        char c = s[i];
        if (std::isspace(c)) {
            ++i;
            continue;
        }

        if (std::isdigit(c) || c == '.') {
            size_t start = i;
            while (
                i < s.size() &&
                (std::isdigit(s[i]) || s[i] == '.' || s[i] == 'e' || s[i] == 'E' ||
                 ((s[i] == '+' || s[i] == '-') && i > 0 && (s[i - 1] == 'e' || s[i - 1] == 'E'))))
                ++i;
            Token t;
            t.type = TokenType::NUMBER;
            t.value = std::stod(s.substr(start, i - start));
            tokens.push_back(t);
        } else if (std::isalpha(c) || c == '_') {
            size_t start = i;
            while (i < s.size() && (std::isalnum(s[i]) || s[i] == '_'))
                ++i;
            std::string word = s.substr(start, i - start);
            std::string lower = word;
            for (auto& ch : lower)
                ch = static_cast<char>(std::tolower(ch));

            auto it = func_map.find(lower);
            if (it != func_map.end()) {
                Token t;
                t.type = it->second;
                tokens.push_back(t);
            } else {
                Token t;
                t.type = TokenType::VARIABLE;
                t.var_name = word;
                tokens.push_back(t);
            }
        } else {
            Token t;
            switch (c) {
            case '+':
                t.type = TokenType::ADD;
                break;
            case '-':
                // Unary minus if at start or after operator/lparen
                if (tokens.empty() || tokens.back().type == TokenType::LPAREN ||
                    isOperator(tokens.back().type) || tokens.back().type == TokenType::COMMA) {
                    t.type = TokenType::NEG;
                } else {
                    t.type = TokenType::SUB;
                }
                break;
            case '*':
                t.type = TokenType::MUL;
                break;
            case '/':
                t.type = TokenType::DIV;
                break;
            case '^':
                t.type = TokenType::POW;
                break;
            case '(':
                t.type = TokenType::LPAREN;
                break;
            case ')':
                t.type = TokenType::RPAREN;
                break;
            case ',':
                t.type = TokenType::COMMA;
                break;
            default:
                ++i;
                continue;
            }
            tokens.push_back(t);
            ++i;
        }
    }
    return tokens;
}

// ============================================================================
// Shunting-yard → postfix
// ============================================================================

// Contract: openswmm::mathexpr::parse.
int parse(const std::string& expr_str, Expression& result) {
    result.postfix.clear();
    result.valid = false;

    auto tokens = tokenize(expr_str);
    std::stack<Token> ops;

    for (const auto& tok : tokens) {
        if (tok.type == TokenType::NUMBER || tok.type == TokenType::VARIABLE) {
            result.postfix.push_back(tok);
        } else if (isFunction(tok.type)) {
            ops.push(tok);
        } else if (tok.type == TokenType::COMMA) {
            while (!ops.empty() && ops.top().type != TokenType::LPAREN) {
                result.postfix.push_back(ops.top());
                ops.pop();
            }
        } else if (isOperator(tok.type)) {
            while (
                !ops.empty() && isOperator(ops.top().type) &&
                ((isRightAssoc(tok.type) && precedence(tok.type) < precedence(ops.top().type)) ||
                 (!isRightAssoc(tok.type) && precedence(tok.type) <= precedence(ops.top().type)))) {
                result.postfix.push_back(ops.top());
                ops.pop();
            }
            ops.push(tok);
        } else if (tok.type == TokenType::LPAREN) {
            ops.push(tok);
        } else if (tok.type == TokenType::RPAREN) {
            while (!ops.empty() && ops.top().type != TokenType::LPAREN) {
                result.postfix.push_back(ops.top());
                ops.pop();
            }
            if (ops.empty())
                return -1; // mismatched parens
            ops.pop();     // pop LPAREN
            if (!ops.empty() && isFunction(ops.top().type)) {
                result.postfix.push_back(ops.top());
                ops.pop();
            }
        }
    }

    while (!ops.empty()) {
        if (ops.top().type == TokenType::LPAREN)
            return -1;
        result.postfix.push_back(ops.top());
        ops.pop();
    }

    result.valid = true;
    return 0;
}

// ============================================================================
// Evaluator
// ============================================================================

// Contract: openswmm::mathexpr::evaluate(const Expression&, const std::function<double(const std::string&)>&).
double evaluate(const Expression& expr,
                const std::function<double(const std::string&)>& var_lookup) {
    std::stack<double> stk;

    for (const auto& tok : expr.postfix) {
        switch (tok.type) {
        case TokenType::NUMBER:
            stk.push(tok.value);
            break;
        case TokenType::VARIABLE:
            stk.push(var_lookup(tok.var_name));
            break;
        case TokenType::NEG: {
            double a = stk.top();
            stk.pop();
            stk.push(-a);
            break;
        }
        case TokenType::ADD:
        case TokenType::SUB:
        case TokenType::MUL:
        case TokenType::DIV:
        case TokenType::POW: {
            double b = stk.top();
            stk.pop();
            double a = stk.top();
            stk.pop();
            switch (tok.type) {
            case TokenType::ADD:
                stk.push(a + b);
                break;
            case TokenType::SUB:
                stk.push(a - b);
                break;
            case TokenType::MUL:
                stk.push(a * b);
                break;
            case TokenType::DIV:
                stk.push(b != 0 ? a / b : 0);
                break;
            case TokenType::POW:
                stk.push(std::pow(a, b));
                break;
            default:
                break;
            }
            break;
        }
        case TokenType::FUNC_ABS: {
            double a = stk.top();
            stk.pop();
            stk.push(std::fabs(a));
            break;
        }
        case TokenType::FUNC_SQRT: {
            double a = stk.top();
            stk.pop();
            stk.push(a >= 0 ? std::sqrt(a) : 0);
            break;
        }
        case TokenType::FUNC_EXP: {
            double a = stk.top();
            stk.pop();
            stk.push(std::exp(a));
            break;
        }
        case TokenType::FUNC_LOG: {
            double a = stk.top();
            stk.pop();
            stk.push(a > 0 ? std::log(a) : 0);
            break;
        }
        case TokenType::FUNC_SIN: {
            double a = stk.top();
            stk.pop();
            stk.push(std::sin(a));
            break;
        }
        case TokenType::FUNC_COS: {
            double a = stk.top();
            stk.pop();
            stk.push(std::cos(a));
            break;
        }
        case TokenType::FUNC_TAN: {
            double a = stk.top();
            stk.pop();
            stk.push(std::tan(a));
            break;
        }
        case TokenType::FUNC_ASIN: {
            double a = stk.top();
            stk.pop();
            stk.push(std::asin(a));
            break;
        }
        case TokenType::FUNC_ACOS: {
            double a = stk.top();
            stk.pop();
            stk.push(std::acos(a));
            break;
        }
        case TokenType::FUNC_ATAN: {
            double a = stk.top();
            stk.pop();
            stk.push(std::atan(a));
            break;
        }
        case TokenType::FUNC_SGN: {
            double a = stk.top();
            stk.pop();
            stk.push(a > 0 ? 1 : (a < 0 ? -1 : 0));
            break;
        }
        case TokenType::FUNC_STEP: {
            double a = stk.top();
            stk.pop();
            stk.push(a >= 0 ? 1 : 0);
            break;
        }
        case TokenType::FUNC_MIN: {
            double b = stk.top();
            stk.pop();
            double a = stk.top();
            stk.pop();
            stk.push(std::min(a, b));
            break;
        }
        case TokenType::FUNC_MAX: {
            double b = stk.top();
            stk.pop();
            double a = stk.top();
            stk.pop();
            stk.push(std::max(a, b));
            break;
        }
        // Legacy mathexpr.c functions (Gap 49)
        case TokenType::FUNC_COT: {
            double a = stk.top();
            stk.pop();
            double t = std::tan(a);
            stk.push(t != 0.0 ? 1.0 / t : 0.0);
            break;
        }
        case TokenType::FUNC_SINH: {
            double a = stk.top();
            stk.pop();
            stk.push(std::sinh(a));
            break;
        }
        case TokenType::FUNC_COSH: {
            double a = stk.top();
            stk.pop();
            stk.push(std::cosh(a));
            break;
        }
        case TokenType::FUNC_TANH: {
            double a = stk.top();
            stk.pop();
            stk.push(std::tanh(a));
            break;
        }
        case TokenType::FUNC_COTH: {
            double a = stk.top();
            stk.pop();
            double t = std::tanh(a);
            stk.push(t != 0.0 ? 1.0 / t : 0.0);
            break;
        }
        case TokenType::FUNC_LOG10: {
            double a = stk.top();
            stk.pop();
            stk.push(a > 0.0 ? std::log10(a) : 0.0);
            break;
        }
        case TokenType::FUNC_ACOT: {
            constexpr double HALF_PI = 1.5707963267948966;
            double a = stk.top();
            stk.pop();
            stk.push(a != 0.0 ? std::atan(1.0 / a) : (a >= 0.0 ? HALF_PI : -HALF_PI));
            break;
        }
        default:
            break;
        }
    }
    return stk.empty() ? 0.0 : stk.top();
}

// Contract: openswmm::mathexpr::evaluate(const Expression&, const double*, int).
double evaluate(const Expression& expr, const double* vars, int n_vars) {
    // Use var_idx on each VARIABLE token to index directly into the vars array.
    // Matching legacy mathexpr.c where variables are resolved by index.
    return evaluate(expr, [vars, n_vars, &expr](const std::string& name) -> double {
        // Find the token with this var_name and use its var_idx
        for (const auto& tok : expr.postfix) {
            if (tok.type == TokenType::VARIABLE && tok.var_name == name) {
                if (tok.var_idx >= 0 && tok.var_idx < n_vars)
                    return vars[tok.var_idx];
                break;
            }
        }
        return 0.0;
    });
}

// ============================================================================
// Variable binding
// ============================================================================

// Contract: openswmm::mathexpr::bind_variables.
int bind_variables(Expression& expr, const char* const* name_table, int n_vars) {
    int bound = 0;
    for (auto& tok : expr.postfix) {
        if (tok.type != TokenType::VARIABLE)
            continue;
        tok.var_idx = -1;
        // Case-insensitive PREFIX match against the name table, in table order,
        // taking the first entry that is a prefix of the token — mirroring the
        // legacy findmatch()/match() used by getVariableIndex (this binder is
        // GWF-only). So a table name like "KS" binds "Ksat", and "K" binds
        // anything else starting with K; an exact-only compare left such
        // legacy-valid tokens unbound (var_idx -1, evaluated as 0). Table order
        // matters: "KS" precedes "K" so "Ksat" binds to KS, not K.
        for (int v = 0; v < n_vars; ++v) {
            const char* tbl = name_table[v];
            const std::string& tn = tok.var_name;
            bool match = true;
            std::size_t k = 0;
            for (; k < tn.size() && tbl[k]; ++k) {
                if (std::toupper(static_cast<unsigned char>(tn[k])) !=
                    std::toupper(static_cast<unsigned char>(tbl[k]))) {
                    match = false;
                    break;
                }
            }
            if (match && tbl[k] == '\0') { // whole table name is a prefix of the token
                tok.var_idx = v;
                ++bound;
                break;
            }
        }
    }
    return bound;
}

// Contract: openswmm::mathexpr::compute_max_stack_depth.
int compute_max_stack_depth(const Expression& expr) {
    int depth = 0, max_depth = 0;
    for (const auto& tok : expr.postfix) {
        switch (tok.type) {
        case TokenType::NUMBER:
        case TokenType::VARIABLE:
            ++depth;
            break;
        case TokenType::NEG:
            break; // pop 1 push 1 = net 0
        case TokenType::ADD:
        case TokenType::SUB:
        case TokenType::MUL:
        case TokenType::DIV:
        case TokenType::POW:
        case TokenType::FUNC_MIN:
        case TokenType::FUNC_MAX:
            --depth;
            break; // pop 2 push 1 = net -1
        default:
            break; // unary functions: pop 1 push 1 = net 0
        }
        if (depth > max_depth)
            max_depth = depth;
    }
    return max_depth;
}

// ============================================================================
// SWMM 5's parser: which expressions it accepts
// ============================================================================

namespace {

/**
 * @brief Legacy mathexpr.c's parser (getLex, getSingleOp, getOp, getTree) without its tree: it
 *     keeps only what decides acceptance, the error flag (Err) and the parenthesis count (Bc).
 *     Lexeme codes are legacy's: 0 end or unknown, 1 '(', 2 ')', 3 '+', 4 '-', 5 '*', 6 '/',
 *     7 number, 8 variable, 10-28 functions, 31 '^'.
 */
class LegacyParse {
public:
    LegacyParse(std::string_view s, const std::function<bool(const std::string&)>& is_variable)
        : s_(s), len_(static_cast<int>(s.size())), is_variable_(is_variable) {}

    bool accepts() {
        tree();
        return !err_ && bc_ == 0;
    }

private:
    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool letter(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }
    /// S[i], with legacy's terminating NUL at S[Len].
    char at(int i) const { return i < len_ ? s_[static_cast<std::size_t>(i)] : '\0'; }

    /// getNumber(): moves past a number; its value does not decide acceptance.
    void number() {
        while (pos_ < len_ && digit(at(pos_)))
            ++pos_;
        if (pos_ < len_) {
            if (at(pos_) == '.') {
                ++pos_;
                while (pos_ < len_ && digit(at(pos_)))
                    ++pos_;
            }
            if (pos_ < len_ && (at(pos_) == 'e' || at(pos_) == 'E')) {
                ++pos_;
                if (pos_ < len_ && (at(pos_) == '-' || at(pos_) == '+'))
                    ++pos_;
                while (pos_ < len_ && digit(at(pos_)))
                    ++pos_;
            }
        }
        --pos_;
    }

    /// getOperand(): a '-' before a digit after an operator or '(' is a negative number. Legacy's
    /// test (CurLex <= 6) also takes in ')', so it refuses "(TSS)-1" (swmm-code-review IO-40);
    /// 6.0 reads that '-' as a subtraction and keeps doing so.
    int operand() {
        switch (at(pos_)) {
        case '(':
            return 1;
        case ')':
            return 2;
        case '+':
            return 3;
        case '-':
            if (pos_ < len_ - 1 && digit(at(pos_ + 1)) &&
                ((cur_lex_ <= 6 && cur_lex_ != 2) || cur_lex_ == 31)) {
                ++pos_;
                number();
                return 7;
            }
            return 4;
        case '*':
            return 5;
        case '/':
            return 6;
        case '^':
            return 31;
        default:
            return 0;
        }
    }

    /// getMathFunc(): legacy's functions, whole words in any case.
    static bool function(const std::string& word) {
        static const char* const kFunctions[] = {
            "COS",  "SIN",  "TAN",  "COT",  "ABS",  "SGN",  "SQRT", "LOG",   "EXP", "ASIN",
            "ACOS", "ATAN", "ACOT", "SINH", "COSH", "TANH", "COTH", "LOG10", "STEP"};
        for (const char* f : kFunctions) {
            const std::string_view fv(f);
            if (fv.size() == word.size() &&
                std::equal(fv.begin(), fv.end(), word.begin(), [](char a, char b) {
                    return std::toupper(static_cast<unsigned char>(a)) ==
                           std::toupper(static_cast<unsigned char>(b));
                }))
                return true;
        }
        return false;
    }

    /// getLex(); at the end of the text it returns 0 without moving PrevLex and CurLex.
    int lex() {
        while (pos_ < len_ && at(pos_) == ' ')
            ++pos_;
        if (pos_ >= len_)
            return 0;
        int n = operand();
        if (n == 0) {
            if (letter(at(pos_))) {
                std::string word;
                while (letter(at(pos_)) || digit(at(pos_)))
                    word += at(pos_++);
                --pos_;
                n = function(word) ? 10 : (is_variable_(word) ? 8 : 0);
            } else if (at(pos_) == '.' || digit(at(pos_))) {
                n = 7;
                number();
            }
        }
        ++pos_;
        prev_lex_ = cur_lex_;
        cur_lex_ = n;
        return n;
    }

    /// getSingleOp(): '(' and a subexpression, a number, a variable, or a function and its
    /// parenthesized argument; then an optional '^' and its operand.
    void single_op(int& lex) {
        if (lex == 1) {
            ++bc_;
            tree();
        } else {
            if (lex < 7 || lex > 30) {
                err_ = true;
                return;
            }
            if (lex != 7 && lex != 8) {
                lex = this->lex();
                if (lex != 1) {
                    err_ = true;
                    return;
                }
                ++bc_;
                tree();
            }
        }
        if (err_)
            return;
        lex = this->lex();
        if (lex == 31) {
            lex = this->lex();
            single_op(lex);
        }
    }

    /// getOp(): an optional leading sign, then operands joined by '*' and '/'.
    void op(int& lex) {
        lex = this->lex();
        if ((prev_lex_ == 0 || prev_lex_ == 1) && (lex == 3 || lex == 4))
            lex = this->lex();
        single_op(lex);
        while (!err_ && (lex == 5 || lex == 6)) {
            lex = this->lex();
            single_op(lex);
        }
    }

    /// getTree(): terms joined by '+' and '-', to the end or a ')'.
    void tree() {
        int lex = 0;
        op(lex);
        while (!err_) {
            if (lex == 0 || lex == 2) {
                if (lex == 2)
                    --bc_;
                return;
            }
            if (lex != 3 && lex != 4) {
                err_ = true;
                return;
            }
            op(lex);
        }
    }

    std::string_view s_;
    int len_;
    const std::function<bool(const std::string&)>& is_variable_;
    int pos_ = 0;
    int bc_ = 0;
    int prev_lex_ = 0;
    int cur_lex_ = 0;
    bool err_ = false;
};

} // namespace

// Contract: openswmm::mathexpr::legacy_accepts.
bool legacy_accepts(std::string_view formula,
                    const std::function<bool(const std::string&)>& is_variable) {
    return LegacyParse(formula, is_variable).accepts();
}

// ============================================================================
// Fast evaluator (Tier 1: fixed stack, indexed variables, no heap)
// ============================================================================

// Contract: openswmm::mathexpr::evaluate_fast.
double evaluate_fast(const Expression& expr, const double* vars) noexcept {
    if (!expr.valid || expr.postfix.empty())
        return 0.0;

    constexpr int MAX_STACK = 32;
    double stk[MAX_STACK];
    int sp = 0; // stack pointer (points to next free slot)

    for (const auto& tok : expr.postfix) {
        switch (tok.type) {
        case TokenType::NUMBER:
            stk[sp++] = tok.value;
            break;
        case TokenType::VARIABLE:
            stk[sp++] = (tok.var_idx >= 0) ? vars[tok.var_idx] : 0.0;
            break;
        case TokenType::NEG:
            stk[sp - 1] = -stk[sp - 1];
            break;
        case TokenType::ADD: {
            double b = stk[--sp];
            stk[sp - 1] += b;
            break;
        }
        case TokenType::SUB: {
            double b = stk[--sp];
            stk[sp - 1] -= b;
            break;
        }
        case TokenType::MUL: {
            double b = stk[--sp];
            stk[sp - 1] *= b;
            break;
        }
        case TokenType::DIV: {
            double b = stk[--sp];
            stk[sp - 1] = (b != 0.0) ? stk[sp - 1] / b : 0.0;
            break;
        }
        case TokenType::POW: {
            double b = stk[--sp];
            stk[sp - 1] = std::pow(stk[sp - 1], b);
            break;
        }
        case TokenType::FUNC_ABS:
            stk[sp - 1] = std::fabs(stk[sp - 1]);
            break;
        case TokenType::FUNC_SQRT:
            stk[sp - 1] = (stk[sp - 1] >= 0.0) ? std::sqrt(stk[sp - 1]) : 0.0;
            break;
        case TokenType::FUNC_EXP:
            stk[sp - 1] = std::exp(stk[sp - 1]);
            break;
        case TokenType::FUNC_LOG:
            stk[sp - 1] = (stk[sp - 1] > 0.0) ? std::log(stk[sp - 1]) : 0.0;
            break;
        case TokenType::FUNC_SIN:
            stk[sp - 1] = std::sin(stk[sp - 1]);
            break;
        case TokenType::FUNC_COS:
            stk[sp - 1] = std::cos(stk[sp - 1]);
            break;
        case TokenType::FUNC_TAN:
            stk[sp - 1] = std::tan(stk[sp - 1]);
            break;
        case TokenType::FUNC_ASIN:
            stk[sp - 1] = std::asin(stk[sp - 1]);
            break;
        case TokenType::FUNC_ACOS:
            stk[sp - 1] = std::acos(stk[sp - 1]);
            break;
        case TokenType::FUNC_ATAN:
            stk[sp - 1] = std::atan(stk[sp - 1]);
            break;
        case TokenType::FUNC_SGN:
            stk[sp - 1] = (stk[sp - 1] > 0.0) ? 1.0 : ((stk[sp - 1] < 0.0) ? -1.0 : 0.0);
            break;
        case TokenType::FUNC_STEP:
            stk[sp - 1] = (stk[sp - 1] >= 0.0) ? 1.0 : 0.0;
            break;
        case TokenType::FUNC_MIN: {
            double b = stk[--sp];
            stk[sp - 1] = std::min(stk[sp - 1], b);
            break;
        }
        case TokenType::FUNC_MAX: {
            double b = stk[--sp];
            stk[sp - 1] = std::max(stk[sp - 1], b);
            break;
        }
        default:
            break;
        }
    }
    return (sp > 0) ? stk[0] : 0.0;
}

} // namespace mathexpr
} // namespace openswmm
