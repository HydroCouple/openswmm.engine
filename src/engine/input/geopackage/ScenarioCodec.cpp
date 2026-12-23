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
 * @file      ScenarioCodec.cpp
 * @brief     Base64, exact REAL text, and GeoPackage geometry to WKT and back.
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioCodec.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace openswmm::scn::codec {

namespace {

const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// The fewest of 15, 16 or 17 significant digits that read back as the same number.
std::string shortest(double value) {
    char text[40];
    for (const int digits : {15, 16, 17}) {
        std::snprintf(text, sizeof text, "%.*g", digits, value);
        if (std::strtod(text, nullptr) == value || value != value)
            break;
    }
    return text;
}

const char* const kTypes[] = {
    nullptr,      "POINT",           "LINESTRING",   "POLYGON",
    "MULTIPOINT", "MULTILINESTRING", "MULTIPOLYGON", "GEOMETRYCOLLECTION"};

/// Reads WKB and writes WKT.
class WkbReader {
public:
    explicit WkbReader(std::string_view wkb) : wkb_(wkb) {}

    bool geometry(std::string& out) {
        if (at_ + 5 > wkb_.size())
            return false;
        little_ = wkb_[at_] == 1;
        std::uint32_t type = u32(at_ + 1);
        at_ += 5;
        bool z = false, m = false;
        if (type & 0x80000000u)
            z = true;
        if (type & 0x40000000u)
            m = true;
        type &= 0x0fffffffu;
        if (type >= 3000)
            z = m = true;
        else if (type >= 2000)
            m = true;
        else if (type >= 1000)
            z = true;
        type %= 1000;
        if (type < 1 || type > 7)
            return false;
        dims_ = 2 + (z ? 1 : 0) + (m ? 1 : 0);
        out += kTypes[type];
        out += z && m ? " ZM" : z ? " Z" : m ? " M" : "";
        std::uint32_t n = 0;
        switch (type) {
        case 1: {
            if (at_ + 8 * dims_ > wkb_.size())
                return false;
            if (std::isnan(f64(at_)) && std::isnan(f64(at_ + 8))) {
                at_ += 8 * dims_;
                out += " EMPTY";
                return true;
            }
            out += " (";
            return point(out) && (out += ")", true);
        }
        case 2:
            return count(n) && (n == 0 ? (out += " EMPTY", true) : (out += " ", points(n, out)));
        case 3:
            if (!count(n))
                return false;
            if (n == 0) {
                out += " EMPTY";
                return true;
            }
            out += " (";
            for (std::uint32_t ring = 0, k = 0; ring < n; ++ring) {
                out += ring ? ", " : "";
                if (!count(k) || !points(k, out))
                    return false;
            }
            out += ")";
            return true;
        default: {
            if (!count(n))
                return false;
            if (n == 0) {
                out += " EMPTY";
                return true;
            }
            out += " (";
            for (std::uint32_t part = 0; part < n; ++part) {
                out += part ? ", " : "";
                // A part of a Multi kind is written without its type name.
                std::string inner;
                WkbReader sub(wkb_);
                sub.at_ = at_;
                if (!sub.geometry(inner))
                    return false;
                at_ = sub.at_;
                if (type != 7) {
                    const bool empty =
                        inner.size() >= 5 && inner.compare(inner.size() - 5, 5, "EMPTY") == 0;
                    inner = empty ? "EMPTY" : inner.substr(inner.find('('));
                }
                out += inner;
            }
            out += ")";
            return true;
        }
        }
    }

    std::size_t at() const { return at_; }

private:
    std::uint32_t u32(std::size_t p) const {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= static_cast<std::uint32_t>(static_cast<unsigned char>(wkb_[p + i]))
                 << (little_ ? 8 * i : 8 * (3 - i));
        return v;
    }
    double f64(std::size_t p) const {
        std::uint64_t bits = 0;
        for (int i = 0; i < 8; ++i)
            bits |= static_cast<std::uint64_t>(static_cast<unsigned char>(wkb_[p + i]))
                    << (little_ ? 8 * i : 8 * (7 - i));
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
    }
    bool count(std::uint32_t& n) {
        if (at_ + 4 > wkb_.size())
            return false;
        n = u32(at_);
        at_ += 4;
        return true;
    }
    bool point(std::string& out) {
        if (at_ + 8 * dims_ > wkb_.size())
            return false;
        for (std::size_t d = 0; d < dims_; ++d, at_ += 8)
            out += (d ? " " : "") + shortest(f64(at_));
        return true;
    }
    bool points(std::uint32_t n, std::string& out) {
        if (n > (wkb_.size() - at_) / (8 * dims_))
            return false;
        out += "(";
        for (std::uint32_t i = 0; i < n; ++i) {
            out += i ? ", " : "";
            point(out);
        }
        out += ")";
        return true;
    }

    std::string_view wkb_;
    std::size_t at_ = 0;
    bool little_ = true;
    std::size_t dims_ = 2;
};

/// Reads WKT and writes little-endian WKB, tracking the XY extent.
class WktReader {
public:
    explicit WktReader(std::string_view wkt) : wkt_(wkt) {}

    bool geometry(std::string& wkb, int expected_type = 0, std::size_t expected_dims = 0) {
        int type = expected_type;
        std::size_t dims = expected_dims ? expected_dims : 2;
        if (!expected_type) {
            const std::string word = keyword();
            type = 0;
            for (int t = 1; t <= 7; ++t)
                if (word == kTypes[t])
                    type = t;
            if (!type)
                return false;
            const std::string mod = peekKeyword();
            if (mod == "Z" || mod == "M" || mod == "ZM") {
                keyword();
                dims = mod == "ZM" ? 4 : 3;
                zm_ = mod;
            } else
                zm_.clear();
        }
        const std::uint32_t code = static_cast<std::uint32_t>(type) + (zm_ == "Z"    ? 1000u
                                                                       : zm_ == "M"  ? 2000u
                                                                       : zm_ == "ZM" ? 3000u
                                                                                     : 0u);
        wkb += '\x01';
        u32(wkb, code);
        dims_ = dims;
        if (peekKeyword() == "EMPTY") {
            keyword();
            if (type == 1) {
                for (std::size_t d = 0; d < dims; ++d)
                    f64(wkb, std::numeric_limits<double>::quiet_NaN());
            } else
                u32(wkb, 0);
            return true;
        }
        switch (type) {
        case 1:
            return expect('(') && point(wkb) && expect(')');
        case 2:
            return pointList(wkb);
        case 3:
            return list(wkb, [&] { return pointList(wkb); });
        case 4:
            return list(wkb, [&] {
                wkb += '\x01';
                u32(wkb, code - 3);
                // Both MULTIPOINT ((1 2), (3 4)) and MULTIPOINT (1 2, 3 4) are WKT.
                if (peek() == '(')
                    return expect('(') && point(wkb) && expect(')');
                return point(wkb);
            });
        case 5:
        case 6:
            return list(wkb, [&] {
                std::string part;
                part += '\x01';
                u32(part, code - 3);
                if (!(type == 5 ? pointList(part) : list(part, [&] { return pointList(part); })))
                    return false;
                wkb += part;
                return true;
            });
        default:
            return list(wkb, [&] {
                const std::string outer = zm_;
                const bool ok = geometry(wkb);
                zm_ = outer;
                return ok;
            });
        }
    }

    bool done() {
        space();
        return at_ == wkt_.size();
    }

    double min_x = std::numeric_limits<double>::infinity(), min_y = min_x, max_x = -min_x,
           max_y = -min_x;
    bool any = false;

private:
    void space() {
        while (at_ < wkt_.size() && std::strchr(" \t\r\n", wkt_[at_]))
            ++at_;
    }
    char peek() {
        space();
        return at_ < wkt_.size() ? wkt_[at_] : '\0';
    }
    bool expect(char c) {
        if (peek() != c)
            return false;
        ++at_;
        return true;
    }
    std::string keyword() {
        space();
        std::string word;
        while (at_ < wkt_.size() && std::isalpha(static_cast<unsigned char>(wkt_[at_])))
            word += static_cast<char>(std::toupper(static_cast<unsigned char>(wkt_[at_++])));
        return word;
    }
    std::string peekKeyword() {
        const std::size_t keep = at_;
        std::string word = keyword();
        at_ = keep;
        return word;
    }
    bool number(double& v) {
        space();
        const std::string rest(wkt_.substr(at_, 64));
        char* end = nullptr;
        v = std::strtod(rest.c_str(), &end);
        if (end == rest.c_str())
            return false;
        at_ += static_cast<std::size_t>(end - rest.c_str());
        return true;
    }
    bool point(std::string& wkb) {
        double v[4];
        for (std::size_t d = 0; d < dims_; ++d)
            if (!number(v[d]))
                return false;
        for (std::size_t d = 0; d < dims_; ++d)
            f64(wkb, v[d]);
        if (v[0] == v[0] && v[1] == v[1]) {
            min_x = std::min(min_x, v[0]), max_x = std::max(max_x, v[0]);
            min_y = std::min(min_y, v[1]), max_y = std::max(max_y, v[1]);
            any = true;
        }
        return true;
    }
    bool pointList(std::string& wkb) {
        if (peekKeyword() == "EMPTY") {
            keyword();
            u32(wkb, 0);
            return true;
        }
        if (!expect('('))
            return false;
        std::string body;
        std::uint32_t n = 0;
        do {
            if (!point(body))
                return false;
            ++n;
        } while (expect(','));
        u32(wkb, n);
        wkb += body;
        return expect(')');
    }
    template <typename Item> bool list(std::string& wkb, Item item) {
        if (!expect('('))
            return false;
        const std::size_t count_at = wkb.size();
        u32(wkb, 0);
        std::uint32_t n = 0;
        do {
            if (!item())
                return false;
            ++n;
        } while (expect(','));
        for (int i = 0; i < 4; ++i)
            wkb[count_at + i] = static_cast<char>((n >> (8 * i)) & 0xff);
        return expect(')');
    }
    static void u32(std::string& out, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            out += static_cast<char>((v >> (8 * i)) & 0xff);
    }
    static void f64(std::string& out, double v) {
        std::uint64_t bits;
        std::memcpy(&bits, &v, 8);
        for (int i = 0; i < 8; ++i)
            out += static_cast<char>((bits >> (8 * i)) & 0xff);
    }

    std::string_view wkt_;
    std::size_t at_ = 0;
    std::size_t dims_ = 2;
    std::string zm_;
};

} // namespace

std::string base64Encode(std::string_view bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        std::uint32_t v = static_cast<unsigned char>(bytes[i]) << 16;
        if (i + 1 < bytes.size())
            v |= static_cast<unsigned char>(bytes[i + 1]) << 8;
        if (i + 2 < bytes.size())
            v |= static_cast<unsigned char>(bytes[i + 2]);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kAlphabet[v & 63] : '=';
    }
    return out;
}

std::optional<std::string> base64Decode(std::string_view text) {
    if (text.size() % 4)
        return std::nullopt;
    std::string out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        std::uint32_t v = 0;
        int pad = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const char c = text[i + k];
            const char* found = c ? std::strchr(kAlphabet, c) : nullptr;
            if (c == '=' && i + 4 == text.size() && k >= 2) {
                ++pad;
                v <<= 6;
                continue;
            }
            if (!found || pad)
                return std::nullopt;
            v = (v << 6) | static_cast<std::uint32_t>(found - kAlphabet);
        }
        out += static_cast<char>((v >> 16) & 0xff);
        if (pad < 2)
            out += static_cast<char>((v >> 8) & 0xff);
        if (pad < 1)
            out += static_cast<char>(v & 0xff);
    }
    // Canonical form only: the bits a padded group drops must be zero.
    if (base64Encode(out) != text)
        return std::nullopt;
    return out;
}

std::string formatReal(double value) {
    std::string text = shortest(value);
    if (text.find_first_of(".eni") == std::string::npos)
        text += ".0";
    return text;
}

std::optional<std::string> gpkgToWkt(std::string_view blob) {
    std::string_view wkb = blob;
    if (blob.size() >= 8 && blob[0] == 'G' && blob[1] == 'P') {
        static const std::size_t envelope[8] = {0, 32, 48, 48, 64, 0, 0, 0};
        const int kind = (static_cast<unsigned char>(blob[3]) >> 1) & 7;
        if (kind > 4)
            return std::nullopt;
        const std::size_t header = 8 + envelope[kind];
        if (header > blob.size())
            return std::nullopt;
        wkb = blob.substr(header);
    }
    WkbReader reader(wkb);
    std::string out;
    if (!reader.geometry(out) || reader.at() != wkb.size())
        return std::nullopt;
    return out;
}

std::optional<std::string> wktToGpkg(std::string_view wkt, std::int32_t srs_id) {
    WktReader reader(wkt);
    std::string wkb;
    if (!reader.geometry(wkb) || !reader.done())
        return std::nullopt;
    std::string out = "GP";
    out += '\0';
    out += static_cast<char>(reader.any ? 0x03 : 0x11); // little endian; XY envelope or empty
    for (int i = 0; i < 4; ++i)
        out += static_cast<char>((static_cast<std::uint32_t>(srs_id) >> (8 * i)) & 0xff);
    if (reader.any)
        for (const double v : {reader.min_x, reader.max_x, reader.min_y, reader.max_y}) {
            std::uint64_t bits;
            std::memcpy(&bits, &v, 8);
            for (int i = 0; i < 8; ++i)
                out += static_cast<char>((bits >> (8 * i)) & 0xff);
        }
    return out + wkb;
}

} // namespace openswmm::scn::codec
