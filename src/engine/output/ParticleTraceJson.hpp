// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      ParticleTraceJson.hpp
 * @brief     Minimal JSON value, emitter and parser for the particle trace sidecar header.
 *
 * The sidecar format (version 1) stores the tracer settings, release schedule, sources,
 * targets and release totals as compact JSON strings in root attributes. The engine has no
 * JSON library, so this small value type keeps those files readable and writable here.
 * Unknown keys are ignored by the readers and missing keys keep their defaults.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::ptrack {

/** @brief A JSON value: null, bool, number, string, array or object (ordered members). */
class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(bool value) : type_(Type::Bool), bool_(value) {}
    Json(int value) : type_(Type::Number), number_(value) {}
    Json(double value) : type_(Type::Number), number_(value) {}
    Json(const char* value) : type_(Type::String), string_(value ? value : "") {}
    Json(std::string value) : type_(Type::String), string_(std::move(value)) {}
    static Json array() {
        Json j;
        j.type_ = Type::Array;
        return j;
    }
    static Json object() {
        Json j;
        j.type_ = Type::Object;
        return j;
    }

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isObject() const { return type_ == Type::Object; }
    bool isArray() const { return type_ == Type::Array; }

    // Scalars (with fallbacks when the value has another type).
    double toNumber(double fallback = 0) const {
        return type_ == Type::Number ? number_ : fallback;
    }
    int toInt(int fallback = 0) const;
    bool toBool(bool fallback = false) const { return type_ == Type::Bool ? bool_ : fallback; }
    std::string toString(const std::string& fallback = {}) const {
        return type_ == Type::String ? string_ : fallback;
    }

    // Arrays.
    size_t size() const { return type_ == Type::Array ? items_.size() : 0; }
    const Json& at(size_t i) const;
    const std::vector<Json>& items() const { return items_; }
    Json& push(Json value);

    // Objects.
    const std::vector<std::pair<std::string, Json>>& members() const { return members_; }
    const Json* find(const std::string& key) const;
    /** @brief Member @p key, inserted as null when absent (turns a null value into an object). */
    Json& operator[](const std::string& key);
    double number(const std::string& key, double fallback) const;
    int integer(const std::string& key, int fallback) const;
    bool boolean(const std::string& key, bool fallback) const;
    std::string string(const std::string& key, const std::string& fallback) const;
    /** @brief Member @p key or a shared null value. */
    const Json& value(const std::string& key) const;

    /** @brief Compact serialization; non-finite numbers emit as null. */
    std::string dump() const;
    /** @brief Parse @p text; a null value on any syntax error (with @p error set). */
    static Json parse(const std::string& text, std::string* error = nullptr);

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0;
    std::string string_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> members_;
};

} // namespace openswmm::ptrack
