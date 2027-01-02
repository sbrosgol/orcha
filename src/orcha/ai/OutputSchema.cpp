#include "OutputSchema.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace Orcha::Ai {

    namespace {
        constexpr int kMaxDepth = 16;
        constexpr std::size_t kMaxWork = 2'000'000;
        struct TooMuchWork {};
        constexpr std::size_t kMaxSchemaBytes = 64 * 1024;
        constexpr std::string_view kTypes[] = {"object", "array", "string", "integer", "number", "boolean", "null"};
        constexpr std::string_view kKeywords[] = {"type", "properties", "required", "additionalProperties", "items",
                                                  "enum", "const", "anyOf", "description"};

        template <class Range>
        bool among(const Range& range, std::string_view word) {
            return std::find(std::begin(range), std::end(range), word) != std::end(range);
        }

        bool has_type(const Json& schema, std::string_view type) {
            const auto it = schema.find("type");
            if (it == schema.end()) return false;
            if (it->is_string()) return it->get_ref<const std::string&>() == type;
            return std::any_of(it->begin(), it->end(),
                               [&](const Json& t) { return t.get_ref<const std::string&>() == type; });
        }

        std::optional<std::string> check(const Json& s, const std::string& at, int depth) {
            if (depth > kMaxDepth) return at + " nests more than " + std::to_string(kMaxDepth) + " levels deep";
            if (!s.is_object()) return at + " must be an object";
            for (const auto& [key, _] : s.items()) {
                if (!among(kKeywords, key)) {
                    return at + " uses '" + key + "', which is not supported (supported: type, properties, required, "
                           "additionalProperties, items, enum, const, anyOf, description)";
                }
            }
            if (!s.contains("type") && !s.contains("enum") && !s.contains("const") && !s.contains("anyOf")) {
                return at + " needs a type, enum, const or anyOf";
            }
            if (const auto it = s.find("description"); it != s.end() && !it->is_string()) {
                return at + ".description must be a string";
            }
            if (const auto it = s.find("type"); it != s.end()) {
                const auto known = [](const Json& t) { return t.is_string() && among(kTypes, t.get<std::string>()); };
                if (!(known(*it) || (it->is_array() && !it->empty() && std::all_of(it->begin(), it->end(), known)))) {
                    return at + ".type must be one of object, array, string, integer, number, boolean, null, or a list of them";
                }
            }
            if (const auto it = s.find("enum"); it != s.end() && (!it->is_array() || it->empty())) {
                return at + ".enum must be a non-empty list";
            }
            if (const auto it = s.find("anyOf"); it != s.end()) {
                if (!it->is_array() || it->empty()) return at + ".anyOf must be a non-empty list";
                for (std::size_t i = 0; i < it->size(); ++i) {
                    if (auto e = check((*it)[i], at + ".anyOf[" + std::to_string(i) + "]", depth + 1)) return e;
                }
            }

            if (has_type(s, "object")) {
                const auto closed = s.find("additionalProperties");
                if (closed == s.end() || *closed != false) return at + " needs \"additionalProperties\": false";
                const auto props = s.find("properties");
                if (props == s.end() || !props->is_object()) return at + " needs properties";
                for (const auto& [name, sub] : props->items()) {
                    if (auto e = check(sub, at + ".properties." + name, depth + 1)) return e;
                }
                if (const auto req = s.find("required"); req != s.end()) {
                    if (!req->is_array()) return at + ".required must be a list of property names";
                    for (const auto& r : *req) {
                        if (!r.is_string() || !props->contains(r.get<std::string>())) {
                            return at + ".required must list names from its properties";
                        }
                    }
                }
            } else {
                for (const char* key : {"properties", "required", "additionalProperties"}) {
                    if (s.contains(key)) return at + "." + key + " needs \"type\": \"object\"";
                }
            }
            if (has_type(s, "array")) {
                const auto items = s.find("items");
                if (items == s.end()) return at + " needs items";
                return check(*items, at + ".items", depth + 1);
            }
            if (s.contains("items")) return at + ".items needs \"type\": \"array\"";
            return std::nullopt;
        }

        bool is_type(const Json& v, std::string_view type) {
            if (type == "object") return v.is_object();
            if (type == "array") return v.is_array();
            if (type == "string") return v.is_string();
            if (type == "boolean") return v.is_boolean();
            if (type == "null") return v.is_null();
            if (type == "number") return v.is_number();
            // JSON Schema: 2.0 is an integer.
            return v.is_number_integer() ||
                   (v.is_number_float() && std::isfinite(v.get<double>()) && std::floor(v.get<double>()) == v.get<double>());
        }

        std::optional<std::string> first_mismatch(const Json& s, const Json& v, const std::string& at, std::size_t& work) {
            // Work is alternatives times items, both up to the schema's author
            // and the model: bounded, since nothing can cancel it.
            work += 1 + (s.contains("enum") ? s.at("enum").size() : 0);
            if (work > kMaxWork) throw TooMuchWork{};
            if (const auto it = s.find("type"); it != s.end()) {
                const bool ok = it->is_string()
                    ? is_type(v, it->get_ref<const std::string&>())
                    : std::any_of(it->begin(), it->end(),
                                  [&](const Json& t) { return is_type(v, t.get_ref<const std::string&>()); });
                if (!ok) return at + " must be of type " + (it->is_string() ? it->get<std::string>() : it->dump());
            }
            if (const auto it = s.find("enum"); it != s.end() && std::find(it->begin(), it->end(), v) == it->end()) {
                return at + " must be one of the values its enum lists";
            }
            if (const auto it = s.find("const"); it != s.end() && *it != v) return at + " must be its const value";
            if (const auto it = s.find("anyOf"); it != s.end() &&
                std::none_of(it->begin(), it->end(), [&](const Json& alt) { return !first_mismatch(alt, v, at, work); })) {
                return at + " matches none of its anyOf alternatives";
            }
            if (v.is_object() && s.contains("properties")) {
                const auto& props = s.at("properties");
                if (const auto req = s.find("required"); req != s.end()) {
                    for (const auto& r : *req) {
                        if (!v.contains(r.get<std::string>())) return at + "." + r.get<std::string>() + " is missing";
                    }
                }
                for (const auto& [name, item] : v.items()) {
                    const auto sub = props.find(name);
                    // The name is the model's: not quoted (it is untrusted text).
                    if (sub == props.end()) return at + " has a property its schema does not list";
                    if (auto e = first_mismatch(*sub, item, at + "." + name, work)) return e;
                }
            }
            if (v.is_array() && s.contains("items")) {
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (auto e = first_mismatch(s.at("items"), v[i], at + "[" + std::to_string(i) + "]", work)) return e;
                }
            }
            return std::nullopt;
        }
    } // namespace

    std::optional<std::string> schema_error(const Json& schema) {
        if (!schema.is_object() || schema.value("type", Json()) != "object") {
            return "output_schema must have \"type\": \"object\" at its root";
        }
        if (auto e = check(schema, "output_schema", 1)) return e;
        if (schema.dump(-1, ' ', false, Json::error_handler_t::replace).size() > kMaxSchemaBytes) {
            return "output_schema is larger than 64 KiB";
        }
        return std::nullopt;
    }

    std::optional<std::string> schema_mismatch(const Json& schema, const Json& value) {
        std::size_t work = 0;
        try {
            return first_mismatch(schema, value, "answer", work);
        } catch (const TooMuchWork&) {
            return "answer is too large to check";
        }
    }

    bool requires_every_property(const Json& s) {
        if (const auto props = s.find("properties"); props != s.end()) {
            const auto req = s.find("required");
            for (const auto& [name, sub] : props->items()) {
                if (req == s.end() || std::find(req->begin(), req->end(), Json(name)) == req->end()) return false;
                if (!requires_every_property(sub)) return false;
            }
        }
        if (const auto items = s.find("items"); items != s.end() && !requires_every_property(*items)) return false;
        if (const auto any = s.find("anyOf"); any != s.end()) {
            return std::all_of(any->begin(), any->end(), requires_every_property);
        }
        return true;
    }

} // namespace Orcha::Ai
