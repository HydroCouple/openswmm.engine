/**
 * @file      NodeCoupling2D.cpp
 * @brief     [2D_NODE_COUPLING] tokens, class defaults, validation, section
 *        handler and row formatting.
 *
 * @see NodeCoupling2D.hpp
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "NodeCoupling2D.hpp"

#include "SimulationContext.hpp"
#include "../2d/data/Report2DVars.hpp"
#include "../input/InputParseUtils.hpp"
#include "../input/Tokenizer.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace openswmm::nodecoupling2d {

namespace {

constexpr const char* kTypeTokens[] = {"NONE", "MANHOLE", "GRATE", "CURB", "OPEN", "OUTFALL"};

constexpr const char* kKeyTokens[kNodeCoupling2DKeys] = {"D",
                                                         "PERIMETER",
                                                         "AREA",
                                                         "CHAMBER_AREA",
                                                         "LID_OPEN_FRACTION",
                                                         "CREST",
                                                         "COEFFS",
                                                         "CW",
                                                         "CSW",
                                                         "COI",
                                                         "COO",
                                                         "LAW",
                                                         "SPREAD",
                                                         "TAILWATER_RELAX",
                                                         "H_EPS",
                                                         "BLOWOUT_DURATION"};

constexpr const char* kCrestTokens[] = {"NODE_RIM", "MESH_BED", "MAX", "MIN"};
constexpr const char* kCoeffsTokens[] = {"DEFAULT", "RUBINATO2017", "RUBINATO2017_LOWER",
                                         "RUBINATO2017_UPPER"};
constexpr const char* kLawTokens[] = {"ORIFICE", "WEIR_ORIFICE"};

/**
 * @brief Find a locale-uppercase token in a compile-time token list.
 *
 * @param[in] tokens Borrowed array of N non-null canonical uppercase literals.
 * @param[in] tok Borrowed untrimmed token copied/uppercased for comparison.
 * @return First matching zero-based index or -1.
 */
template <std::size_t N> int findToken(const char* const (&tokens)[N], std::string_view tok) {
    const std::string up = input::Tokenizer::to_upper(tok);
    for (std::size_t i = 0; i < N; ++i)
        if (up == tokens[i])
            return static_cast<int>(i);
    return -1;
}

/**
 * @brief Join canonical token choices into a diagnostic list.
 *
 * @param[in] tokens Borrowed array of N non-null literals.
 * @return Owned tokens separated by vertical bars, empty for zero choices.
 */
template <std::size_t N> std::string choices(const char* const (&tokens)[N]) {
    std::string s;
    for (std::size_t i = 0; i < N; ++i)
        s += (i ? "|" : "") + std::string(tokens[i]);
    return s;
}

/**
 * @brief Parse a whole finite numeric token with C-locale strtod.
 *
 * No explicit errno/range check; no units or positivity check.
 *
 * @param[in] tok Borrowed NUL-terminated token; leading whitespace follows strtod, trailing bytes
 *     refuse conversion.
 * @param[out] out Always assigned the strtod result, even when the return value is false.
 * @return True for nonempty complete finite conversion; false otherwise.
 */
bool number(const std::string& tok, double& out) {
    char* end = nullptr;
    out = std::strtod(tok.c_str(), &end);
    return end != tok.c_str() && *end == '\0' && std::isfinite(out);
}

// Shortest %g form that reads back to v.
/**
 * @brief Choose the first %g precision from six through seventeen that reads back equal.
 *
 * @param[in] v Finite numeric value; caller controls current C locale.
 * @return Owned numeric text from the first matching precision, or the final 17-digit attempt.
 */
std::string shortest(double v) {
    char buf[32];
    for (int prec = 6; prec <= 17; ++prec) {
        std::snprintf(buf, sizeof buf, "%.*g", prec, v);
        if (std::strtod(buf, nullptr) == v)
            break;
    }
    return buf;
}

/**
 * @brief Identify the two outfall-specific parameter slots.
 *
 * @param[in] k Valid NodeCoupling2DKey excluding COUNT unless a fallback is explicitly described.
 * @return True for SPREAD/TAILWATER_RELAX, false otherwise.
 */
bool isOutfallKey(NodeCoupling2DKey k) noexcept {
    return k == NodeCoupling2DKey::SPREAD || k == NodeCoupling2DKey::TAILWATER_RELAX;
}

/**
 * @brief Parse a duration strictly: plain seconds, or H:MM or H:MM:SS clock fields.
 *
 * A plain number is read as number() reads it (the caller refuses negatives). Clock fields
 * take unsigned digits; minutes and seconds must be below 60, the hours field is unbounded and
 * the seconds field may carry a fraction. Blanks and trailing text are refused.
 *
 * @param[in] tok Borrowed token.
 * @param[out] out Seconds when the return value is true; unspecified otherwise.
 * @return True for a complete finite duration.
 */
bool duration(const std::string& tok, double& out) {
    if (number(tok, out))
        return true;
    const auto colon = tok.find(':');
    if (colon == std::string::npos || colon == 0)
        return false;
    auto digits = [](const std::string& s) {
        return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
    };
    const std::string h = tok.substr(0, colon);
    const std::string rest = tok.substr(colon + 1);
    const auto colon2 = rest.find(':');
    const std::string m = rest.substr(0, colon2);
    const std::string sec = colon2 == std::string::npos ? "0" : rest.substr(colon2 + 1);
    double hv = 0.0, mv = 0.0, sv = 0.0;
    if (!digits(h) || !digits(m) || !number(h, hv) || !number(m, mv) || !(mv < 60.0) ||
        sec.empty() || !std::isdigit(static_cast<unsigned char>(sec.front())) || !number(sec, sv) ||
        !(sv < 60.0))
        return false;
    out = hv * 3600.0 + mv * 60.0 + sv;
    return std::isfinite(out);
}

} // namespace

const char* typeToken(NodeCoupling2DType t) noexcept {
    const auto i = static_cast<int>(t);
    return (i >= 0 && i < 6) ? kTypeTokens[i] : "NONE";
}

bool parseType(std::string_view token, NodeCoupling2DType& out) {
    const int i = findToken(kTypeTokens, token);
    if (i < 0)
        return false;
    out = static_cast<NodeCoupling2DType>(i);
    return true;
}

const char* keyToken(NodeCoupling2DKey k) noexcept {
    const auto i = static_cast<int>(k);
    return (i >= 0 && i < kNodeCoupling2DKeys) ? kKeyTokens[i] : "";
}

bool parseKey(std::string_view token, NodeCoupling2DKey& out) {
    const int i = findToken(kKeyTokens, token);
    if (i < 0)
        return false;
    out = static_cast<NodeCoupling2DKey>(i);
    return true;
}

std::string parseValue(NodeCoupling2DKey k, const std::string& token, double& out) {
    const std::string key = keyToken(k);
    int i = -1;
    switch (k) {
    case NodeCoupling2DKey::CREST:
        if ((i = findToken(kCrestTokens, token)) < 0)
            return key + " must be " + choices(kCrestTokens) + ": " + token;
        out = i;
        return {};
    case NodeCoupling2DKey::COEFFS:
        if ((i = findToken(kCoeffsTokens, token)) < 0)
            return key + " must be " + choices(kCoeffsTokens) + ": " + token;
        out = i;
        return {};
    case NodeCoupling2DKey::LAW:
        if ((i = findToken(kLawTokens, token)) < 0)
            return key + " must be " + choices(kLawTokens) + ": " + token;
        out = i;
        return {};
    case NodeCoupling2DKey::BLOWOUT_DURATION:
        if (!duration(token, out) || out < 0.0)
            return key + " must be a duration >= 0 (seconds or HH:MM:SS): " + token;
        return {};
    default:
        break;
    }
    if (!number(token, out))
        return key + " must be a number: " + token;
    switch (k) {
    case NodeCoupling2DKey::LID_OPEN_FRACTION:
        if (!(out > 0.0 && out <= 1.0))
            return key + " must be in (0, 1]: " + token;
        break;
    case NodeCoupling2DKey::SPREAD:
    case NodeCoupling2DKey::TAILWATER_RELAX:
        if (out < 0.0)
            return key + " must be >= 0: " + token;
        break;
    default:
        if (!(out > 0.0))
            return key + " must be > 0: " + token;
        break;
    }
    return {};
}

std::string formatValue(NodeCoupling2DKey k, double v) {
    const int i = (k == NodeCoupling2DKey::CREST || k == NodeCoupling2DKey::COEFFS ||
                   k == NodeCoupling2DKey::LAW)
                      ? static_cast<int>(v)
                      : 0;
    switch (k) {
    case NodeCoupling2DKey::CREST:
        return (i >= 0 && i < 4) ? kCrestTokens[i] : "";
    case NodeCoupling2DKey::COEFFS:
        return (i >= 0 && i < 4) ? kCoeffsTokens[i] : "";
    case NodeCoupling2DKey::LAW:
        return (i >= 0 && i < 2) ? kLawTokens[i] : "";
    case NodeCoupling2DKey::BLOWOUT_DURATION:
        return twoD::report2d::formatStep(v);
    default:
        return shortest(v);
    }
}

bool keyAllowed(NodeCoupling2DType t, NodeCoupling2DKey k) noexcept {
    switch (t) {
    case NodeCoupling2DType::NONE:
        return false;
    case NodeCoupling2DType::OUTFALL:
        return isOutfallKey(k);
    default:
        return !isOutfallKey(k);
    }
}

NodeCoupling2DType defaultType(const SimulationContext& ctx, int node) {
    const auto un = static_cast<std::size_t>(node);
    switch (ctx.nodes.type[un]) {
    case NodeType::OUTFALL:
        return NodeCoupling2DType::OUTFALL;
    case NodeType::STORAGE:
        return NodeCoupling2DType::OPEN;
    case NodeType::DIVIDER:
        return NodeCoupling2DType::MANHOLE;
    case NodeType::JUNCTION:
        break;
    }
    // Inlet junctions already route street flow into the sewer through
    // [INLETS]; coupling them to the mesh too would route it twice (D6).
    // Virtual junctions have no rim.
    const bool inlet = un < ctx.nodes.is_inlet.size() && ctx.nodes.is_inlet[un] != 0;
    const bool virtual_ = un < ctx.nodes.is_virtual.size() && ctx.nodes.is_virtual[un] != 0;
    return (inlet || virtual_) ? NodeCoupling2DType::NONE : NodeCoupling2DType::MANHOLE;
}

NodeCoupling2DType effectiveType(const SimulationContext& ctx, int node) {
    const int r = ctx.node_coupling_2d.row_of(node);
    return r >= 0 ? ctx.node_coupling_2d.type[static_cast<std::size_t>(r)] : defaultType(ctx, node);
}

std::string checkType(const SimulationContext& ctx, int node, NodeCoupling2DType t) {
    const bool outfall = ctx.nodes.type[static_cast<std::size_t>(node)] == NodeType::OUTFALL;
    if (outfall && t != NodeCoupling2DType::OUTFALL && t != NodeCoupling2DType::NONE)
        return std::string("an outfall couples as OUTFALL or NONE, not ") + typeToken(t);
    if (!outfall && t == NodeCoupling2DType::OUTFALL)
        return "type OUTFALL needs an outfall node";
    if (t == NodeCoupling2DType::OPEN &&
        ctx.nodes.type[static_cast<std::size_t>(node)] != NodeType::STORAGE)
        return "type OPEN needs a storage node";
    return {};
}

void readSection(SimulationContext& ctx, const std::vector<std::string>& lines) {
    auto& rows = ctx.node_coupling_2d;
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        const auto t = input::Tokenizer::tokenize(line);
        if (t.empty())
            continue;
        // A bad row is an error at its line (benchmarks #10 P9b): legacy's code naming the token
        // where a word is at fault (input::token_error), otherwise v6's text.
        auto fail = [&](const std::string& why) {
            ctx.errors.push_back(input::section_error("2D_NODE_COUPLING", why));
        };
        if (t.size() < 2) {
            fail(input::token_error(ERR_ITEMS, "",
                                    "[2D_NODE_COUPLING] expected NODE TYPE [KEY=VALUE ...]"));
            continue;
        }
        const int n = ctx.node_names.find(t[0]);
        if (n < 0) {
            ctx.defer_row("2D_NODE_COUPLING", line); // its replay errors keep this line
            continue;
        }
        NodeCoupling2DType type{};
        if (!parseType(t[1], type)) {
            fail(input::token_error(ERR_KEYWORD, t[1],
                                    "[2D_NODE_COUPLING] type (expected " + choices(kTypeTokens) +
                                        ")"));
            continue;
        }
        if (auto why = checkType(ctx, n, type); !why.empty()) {
            fail(t[0] + ": " + why);
            continue;
        }
        if (rows.row_of(n) >= 0) {
            fail("duplicate row for node " + t[0]);
            continue;
        }

        NodeCoupling2DParams params = unsetNodeCoupling2DParams();
        std::string err;
        for (std::size_t i = 2; i < t.size() && err.empty(); ++i) {
            const auto eq = t[i].find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == t[i].size()) {
                err =
                    input::token_error(ERR_KEYWORD, t[i], "[2D_NODE_COUPLING] expected KEY=VALUE");
                break;
            }
            NodeCoupling2DKey key{};
            if (!parseKey(t[i].substr(0, eq), key)) {
                err = input::token_error(ERR_KEYWORD, t[i].substr(0, eq), "[2D_NODE_COUPLING] key");
                break;
            }
            if (!keyAllowed(type, key)) {
                err = input::token_error(ERR_KEYWORD, keyToken(key),
                                         std::string("[2D_NODE_COUPLING] key for type ") +
                                             typeToken(type));
                break;
            }
            auto& slot = params[static_cast<std::size_t>(key)];
            if (!std::isnan(slot)) {
                err = std::string("duplicate key ") + keyToken(key);
                break;
            }
            const std::string value = t[i].substr(eq + 1);
            err = parseValue(key, value, slot);
            if (!err.empty()) {
                const bool word = key == NodeCoupling2DKey::CREST ||
                                  key == NodeCoupling2DKey::COEFFS || key == NodeCoupling2DKey::LAW;
                const int code = word                                         ? ERR_KEYWORD
                                 : key == NodeCoupling2DKey::BLOWOUT_DURATION ? ERR_DATETIME
                                                                              : ERR_NUMBER;
                err = input::token_error(code, value, "[2D_NODE_COUPLING] " + err);
            }
        }
        if (!err.empty()) {
            fail(err);
            continue;
        }

        rows.node.push_back(n);
        rows.type.push_back(type);
        rows.params.push_back(params);
    }
}

std::string formatParams(const SimulationContext& ctx, int r) {
    const auto& p = ctx.node_coupling_2d.params[static_cast<std::size_t>(r)];
    std::string text;
    for (int k = 0; k < kNodeCoupling2DKeys; ++k) {
        const double v = p[static_cast<std::size_t>(k)];
        if (std::isnan(v))
            continue;
        const auto key = static_cast<NodeCoupling2DKey>(k);
        text += (text.empty() ? "" : " ") + std::string(keyToken(key)) + "=" + formatValue(key, v);
    }
    return text;
}

std::string formatRow(const SimulationContext& ctx, int r) {
    const auto ur = static_cast<std::size_t>(r);
    const auto& rows = ctx.node_coupling_2d;
    char head[96];
    std::snprintf(head, sizeof head, "%-16s %-8s", ctx.node_names.name_of(rows.node[ur]).c_str(),
                  typeToken(rows.type[ur]));
    std::string line = head;
    const std::string params = formatParams(ctx, r);
    if (!params.empty())
        line += " " + params;
    while (!line.empty() && line.back() == ' ')
        line.pop_back();
    return line;
}

} // namespace openswmm::nodecoupling2d
