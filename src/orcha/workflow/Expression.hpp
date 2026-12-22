//
// Expression.hpp - the safe expression language of composite activities
// (if / switch conditions), roadmap Phase 2. See
// docs/wf-phase2-composite-activities.md §3.
//
// One pass: an expression is parsed once (at WorkflowDefinition::from_json)
// and evaluated against values; values are never parsed again. No code, no
// I/O, no assignment, no loops, no user-defined functions, no coercion.
//

#pragma once

#include "../core/Json.hpp"
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Orcha::Workflow {

    /// A runtime failure of an expression (a missing path, a type mismatch,
    /// a non-boolean condition). Messages name paths and types, never values.
    class ExpressionError : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };

    /// What an expression reads: checked against the definition at parse time.
    struct ExpressionRefs {
        std::vector<size_t> positions;     ///< step<N>.output: N as written (1-based)
        std::vector<std::string> names;    ///< steps.<name>.output
        std::vector<std::string> inputs;   ///< inputs.<name>
        std::vector<std::string> secrets;  ///< secrets.<name> (never allowed)
        bool error = false;                ///< error.message|failure|path (catch only)
        bool loop = false;                 ///< loop.item|index (inside a loop only)
        std::vector<std::string> loop_names;   ///< loops.<name>.item|index
    };

    /// Values an expression is evaluated against.
    class ExpressionEnv {
    public:
        virtual ~ExpressionEnv() = default;
        /// The output of a step, or nullptr with why it cannot be read
        /// (not run, failed) in @p why.
        [[nodiscard]] virtual const Json* step_output(const std::string& name, std::string& why) const = 0;
        [[nodiscard]] virtual const Json* step_output(size_t position, std::string& why) const = 0;
        /// The run's bound inputs (an object), or nullptr if none are declared.
        [[nodiscard]] virtual const Json* inputs() const = 0;
        /// In a catch: {"message", "failure", "path"} of the failure caught.
        [[nodiscard]] virtual const Json* error() const { return nullptr; }
        /// Inside a loop: {"item", "index"} of the innermost loop (@p name
        /// empty) or of the enclosing loop named @p name; nullptr otherwise.
        [[nodiscard]] virtual const Json* loop(const std::string& /*name*/) const { return nullptr; }
    };

    class Expression {
    public:
        static constexpr std::size_t kMaxLength = 1024;
        static constexpr int kMaxNesting = 32;

        /// @throws std::invalid_argument with the position of a syntax error,
        ///         an unknown name or function, or a text over the limits.
        [[nodiscard]] static std::shared_ptr<const Expression> parse(std::string_view text);

        /// @throws ExpressionError when the expression cannot be evaluated.
        [[nodiscard]] Json evaluate(const ExpressionEnv& env) const;

        [[nodiscard]] const ExpressionRefs& references() const { return refs_; }
        [[nodiscard]] const std::string& text() const { return text_; }

        struct Node;
        ~Expression();
        Expression(const Expression&) = delete;
        Expression& operator=(const Expression&) = delete;

    private:
        Expression() = default;
        std::string text_;
        std::unique_ptr<Node> root_;
        ExpressionRefs refs_;
    };

    /// The JSON type name used in messages ("string", "integer", ...).
    [[nodiscard]] std::string json_type_name(const Json& value);

    /// Equality by value: numbers compare exactly whatever their JSON type
    /// (1 == 1.0; -1 != 18446744073709551615), arrays and objects element by
    /// element; never converts between other types. Used by == / != / in /
    /// contains() and by switch matching.
    [[nodiscard]] bool json_equal(const Json& a, const Json& b);

} // namespace Orcha::Workflow
