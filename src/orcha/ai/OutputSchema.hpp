//
// OutputSchema.hpp - The JSON Schema subset `output_schema` supports
// (docs/ai-steps.md, section 4): the part every provider family accepts, so a
// step works unchanged on another provider. Orcha checks every answer itself:
// services (and local models) do not always keep to the schema they are given.
//
// Keywords: type, properties, required, additionalProperties: false, items,
// enum, const, anyOf, description. The root, and every object in it, is
// closed ("additionalProperties": false).
//

#pragma once

#include "../core/Json.hpp"

#include <optional>
#include <string>

namespace Orcha::Ai {

    /// Why @p schema is not one Orcha supports, or nothing.
    [[nodiscard]] std::optional<std::string> schema_error(const Json& schema);

    /// Where and how @p value breaks @p schema (a supported one), or nothing.
    /// Names the place and the rule, never the value.
    [[nodiscard]] std::optional<std::string> schema_mismatch(const Json& schema, const Json& value);

    /// Whether every object lists all its properties as required, as some
    /// services ask for before they enforce a schema strictly.
    [[nodiscard]] bool requires_every_property(const Json& schema);

} // namespace Orcha::Ai
