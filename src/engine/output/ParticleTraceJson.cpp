// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceJson.cpp
 * @brief     Minimal JSON value, emitter and parser for the particle trace sidecar header.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ParticleTraceJson.hpp"
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace openswmm::ptrack {
namespace {
const Json kNull;

void quote(const std::string& text, std::string& out) {
    out += '"';
    for (unsigned char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out += char(c);
            }
        }
    }
    out += '"';
}

void emitNumber(double v, std::string& out) {
    if (!std::isfinite(v)) {
        out += "null";
        return;
    }
    if (v == std::floor(v) && std::abs(v) < 9007199254740992.) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(v));
        out += buf;
        return;
    }
    char buf[32];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    out.append(buf, r.ptr);
#else
    std::snprintf(buf, sizeof buf, "%.17g", v);
    out += buf;
#endif
}

struct Parser {
    const std::string& s;
    size_t i = 0;
    std::string error;

    bool fail(const char* why) {
        if (error.empty())
            error = why;
        return false;
    }
    void skip() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
            ++i;
    }
    bool match(const char* literal) {
        const size_t n = std::char_traits<char>::length(literal);
        if (s.compare(i, n, literal) != 0)
            return false;
        i += n;
        return true;
    }
    void appendUtf8(unsigned code, std::string& out) {
        if (code < 0x80) {
            out += char(code);
        } else if (code < 0x800) {
            out += char(0xC0 | (code >> 6));
            out += char(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += char(0xE0 | (code >> 12));
            out += char(0x80 | ((code >> 6) & 0x3F));
            out += char(0x80 | (code & 0x3F));
        } else {
            out += char(0xF0 | (code >> 18));
            out += char(0x80 | ((code >> 12) & 0x3F));
            out += char(0x80 | ((code >> 6) & 0x3F));
            out += char(0x80 | (code & 0x3F));
        }
    }
    bool hex4(unsigned& code) {
        if (i + 4 > s.size())
            return fail("truncated \\u escape");
        code = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s[i++];
            code <<= 4;
            if (c >= '0' && c <= '9')
                code |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f')
                code |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                code |= unsigned(c - 'A' + 10);
            else
                return fail("bad \\u escape");
        }
        return true;
    }
    bool string(std::string& out) {
        if (i >= s.size() || s[i] != '"')
            return fail("expected a string");
        ++i;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"')
                return true;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i >= s.size())
                return fail("truncated escape");
            const char e = s[i++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out += e;
                break;
            case 'b':
                out += '\b';
                break;
            case 'f':
                out += '\f';
                break;
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case 'u': {
                unsigned code;
                if (!hex4(code))
                    return false;
                if (code >= 0xD800 && code < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' &&
                    s[i + 1] == 'u') {
                    i += 2;
                    unsigned low;
                    if (!hex4(low))
                        return false;
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                }
                appendUtf8(code, out);
                break;
            }
            default:
                return fail("unknown escape");
            }
        }
        return fail("unterminated string");
    }
    bool value(Json& out) {
        skip();
        if (i >= s.size())
            return fail("unexpected end of text");
        const char c = s[i];
        if (c == '{') {
            ++i;
            out = Json::object();
            skip();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            for (;;) {
                skip();
                std::string key;
                if (!string(key))
                    return false;
                skip();
                if (i >= s.size() || s[i] != ':')
                    return fail("expected ':'");
                ++i;
                Json member;
                if (!value(member))
                    return false;
                out[key] = std::move(member);
                skip();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == '}') {
                    ++i;
                    return true;
                }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++i;
            out = Json::array();
            skip();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            for (;;) {
                Json item;
                if (!value(item))
                    return false;
                out.push(std::move(item));
                skip();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == ']') {
                    ++i;
                    return true;
                }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            std::string text;
            if (!string(text))
                return false;
            out = Json(std::move(text));
            return true;
        }
        if (match("true")) {
            out = Json(true);
            return true;
        }
        if (match("false")) {
            out = Json(false);
            return true;
        }
        if (match("null")) {
            out = Json();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* begin = s.c_str() + i;
            char* end = nullptr;
            const double v = std::strtod(begin, &end);
            if (end == begin)
                return fail("bad number");
            i += size_t(end - begin);
            out = Json(v);
            return true;
        }
        return fail("unexpected character");
    }
};
} // namespace

int Json::toInt(int fallback) const {
    if (type_ != Type::Number || !std::isfinite(number_))
        return fallback;
    if (number_ > std::numeric_limits<int>::max() || number_ < std::numeric_limits<int>::min())
        return fallback;
    return int(number_);
}

const Json& Json::at(size_t i) const {
    return type_ == Type::Array && i < items_.size() ? items_[i] : kNull;
}

Json& Json::push(Json value) {
    if (type_ != Type::Array) {
        *this = array();
    }
    items_.push_back(std::move(value));
    return *this;
}

const Json* Json::find(const std::string& key) const {
    if (type_ != Type::Object)
        return nullptr;
    for (const auto& m : members_)
        if (m.first == key)
            return &m.second;
    return nullptr;
}

Json& Json::operator[](const std::string& key) {
    if (type_ != Type::Object)
        *this = object();
    for (auto& m : members_)
        if (m.first == key)
            return m.second;
    members_.emplace_back(key, Json());
    return members_.back().second;
}

const Json& Json::value(const std::string& key) const {
    const Json* v = find(key);
    return v ? *v : kNull;
}
double Json::number(const std::string& key, double fallback) const {
    return value(key).toNumber(fallback);
}
int Json::integer(const std::string& key, int fallback) const {
    return value(key).toInt(fallback);
}
bool Json::boolean(const std::string& key, bool fallback) const {
    return value(key).toBool(fallback);
}
std::string Json::string(const std::string& key, const std::string& fallback) const {
    return value(key).toString(fallback);
}

std::string Json::dump() const {
    std::string out;
    switch (type_) {
    case Type::Null:
        out = "null";
        break;
    case Type::Bool:
        out = bool_ ? "true" : "false";
        break;
    case Type::Number:
        emitNumber(number_, out);
        break;
    case Type::String:
        quote(string_, out);
        break;
    case Type::Array:
        out += '[';
        for (size_t i = 0; i < items_.size(); ++i) {
            if (i)
                out += ',';
            out += items_[i].dump();
        }
        out += ']';
        break;
    case Type::Object:
        out += '{';
        for (size_t i = 0; i < members_.size(); ++i) {
            if (i)
                out += ',';
            quote(members_[i].first, out);
            out += ':';
            out += members_[i].second.dump();
        }
        out += '}';
        break;
    }
    return out;
}

Json Json::parse(const std::string& text, std::string* error) {
    Parser p{text};
    Json out;
    if (!p.value(out)) {
        if (error)
            *error = p.error;
        return Json();
    }
    p.skip();
    if (p.i != text.size()) {
        if (error)
            *error = "trailing characters";
        return Json();
    }
    return out;
}

} // namespace openswmm::ptrack
