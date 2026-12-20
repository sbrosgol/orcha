//
// WorkflowEngine.cpp - Refactored workflow engine implementation
// Created as part of architectural improvements
//

#include "WorkflowEngine.hpp"
#include "../core/Json.hpp"
#include "ExecutionContext.hpp"
#include "IdempotencyKey.hpp"
#include "../utils/YamlJson.hpp"
#include <fstream>
#include <iterator>
#include <regex>
#include <algorithm>
#include <charconv>
#include <ranges>
#include <condition_variable>
#include <future>
#include <mutex>
#include <random>
#include <cstdint>
#include <cstdio>

namespace Orcha::Workflow {

    // ============================================================================
    // SyncStepExecutor Implementation
    // ============================================================================

    WorkflowStepResult SyncStepExecutor::execute_step(
        const std::shared_ptr<Core::ICommand>& cmd,
        const Orcha::Json& params,
        const Core::ExecutionControl& control) {

        WorkflowStepResult result;
        result.command_name = cmd->name();

        try {
            // Validate parameters first
            auto validation = cmd->validate(params);
            if (!validation.is_ok()) {
                result.success = false;
                result.error_message = "Validation failed for parameter '" +
                    validation.error().parameter_name + "': " +
                    validation.error().message;
                result.failure = StepFailure::Validation;
                return result;
            }

            result.output = cmd->execute_with_control(params, control);

            // Commands may report failure in-band instead of throwing:
            // { "success": false, "error": "..." }. Honour it, otherwise a
            // failed shell command / HTTP 500 would count as a successful step.
            const auto& out = result.output;
            if (out.is_object() && out.contains("success") &&
                out.at("success").is_boolean() && !out.at("success").get<bool>()) {
                result.success = false;
                result.error_message =
                    (out.contains("error") && out.at("error").is_string())
                        ? out.at("error").get<std::string>()
                        : "Command reported failure";
                result.failure = StepFailure::Command;
                return result;
            }
            result.success = true;
        } catch (const std::exception& ex) {
            result.success = false;
            result.error_message = ex.what();
            result.failure = StepFailure::Command;
        } catch (...) {
            result.success = false;
            result.error_message = "Unknown error during command execution";
            result.failure = StepFailure::Command;
        }

        return result;
    }

    // ============================================================================
    // PlaceholderResolver Implementation
    // ============================================================================

    namespace {
        const std::regex& placeholder_pattern();
        std::optional<size_t> parse_position(const std::ssub_match& m);
    }

    Orcha::Json PlaceholderResolver::resolve(
        const Orcha::Json& input,
        const std::vector<WorkflowStepResult>& previous_results,
        const Orcha::Json& inputs,
        bool typed_steps,
        const Orcha::Json& secrets) {

        if (input.is_string()) {
            const auto& str = input.get_ref<const std::string&>();
            // A string that is exactly one placeholder may stand for the
            // value itself, with its type (an integer input stays an integer).
            std::smatch whole;
            if (str.size() > 4 && str.starts_with("{{") &&
                std::regex_match(str, whole, placeholder_pattern())) {
                if (whole[4].matched && !inputs.is_null()) {
                    return navigate_output(inputs, "." + whole[4].str() + whole[5].str());
                }
                if (typed_steps && !whole[4].matched && !whole[6].matched) {
                    const WorkflowStepResult* source = nullptr;
                    if (whole[1].matched) {
                        if (auto pos = parse_position(whole[1]); pos && *pos <= previous_results.size()) {
                            source = &previous_results[*pos - 1];
                        }
                    } else {
                        const std::string step_name = whole[2].str();
                        for (const auto& prev : std::views::reverse(previous_results)) {
                            if (!prev.name.empty() && prev.name == step_name) {
                                source = &prev;
                                break;
                            }
                        }
                    }
                    return source ? navigate_output(source->output, whole[3].str()) : Orcha::Json(nullptr);
                }
            }
            return resolve_string(str, previous_results, inputs, secrets);
        }

        if (input.is_object()) {
            Orcha::Json out = Orcha::Json::object();
            for (const auto& [key, value] : input.items()) {
                out[key] = resolve(value, previous_results, inputs, typed_steps, secrets);
            }
            return out;
        }

        if (input.is_array()) {
            Orcha::Json out = Orcha::Json::array();
            for (const auto& elem : input) {
                out.push_back(resolve(elem, previous_results, inputs, typed_steps, secrets));
            }
            return out;
        }

        return input;
    }

    namespace {
        std::string utf8_prefix(const std::string& s, std::size_t max);

        /// The engine's services for one command call (IStepHost version 1).
        /// Callable from the command's helper threads (it keeps no state).
        class EngineStepHost final : public Core::IStepHost {
        public:
            EngineStepHost(std::string command, size_t step, std::shared_ptr<Utils::ILogger> logger,
                           std::shared_ptr<const Orcha::Json> secret_values = nullptr)
                : command_(std::move(command)), step_(step), logger_(std::move(logger)),
                  secrets_(ExecutionContext::capture().secrets), secret_values_(std::move(secret_values)) {}
            [[nodiscard]] int version() const noexcept override { return kVersion; }
            void report_progress(const Orcha::Json& progress) const override {
                if (logger_) {
                    logger_->debug("Step " + std::to_string(step_ + 1) + " (" + command_ + ") progress: " +
                                   utf8_prefix(mask_secrets(progress.dump(-1, ' ', false, Orcha::Json::error_handler_t::replace),
                                                            secrets_ ? *secrets_ : std::vector<std::string>{}), 512));
                }
            }
            void heartbeat() const override {}
            [[nodiscard]] std::optional<std::string> config(std::string_view) const override { return std::nullopt; }
            /// Only the secrets the workflow declares ("secrets"); they are
            /// masked in what the run reports, like {{secrets.*}}.
            [[nodiscard]] std::optional<std::string> secret(std::string_view name) const override {
                if (!secret_values_) return std::nullopt;
                const auto it = secret_values_->find(std::string(name));
                if (it == secret_values_->end() || !it->is_string()) return std::nullopt;
                return it->get<std::string>();
            }
        private:
            std::string command_;
            size_t step_;
            std::shared_ptr<Utils::ILogger> logger_;
            /// The run's, taken where the host is made (a step thread): the
            /// command may report progress from threads of its own.
            std::shared_ptr<const std::vector<std::string>> secrets_;
            std::shared_ptr<const Orcha::Json> secret_values_;   ///< declared secrets by name
        };

        /// 32 hex digits, for runs that are not stored.
        std::string random_run_id() {
            static std::mutex mutex;
            static std::mt19937_64 rng = [] {
                try {
                    return std::mt19937_64{(static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                                           std::random_device{}()};
                } catch (...) {
                    return std::mt19937_64{static_cast<std::uint64_t>(
                        std::chrono::steady_clock::now().time_since_epoch().count())};
                }
            }();
            std::lock_guard lock(mutex);
            char buf[33];
            std::snprintf(buf, sizeof buf, "%016llx%016llx",
                          static_cast<unsigned long long>(rng()), static_cast<unsigned long long>(rng()));
            return buf;
        }

        /// At most @p max bytes of @p s, never splitting a UTF-8 sequence.
        std::string utf8_prefix(const std::string& s, std::size_t max) {
            std::size_t n = std::min(s.size(), max);
            while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
            return s.substr(0, n);
        }

        /// Backoff before the attempt after @p failed, with the policy's jitter.
        std::int64_t backoff_delay_ms(const RetryPolicy& retry, int failed) {
            const std::int64_t base = retry.base_delay_ms(failed);
            if (!retry.full_jitter || base <= 0) return base;
            static std::mutex mutex;
            static std::mt19937_64 rng = [] {
                try {
                    return std::mt19937_64{std::random_device{}()};
                } catch (...) {   // no entropy source: jitter needs none
                    return std::mt19937_64{static_cast<std::uint64_t>(
                        std::chrono::steady_clock::now().time_since_epoch().count())};
                }
            }();
            std::lock_guard lock(mutex);
            return std::uniform_int_distribution<std::int64_t>(0, base)(rng);
        }


        // {{stepN.output.a.b}}  -> group 1 = N
        // {{steps.<name>.output.a.b}} -> group 2 = name ("steps." prefix avoids
        // any clash with the positional "stepN" form). Group 3 = the WHOLE
        // dotted field path (a repeated capturing group would only keep its
        // last iteration).
        // {{inputs.<name>.a.b}} -> group 4 = name, group 5 = the path after it.
        const std::regex& placeholder_pattern() {
            static const std::regex re(
                R"(\{\{(?:(?:step(\d+)|steps\.([A-Za-z_]\w*))\.output((?:\.\w+)*)|inputs\.([A-Za-z_]\w*)((?:\.\w+)*)|secrets\.([A-Za-z_][A-Za-z0-9_.-]{0,127}))\}\})");
            return re;
        }

        /// Parse a 1-based step position; nullopt on overflow or 0.
        std::optional<size_t> parse_position(const std::ssub_match& m) {
            size_t value = 0;
            const char* first = &*m.first;
            const char* last = first + m.length();
            auto [ptr, ec] = std::from_chars(first, last, value);
            if (ec != std::errc{} || ptr != last || value == 0) {
                return std::nullopt;
            }
            return value;
        }

        /// For References::positions: the number as written, 0 for
        /// {{step0...}}, kPositionOutOfRange if it does not fit a size_t.
        size_t position_or_sentinel(const std::ssub_match& m) {
            size_t value = 0;
            const char* first = &*m.first;
            const char* last = first + m.length();
            auto [ptr, ec] = std::from_chars(first, last, value);
            if (ec != std::errc{} || ptr != last) {
                return PlaceholderResolver::kPositionOutOfRange;
            }
            return value;
        }

    } // namespace

    std::string PlaceholderResolver::resolve_string(
        const std::string& input,
        const std::vector<WorkflowStepResult>& previous_results,
        const Orcha::Json& inputs,
        const Orcha::Json& secrets) {

        // Single left-to-right pass over the ORIGINAL input. Substituted text
        // is never re-scanned, so a step output that itself contains
        // "{{step1.output...}}" cannot cause re-expansion or an endless loop.
        std::string result;
        result.reserve(input.size());
        size_t copied_up_to = 0;

        const auto& re = placeholder_pattern();
        for (std::sregex_iterator it(input.begin(), input.end(), re), end; it != end; ++it) {
            const std::smatch& match = *it;
            result.append(input, copied_up_to,
                          static_cast<size_t>(match.position(0)) - copied_up_to);
            copied_up_to = static_cast<size_t>(match.position(0) + match.length(0));

            if (match[6].matched) {
                const auto it = secrets.is_object() ? secrets.find(match[6].str()) : secrets.end();
                // Without a "secrets" declaration: plain text, as before.
                result += (secrets.is_object() && it != secrets.end() && it->is_string())
                    ? it->get<std::string>() : match.str(0);
                continue;
            }
            if (match[4].matched) {
                if (inputs.is_null()) {
                    // No inputs declared: plain text, as before inputs existed.
                    result += match.str(0);
                } else {
                    const auto value = navigate_output(inputs, "." + match[4].str() + match[5].str());
                    // Exact numbers (0.1, not 0.100000); no overflow for large ones.
                    result += value.is_number() ? value.dump() : json_value_to_string(value);
                }
                continue;
            }
            const std::string field_path = match[3].str();
            const WorkflowStepResult* source = nullptr;

            if (match[1].matched) {
                if (auto pos = parse_position(match[1]);
                    pos && *pos <= previous_results.size()) {
                    source = &previous_results[*pos - 1];
                }
            } else {
                // Walk in reverse so the MOST RECENT step with this name wins
                // when names are duplicated (consistent with the dependency
                // analysis, which also binds a name to its latest step).
                const std::string step_name = match[2].str();
                for (const auto& prev : std::views::reverse(previous_results)) {
                    if (!prev.name.empty() && prev.name == step_name) {
                        source = &prev;
                        break;
                    }
                }
            }

            if (source) {
                result += json_value_to_string(navigate_output(source->output, field_path));
            }
        }
        result.append(input, copied_up_to);
        return result;
    }

    PlaceholderResolver::References PlaceholderResolver::references(const Orcha::Json& input) {
        References refs;
        collect_references(input, refs);
        return refs;
    }

    void PlaceholderResolver::collect_references(const Orcha::Json& input, References& out) {
        if (input.is_string()) {
            const auto& str = input.get_ref<const std::string&>();
            const auto& re = placeholder_pattern();
            for (std::sregex_iterator it(str.begin(), str.end(), re), end; it != end; ++it) {
                if ((*it)[4].matched) {
                    out.inputs.push_back((*it)[4].str());
                } else if ((*it)[6].matched) {
                    out.secrets.push_back((*it)[6].str());
                } else if ((*it)[1].matched) {
                    out.positions.push_back(position_or_sentinel((*it)[1]));
                } else {
                    out.names.push_back((*it)[2].str());
                }
            }
        } else if (input.is_structured()) {
            for (const auto& elem : input) {
                collect_references(elem, out);
            }
        }
    }

    Orcha::Json PlaceholderResolver::navigate_output(
        const Orcha::Json& output,
        const std::string& field_path) {

        if (field_path.empty()) {
            return output;
        }

        Orcha::Json current = output;
        size_t start = 1;  // Skip leading dot

        while (start < field_path.size()) {
            size_t next = field_path.find('.', start);
            std::string key = field_path.substr(
                start, next == std::string::npos ? std::string::npos : next - start);

            if (current.is_object() && current.contains(key)) {
                current = current.at(key);
            } else {
                return Orcha::Json(nullptr);
            }

            start = (next == std::string::npos) ? field_path.size() : next + 1;
        }

        return current;
    }

    std::string PlaceholderResolver::json_value_to_string(
        const Orcha::Json& value) {

        if (value.is_null()) {
            return "";
        }
        if (value.is_string()) {
            return value.get<std::string>();
        }
        if (value.is_number_unsigned()) {
            return std::to_string(value.get<unsigned long long>());
        }
        if (value.is_number_integer()) {
            return std::to_string(value.get<long long>());
        }
        if (value.is_number_float()) {
            return std::to_string(value.get<double>());
        }
        if (value.is_boolean()) {
            return value.get<bool>() ? "true" : "false";
        }

        return "<non-scalar>";
    }

    // ============================================================================
    // WorkflowEngine Implementation
    // ============================================================================

    WorkflowEngine::WorkflowEngine(
        std::shared_ptr<Core::ICommandRegistry> registry,
        std::shared_ptr<IStepExecutor> executor,
        std::shared_ptr<Utils::ILogger> logger,
        EngineOptions options)
        : registry_(std::move(registry))
        , executor_(std::move(executor))
        , logger_(std::move(logger))
        , options_(std::move(options))
        , breakers_(options_.circuit_breakers
                        ? options_.circuit_breakers
                        : std::make_shared<Core::CircuitBreakerRegistry>()) {

        if (!executor_) {
            executor_ = std::make_shared<SyncStepExecutor>();
        }
    }

    WorkflowEngine::WorkflowEngine(std::shared_ptr<Core::ICommandRegistry> registry)
        : WorkflowEngine(std::move(registry), std::make_shared<SyncStepExecutor>(), nullptr) {}

    namespace {

        /// For each step, the earlier steps whose output it references.
        std::vector<std::vector<size_t>> step_dependencies(const WorkflowDefinition& def) {
            std::vector<std::vector<size_t>> deps(def.steps.size());
            for (size_t i = 0; i < def.steps.size(); ++i) {
                const auto refs = PlaceholderResolver::references(def.steps[i].params);
                for (size_t pos : refs.positions) {
                    if (pos >= 1 && pos - 1 < i) {
                        deps[i].push_back(pos - 1);
                    }
                }
                for (const auto& name : refs.names) {
                    // Bind to the latest earlier step with this name.
                    for (size_t j = i; j-- > 0;) {
                        if (def.steps[j].name == name) {
                            deps[i].push_back(j);
                            break;
                        }
                    }
                }
            }
            return deps;
        }

    } // namespace

    std::int64_t RetryPolicy::base_delay_ms(int failed) const {
        double delay = static_cast<double>(initial_delay_ms);
        for (int k = 1; k < failed && delay < static_cast<double>(max_delay_ms); ++k) {
            delay *= multiplier;
        }
        return static_cast<std::int64_t>(std::min(delay, static_cast<double>(max_delay_ms)));
    }

    RetryPolicy RetryPolicy::from_json(const Json& json, const std::string& where) {
        if (!json.is_object()) {
            throw std::invalid_argument("'" + where + "' must be an object");
        }
        static const std::vector<std::string> known{"max_attempts", "initial_delay_ms", "multiplier",
                                                    "max_delay_ms", "jitter", "retry_on"};
        for (const auto& [key, _] : json.items()) {
            if (std::find(known.begin(), known.end(), key) == known.end()) {
                throw std::invalid_argument("'" + where + "' has unknown key '" + key +
                    "'; expected max_attempts, initial_delay_ms, multiplier, max_delay_ms, jitter, retry_on");
            }
        }
        const auto int_in = [&](const char* key, std::int64_t lo, std::int64_t hi, std::int64_t fallback) {
            if (!json.contains(key)) return fallback;
            const auto& v = json.at(key);
            const auto bad = [&] {
                return std::invalid_argument("'" + where + "." + key + "' must be an integer from " +
                                             std::to_string(lo) + " to " + std::to_string(hi));
            };
            if (!v.is_number_integer()) throw bad();
            // Parsed JSON stores non-negative numbers as unsigned.
            if (v.is_number_unsigned() && v.get<std::uint64_t>() > static_cast<std::uint64_t>(hi)) throw bad();
            const auto n = v.is_number_unsigned() ? static_cast<std::int64_t>(v.get<std::uint64_t>())
                                                  : v.get<std::int64_t>();
            if (n < lo || n > hi) throw bad();
            return n;
        };
        RetryPolicy p;
        p.max_attempts = static_cast<int>(int_in("max_attempts", 1, kMaxAttempts, p.max_attempts));
        p.initial_delay_ms = int_in("initial_delay_ms", 0, kMaxDelayMs, p.initial_delay_ms);
        p.max_delay_ms = int_in("max_delay_ms", 0, kMaxDelayMs,
                                std::max(p.max_delay_ms, p.initial_delay_ms));
        if (p.max_delay_ms < p.initial_delay_ms) {
            throw std::invalid_argument("'" + where + ".max_delay_ms' must be at least initial_delay_ms");
        }
        if (json.contains("multiplier")) {
            const auto& v = json.at("multiplier");
            if (!v.is_number() || !(v.get<double>() >= 1.0 && v.get<double>() <= 10.0)) {   // NaN fails
                throw std::invalid_argument("'" + where + ".multiplier' must be a number from 1 to 10");
            }
            p.multiplier = v.get<double>();
        }
        if (json.contains("jitter")) {
            const auto& v = json.at("jitter");
            if (!v.is_string() || (v != "full" && v != "none")) {
                throw std::invalid_argument("'" + where + ".jitter' must be \"full\" or \"none\"");
            }
            p.full_jitter = v == "full";
        }
        if (json.contains("retry_on")) {
            const auto& v = json.at("retry_on");
            const auto bad = std::invalid_argument("'" + where +
                ".retry_on' must be a non-empty array of \"error\" and \"timeout\"");
            if (!v.is_array() || v.empty() || v.size() > 2) throw bad;
            p.retry_on_error = p.retry_on_timeout = false;
            for (const auto& e : v) {
                if (e == "error" && !p.retry_on_error) p.retry_on_error = true;
                else if (e == "timeout" && !p.retry_on_timeout) p.retry_on_timeout = true;
                else throw bad;
            }
        }
        return p;
    }

    namespace {
        const std::vector<std::string>& input_types() {
            static const std::vector<std::string> types{"string", "integer", "number", "boolean",
                                                        "object", "array", "any"};
            return types;
        }

        /// "an integer", "a string", ... for messages.
        std::string with_article(const std::string& type) {
            if (type == "any") return "any value";
            if (type == "integer" || type == "object" || type == "array") return "an " + type;
            return "a " + type;
        }

        /// "a string", "an integer", ... : what @p value is, never what it says.
        std::string json_kind(const Json& value) {
            if (value.is_string()) return "a string";
            if (value.is_number_integer()) return "an integer";
            if (value.is_number()) return "a number";
            if (value.is_boolean()) return "a boolean";
            if (value.is_object()) return "an object";
            if (value.is_array()) return "an array";
            return "null";
        }

        bool valid_io_name(const std::string& name) {
            static const std::regex re(R"([A-Za-z_][A-Za-z0-9_]*)");
            return !name.empty() && name.size() <= kMaxInputNameLength && std::regex_match(name, re);
        }

        std::map<std::string, WorkflowInput> parse_inputs(const Json& json) {
            if (!json.is_object()) {
                throw std::invalid_argument("'inputs' must be an object mapping input names to declarations");
            }
            if (json.size() > kMaxWorkflowInputs) {
                throw std::invalid_argument("'inputs' declares " + std::to_string(json.size()) +
                                            " inputs; at most " + std::to_string(kMaxWorkflowInputs) + " are allowed");
            }
            std::map<std::string, WorkflowInput> out;
            for (const auto& [name, decl] : json.items()) {
                const std::string where = "'inputs." + name + "'";
                if (!valid_io_name(name)) {
                    throw std::invalid_argument(where + ": input names must match [A-Za-z_][A-Za-z0-9_]* (at most " +
                                                std::to_string(kMaxInputNameLength) + " characters)");
                }
                if (!decl.is_object()) {
                    throw std::invalid_argument(where + " must be an object with optional type, default, description");
                }
                WorkflowInput input;
                for (const auto& [key, value] : decl.items()) {
                    if (key == "type") {
                        const auto& types = input_types();
                        if (!value.is_string() ||
                            std::find(types.begin(), types.end(), value.get<std::string>()) == types.end()) {
                            throw std::invalid_argument("'inputs." + name +
                                ".type' must be one of string, integer, number, boolean, object, array, any");
                        }
                        input.type = value.get<std::string>();
                    } else if (key == "description") {
                        if (!value.is_string()) {
                            throw std::invalid_argument("'inputs." + name + ".description' must be a string");
                        }
                        input.description = value.get<std::string>();
                    } else if (key == "default") {
                        input.default_value = value;
                    } else if (key == "sensitive") {
                        if (!value.is_boolean()) {
                            throw std::invalid_argument("'inputs." + name + ".sensitive' must be true or false");
                        }
                        input.sensitive = value.get<bool>();
                    } else {
                        throw std::invalid_argument(where + " has unknown key '" + key +
                                                    "'; expected type, default, description, sensitive");
                    }
                }
                if (input.sensitive && input.type != "string") {
                    // Masking finds text; numbers, booleans and nested values it cannot hide reliably.
                    throw std::invalid_argument("'inputs." + name + "' is sensitive, so its type must be string");
                }
                if (input.sensitive && input.default_value && !input.default_value->is_null()) {
                    // The definition is stored and shown in clear.
                    throw std::invalid_argument("'inputs." + name + "' is sensitive, so it cannot have a default "
                                                "(it would be stored in the definition in clear); pass the value "
                                                "as an argument, or use default: null to make it optional");
                }
                // null is a valid default of any type: the input is optional.
                if (input.default_value && !input.accepts(*input.default_value)) {
                    throw std::invalid_argument("'inputs." + name + ".default' must be " + with_article(input.type));
                }
                out.emplace(name, std::move(input));
            }
            return out;
        }

        Json parse_outputs(const Json& json) {
            if (!json.is_object()) {
                throw std::invalid_argument("'outputs' must be an object mapping output names to values");
            }
            if (json.size() > kMaxWorkflowInputs) {
                throw std::invalid_argument("'outputs' declares " + std::to_string(json.size()) +
                                            " outputs; at most " + std::to_string(kMaxWorkflowInputs) + " are allowed");
            }
            for (const auto& [name, _] : json.items()) {
                if (!valid_io_name(name)) {
                    throw std::invalid_argument("'outputs." + name + "': output names must match "
                                                "[A-Za-z_][A-Za-z0-9_]* (at most " +
                                                std::to_string(kMaxInputNameLength) + " characters)");
                }
            }
            return json;
        }
    } // namespace

    std::vector<std::string> sensitive_values(const WorkflowDefinition& definition, const Json& bound) {
        std::vector<std::string> out;
        if (!bound.is_object()) return out;
        for (const auto& [name, input] : definition.inputs) {
            if (!input.sensitive) continue;
            const auto it = bound.find(name);
            if (it == bound.end() || !it->is_string()) continue;
            const auto& value = it->get_ref<const std::string&>();
            out.push_back(value);
            // As it appears inside serialized JSON (quotes, backslashes, control characters).
            const auto quoted = it->dump(-1, ' ', false, Json::error_handler_t::replace);
            if (quoted.size() > 2 && quoted.compare(1, quoted.size() - 2, value) != 0) {
                out.push_back(quoted.substr(1, quoted.size() - 2));
            }
        }
        return out;
    }

    Json redact_inputs(const WorkflowDefinition& definition, const Json& bound,
                       const std::vector<std::string>& inherited) {
        if (!bound.is_object()) return bound;
        std::vector<std::string> secrets = inherited;
        const auto own = sensitive_values(definition, bound);
        secrets.insert(secrets.end(), own.begin(), own.end());
        normalize_secrets(secrets);
        Json out = bound;
        for (auto& [name, value] : out.items()) {
            if (value.is_null()) continue;
            const auto input = definition.inputs.find(name);
            const bool sensitive = input != definition.inputs.end() && input->second.sensitive;
            // A short secret is not masked inside text, but a value equal to one is.
            const bool equal_secret = value.is_string() &&
                std::find(secrets.begin(), secrets.end(), value.get_ref<const std::string&>()) != secrets.end();
            if (sensitive || equal_secret) {
                value = std::string(kRedacted);
            } else {
                mask_secrets(value, secrets);   // e.g. "Bearer <parent's token>", nested fields
            }
        }
        return out;
    }

    void normalize_secrets(std::vector<std::string>& secrets) {
        std::erase_if(secrets, [](const std::string& s) { return s.empty(); });
        std::sort(secrets.begin(), secrets.end(), [](const std::string& a, const std::string& b) {
            return a.size() != b.size() ? a.size() > b.size() : a < b;
        });
        secrets.erase(std::unique(secrets.begin(), secrets.end()), secrets.end());
    }

    std::string mask_secrets(std::string text, const std::vector<std::string>& secrets) {
        // Every match of every secret in the original text, merged, then one
        // copy: overlapping secrets are hidden whole, and the cost stays
        // linear in the text whatever the number of matches.
        std::vector<std::pair<std::size_t, std::size_t>> spans;
        for (const auto& secret : secrets) {
            if (secret.size() < kMinMaskedSecretLength) continue;
            for (std::size_t at = text.find(secret); at != std::string::npos; at = text.find(secret, at + 1)) {
                spans.emplace_back(at, at + secret.size());
            }
        }
        if (spans.empty()) return text;
        std::sort(spans.begin(), spans.end());
        std::string out;
        out.reserve(text.size());
        std::size_t copied = 0;
        for (std::size_t i = 0; i < spans.size();) {
            auto [begin, end] = spans[i];
            for (++i; i < spans.size() && spans[i].first <= end; ++i) end = std::max(end, spans[i].second);
            out.append(text, copied, begin - copied);
            out.append(kRedacted);
            copied = end;
        }
        out.append(text, copied, std::string::npos);
        return out;
    }

    void mask_secrets(Json& value, const std::vector<std::string>& secrets) {
        if (secrets.empty()) return;
        if (value.is_string()) {
            value = mask_secrets(value.get<std::string>(), secrets);
        } else if (value.is_structured()) {
            for (auto& item : value) mask_secrets(item, secrets);
        }
    }

    bool WorkflowInput::accepts(const Json& value) const {
        if (value.is_null() && default_value && default_value->is_null()) return true;
        if (type == "string") return value.is_string();
        if (type == "integer") return value.is_number_integer();
        if (type == "number") return value.is_number();
        if (type == "boolean") return value.is_boolean();
        if (type == "object") return value.is_object();
        if (type == "array") return value.is_array();
        return true;   // any
    }

    Json bind_inputs(const WorkflowDefinition& definition, const Json& arguments, std::size_t max_bytes) {
        if (!arguments.is_null() && !arguments.is_object()) {
            throw std::invalid_argument("'arguments' must be an object");
        }
        if (definition.inputs.empty()) {
            if (arguments.is_object() && !arguments.empty()) {
                throw std::invalid_argument("the workflow declares no inputs");
            }
            return Json(nullptr);
        }
        if (arguments.is_object()) {
            for (const auto& [name, _] : arguments.items()) {
                if (!definition.inputs.contains(name)) {
                    std::string declared;
                    for (const auto& [known, __] : definition.inputs) {
                        declared += (declared.empty() ? "" : ", ") + known;
                    }
                    throw std::invalid_argument("unknown input '" + utf8_prefix(name, 64) +
                                                "'; the workflow declares: " + declared);
                }
            }
        }
        Json bound = Json::object();
        for (const auto& [name, input] : definition.inputs) {
            if (arguments.is_object() && arguments.contains(name)) {
                const auto& value = arguments.at(name);
                if (!input.accepts(value)) {
                    // The value itself may be a secret: name its type only.
                    throw std::invalid_argument("input '" + name + "' must be " + with_article(input.type) +
                                                " (got " + json_kind(value) + ")");
                }
                bound[name] = value;
            } else if (input.default_value) {
                bound[name] = *input.default_value;
            } else {
                throw std::invalid_argument("input '" + name + "' is required");
            }
        }
        const auto bytes = bound.dump(-1, ' ', false, Json::error_handler_t::replace).size();
        if (bytes > max_bytes) {
            throw std::invalid_argument("arguments are " + std::to_string(bytes) + " bytes; the limit is " +
                                        std::to_string(max_bytes) + " (workflow.max_step_output_bytes)");
        }
        return bound;
    }

    std::optional<std::string> first_required_input(const WorkflowDefinition& definition) {
        for (const auto& [name, input] : definition.inputs) {
            if (input.required()) return name;
        }
        return std::nullopt;
    }

    WorkflowDefinition WorkflowDefinition::from_json(const Json& json) {
        WorkflowDefinition def;

        if (json.contains("name")) {
            def.name = json.at("name").get<std::string>();
        }
        if (json.contains("description")) {
            def.description = json.at("description").get<std::string>();
        }
        if (json.contains("timeout_ms")) {
            def.timeout_ms = parse_timeout_ms(json.at("timeout_ms"), "timeout_ms");
        }
        if (json.contains("rollback")) {
            const auto& rb = json.at("rollback");
            if (!rb.is_string()) {
                throw std::invalid_argument(
                    "'rollback' must be a string: none, reverse or best_effort");
            }
            def.rollback = parse_rollback_strategy(rb.get<std::string>());
        }
        if (json.contains("circuit_breaker")) {
            const auto& cb = json.at("circuit_breaker");
            if (!cb.is_boolean()) {
                throw std::invalid_argument("'circuit_breaker' must be true or false");
            }
            def.circuit_breaker = cb.get<bool>();
        }
        if (json.contains("inputs")) {
            def.inputs = parse_inputs(json.at("inputs"));
            def.declares_inputs = true;
        }
        if (json.contains("secrets")) {
            const auto& list = json.at("secrets");
            if (!list.is_array()) {
                throw std::invalid_argument("'secrets' must be an array of secret names");
            }
            if (list.size() > kMaxWorkflowInputs) {
                throw std::invalid_argument("'secrets' lists " + std::to_string(list.size()) +
                                            " names; at most " + std::to_string(kMaxWorkflowInputs) + " are allowed");
            }
            for (const auto& item : list) {
                if (!item.is_string() || !Core::valid_secret_name(item.get<std::string>())) {
                    throw std::invalid_argument("'secrets' entries must be names matching "
                                                "[A-Za-z_][A-Za-z0-9_.-]* (at most 128 characters)");
                }
                const auto name = item.get<std::string>();
                if (std::find(def.secrets.begin(), def.secrets.end(), name) != def.secrets.end()) {
                    throw std::invalid_argument("'secrets' lists '" + name + "' twice");
                }
                def.secrets.push_back(name);
            }
            def.declares_secrets = true;
        }
        if (json.contains("arguments")) {
            // Values belong to a run (POST /workflow's "arguments", a job's
            // run request), never to the stored definition.
            throw std::invalid_argument("'arguments' is not part of a workflow definition: pass the values "
                                        "when starting a run (POST /workflow \"arguments\" beside the "
                                        "definition, or {\"arguments\": ...} on POST /api/jobs/{id}/run)");
        }
        if (json.contains("outputs")) {
            def.outputs = parse_outputs(json.at("outputs"));
        }

        if (json.contains("steps") && json.at("steps").is_array()) {
            for (const auto& step_json : json.at("steps")) {
                WorkflowStep step;

                if (step_json.contains("command")) {
                    step.command_name = step_json.at("command").get<std::string>();
                }
                if (step_json.contains("params")) {
                    step.params = step_json.at("params");
                } else {
                    step.params = Json::object();
                }
                if (step_json.contains("parallel")) {
                    step.parallel = step_json.at("parallel").get<bool>();
                }
                if (step_json.contains("name")) {
                    step.name = step_json.at("name").get<std::string>();
                }
                if (step_json.contains("timeout_ms")) {
                    step.timeout_ms = parse_timeout_ms(step_json.at("timeout_ms"),
                                                       "steps[" + std::to_string(def.steps.size()) + "].timeout_ms");
                }
                if (step_json.contains("retry")) {
                    step.retry = RetryPolicy::from_json(step_json.at("retry"),
                                                        "steps[" + std::to_string(def.steps.size()) + "].retry");
                }

                def.steps.push_back(step);
            }
        }

        if (auto error = reference_error(def)) {
            throw std::invalid_argument(*error);
        }
        return def;
    }

    std::optional<std::string> reference_error(const WorkflowDefinition& definition) {
        constexpr const char* rule = "; a placeholder can only use the output of an earlier step";
        const auto undeclared_input = [&](const std::vector<std::string>& names) -> std::optional<std::string> {
            if (!definition.declares_inputs) return std::nullopt;   // plain text there
            for (const auto& name : names) {
                if (!definition.inputs.contains(name)) return name;
            }
            return std::nullopt;
        };
        for (size_t i = 0; i < definition.steps.size(); ++i) {
            const auto& step = definition.steps[i];
            const auto refs = PlaceholderResolver::references(step.params);
            const std::string who = "Step " + std::to_string(i + 1) + " (steps[" + std::to_string(i) + "])";
            if (const auto name = undeclared_input(refs.inputs)) {
                return who + " refers to input '" + *name + "' ({{inputs." + *name +
                       "}}), but the workflow declares no such input";
            }
            if (definition.declares_secrets) {
                for (const auto& name : refs.secrets) {
                    if (std::find(definition.secrets.begin(), definition.secrets.end(), name) ==
                        definition.secrets.end()) {
                        return who + " refers to secret '" + name + "' ({{secrets." + name +
                               "}}), but the workflow does not list it in \"secrets\"";
                    }
                }
            }
            for (size_t pos : refs.positions) {
                const std::string text = "{{step" + std::to_string(pos) + ".output...}}";
                if (pos == PlaceholderResolver::kPositionOutOfRange) {
                    return who + " refers to a step number that is out of range" + rule;
                }
                if (pos == 0) {
                    return who + " refers to step 0 (" + text + "); steps count from 1";
                }
                if (pos == i + 1) {
                    return who + " refers to its own output (" + text + ")" + rule;
                }
                if (pos > i + 1) {
                    return who + " refers to step " + std::to_string(pos) + " (" + text +
                           "), which comes after it" + rule;
                }
            }
            for (const auto& name : refs.names) {
                const auto before = definition.steps.begin() + static_cast<std::ptrdiff_t>(i);
                if (std::none_of(definition.steps.begin(), before,
                                 [&](const WorkflowStep& s) { return s.name == name; })) {
                    const std::string text = "{{steps." + name + ".output...}}";
                    return step.name == name
                        ? who + " refers to its own output (" + text + ")" + rule
                        : who + " refers to step '" + name + "' (" + text +
                              "), but no earlier step has that name";
                }
            }
        }
        // Outputs are evaluated after every step: any step will do.
        if (definition.outputs) {
            const size_t count = definition.steps.size();
            for (const auto& [output, value] : definition.outputs->items()) {
                const auto refs = PlaceholderResolver::references(value);
                const std::string who = "Output '" + output + "'";
                if (definition.declares_secrets && !refs.secrets.empty()) {
                    return who + " refers to secret '" + refs.secrets.front() +
                           "': outputs are returned to callers, so they cannot hold secrets";
                }
                if (const auto name = undeclared_input(refs.inputs)) {
                    return who + " refers to input '" + *name + "' ({{inputs." + *name +
                           "}}), but the workflow declares no such input";
                }
                for (size_t pos : refs.positions) {
                    if (pos == PlaceholderResolver::kPositionOutOfRange || pos == 0 || pos > count) {
                        const std::string text = pos == PlaceholderResolver::kPositionOutOfRange
                            ? std::string("{{stepN.output...}}") : "{{step" + std::to_string(pos) + ".output...}}";
                        return who + " refers to step " +
                               (pos == PlaceholderResolver::kPositionOutOfRange ? std::string("N")
                                                                                : std::to_string(pos)) +
                               " (" + text + "), but the workflow has " + std::to_string(count) +
                               (count == 1 ? " step" : " steps") + " (counted from 1)";
                    }
                }
                for (const auto& name : refs.names) {
                    if (std::none_of(definition.steps.begin(), definition.steps.end(),
                                     [&](const WorkflowStep& s) { return s.name == name; })) {
                        return who + " refers to step '" + name + "' ({{steps." + name +
                               ".output...}}), but no step has that name";
                    }
                }
            }
        }
        return std::nullopt;
    }

    WorkflowResult WorkflowEngine::execute(const WorkflowDefinition& definition,
                                           const Orcha::Json& arguments) {
        // Secrets of this run (its sensitive inputs) and of any enclosing
        // run: installed for the steps (masked in logs and nested runs), then
        // masked out of everything the result reports.
        const std::vector<std::string> inherited = ExecutionContext::secrets();
        auto secrets = std::make_shared<std::vector<std::string>>(inherited);
        std::vector<std::string> own;
        try {
            own = sensitive_values(definition, bind_inputs(definition, arguments, options_.max_step_output_bytes));
        } catch (const std::exception&) {}   // run_workflow reports the binding error (no values in it)
        secrets->insert(secrets->end(), own.begin(), own.end());
        normalize_secrets(*secrets);
        normalize_secrets(own);
        std::erase_if(own, [&](const std::string& s) {
            return std::find(inherited.begin(), inherited.end(), s) != inherited.end();
        });
        ExecutionContext::SecretsScope secrets_scope(secrets);

        // Declared secrets: read now (a rotated value is picked up by the next
        // run), masked like sensitive inputs; a missing one fails the run
        // before any step runs.
        std::shared_ptr<const Orcha::Json> secret_values;
        if (definition.declares_secrets) {
            auto values = std::make_shared<Orcha::Json>(Orcha::Json::object());
            // Callers see no paths or prefixes (configuration); the log does.
            const auto fail = [&](const std::string& name, const std::string& why, const std::string& detail) {
                WorkflowResult failed;
                failed.success = false;
                failed.error_message = "Secret '" + name + "' " + why;
                if (logger_) logger_->warn(failed.error_message + detail);
                return failed;
            };
            for (const auto& name : definition.secrets) {
                if (!options_.secrets) {
                    return fail(name, "is not available: no secrets provider is configured "
                                      "(secrets.directory, secrets.env_prefix)", "");
                }
                std::optional<std::string> value;
                try {
                    value = options_.secrets->get(name);
                } catch (const Core::SecretReadError& ex) {
                    return fail(name, std::string("cannot be used: ") + ex.what(),
                                " (looked for " + options_.secrets->describe() + ")");
                }
                if (!value) {
                    return fail(name, "is not available (the server log says where it was looked for)",
                                ": expected " + options_.secrets->describe());
                }
                (*values)[name] = *value;
                own.push_back(*value);
                secrets->push_back(std::move(*value));
            }
            normalize_secrets(*secrets);
            normalize_secrets(own);
            // A secret the enclosing run also has is not hidden from it
            // (run_job returns real values; that run masks what it stores).
            std::erase_if(own, [&](const std::string& s) {
                return std::find(inherited.begin(), inherited.end(), s) != inherited.end();
            });
            secret_values = std::move(values);
        }

        WorkflowResult result;
        try {
            result = run_workflow(definition, arguments, secret_values);
        } catch (const std::exception& ex) {
            throw std::runtime_error(mask_secrets(ex.what(), *secrets));
        }
        // For a caller that is itself a run (run_job): the enclosing run's
        // secrets stay usable, as with inline steps (that run masks what it
        // stores); only this run's own are hidden from it.
        result.caller_outputs = result.outputs;
        mask_secrets(result.caller_outputs, own);
        if (!secrets->empty()) {
            const auto& s = *secrets;
            result.error_message = mask_secrets(std::move(result.error_message), s);
            mask_secrets(result.outputs, s);
            for (auto& step : result.step_results) {
                step.error_message = mask_secrets(std::move(step.error_message), s);
                mask_secrets(step.output, s);
                if (step.rollback) step.rollback->message = mask_secrets(std::move(step.rollback->message), s);
                for (auto& attempt : step.failed_attempts) attempt.error = mask_secrets(std::move(attempt.error), s);
            }
        }
        result.inputs = redact_inputs(definition, result.inputs, ExecutionContext::secrets());
        return result;
    }

    std::string WorkflowEngine::masked(std::string text) {
        return mask_secrets(std::move(text), ExecutionContext::secrets());
    }

    WorkflowResult WorkflowEngine::run_workflow(const WorkflowDefinition& definition,
                                                const Orcha::Json& arguments,
                                                const std::shared_ptr<const Orcha::Json>& secret_values) {
        static const Orcha::Json no_secrets(nullptr);
        const Orcha::Json& secrets_json = secret_values ? *secret_values : no_secrets;
        using Clock = Core::ExecutionControl::Clock;
        using std::chrono::milliseconds;

        const size_t step_count = definition.steps.size();
        const auto deps = step_dependencies(definition);

        // Run id behind each step's idempotency key: the stored run's id, or
        // a fresh one for a run that is not stored (CLI).
        const std::string key_run_id = ExecutionContext::run_id().empty()
            ? random_run_id() : ExecutionContext::run_id();

        // Whole-run deadline, if the workflow sets timeout_ms.
        const auto started = Clock::now();
        const std::optional<milliseconds> run_limit =
            definition.timeout_ms && *definition.timeout_ms > 0
                ? std::optional(milliseconds(*definition.timeout_ms)) : std::nullopt;
        std::optional<Clock::time_point> run_deadline =
            run_limit ? std::optional(started + *run_limit) : std::nullopt;
        // A nested run (run_job) must finish within the calling step's deadline.
        bool inherited_deadline_binds = false;
        if (const auto inherited = ExecutionContext::deadline();
            inherited && (!run_deadline || *inherited < *run_deadline)) {
            run_deadline = inherited;
            inherited_deadline_binds = true;
        }

        // The run is cancelled by the engine's token (shutdown) or by the
        // enclosing run's token when this is a nested run_job. Installing the
        // run token in the ExecutionContext lets nested runs inherit it.
        // The engine also stops it itself when a step fails, so steps still
        // running beside the failed one are cancelled.
        std::stop_source run_stop;
        const std::stop_token parent_stop = ExecutionContext::stop_token();
        std::stop_callback on_engine_cancel(options_.cancel, [&run_stop] { run_stop.request_stop(); });
        std::stop_callback on_parent_cancel(parent_stop, [&run_stop] { run_stop.request_stop(); });
        const auto cancelled_from_outside = [&] {
            return options_.cancel.stop_requested() || parent_stop.stop_requested();
        };
        ExecutionContext::StopScope stop_scope(run_stop.get_token());

        WorkflowResult result;
        // Bounded before anything runs: a workflow is only as large as allowed.
        if (step_count > options_.max_steps) {
            result.success = false;
            result.error_message = "The workflow has " + std::to_string(step_count) +
                " steps; the limit is " + std::to_string(options_.max_steps) + " (workflow.max_steps)";
            if (logger_) logger_->warn(result.error_message);
            return result;
        }
        // Definitions from from_json are already checked; built ones may not be.
        if (auto error = reference_error(definition)) {
            result.success = false;
            result.error_message = "Invalid workflow: " + *error;
            if (logger_) logger_->warn(result.error_message);
            return result;
        }
        // The run's inputs: bound (and checked) again here, since not every
        // caller binds first (the CLI, the scheduler, stored runs).
        try {
            result.inputs = bind_inputs(definition, arguments, options_.max_step_output_bytes);
        } catch (const std::invalid_argument& ex) {
            result.success = false;
            result.error_message = std::string("Invalid arguments: ") + ex.what();
            if (logger_) logger_->warn(result.error_message);
            return result;
        }
        const Orcha::Json& inputs = result.inputs;   // read-only from here: shared by step threads
        result.step_results.resize(step_count);
        // Guards result.step_results: `parallel: true` steps run concurrently
        // with the steps that follow them.
        std::mutex results_mutex;
        // Completion signal of each launched `parallel: true` step.
        std::vector<std::shared_future<void>> in_flight(step_count);
        // Parallel steps running now (at most max_parallel_steps); guarded by
        // slots_mutex, signalled when one finishes.
        std::size_t parallel_running = 0;
        std::mutex slots_mutex;
        std::condition_variable_any slot_freed;
        // Bytes of step output kept so far (max_run_output_bytes); results_mutex.
        std::size_t run_output_bytes = 0;
        // For rollback: the order steps succeeded in, and the resolved
        // parameters each ran with. Guarded by results_mutex.
        std::vector<size_t> completion_order;
        std::vector<Orcha::Json> executed_params(step_count);
        // The step whose failure ended the run (the first to fail, in time);
        // guarded by results_mutex.
        std::optional<size_t> first_failure;
        // Whether an outside cancel (user, shutdown, parent) had already come
        // when first_failure was recorded: then the run was cancelled, even if
        // that step failed on its own. Guarded by results_mutex.
        bool cancel_came_first = false;
        const auto context = ExecutionContext::capture();

        // The failed step that stopped the run, unless the cancel came from
        // outside (user or shutdown).
        const auto failure_behind_cancel = [&]() -> std::optional<size_t> {
            std::lock_guard lock(results_mutex);
            if (first_failure && !cancelled_from_outside()) return first_failure;
            return std::nullopt;
        };
        // A cancelled step's error: why it was cancelled, then what the step
        // itself said (@p detail, possibly empty).
        const auto cancel_message = [&](const std::string& detail) -> std::string {
            if (const auto failed = failure_behind_cancel()) {
                const std::string reason = "Cancelled: step " + std::to_string(*failed + 1) + " failed";
                return detail.empty() ? reason : reason + " (" + detail + ")";
            }
            if (detail.empty()) return "Cancelled";
            return detail.rfind("Cancelled", 0) == 0 ? detail : "Cancelled: " + detail;
        };

        // One attempt of step i: admission, the command call, the overrun /
        // cancel classification, output limits and the breaker outcome.
        struct Attempt {
            WorkflowStepResult result;
            bool own_deadline_timed_out = false;   // the step's own limit bound (retryable)
            bool plugin_says_final = false;        // output said "retryable": false
            bool invoked = false;                  // the command was called
            std::size_t counted_output_bytes = 0;  // added to run_output_bytes
        };
        auto run_attempt = [&](size_t i, int attempt, std::optional<Orcha::Json>& resolved_params,
                               const std::string& key) -> Attempt {
            const auto& step = definition.steps[i];
            Attempt a;
            WorkflowStepResult& step_result = a.result;
            bool& own_deadline_timed_out = a.own_deadline_timed_out;
            std::size_t& counted_output_bytes = a.counted_output_bytes;
            // The step's deadline is the earlier of its own limit and the run's.
            const milliseconds step_limit = step.timeout_ms && *step.timeout_ms > 0
                ? milliseconds(*step.timeout_ms) : options_.default_step_timeout;
            const auto step_start = Clock::now();
            std::optional<Clock::time_point> deadline = run_deadline;
            bool run_deadline_binds = run_deadline.has_value();
            if (step_limit > milliseconds::zero() &&
                (!deadline || step_start + step_limit < *deadline)) {
                deadline = step_start + step_limit;
                run_deadline_binds = false;
            }
            const auto timeout_message = [&]() -> std::string {
                if (!run_deadline_binds) {
                    return "Step timed out after " + std::to_string(step_limit.count()) + " ms";
                }
                if (inherited_deadline_binds) {
                    return "Timed out: the calling step's deadline passed";
                }
                return "Workflow timed out after " + std::to_string(run_limit->count()) + " ms";
            };

            Core::CircuitBreaker* breaker = definition.circuit_breaker
                ? &breakers_->get_or_create(step.command_name, options_.circuit_breaker_config)
                : nullptr;

            if (run_stop.stop_requested() && attempt == 1) {
                // Stopped before its command was invoked (a dependency it
                // waited for failed, or its thread started late): skipped,
                // with the run's reason filled in at the end.
                step_result.success = false;
                step_result.skipped = true;
                step_result.failure = StepFailure::Cancelled;
                breaker = nullptr;   // nothing was admitted, nothing to record
            } else if (run_stop.stop_requested()) {
                // Stopped between attempts (the backoff wait saw it first
                // in practice; this covers the race).
                step_result.success = false;
                step_result.failure = StepFailure::Cancelled;
                step_result.error_message = cancel_message("");
                breaker = nullptr;
            } else if (deadline && step_start >= *deadline) {
                step_result.success = false;
                step_result.error_message = timeout_message();
                step_result.failure = StepFailure::Timeout;
                breaker = nullptr;   // nothing was admitted, nothing to record
            } else if (breaker && !breaker->allow_request()) {
                const auto wait = breaker->time_until_probe();
                step_result.success = false;
                step_result.failure = StepFailure::CircuitOpen;
                step_result.error_message = "Circuit breaker open for '" + step.command_name + "'" +
                    (wait > milliseconds::zero()
                        ? "; next attempt allowed in " + std::to_string(wait.count()) + " ms"
                        : "; a recovery probe is in progress");
                breaker = nullptr;   // nothing was admitted, nothing to record
            } else {
                const EngineStepHost host(step.command_name, i, logger_, secret_values);
                const Core::ExecutionControl control(run_stop.get_token(), deadline, attempt,
                                                 key,
                                                 options_.max_step_output_bytes, &host);
                // Whether the stop came before the command returned: only
                // then is its failure the cancel's doing. A step that failed
                // on its own a moment after a sibling keeps its own failure
                // (and still counts against its breaker).
                bool stopped_before_return = false;
                try {
                    if (!resolved_params) {
                        std::lock_guard lock(results_mutex);
                        resolved_params = PlaceholderResolver::resolve(step.params, result.step_results, inputs,
                                                                       false, secrets_json);
                        // run_job "arguments" feed typed inputs: there a
                        // whole-value step placeholder keeps its type (a new
                        // param, so no existing definition changes; user decision).
                        if (step.command_name == "run_job" && step.params.is_object() &&
                            step.params.contains("arguments") && resolved_params->is_object()) {
                            (*resolved_params)["arguments"] = PlaceholderResolver::resolve(
                                step.params.at("arguments"), result.step_results, inputs, /*typed_steps=*/true,
                                secrets_json);
                        }
                        executed_params[i] = *resolved_params;
                    }
                    a.invoked = true;
                    step_result = execute_single_step(step, *resolved_params, static_cast<int>(i), control);
                    stopped_before_return = run_stop.stop_requested();
                } catch (const std::exception& ex) {
                    a.invoked = true;
                    stopped_before_return = run_stop.stop_requested();
                    step_result.success = false;
                    step_result.error_message = ex.what();
                    step_result.failure = StepFailure::Command;
                }

                if (deadline && Clock::now() > *deadline) {
                    // Returned after its deadline (it ignored or overran the
                    // control): its result is not trusted.
                    step_result.success = false;
                    step_result.error_message = timeout_message();
                    step_result.failure = StepFailure::Timeout;
                    own_deadline_timed_out = !run_deadline_binds;
                } else if (!step_result.success && stopped_before_return && control.stop_may_have_been_seen()) {
                    step_result.failure = StepFailure::Cancelled;
                    step_result.error_message = cancel_message(step_result.error_message);
                }
            }

            // A plugin can mark its failure final ({"success": false,
            // "retryable": false}); read before the limits may drop the output.
            if (const auto it = step_result.output.is_object() ? step_result.output.find("retryable")
                                                              : step_result.output.end();
                step_result.output.is_object() && it != step_result.output.end() && *it == false) {
                a.plugin_says_final = true;
            }
            // A plugin that stopped because its output would pass the step's
            // limit (control.max_output_bytes()) says so: a Limit failure,
            // like an oversized output, not a breaker failure, never retried.
            if (!step_result.success && step_result.failure == StepFailure::Command &&
                step_result.output.is_object() && step_result.output.contains("output_limit_exceeded") &&
                step_result.output.at("output_limit_exceeded") == true) {
                step_result.failure = StepFailure::Limit;
            }

            // Output size limits. Measured as stored (UTF-8 replaced, as run
            // history writes it); an oversized output is dropped, never kept
            // in memory or passed on through placeholders.
            if (!step_result.output.is_null()) {
                const auto bytes = step_result.output.dump(-1, ' ', false, Orcha::Json::error_handler_t::replace).size();
                std::string over;
                {
                    std::lock_guard lock(results_mutex);
                    if (bytes > options_.max_step_output_bytes) {
                        over = "its output is " + std::to_string(bytes) + " bytes; the limit is " +
                               std::to_string(options_.max_step_output_bytes) + " (workflow.max_step_output_bytes)";
                    } else if (run_output_bytes + bytes > options_.max_run_output_bytes) {
                        over = "with its output the run's step outputs would total " + std::to_string(run_output_bytes + bytes) +
                               " bytes; the limit is " + std::to_string(options_.max_run_output_bytes) +
                               " (workflow.max_run_output_bytes)";
                    } else {
                        run_output_bytes += bytes;
                        counted_output_bytes = bytes;
                    }
                }
                if (!over.empty()) {
                    step_result.output = nullptr;
                    if (step_result.success) {
                        step_result.success = false;
                        step_result.failure = StepFailure::Limit;
                        step_result.error_message = "Step failed: " + over;
                    } else {
                        step_result.error_message += (step_result.error_message.empty() ? "" : "; ") +
                                                     std::string("output dropped: ") + over;
                    }
                }
            }

            // Only outcomes that say something about the command's health
            // move its breaker; everything else releases the admission.
            if (breaker) {
                switch (step_result.failure) {
                    case StepFailure::None:    breaker->record_success(); break;
                    case StepFailure::Command:
                    case StepFailure::Timeout: breaker->record_failure(); break;
                    default:                   breaker->abandon(); break;
                }
            }
            return a;
        };

        // Retry only a failure of the command's own: an error, or its own
        // step deadline; never a cancel, a limit, an open circuit, the run's
        // or the caller's deadline, or a plugin's "retryable": false.
        const auto should_retry = [](const RetryPolicy& retry, const Attempt& a, int attempt) {
            if (attempt >= retry.max_attempts || a.plugin_says_final) return false;
            return (a.result.failure == StepFailure::Command && retry.retry_on_error) ||
                   (a.result.failure == StepFailure::Timeout && a.own_deadline_timed_out && retry.retry_on_timeout);
        };

        // Waits until @p resume_at; false if the run was stopped first.
        const auto wait_backoff = [&](Clock::time_point resume_at) {
            std::mutex backoff_mutex;
            std::condition_variable_any backoff;
            std::unique_lock lock(backoff_mutex);
            auto token = run_stop.get_token();
            (void)backoff.wait_until(lock, token, resume_at, [] { return false; });
            return !run_stop.stop_requested();
        };

        // Runs step i after every step it references has finished, so a
        // reference to a still-running parallel step never sees a blank result.
        auto run_step = [&](size_t i) -> WorkflowStepResult {
            for (size_t dep : deps[i]) {
                if (in_flight[dep].valid()) {
                    in_flight[dep].wait();
                }
            }

            const auto& step = definition.steps[i];
            std::optional<Orcha::Json> resolved_params;   // resolved once, for every attempt
            // The same for every attempt; computed before any breaker admission
            // (an exception here must not leave an admission open).
            const std::string key = step_key(key_run_id, i, definition.steps[i].command_name, "execute");
            std::vector<FailedAttempt> failed_attempts;   // every command attempt but the last
            int invoked = 0;
            Attempt a;
            for (int attempt = 1;; ++attempt) {
                const auto attempt_started = Clock::now();
                a = run_attempt(i, attempt, resolved_params, key);
                if (a.invoked) ++invoked;
                if (!step.retry || !a.invoked || !should_retry(*step.retry, a, attempt)) break;

                const auto delay_ms = backoff_delay_ms(*step.retry, attempt);
                const auto resume_at = Clock::now() + milliseconds(delay_ms);
                if (run_deadline && resume_at >= *run_deadline) {
                    a.result.error_message += inherited_deadline_binds
                        ? " (no retry: the calling step's deadline would pass during backoff)"
                        : " (no retry: the workflow deadline would pass during backoff)";
                    break;
                }
                if (definition.circuit_breaker) {
                    // Don't wait out a backoff only to be refused at the end.
                    const auto wait = breakers_->get_or_create(step.command_name, options_.circuit_breaker_config)
                                          .time_until_probe();
                    if (wait > milliseconds(delay_ms)) {
                        a.result.error_message += " (no retry: the circuit breaker for '" + step.command_name +
                                                  "' is open)";
                        break;
                    }
                }
                // Retrying: this attempt's output is discarded and no longer counts.
                if (a.counted_output_bytes > 0) {
                    std::lock_guard lock(results_mutex);
                    run_output_bytes -= a.counted_output_bytes;
                }
                FailedAttempt failed;
                failed.attempt = attempt;
                failed.failure = a.result.failure == StepFailure::Timeout ? "timeout" : "error";
                failed.error = utf8_prefix(masked(a.result.error_message), 512);   // mask, then cut
                failed.duration_ms = std::chrono::duration_cast<milliseconds>(Clock::now() - attempt_started).count();
                failed.delay_ms = delay_ms;
                failed_attempts.push_back(std::move(failed));
                if (!wait_backoff(resume_at)) {
                    // Cancelled during the wait: no further attempt ran.
                    a = Attempt{};
                    a.result.success = false;
                    a.result.failure = StepFailure::Cancelled;
                    break;
                }
            }

            WorkflowStepResult step_result = std::move(a.result);
            if (step.retry && invoked > 0) {
                if (!a.invoked && !failed_attempts.empty()) {
                    // Stopped, timed out or refused before the next attempt
                    // ran: the last command attempt is the one to report.
                    const FailedAttempt last = std::move(failed_attempts.back());
                    failed_attempts.pop_back();
                    const std::string what = "retry backoff after attempt " + std::to_string(last.attempt) +
                                             " failed: " + last.error;
                    if (step_result.failure == StepFailure::Cancelled) {
                        step_result.error_message = cancel_message(what);
                    } else {
                        step_result.error_message += " (after attempt " + std::to_string(last.attempt) +
                                                     ": " + last.error + ")";
                    }
                } else if (!step_result.success && invoked > 1 &&
                           step_result.failure != StepFailure::Cancelled) {
                    step_result.error_message += " (after " + std::to_string(invoked) + " attempts)";
                }
                step_result.attempts = invoked;
                step_result.failed_attempts = std::move(failed_attempts);
            }
            step_result.step_index = static_cast<int>(i);
            step_result.command_name = step.command_name;
            step_result.name = step.name.value_or("");

            if (!step_result.skipped) {
                log_step_complete(step_result, static_cast<int>(i));
            }
            bool stop_the_rest = false;
            {
                std::lock_guard lock(results_mutex);
                result.step_results[i] = step_result;
                if (step_result.success) {
                    completion_order.push_back(i);
                } else if (!first_failure && !step_result.skipped) {
                    first_failure = i;
                    cancel_came_first = cancelled_from_outside();
                    stop_the_rest = true;
                }
            }
            // Any failure ends the run: steps running beside it (parallel)
            // are cancelled and no further step starts.
            if (stop_the_rest) {
                run_stop.request_stop();
            }
            return step_result;
        };

        // An exception that escaped run_step on a parallel task (past the
        // command call: logging, bookkeeping) would otherwise be lost in the
        // future: record it as the step's failure and stop the run.
        auto record_escaped = [&](size_t i, const std::string& what) {
            bool stop_the_rest = false;
            {
                std::lock_guard lock(results_mutex);
                auto& r = result.step_results[i];
                if (r.step_index < 0) {
                    r.success = false;
                    r.failure = StepFailure::Command;
                    r.error_message = "Step failed: " + what;
                    r.step_index = static_cast<int>(i);
                    r.command_name = definition.steps[i].command_name;
                    r.name = definition.steps[i].name.value_or("");
                }
                if (!first_failure) {
                    first_failure = i;
                    cancel_came_first = cancelled_from_outside();
                    stop_the_rest = true;
                }
            }
            if (stop_the_rest) run_stop.request_stop();
        };

        auto wait_all = [&in_flight] {
            for (auto& f : in_flight) {
                if (f.valid()) {
                    f.wait();
                }
            }
        };

        try {
            for (size_t i = 0; i < step_count; ++i) {
                // A failure or cancel ended the run: the rest are skipped.
                if (run_stop.stop_requested()) {
                    break;
                }
                const auto& step = definition.steps[i];
                log_step_start(step, static_cast<int>(i));

                if (step.parallel) {
                    // Wait for a free slot (max_parallel_steps), but not past
                    // a cancel or the run's deadline: the step then runs here
                    // and records the cancel/timeout itself, starting no thread.
                    bool have_slot = false;
                    {
                        std::unique_lock lock(slots_mutex);
                        const auto free = [&] { return parallel_running < options_.max_parallel_steps; };
                        have_slot = run_deadline
                            ? slot_freed.wait_until(lock, run_stop.get_token(), *run_deadline, free)
                            : slot_freed.wait(lock, run_stop.get_token(), free);
                        if (have_slot) ++parallel_running;
                    }
                    if (!have_slot) {
                        if (run_stop.stop_requested()) {
                            break;   // skipped, like the steps after it
                        }
                        (void)run_step(i);   // records the timeout
                        continue;
                    }
                    // in_flight is pre-sized and only element i is written
                    // here; tasks read elements < i, so there is no race.
                    in_flight[i] = std::async(std::launch::async,
                                              [run_step, record_escaped, context, i, &parallel_running, &slots_mutex, &slot_freed] {
                        // The slot is released however the step ends; the
                        // frame outlives the task (wait_all() before return).
                        struct Release {
                            std::size_t& running; std::mutex& m; std::condition_variable_any& cv;
                            ~Release() { { std::lock_guard l(m); --running; } cv.notify_all(); }
                        } release{parallel_running, slots_mutex, slot_freed};
                        ExecutionContext::Scope scope(context);
                        try {
                            (void)run_step(i);
                        } catch (const std::exception& ex) {
                            record_escaped(i, ex.what());
                        } catch (...) {
                            record_escaped(i, "unknown error");
                        }
                    }).share();
                    continue;
                }

                auto step_result = run_step(i);
                // Stop on failure for non-parallel steps
                if (!step_result.success) {
                    break;
                }
            }
        } catch (...) {
            run_stop.request_stop();   // don't wait for siblings to finish on their own
            wait_all();                // tasks reference locals of this frame
            throw;
        }
        wait_all();

        // All tasks have finished: no more concurrent access to the results.
        // Steps that never started are reported as skipped, with the reason.
        std::string skip_reason = "Not run: the run was cancelled";
        if (first_failure && result.step_results[*first_failure].failure != StepFailure::Cancelled) {
            skip_reason = "Not run: step " + std::to_string(*first_failure + 1) +
                (result.step_results[*first_failure].failure == StepFailure::Timeout ? " timed out" : " failed");
        }
        for (size_t i = 0; i < step_count; ++i) {
            auto& r = result.step_results[i];
            if (r.step_index < 0 || r.skipped) {
                r.skipped = true;
                r.success = false;
                r.failure = StepFailure::Cancelled;
                r.step_index = static_cast<int>(i);
                r.command_name = definition.steps[i].command_name;
                r.name = definition.steps[i].name.value_or("");
                r.error_message = skip_reason;
            }
        }
        result.success = std::ranges::all_of(result.step_results,
            [](const auto& r) { return r.success; });
        // Outputs: evaluated once, only when every step succeeded, and held
        // to the same limits as one more step output.
        std::optional<std::string> outputs_error;
        if (result.success && definition.outputs) {
            Orcha::Json outputs = PlaceholderResolver::resolve(*definition.outputs, result.step_results,
                                                               inputs, /*typed_steps=*/true);
            const auto bytes = outputs.dump(-1, ' ', false, Orcha::Json::error_handler_t::replace).size();
            if (bytes > options_.max_step_output_bytes) {
                outputs_error = "Run outputs are " + std::to_string(bytes) + " bytes; the limit is " +
                                std::to_string(options_.max_step_output_bytes) + " (workflow.max_step_output_bytes)";
            } else if (run_output_bytes + bytes > options_.max_run_output_bytes) {
                outputs_error = "Run outputs are " + std::to_string(bytes) + " bytes; with them the run's outputs "
                                "would total " + std::to_string(run_output_bytes + bytes) + " bytes; the limit is " +
                                std::to_string(options_.max_run_output_bytes) + " (workflow.max_run_output_bytes)";
            } else {
                result.outputs = std::move(outputs);
            }
            if (outputs_error) {
                result.success = false;
                if (logger_) logger_->warn(masked(*outputs_error));
            }
        }
        if (!result.success) {
            // The run failed because of the first step to fail, not because
            // of the steps that were cancelled or skipped after it.
            result.error_message = outputs_error ? *outputs_error
                : first_failure ? result.step_results[*first_failure].error_message
                : std::string("Cancelled");
            // Cancelled only if the cancel came first: a run that failed and
            // was cancelled afterwards (say, while siblings stopped) failed.
            // A step's own failure after a user cancel keeps its error (and
            // breaker effect), but the run was cancelled.
            result.cancelled = !outputs_error &&
                               (!first_failure || cancel_came_first ||
                                result.step_results[*first_failure].failure == StepFailure::Cancelled);
            if (definition.rollback != RollbackStrategy::None && !completion_order.empty()) {
                // A user cancel (the run's own token) still rolls back; only a
                // server shutdown (the engine token) skips it.
                roll_back(definition, result, completion_order, executed_params,
                          options_.cancel.stop_requested(), key_run_id, secret_values);
            }
        }

        return result;
    }

    void WorkflowEngine::roll_back(const WorkflowDefinition& definition,
                                   WorkflowResult& result,
                                   const std::vector<size_t>& completion_order,
                                   const std::vector<Orcha::Json>& executed_params,
                                   bool shutting_down,
                                   const std::string& key_run_id,
                                   const std::shared_ptr<const Orcha::Json>& secret_values) {
        if (logger_) {
            logger_->info(shutting_down
                ? "Server shutting down; skipping rollback of " +
                      std::to_string(completion_order.size()) + " completed step(s)"
                : "Workflow failed; rolling back " +
                      std::to_string(completion_order.size()) + " completed step(s)");
        }

        bool halted = false;
        for (auto it = completion_order.rbegin(); it != completion_order.rend(); ++it) {
            auto& step_result = result.step_results[*it];
            StepRollback rollback;

            if (shutting_down) {
                // Rollback cannot be cancelled; do not hold up shutdown with it.
                rollback.message = "server shutting down";
            } else if (halted) {
                rollback.message = "an earlier rollback failed";
            } else if (auto cmd = registry_->get_command(step_result.command_name); !cmd) {
                rollback.status = StepRollback::Status::Failed;
                rollback.message = "command is no longer registered";
            } else if (!cmd->metadata().supports_rollback) {
                rollback.status = StepRollback::Status::NotSupported;
            } else {
                try {
                    const EngineStepHost host(step_result.command_name, *it, logger_, secret_values);
                    const Core::ExecutionControl control(options_.cancel, std::nullopt,
                                                         std::max(1, step_result.attempts),
                                                         step_key(key_run_id, *it, step_result.command_name,
                                                                  "rollback"),
                                                         options_.max_step_output_bytes, &host);
                    cmd->rollback_with_control(executed_params[*it], step_result.output, control);
                    rollback.status = StepRollback::Status::RolledBack;
                } catch (const std::exception& ex) {
                    rollback.status = StepRollback::Status::Failed;
                    rollback.message = ex.what();
                } catch (...) {
                    rollback.status = StepRollback::Status::Failed;
                    rollback.message = "unknown error during rollback";
                }
            }

            if (rollback.status == StepRollback::Status::Failed) {
                if (logger_) {
                    logger_->warn("Rollback of step " + std::to_string(*it + 1) + " (" +
                                  step_result.command_name + ") failed: " + masked(rollback.message));
                }
                halted = definition.rollback == RollbackStrategy::Reverse;
            }
            step_result.rollback = std::move(rollback);
        }
    }

    Orcha::Json WorkflowEngine::execute_json(const Orcha::Json& workflow_json) {
        // Validate input
        if (!workflow_json.contains("steps") ||
            !workflow_json.at("steps").is_array()) {
            WorkflowResult error_result;
            error_result.success = false;
            WorkflowStepResult error_step;
            error_step.success = false;
            error_step.error_message = "No 'steps' array in workflow JSON";
            error_result.step_results.push_back(error_step);
            return error_result.to_json();
        }

        auto definition = WorkflowDefinition::from_json(workflow_json);
        auto result = execute(definition);
        return result.to_json();
    }

    WorkflowResult WorkflowEngine::execute_yaml(const std::string& yaml_path) {
        try {
            std::ifstream in(yaml_path, std::ios::binary);
            if (!in) throw std::runtime_error("cannot open " + yaml_path);
            const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            auto definition = WorkflowDefinition::from_json(Utils::parse_yaml(text));
            return execute(definition);
        } catch (const std::exception& ex) {
            WorkflowResult error_result;
            error_result.success = false;
            error_result.error_message = std::string("Failed to load YAML: ") + ex.what();
            return error_result;
        }
    }

    WorkflowResult WorkflowEngine::execute_yaml_string(const std::string& yaml_content) {
        try {
            auto definition = WorkflowDefinition::from_json(Utils::parse_yaml(yaml_content));
            return execute(definition);
        } catch (const std::exception& ex) {
            WorkflowResult error_result;
            error_result.success = false;
            error_result.error_message = std::string("Failed to parse YAML: ") + ex.what();
            return error_result;
        }
    }

    WorkflowStepResult WorkflowEngine::execute_single_step(
        const WorkflowStep& step,
        const Orcha::Json& resolved_params,
        int step_index,
        const Core::ExecutionControl& control) {

        WorkflowStepResult result;
        result.step_index = step_index;
        result.command_name = step.command_name;

        // Get command. The shared_ptr keeps a plugin's library loaded for the
        // whole execution, even if the plugin is disabled meanwhile.
        auto cmd = registry_->get_command(step.command_name);
        if (!cmd) {
            result.success = false;
            result.error_message = "Command not found: " + step.command_name;
            result.failure = StepFailure::NotFound;
            return result;
        }

        result = executor_->execute_step(cmd, resolved_params, control);
        result.step_index = step_index;
        result.command_name = step.command_name;
        result.name = step.name.value_or("");  // enables {{steps.<name>.output}} refs

        return result;
    }

    std::string WorkflowEngine::step_key(const std::string& key_run_id, size_t index,
                                         const std::string& command, std::string_view purpose) const {
        static const std::string process_secret = random_idempotency_secret();
        const std::string& secret = options_.idempotency_secret.empty() ? process_secret
                                                                       : options_.idempotency_secret;
        std::string key = idempotency_key(secret, key_run_id, std::to_string(index + 1), command, purpose);
        if (logger_) {
            // The only place a key can be traced back to its run and step.
            logger_->debug("Idempotency key " + key + " = run " + key_run_id + " step " +
                           std::to_string(index + 1) + " (" + command + ", " + std::string(purpose) + ")");
        }
        return key;
    }

    void WorkflowEngine::log_step_start(const WorkflowStep& step, int index) {
        if (logger_) {
            logger_->debug("Starting step " + std::to_string(index + 1) +
                          ": " + step.command_name +
                          (step.parallel ? " (parallel)" : ""));
        }
    }

    void WorkflowEngine::log_step_complete(const WorkflowStepResult& result, int index) {
        if (logger_) {
            if (result.success) {
                logger_->debug("Step " + std::to_string(index + 1) +
                              " completed successfully");
            } else {
                logger_->warn("Step " + std::to_string(index + 1) +
                             " failed: " + masked(result.error_message));
            }
        }
    }

} // namespace Orcha::Workflow
