//
// ICommand.hpp - Command interface with metadata support
// Created by Slava Brosgol on 24/06/2025.
// Updated with metadata and validation support
//

#pragma once

#include "Json.hpp"
#include <cstddef>
#include <string>
#include <vector>
#include <optional>
#include <string_view>
#include "Result.hpp"
#include "ExecutionControl.hpp"
#include "IStepHost.hpp"
#include "core/Version.hpp"

namespace Orcha::Core {

    /**
     * @struct CommandParameter
     * @brief Describes a command parameter for documentation and validation.
     */
    struct CommandParameter {
        std::string name;
        std::string type;  // "string", "int", "bool", "double", "object", "array"
        bool required = false;
        std::optional<std::string> description;
        std::optional<std::string> default_value;
        std::optional<std::string> example;
        /// Optional JSON Schema for the value (richer than type); null if none.
        Json schema = nullptr;

        [[nodiscard]] Json to_json() const {
            Json obj = Json::object();
            obj["name"] = name;
            obj["type"] = type;
            if (!schema.is_null()) {
                obj["schema"] = schema;
            }
            obj["required"] = required;
            if (description) {
                obj["description"] = *description;
            }
            if (default_value) {
                obj["default"] = *default_value;
            }
            if (example) {
                obj["example"] = *example;
            }
            return obj;
        }
    };

    /**
     * @struct CommandMetadata
     * @brief Rich metadata about a command for documentation and validation.
     */
    struct CommandMetadata {
        std::string name;
        std::string version = Orcha::kVersion;
        std::string description;
        std::string author;
        std::vector<std::string> tags;
        std::vector<CommandParameter> parameters;
        bool supports_rollback = false;

        /// Whether running the command twice is harmless.
        enum class Idempotency {
            Unknown,      ///< Not declared: assume a repeat may act twice.
            Idempotent,   ///< Repeating a call has no further effect.
            Keyed,        ///< Passes ExecutionControl::idempotency_key() on, so a
                          ///< repeated call with the same key takes effect once.
        };
        Idempotency idempotency = Idempotency::Unknown;

        /// Extra metadata by name, for features added without an ABI bump.
        Json extensions = Json::object();

        [[nodiscard]] Json to_json() const {
            Json obj = Json::object();
            obj["name"] = name;
            obj["version"] = version;
            obj["description"] = description;

            if (!author.empty()) {
                obj["author"] = author;
            }

            if (!tags.empty()) {
                Json arr = Json::array();
                for (const auto& tag : tags) {
                    arr.push_back(tag);
                }
                obj["tags"] = arr;
            }

            if (!parameters.empty()) {
                Json params = Json::array();
                for (const auto& param : parameters) {
                    params.push_back(param.to_json());
                }
                obj["parameters"] = params;
            }

            obj["supports_rollback"] = supports_rollback;
            obj["idempotency"] = idempotency == Idempotency::Idempotent ? "idempotent"
                               : idempotency == Idempotency::Keyed      ? "keyed"
                                                                         : "unknown";
            if (extensions.is_object() && !extensions.empty()) {
                obj["extensions"] = extensions;
            }

            return obj;
        }
    };

    /**
     * @struct ValidationError
     * @brief Error information from parameter validation.
     */
    struct ValidationError {
        std::string parameter_name;
        std::string message;

        ValidationError(std::string param, std::string msg)
            : parameter_name(std::move(param)), message(std::move(msg)) {}
    };

    /**
     * @class ICommand
     * @brief An interface representing a command in the Orcha namespace.
     *
     * ICommand serves as a base interface for defining commands, allowing for
     * a standard structure within the command design pattern. Implementing classes
     * can define specific command behaviors.
     *
     * This class is intended to be extended by other classes to provide
     * concrete implementations of the command logic.
     *
     * Part of the Orcha namespace.
     */
    class ICommand {
    public:
        virtual ~ICommand() = default;

        /**
         * @brief Get the unique name of this command.
         */
        [[nodiscard]] virtual std::string name() const = 0;

        /**
         * @brief Execute the command with given parameters.
         * @param params JSON object containing command parameters.
         * @return JSON result of execution.
         *
         * Failure contract: a command fails its workflow step either by
         * throwing, or by returning an object with `"success": false` (and
         * optionally an `"error"` string used as the step's error message).
         * Any other return value is a successful step.
         */
        virtual Json execute(const Json& params) = 0;

        /**
         * @brief Execute with cancellation and a deadline.
         * @param params  JSON object containing command parameters.
         * @param control Stop token and deadline for this execution.
         * @return JSON result of execution (same contract as execute()).
         *
         * The engine always calls this overload. The default ignores
         * @p control and calls execute(params); commands that block (child
         * processes, network I/O) should override it, poll
         * control.should_stop() and return promptly, e.g. with
         * { "success": false, "error": "Timed out" }. Such commands can
         * implement execute(params) as execute_with_control(params, {}).
         */
        virtual Json execute_with_control(const Json& params, const ExecutionControl& control) {
            (void)control;
            return execute(params);
        }

        /**
         * @brief Rollback the command (undo execution).
         * @param params Original parameters used for execution.
         *
         * Default implementation does nothing.
         */
        virtual void rollback(const Json&) {}

        /**
         * @brief Rollback with the step's output and a control.
         * @param params  Parameters the successful attempt ran with.
         * @param output  What that attempt returned (e.g. the id of a created
         *                resource), null if it was dropped.
         * @param control No deadline; stops only when the server shuts down.
         *                attempt() is the step's attempts; idempotency_key()
         *                is the rollback's own (stable across repeats of this
         *                rollback, unrelated to the step's); host() as in execute.
         *
         * The engine always calls this overload; the default calls
         * rollback(params). Make it safe to repeat.
         */
        virtual void rollback_with_control(const Json& params, const Json& output,
                                           const ExecutionControl& control) {
            (void)output;
            (void)control;
            rollback(params);
        }

        /**
         * @brief Get rich metadata about this command.
         *
         * Default implementation returns basic metadata from name().
         * Override for full documentation.
         */
        [[nodiscard]] virtual CommandMetadata metadata() const {
            CommandMetadata meta;
            meta.name = name();
            meta.version = Orcha::kVersion;
            meta.description = "No description available";
            return meta;
        }

        /**
         * @brief Validate parameters before execution.
         * @param params Parameters to validate.
         * @return Ok if valid, or Error with validation details.
         *
         * Default implementation validates based on metadata().
         */
        [[nodiscard]] virtual Result<void, ValidationError> validate(
            const Json& params) const {

            const auto& meta = metadata();

            for (const auto& param : meta.parameters) {
                if (param.required) {
                    if (!params.contains(param.name)) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Required parameter missing"));
                    }
                }

                // Type validation for present parameters
                if (params.contains(param.name)) {
                    const auto& value = params.at(param.name);

                    if (param.type == "string" && !value.is_string()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected string type"));
                    }
                    if (param.type == "int" && !value.is_number_integer()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected integer type"));
                    }
                    if (param.type == "bool" && !value.is_boolean()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected boolean type"));
                    }
                    if (param.type == "double" && !value.is_number()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected number type"));
                    }
                    if (param.type == "object" && !value.is_object()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected object type"));
                    }
                    if (param.type == "array" && !value.is_array()) {
                        return Result<void, ValidationError>::Err(
                            ValidationError(param.name, "Expected array type"));
                    }
                }
            }

            return Result<void, ValidationError>::Ok();
        }

        /**
         * @brief An optional interface this command implements, by id (e.g.
         *        "orcha.streaming/1"), or nullptr. Lets later features add
         *        interfaces without new virtuals here (an ABI bump). The
         *        pointer lives as long as the command.
         */
        [[nodiscard]] virtual void* query_extension(std::string_view id) {
            (void)id;
            return nullptr;
        }
    };

    /// query_extension() id of a command whose params are text for a reader:
    /// an object or list that a placeholder puts inside a string becomes JSON,
    /// with the run's secrets masked, rather than "<non-scalar>". Any non-null
    /// answer turns it on; the pointer is not used.
    inline constexpr std::string_view kJsonTextParams = "orcha.params.json_text/1";

    /**
     * @brief Plugin ABI version.
     *
     * Bumped whenever ICommand's layout changes (e.g. a new virtual). Plugins
     * export it via ORCHA_PLUGIN_ABI_EXPORT(); the registry refuses plugins
     * built against a different version instead of calling into a mismatched
     * vtable.
     *
     * 2: added ICommand::execute_with_control.
     * 3: added ICommand::rollback_with_control and query_extension;
     *    ExecutionControl carries the attempt, an idempotency key, the
     *    step's output limit, whether the stop was seen and an IStepHost;
     *    CommandMetadata gained idempotency and extensions, CommandParameter
     *    a schema; plugins also export a build fingerprint
     *    (kPluginAbiFingerprint). Built to last: IStepHost grows by version,
     *    commands by query_extension, metadata by extensions.
     */
    inline constexpr int kPluginAbiVersion = 3;

#if !defined(NLOHMANN_JSON_VERSION_MAJOR) || !defined(NLOHMANN_JSON_ABI_TAGS)
#error "core/ICommand.hpp needs nlohmann/json (through utils/Json.hpp) for the plugin ABI fingerprint"
#endif
    static_assert(__cplusplus >= 202002L, "Orcha plugins are built as C++20 or later");

    namespace detail {
#define ORCHA_ABI_STR2(x) #x
#define ORCHA_ABI_STR(x) ORCHA_ABI_STR2(x)
        /// A fingerprint built at compile time (no allocation, no globals).
        struct AbiFingerprint {
            char text[192]{};
            std::size_t length = 0;
            constexpr AbiFingerprint& add(const char* s) {
                while (*s && length + 1 < sizeof text) text[length++] = *s++;
                return *this;
            }
            constexpr AbiFingerprint& add(long long v) {
                char digits[24]{};
                int n = 0;
                const bool negative = v < 0;
                unsigned long long u = negative ? 0ULL - static_cast<unsigned long long>(v)
                                                : static_cast<unsigned long long>(v);
                do { digits[n++] = static_cast<char>('0' + u % 10); u /= 10; } while (u != 0);
                if (negative) add("-");
                while (n > 0 && length + 1 < sizeof text) text[length++] = digits[--n];
                return *this;
            }
        };

        /**
         * What must match for objects (std::string, nlohmann::json,
         * exceptions) to cross the plugin boundary safely. Release numbers
         * count at major level (a toolchain patch update keeps plugins
         * loading); the switches that change layout count exactly: the
         * standard library's ABI namespace / dual ABI / debug mode and
         * nlohmann/json's ABI tags (JSON_DIAGNOSTICS etc.).
         */
        constexpr AbiFingerprint make_abi_fingerprint() {
            AbiFingerprint f;
#if defined(_LIBCPP_VERSION)
            // _LIBCPP_VERSION is MMmmpp since LLVM 16, Mmmpp before.
            f.add("libc++-").add(static_cast<long long>(_LIBCPP_VERSION >= 100000 ? _LIBCPP_VERSION / 10000
                                                                                 : _LIBCPP_VERSION / 1000))
             .add("-" ORCHA_ABI_STR(_LIBCPP_ABI_NAMESPACE));
#elif defined(__GLIBCXX__)
            f.add("libstdc++-").add(static_cast<long long>(_GLIBCXX_RELEASE))
             .add("-cxx11abi" ORCHA_ABI_STR(_GLIBCXX_USE_CXX11_ABI));
#if defined(_GLIBCXX_DEBUG)
            f.add("-debug");
#endif
#elif defined(_MSC_VER)
            f.add("msvc-").add(static_cast<long long>(_MSC_VER / 100));
#if defined(_ITERATOR_DEBUG_LEVEL)
            f.add("-idl").add(static_cast<long long>(_ITERATOR_DEBUG_LEVEL));
#endif
#else
            f.add("unknown");
#endif
            f.add(";cxx20+;nlohmann-json-").add(static_cast<long long>(NLOHMANN_JSON_VERSION_MAJOR))
             .add("-" ORCHA_ABI_STR(NLOHMANN_JSON_ABI_TAGS));
            return f;
        }
#undef ORCHA_ABI_STR
#undef ORCHA_ABI_STR2
    } // namespace detail

    /// This build's fingerprint; the registry refuses a plugin whose
    /// fingerprint (its orcha_plugin_abi_fingerprint()) differs.
    inline constexpr detail::AbiFingerprint kPluginAbiFingerprintText = detail::make_abi_fingerprint();
    inline constexpr const char* kPluginAbiFingerprint = kPluginAbiFingerprintText.text;
    static_assert(kPluginAbiFingerprintText.length + 1 < sizeof kPluginAbiFingerprintText.text,
                  "the ABI fingerprint was truncated: enlarge AbiFingerprint::text");

    /**
     * @brief Factory function type for creating commands.
     *
     * Plugins must export a function with this signature named "create_command".
     */
    extern "C" {
        typedef ICommand* (*CreateCommandFunc)();

        /**
         * @brief Optional destructor export ("destroy_command").
         *
         * When a plugin exports it, the host destroys commands through it so
         * the object is freed by the allocator that created it. Without it the
         * host falls back to `delete` (virtual destructor).
         */
        typedef void (*DestroyCommandFunc)(ICommand*);

        /// Required export ("orcha_plugin_abi_version"); see kPluginAbiVersion.
        typedef int (*PluginAbiVersionFunc)();

        /// Required export since ABI 3 ("orcha_plugin_abi_fingerprint").
        typedef const char* (*PluginAbiFingerprintFunc)();
    }

} // namespace Orcha::Core

/**
 * @brief Export the plugin ABI version. Every plugin must expand this once at
 *        namespace scope, next to create_command().
 */
#define ORCHA_PLUGIN_ABI_EXPORT()                                   \
    extern "C" int orcha_plugin_abi_version() {                     \
        return ::Orcha::Core::kPluginAbiVersion;                    \
    }                                                               \
    extern "C" const char* orcha_plugin_abi_fingerprint() {         \
        /* evaluated in the plugin, a copy of its own */               \
        static constexpr ::Orcha::Core::detail::AbiFingerprint fp =    \
            ::Orcha::Core::detail::make_abi_fingerprint();              \
        return fp.text;                                                 \
    }
