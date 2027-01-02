//
// WorkflowEngine.cpp - Refactored workflow engine implementation
// Created as part of architectural improvements
//

#include "WorkflowEngine.hpp"
#include "../core/Json.hpp"
#include "ExecutionContext.hpp"
#include "IdempotencyKey.hpp"
#include "Expression.hpp"
#include "../utils/YamlJson.hpp"
#include <deque>
#include <fstream>
#include <functional>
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
        std::optional<Orcha::Json> loop_value(const std::smatch& m, const PlaceholderResolver::Lookup& lookup);
    }

    Orcha::Json PlaceholderResolver::resolve(
        const Orcha::Json& input,
        const std::vector<WorkflowStepResult>& previous_results,
        const Orcha::Json& inputs,
        bool typed_steps,
        const Orcha::Json& secrets) {
        Lookup lookup;
        lookup.by_position = [&](size_t pos) -> const WorkflowStepResult* {
            return pos >= 1 && pos <= previous_results.size() ? &previous_results[pos - 1] : nullptr;
        };
        // The MOST RECENT step with this name wins when names are duplicated
        // (consistent with the dependency analysis).
        lookup.by_name = [&](const std::string& name) -> const WorkflowStepResult* {
            for (const auto& prev : std::views::reverse(previous_results)) {
                if (!prev.name.empty() && prev.name == name) return &prev;
            }
            return nullptr;
        };
        return resolve(input, lookup, inputs, typed_steps, secrets);
    }

    Orcha::Json PlaceholderResolver::resolve(
        const Orcha::Json& input,
        const Lookup& lookup,
        const Orcha::Json& inputs,
        bool typed_steps,
        const Orcha::Json& secrets,
        bool json_text) {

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
                // Loop items are data, like inputs: a whole placeholder keeps its type.
                if (whole[8].matched || whole[10].matched) {
                    if (auto v = loop_value(whole, lookup)) return *v;
                }
                if (typed_steps && !whole[4].matched && !whole[6].matched && !whole[7].matched &&
                    !whole[8].matched && !whole[10].matched) {
                    const WorkflowStepResult* source = nullptr;
                    if (whole[1].matched) {
                        if (auto pos = parse_position(whole[1])) source = lookup.by_position(*pos);
                    } else {
                        source = lookup.by_name(whole[2].str());
                    }
                    return source ? navigate_output(source->output, whole[3].str()) : Orcha::Json(nullptr);
                }
            }
            return resolve_string(str, lookup, inputs, secrets, json_text);
        }

        if (input.is_object()) {
            Orcha::Json out = Orcha::Json::object();
            for (const auto& [key, value] : input.items()) {
                out[key] = resolve(value, lookup, inputs, typed_steps, secrets, json_text);
            }
            return out;
        }

        if (input.is_array()) {
            Orcha::Json out = Orcha::Json::array();
            for (const auto& elem : input) {
                out.push_back(resolve(elem, lookup, inputs, typed_steps, secrets, json_text));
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
            EngineStepHost(std::string command, std::string label, std::shared_ptr<Utils::ILogger> logger,
                           std::shared_ptr<const Orcha::Json> secret_values = nullptr)
                : command_(std::move(command)), label_(std::move(label)), logger_(std::move(logger)),
                  secrets_(ExecutionContext::capture().secrets), secret_values_(std::move(secret_values)) {}
            [[nodiscard]] int version() const noexcept override { return kVersion; }
            void report_progress(const Orcha::Json& progress) const override {
                if (logger_) {
                    logger_->debug(label_ + " (" + command_ + ") progress: " +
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
            std::string label_;   ///< "Step 3", "Activity 2.then.0"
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
        // {{secrets.<name>}} -> group 6; {{error.message|failure|path}} -> group 7.
        // {{loop.item|index.a.b}} -> group 8 = item|index, group 9 = the path;
        // {{loops.<name>.item|index.a.b}} -> group 10 = name, 11, 12.
        const std::regex& placeholder_pattern() {
            static const std::regex re(
                R"(\{\{(?:(?:step(\d+)|steps\.([A-Za-z_]\w*))\.output((?:\.\w+)*)|inputs\.([A-Za-z_]\w*)((?:\.\w+)*)|secrets\.([A-Za-z_][A-Za-z0-9_.-]{0,127})|error\.(message|failure|path)|loop\.(item|index)((?:\.\w+)*)|loops\.([A-Za-z_]\w*)\.(item|index)((?:\.\w+)*))\}\})");
            return re;
        }

        /// A {{loop...}} / {{loops...}} match: the value it names, or nullopt
        /// when there is no such loop here (left as text).
        std::optional<Orcha::Json> loop_value(const std::smatch& m, const PlaceholderResolver::Lookup& lookup) {
            const bool named = m[10].matched;
            if (!lookup.loop) return std::nullopt;
            const Orcha::Json* loop = lookup.loop(named ? m[10].str() : std::string());
            if (!loop || !loop->is_object()) return std::nullopt;
            const std::string field = named ? m[11].str() : m[8].str();
            const auto it = loop->find(field);
            if (it == loop->end()) return std::nullopt;
            return PlaceholderResolver::navigate_output(*it, named ? m[12].str() : m[9].str());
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
        const Lookup& lookup,
        const Orcha::Json& inputs,
        const Orcha::Json& secrets,
        bool json_text) {

        const auto as_text = [json_text](const Orcha::Json& value) {
            if (!json_text || !(value.is_structured() || value.is_number())) return json_value_to_string(value);
            // Masked before it is serialized: text inside it that is JSON
            // itself gets escaped twice, and would no longer match.
            auto shown = value;
            mask_secrets(shown, ExecutionContext::secrets());
            return shown.dump(-1, ' ', false, Orcha::Json::error_handler_t::replace);
        };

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

            if (match[8].matched || match[10].matched) {
                // Only inside such a loop (checked when the definition is read).
                if (auto v = loop_value(match, lookup)) {
                    result += v->is_number() ? v->dump() : as_text(*v);
                } else {
                    result += match.str(0);
                }
                continue;
            }
            if (match[7].matched) {
                // Only in a catch (checked when the definition is read).
                const auto* error = lookup.error;
                result += (error && error->is_object() && error->contains(match[7].str()))
                    ? json_value_to_string(error->at(match[7].str())) : match.str(0);
                continue;
            }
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
                    result += value.is_number() ? value.dump() : as_text(value);
                }
                continue;
            }
            const std::string field_path = match[3].str();
            const WorkflowStepResult* source = nullptr;

            if (match[1].matched) {
                if (auto pos = parse_position(match[1])) source = lookup.by_position(*pos);
            } else {
                source = lookup.by_name(match[2].str());
            }

            if (source) {
                result += as_text(navigate_output(source->output, field_path));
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
                if ((*it)[8].matched) {
                    out.loop = true;
                } else if ((*it)[10].matched) {
                    out.loop_names.push_back((*it)[10].str());
                } else if ((*it)[7].matched) {
                    out.error = true;
                } else if ((*it)[4].matched) {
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

        /// Every step reference in @p step and the activities below it.
        void collect_list_refs(const std::vector<WorkflowStep>& list, PlaceholderResolver::References& out,
                               std::vector<std::string> defined = {});

        void collect_subtree_refs(const WorkflowStep& step, PlaceholderResolver::References& out) {
            const auto add = [&out](const PlaceholderResolver::References& r) {
                out.positions.insert(out.positions.end(), r.positions.begin(), r.positions.end());
                out.names.insert(out.names.end(), r.names.begin(), r.names.end());
            };
            switch (step.kind) {
                case ActivityKind::Command: add(PlaceholderResolver::references(step.params)); break;
                case ActivityKind::Fail: add(PlaceholderResolver::references(step.fail_message)); break;
                default: break;
            }
            if (step.condition) {
                const auto& e = step.condition->references();
                out.positions.insert(out.positions.end(), e.positions.begin(), e.positions.end());
                for (const auto& name : e.names) {
                    // A while tested after each iteration reads its body's names.
                    const bool body_name = step.kind == ActivityKind::While && step.test_after &&
                        std::any_of(step.body.begin(), step.body.end(), [&](const WorkflowStep& b) { return b.name == name; });
                    if (!body_name) out.names.push_back(name);
                }
            }
            for (const auto& b : step.branches) collect_list_refs(b.steps, out);
            collect_list_refs(step.body, out);
            collect_list_refs(step.else_body, out);
            for (const auto& c : step.cases) collect_list_refs(c.steps, out);
            if (step.default_body) collect_list_refs(*step.default_body, out);
            // catch and finally see the try body's names: those are not outside refs.
            std::vector<std::string> try_names;
            if (step.kind == ActivityKind::Try) {
                for (const auto& s : step.body) {
                    if (s.name && !s.name->empty()) try_names.push_back(*s.name);
                }
            }
            if (step.catch_body) collect_list_refs(*step.catch_body, out, try_names);
            if (step.finally_body) collect_list_refs(*step.finally_body, out, try_names);
        }

        /// The references of a nested list that reach outside it: a name an
        /// earlier item of the list defines is bound there, not passed up
        /// (else a block would wait for an outer sibling of that name).
        void collect_list_refs(const std::vector<WorkflowStep>& list, PlaceholderResolver::References& out,
                               std::vector<std::string> defined) {
            for (const auto& s : list) {
                PlaceholderResolver::References inner;
                collect_subtree_refs(s, inner);
                out.positions.insert(out.positions.end(), inner.positions.begin(), inner.positions.end());
                for (auto& name : inner.names) {
                    if (std::find(defined.begin(), defined.end(), name) == defined.end()) {
                        out.names.push_back(std::move(name));
                    }
                }
                if (s.name && !s.name->empty()) defined.push_back(*s.name);
            }
        }

        /// For each item of @p steps, the earlier items of the same list whose
        /// output it (or anything inside it) references, so a block waits for
        /// a `parallel: true` sibling that something deep inside it uses.
        /// Positions ({{stepN}}) count top-level items only.
        std::vector<std::vector<size_t>> step_dependencies(const std::vector<WorkflowStep>& steps, bool top) {
            std::vector<std::vector<size_t>> deps(steps.size());
            for (size_t i = 0; i < steps.size(); ++i) {
                PlaceholderResolver::References refs;
                collect_subtree_refs(steps[i], refs);
                if (top) {
                    for (size_t pos : refs.positions) {
                        if (pos >= 1 && pos - 1 < i) {
                            deps[i].push_back(pos - 1);
                        }
                    }
                }
                for (const auto& name : refs.names) {
                    // Bind to the latest earlier step with this name.
                    for (size_t j = i; j-- > 0;) {
                        if (steps[j].name == name) {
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

    namespace {
        /// @p value as it stands and, if that differs, as it appears inside
        /// serialized JSON (quotes, backslashes, control characters).
        void add_secret_forms(std::vector<std::string>& out, const std::string& value) {
            out.push_back(value);
            const auto quoted = Json(value).dump(-1, ' ', false, Json::error_handler_t::replace);
            if (quoted.size() > 2 && quoted.compare(1, quoted.size() - 2, value) != 0) {
                out.push_back(quoted.substr(1, quoted.size() - 2));
            }
        }
    } // namespace

    std::vector<std::string> sensitive_values(const WorkflowDefinition& definition, const Json& bound) {
        std::vector<std::string> out;
        if (!bound.is_object()) return out;
        for (const auto& [name, input] : definition.inputs) {
            if (!input.sensitive) continue;
            const auto it = bound.find(name);
            if (it == bound.end() || !it->is_string()) continue;
            add_secret_forms(out, it->get_ref<const std::string&>());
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

    const char* activity_kind_name(ActivityKind kind) {
        switch (kind) {
            case ActivityKind::Command: return "";
            case ActivityKind::Sequence: return "sequence";
            case ActivityKind::If: return "if";
            case ActivityKind::Switch: return "switch";
            case ActivityKind::Fail: return "fail";
            case ActivityKind::Try: return "try";
            case ActivityKind::Branches: return "branches";
            case ActivityKind::Foreach: return "foreach";
            case ActivityKind::While: return "while";
        }
        return "";
    }

    const char* failure_kind_name(StepFailure failure) {
        switch (failure) {
            case StepFailure::None: return "";
            case StepFailure::Command: return "command";
            case StepFailure::Validation: return "validation";
            case StepFailure::NotFound: return "not_found";
            case StepFailure::Timeout: return "timeout";
            case StepFailure::Cancelled: return "cancelled";
            case StepFailure::CircuitOpen: return "circuit_open";
            case StepFailure::Limit: return "limit";
        }
        return "";
    }

    namespace {

        /// Kind keys of the composite activities, in the order they are reported.
        constexpr const char* kBlockKeys[] = {"sequence", "if", "switch", "fail",
                                              "branches", "foreach", "while", "try"};

        /// An integer from @p lo to @p hi, or the message naming the range.
        size_t bounded_count(const Json& v, size_t lo, size_t hi, const std::string& where, const std::string& what) {
            if (!v.is_number_integer() || (!v.is_number_unsigned() && v.get<std::int64_t>() < 0) ||
                v.get<std::uint64_t>() < lo || v.get<std::uint64_t>() > hi) {
                throw std::invalid_argument("'" + where + "' must be " + what + ", an integer from " +
                                            std::to_string(lo) + " to " + std::to_string(hi));
            }
            return static_cast<size_t>(v.get<std::uint64_t>());
        }

        std::vector<WorkflowStep> parse_list(const Json& list, const std::string& path_prefix,
                                             const std::string& json_loc, int depth);

        /// A command step (today's step). @p where is its JSON location
        /// ("steps[2]", "steps[2].then[0]") for messages.
        WorkflowStep parse_command_item(const Json& step_json, const std::string& where) {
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
                step.timeout_ms = parse_timeout_ms(step_json.at("timeout_ms"), where + ".timeout_ms");
            }
            if (step_json.contains("retry")) {
                step.retry = RetryPolicy::from_json(step_json.at("retry"), where + ".retry");
            }
            return step;
        }

        std::shared_ptr<const Expression> parse_expression(const Json& value, const std::string& where) {
            if (!value.is_string()) {
                throw std::invalid_argument("'" + where + "' must be an expression (a string), e.g. "
                                            "\"steps.check.output.status == 200\"");
            }
            try {
                return Expression::parse(value.get<std::string>());
            } catch (const std::invalid_argument& ex) {
                throw std::invalid_argument("'" + where + "' is not a valid expression: " + ex.what());
            }
        }

        bool scalar(const Json& v) { return v.is_null() || v.is_boolean() || v.is_number() || v.is_string(); }

        /// One item of a step list. Only an item without "command" can be a
        /// block: a stored command step that happens to carry "if" or "try"
        /// keeps running as a command (unknown step keys were always ignored).
        WorkflowStep parse_item(const Json& item, const std::string& path, const std::string& where,
                                int depth, bool nested) {
            if (!item.is_object()) {
                if (nested) throw std::invalid_argument("'" + where + "' must be an object (an activity)");
                return parse_command_item(item, where);   // top level: as lenient as before
            }
            if (item.contains("command")) return parse_command_item(item, where);

            std::vector<std::string> kinds;
            for (const char* key : kBlockKeys) {
                if (item.contains(key)) kinds.emplace_back(key);
            }
            if (kinds.empty()) return parse_command_item(item, where);   // fails at run time, as before
            if (kinds.size() > 1) {
                throw std::invalid_argument("'" + where + "' has both '" + kinds[0] + "' and '" + kinds[1] +
                                            "': an activity has exactly one kind");
            }
            const std::string& kind = kinds[0];
            if (depth >= kMaxBlockDepth) {
                throw std::invalid_argument("'" + where + "': blocks are nested more than " +
                                            std::to_string(kMaxBlockDepth) + " deep");
            }

            // Block keys are strict: a typo such as "els" must not drop a branch.
            std::vector<std::string> allowed = {"name", "description"};
            if (kind != "fail") allowed.emplace_back("timeout_ms");
            if (kind == "sequence") allowed.insert(allowed.end(), {"sequence"});
            if (kind == "if") allowed.insert(allowed.end(), {"if", "then", "else"});
            if (kind == "switch") allowed.insert(allowed.end(), {"switch", "cases", "default"});
            if (kind == "fail") allowed.insert(allowed.end(), {"fail"});
            if (kind == "try") allowed.insert(allowed.end(), {"try", "catch", "finally", "finally_timeout_ms"});
            if (kind == "branches") allowed.insert(allowed.end(), {"branches", "completion"});
            if (kind == "foreach") allowed.insert(allowed.end(), {"foreach", "steps", "max_parallel"});
            if (kind == "while") allowed.insert(allowed.end(), {"while", "steps", "max_iterations", "test"});
            for (const auto& [key, value] : item.items()) {
                if (std::find(allowed.begin(), allowed.end(), key) != allowed.end()) continue;
                if (key == "retry") {
                    throw std::invalid_argument("'" + where + ".retry': retry applies to command steps only");
                }
                if (key == "timeout_ms") {   // fail: it ends at once
                    throw std::invalid_argument("'" + where + ".timeout_ms' does not apply to a fail block");
                }
                if (key == "parallel") {
                    throw std::invalid_argument("'" + where + "." + key + "' on a " + kind +
                                                " block is not supported yet");
                }
                std::string list;
                for (const auto& a : allowed) list += (list.empty() ? "" : ", ") + a;
                throw std::invalid_argument("'" + where + "' has the unknown key '" + key + "' for a " + kind +
                                            " block (allowed: " + list + ")");
            }

            WorkflowStep step;
            step.params = Json::object();
            if (item.contains("name")) {
                if (!item.at("name").is_string()) throw std::invalid_argument("'" + where + ".name' must be a string");
                step.name = item.at("name").get<std::string>();
            }
            if (item.contains("description") && !item.at("description").is_string()) {
                throw std::invalid_argument("'" + where + ".description' must be a string");
            }
            if (item.contains("timeout_ms")) {
                step.timeout_ms = parse_timeout_ms(item.at("timeout_ms"), where + ".timeout_ms");
            }

            if (kind == "sequence") {
                step.kind = ActivityKind::Sequence;
                step.body = parse_list(item.at("sequence"), path + ".sequence.", where + ".sequence", depth + 1);
            } else if (kind == "if") {
                step.kind = ActivityKind::If;
                step.condition = parse_expression(item.at("if"), where + ".if");
                if (!item.contains("then")) throw std::invalid_argument("'" + where + "' (if) needs a 'then' list");
                step.body = parse_list(item.at("then"), path + ".then.", where + ".then", depth + 1);
                if (item.contains("else")) {
                    step.has_else = true;
                    step.else_body = parse_list(item.at("else"), path + ".else.", where + ".else", depth + 1);
                }
            } else if (kind == "switch") {
                step.kind = ActivityKind::Switch;
                step.condition = parse_expression(item.at("switch"), where + ".switch");
                if (!item.contains("cases") || !item.at("cases").is_array() || item.at("cases").empty()) {
                    throw std::invalid_argument("'" + where + ".cases' must be a non-empty list of "
                                                "{\"when\": ..., \"steps\": [...]}");
                }
                const auto& cases = item.at("cases");
                size_t value_count = 0;
                for (size_t k = 0; k < cases.size(); ++k) {
                    const std::string cwhere = where + ".cases[" + std::to_string(k) + "]";
                    const auto& c = cases[k];
                    if (!c.is_object() || !c.contains("when") || !c.contains("steps")) {
                        throw std::invalid_argument("'" + cwhere + "' must be {\"when\": ..., \"steps\": [...]}");
                    }
                    for (const auto& [key, value] : c.items()) {
                        if (key != "when" && key != "steps") {
                            throw std::invalid_argument("'" + cwhere + "' has the unknown key '" + key +
                                                        "' (allowed: when, steps)");
                        }
                    }
                    SwitchCase sc;
                    const auto& when = c.at("when");
                    if (when.is_array()) {
                        if (when.empty()) throw std::invalid_argument("'" + cwhere + ".when' is an empty list");
                        for (const auto& v : when) sc.values.push_back(v);
                    } else {
                        sc.values.push_back(when);
                    }
                    value_count += sc.values.size();
                    if (value_count > kMaxSwitchValues) {
                        throw std::invalid_argument("'" + where + ".cases' lists more than " +
                                                    std::to_string(kMaxSwitchValues) + " 'when' values");
                    }
                    for (const auto& v : sc.values) {
                        if (!scalar(v)) {
                            throw std::invalid_argument("'" + cwhere + ".when' values must be strings, numbers, "
                                                        "booleans or null");
                        }
                        for (const auto& earlier : step.cases) {
                            if (std::any_of(earlier.values.begin(), earlier.values.end(),
                                            [&](const Json& e) { return json_equal(e, v); })) {
                                throw std::invalid_argument("'" + cwhere + ".when': the value " + v.dump() +
                                                            " appears in two cases");
                            }
                        }
                        if (std::count_if(sc.values.begin(), sc.values.end(),
                                          [&](const Json& e) { return json_equal(e, v); }) > 1) {
                            throw std::invalid_argument("'" + cwhere + ".when' lists " + v.dump() + " twice");
                        }
                    }
                    sc.steps = parse_list(c.at("steps"), path + ".cases." + std::to_string(k) + ".steps.",
                                          cwhere + ".steps", depth + 1);
                    step.cases.push_back(std::move(sc));
                }
                if (item.contains("default")) {
                    step.default_body = parse_list(item.at("default"), path + ".default.", where + ".default",
                                                   depth + 1);
                }
            } else if (kind == "try") {
                step.kind = ActivityKind::Try;
                step.body = parse_list(item.at("try"), path + ".try.", where + ".try", depth + 1);
                if (!item.contains("catch") && !item.contains("finally")) {
                    throw std::invalid_argument("'" + where + "' (try) needs a 'catch' or a 'finally'");
                }
                if (item.contains("catch")) {
                    const auto& c = item.at("catch");
                    if (c.is_object()) {
                        // {"on": [kinds], "steps": [...]}: catches only those kinds.
                        for (const auto& [key, value] : c.items()) {
                            if (key != "on" && key != "steps") {
                                throw std::invalid_argument("'" + where + ".catch' has the unknown key '" + key +
                                                            "' (allowed: on, steps)");
                            }
                        }
                        if (!c.contains("steps")) {
                            throw std::invalid_argument("'" + where + ".catch' needs 'steps' (and 'on' to catch "
                                                        "only some failures)");
                        }
                        if (c.contains("on")) {
                            const auto& on = c.at("on");
                            static const std::pair<const char*, StepFailure> kinds[] = {
                                {"command", StepFailure::Command}, {"validation", StepFailure::Validation},
                                {"not_found", StepFailure::NotFound}, {"circuit_open", StepFailure::CircuitOpen},
                                {"timeout", StepFailure::Timeout}, {"limit", StepFailure::Limit}};
                            if (!on.is_array() || on.empty()) {
                                throw std::invalid_argument("'" + where + ".catch.on' must be a non-empty list of "
                                                            "command, validation, not_found, circuit_open, timeout, limit");
                            }
                            for (const auto& v : on) {
                                const auto* k = v.is_string()
                                    ? std::find_if(std::begin(kinds), std::end(kinds),
                                                   [&](const auto& kv) { return v.get_ref<const std::string&>() == kv.first; })
                                    : std::end(kinds);
                                if (k == std::end(kinds)) {
                                    throw std::invalid_argument("'" + where + ".catch.on' has " + v.dump() +
                                                                "; failure kinds are command, validation, not_found, "
                                                                "circuit_open, timeout, limit");
                                }
                                if (std::find(step.catch_on.begin(), step.catch_on.end(), k->second) !=
                                    step.catch_on.end()) {
                                    throw std::invalid_argument("'" + where + ".catch.on' lists " + v.dump() + " twice");
                                }
                                step.catch_on.push_back(k->second);
                            }
                        }
                        step.catch_as_object = true;
                        step.catch_body = parse_list(c.at("steps"), path + ".catch.", where + ".catch.steps", depth + 1);
                    } else {
                        step.catch_body = parse_list(c, path + ".catch.", where + ".catch", depth + 1);
                    }
                }
                if (item.contains("finally")) {
                    step.finally_body = parse_list(item.at("finally"), path + ".finally.", where + ".finally", depth + 1);
                }
                if (item.contains("finally_timeout_ms")) {
                    if (!step.finally_body) {
                        throw std::invalid_argument("'" + where + ".finally_timeout_ms' needs a 'finally'");
                    }
                    const auto& v = item.at("finally_timeout_ms");
                    if (!v.is_number_integer() || v.get<std::int64_t>() < 1 || v.get<std::int64_t>() > kMaxFinallyTimeoutMs ||
                        (v.is_number_unsigned() && v.get<std::uint64_t>() > static_cast<std::uint64_t>(kMaxFinallyTimeoutMs))) {
                        throw std::invalid_argument("'" + where + ".finally_timeout_ms' must be an integer from 1 to " +
                                                    std::to_string(kMaxFinallyTimeoutMs) + " (ms)");
                    }
                    step.finally_timeout_ms = v.get<std::int64_t>();
                }
            } else if (kind == "branches") {
                step.kind = ActivityKind::Branches;
                const auto& list = item.at("branches");
                if (!list.is_array() || list.empty() || list.size() > kMaxBranches) {
                    throw std::invalid_argument("'" + where + ".branches' must be a list of 1 to " +
                                                std::to_string(kMaxBranches) + " branches (each a list of "
                                                "activities, or {\"name\": ..., \"steps\": [...]})");
                }
                for (size_t k = 0; k < list.size(); ++k) {
                    const std::string bwhere = where + ".branches[" + std::to_string(k) + "]";
                    const std::string bpath = path + ".branches." + std::to_string(k) + ".";
                    const auto& b = list[k];
                    Branch branch;
                    if (b.is_object()) {
                        for (const auto& [key, value] : b.items()) {
                            if (key != "name" && key != "steps") {
                                throw std::invalid_argument("'" + bwhere + "' has the unknown key '" + key +
                                                            "' (allowed: name, steps)");
                            }
                        }
                        if (!b.contains("steps")) throw std::invalid_argument("'" + bwhere + "' needs 'steps'");
                        if (b.contains("name")) {
                            if (!b.at("name").is_string()) throw std::invalid_argument("'" + bwhere + ".name' must be a string");
                            branch.name = b.at("name").get<std::string>();
                        }
                        branch.as_object = true;
                        branch.steps = parse_list(b.at("steps"), bpath + "steps.", bwhere + ".steps", depth + 1);
                    } else if (b.is_array()) {
                        branch.steps = parse_list(b, bpath, bwhere, depth + 1);
                    } else {
                        throw std::invalid_argument("'" + bwhere + "' must be a list of activities or "
                                                    "{\"name\": ..., \"steps\": [...]}");
                    }
                    step.branches.push_back(std::move(branch));
                }
                step.completion = step.branches.size();
                if (item.contains("completion")) {
                    const auto& c = item.at("completion");
                    if (c == "all") {
                        step.completion = step.branches.size();
                    } else if (c == "any") {
                        step.completion = 1;
                        step.completion_all = false;
                    } else if (c.is_number_integer()) {
                        step.completion = bounded_count(c, 1, step.branches.size(), where + ".completion",
                                                        "\"all\", \"any\" or how many branches must succeed");
                        step.completion_all = step.completion == step.branches.size();
                    } else {
                        throw std::invalid_argument("'" + where + ".completion' must be \"all\", \"any\" or how many "
                                                    "branches must succeed (1 to " + std::to_string(step.branches.size()) + ")");
                    }
                }
            } else if (kind == "foreach" || kind == "while") {
                step.kind = kind == "foreach" ? ActivityKind::Foreach : ActivityKind::While;
                step.condition = parse_expression(item.at(kind), where + "." + kind);
                if (!item.contains("steps")) {
                    throw std::invalid_argument("'" + where + "' (" + kind + ") needs a 'steps' list (the body)");
                }
                step.body = parse_list(item.at("steps"), path + ".steps.", where + ".steps", depth + 1);
                if (kind == "foreach") {
                    if (item.contains("max_parallel")) {
                        step.max_parallel = bounded_count(item.at("max_parallel"), 1, kMaxForeachParallel,
                                                          where + ".max_parallel", "how many iterations run at once");
                    }
                } else {
                    if (!item.contains("max_iterations")) {
                        throw std::invalid_argument("'" + where + "' (while) needs 'max_iterations' (1 to " +
                                                    std::to_string(kMaxWhileIterations) + ")");
                    }
                    step.max_iterations = bounded_count(item.at("max_iterations"), 1, kMaxWhileIterations,
                                                        where + ".max_iterations", "the most iterations");
                    if (item.contains("test")) {
                        const auto& t = item.at("test");
                        if (t != "before" && t != "after") {
                            throw std::invalid_argument("'" + where + ".test' must be \"before\" (test the condition "
                                                        "before each iteration) or \"after\"");
                        }
                        step.test_after = t == "after";
                    }
                }
            } else {   // fail
                step.kind = ActivityKind::Fail;
                if (!item.at("fail").is_string()) {
                    throw std::invalid_argument("'" + where + ".fail' must be a message (a string)");
                }
                step.fail_message = item.at("fail");
            }
            return step;
        }

        std::vector<WorkflowStep> parse_list(const Json& list, const std::string& path_prefix,
                                             const std::string& json_loc, int depth) {
            if (!list.is_array()) {
                throw std::invalid_argument("'" + json_loc + "' must be a list of activities");
            }
            std::vector<WorkflowStep> steps;
            for (size_t i = 0; i < list.size(); ++i) {
                steps.push_back(parse_item(list[i], path_prefix + std::to_string(i),
                                           json_loc + "[" + std::to_string(i) + "]", depth, true));
            }
            return steps;
        }

    } // namespace

    size_t count_activities(const std::vector<WorkflowStep>& steps) {
        size_t n = 0;
        for (const auto& s : steps) {
            n += 1 + count_activities(s.body) + count_activities(s.else_body);
            for (const auto& c : s.cases) n += count_activities(c.steps);
            if (s.default_body) n += count_activities(*s.default_body);
            if (s.catch_body) n += count_activities(*s.catch_body);
            if (s.finally_body) n += count_activities(*s.finally_body);
            for (const auto& b : s.branches) n += count_activities(b.steps);
        }
        return n;
    }

    namespace {
        /// Strands alive at once below a list: the most any one item has (a
        /// list's blocks run one after another: blocks are never parallel).
        size_t list_strands(const std::vector<WorkflowStep>& steps);
        size_t item_strands(const WorkflowStep& s) {
            const auto most = [](std::initializer_list<size_t> v) { return std::max(v); };
            switch (s.kind) {
                case ActivityKind::Branches: {
                    size_t n = 0;
                    for (const auto& b : s.branches) n = std::min<size_t>(n + 1 + list_strands(b.steps), std::numeric_limits<size_t>::max() / 2);
                    return n;
                }
                case ActivityKind::Foreach:
                    return s.max_parallel > 1 ? std::min<size_t>(s.max_parallel * (1 + list_strands(s.body)), std::numeric_limits<size_t>::max() / 2)
                                              : list_strands(s.body);
                case ActivityKind::If:
                    return most({list_strands(s.body), list_strands(s.else_body)});
                case ActivityKind::Switch: {
                    size_t n = s.default_body ? list_strands(*s.default_body) : 0;
                    for (const auto& c : s.cases) n = std::max(n, list_strands(c.steps));
                    return n;
                }
                case ActivityKind::Try:
                    return most({list_strands(s.body), s.catch_body ? list_strands(*s.catch_body) : 0,
                                 s.finally_body ? list_strands(*s.finally_body) : 0});
                default:
                    return list_strands(s.body);
            }
        }
        size_t list_strands(const std::vector<WorkflowStep>& steps) {
            size_t n = 0;
            for (const auto& s : steps) n = std::max(n, std::min<size_t>(item_strands(s), std::numeric_limits<size_t>::max() / 2));
            return n;
        }
        size_t while_cost(const std::vector<WorkflowStep>& steps) {
            size_t most = 0;
            const auto visit = [&](const std::vector<WorkflowStep>& l) { most = std::max(most, while_cost(l)); };
            for (const auto& s : steps) {
                if (s.kind == ActivityKind::While) most = std::max(most, s.max_iterations * count_activities(s.body));
                visit(s.body);
                visit(s.else_body);
                for (const auto& c : s.cases) visit(c.steps);
                if (s.default_body) visit(*s.default_body);
                if (s.catch_body) visit(*s.catch_body);
                if (s.finally_body) visit(*s.finally_body);
                for (const auto& b : s.branches) visit(b.steps);
            }
            return most;
        }
    } // namespace

    void for_each_step(const std::vector<WorkflowStep>& steps, const std::function<void(const WorkflowStep&)>& visit) {
        for (const auto& s : steps) {
            visit(s);
            for_each_step(s.body, visit);
            for_each_step(s.else_body, visit);
            for (const auto& c : s.cases) for_each_step(c.steps, visit);
            if (s.default_body) for_each_step(*s.default_body, visit);
            if (s.catch_body) for_each_step(*s.catch_body, visit);
            if (s.finally_body) for_each_step(*s.finally_body, visit);
            for (const auto& b : s.branches) for_each_step(b.steps, visit);
        }
    }

    size_t max_strands(const std::vector<WorkflowStep>& steps) { return list_strands(steps); }
    size_t max_while_activities(const std::vector<WorkflowStep>& steps) { return while_cost(steps); }

    std::optional<std::string> definition_limits_error(const std::vector<WorkflowStep>& steps,
                                                       const DefinitionLimits& limits) {
        std::optional<std::string> too_big;
        if (const size_t strands = max_strands(steps); strands > limits.max_strands) {
            too_big = "The workflow can run " + std::to_string(strands) + " strands (branches, parallel foreach "
                      "iterations) at once; the limit is " + std::to_string(limits.max_strands) +
                      " (workflow.max_strands)";
        }
        std::function<void(const std::vector<WorkflowStep>&)> foreach_widths = [&](const std::vector<WorkflowStep>& list) {
            for (const auto& s : list) {
                if (too_big) return;
                if (s.kind == ActivityKind::Foreach && s.max_parallel > limits.max_parallel_steps) {
                    too_big = "A foreach has max_parallel " + std::to_string(s.max_parallel) + "; the limit is " +
                              std::to_string(limits.max_parallel_steps) + " (workflow.max_parallel_steps)";
                    return;
                }
                foreach_widths(s.body);
                foreach_widths(s.else_body);
                for (const auto& c : s.cases) foreach_widths(c.steps);
                if (s.default_body) foreach_widths(*s.default_body);
                if (s.catch_body) foreach_widths(*s.catch_body);
                if (s.finally_body) foreach_widths(*s.finally_body);
                for (const auto& b : s.branches) foreach_widths(b.steps);
            }
        };
        foreach_widths(steps);
        if (const size_t cost = max_while_activities(steps); !too_big && cost > limits.max_executed_activities) {
            too_big = "A while can run " + std::to_string(cost) + " activities (max_iterations x its body); "
                      "the limit is " + std::to_string(limits.max_executed_activities) +
                      " (workflow.max_executed_activities)";
        }
        return too_big;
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
            const auto& steps = json.at("steps");
            for (size_t i = 0; i < steps.size(); ++i) {
                def.steps.push_back(parse_item(steps[i], std::to_string(i), "steps[" + std::to_string(i) + "]",
                                               0, false));
                def.has_blocks = def.has_blocks || def.steps.back().is_block();
            }
        }

        if (auto error = reference_error(def)) {
            throw std::invalid_argument(*error);
        }
        return def;
    }

    namespace {

        /// One list on the way from the top level to the activity being
        /// checked, and the index of the item reached in it.
        struct ScopeFrame {
            const std::vector<WorkflowStep>* list;
            size_t index;
            /// A try body seen from its catch/finally (all of it visible; not
            /// a list the activity is part of).
            bool extra = false;
        };

        /// Checks the references of every activity in @p list (and below),
        /// with lexical scope: an activity sees the items before it in its own
        /// list and those before each enclosing block in the enclosing lists.
        std::optional<std::string> check_list_refs(const WorkflowDefinition& definition,
                                                   const std::vector<WorkflowStep>& list,
                                                   std::vector<ScopeFrame>& frames,
                                                   const std::string& path_prefix,
                                                   const std::string& json_prefix,
                                                   bool in_catch,
                                                   std::vector<std::string>& loops) {
            constexpr const char* rule = "; a placeholder can only use the output of an earlier step";
            const auto undeclared_input = [&](const std::vector<std::string>& names) -> std::optional<std::string> {
                if (!definition.declares_inputs) return std::nullopt;   // plain text there
                for (const auto& name : names) {
                    if (!definition.inputs.contains(name)) return name;
                }
                return std::nullopt;
            };
            frames.push_back({&list, 0});
            const bool top = frames.size() == 1;
            for (size_t i = 0; i < list.size(); ++i) {
                frames.back().index = i;
                const auto& step = list[i];
                const size_t top_index = frames.front().index;
                const std::string path = path_prefix + std::to_string(i);
                const std::string where = json_prefix + "[" + std::to_string(i) + "]";
                const std::string who = top
                    ? "Step " + std::to_string(i + 1) + " (steps[" + std::to_string(i) + "])"
                    : "Activity " + path + " (" + where + ")";

                PlaceholderResolver::References refs;
                const bool expression = step.kind == ActivityKind::If || step.kind == ActivityKind::Switch ||
                                        step.kind == ActivityKind::Foreach || step.kind == ActivityKind::While;
                if (step.kind == ActivityKind::Command) {
                    refs = PlaceholderResolver::references(step.params);
                } else if (step.kind == ActivityKind::Fail) {
                    refs = PlaceholderResolver::references(step.fail_message);
                } else if (expression && step.condition) {
                    const auto& e = step.condition->references();
                    refs.positions = e.positions;
                    refs.names = e.names;
                    refs.inputs = e.inputs;
                    refs.secrets = e.secrets;
                    refs.error = e.error;
                    refs.loop = e.loop;
                    refs.loop_names = e.loop_names;
                }
                if (refs.error && !in_catch) {
                    return who + (expression ? " reads error.* in its expression" : " uses {{error.*}}") +
                           ", which is only available inside a catch block";
                }
                // loop.* inside a loop; a loop's own expression is evaluated
                // outside it (it reads the enclosing loop).
                if (refs.loop && loops.empty()) {
                    return who + (expression ? " reads loop.* in its expression" : " uses {{loop.*}}") +
                           ", which is only available inside foreach and while blocks";
                }
                for (const auto& name : refs.loop_names) {
                    if (std::find(loops.begin(), loops.end(), name) == loops.end()) {
                        return who + " refers to loop '" + name + "' (" +
                               (expression ? "loops." + name : "{{loops." + name + "...}}") +
                               "), but it is not inside a foreach or while of that name";
                    }
                }

                if (expression) {
                    // Which branch ran is recorded: branching on a secret
                    // would leak it a bit at a time.
                    if (!refs.secrets.empty()) {
                        return who + " reads secret '" + refs.secrets.front() +
                               "' in its expression; secrets cannot be used in conditions";
                    }
                    for (const auto& name : refs.inputs) {
                        if (!definition.declares_inputs || !definition.inputs.contains(name)) {
                            return who + " refers to input '" + name + "' (inputs." + name +
                                   "), but the workflow declares no such input";
                        }
                        if (definition.inputs.at(name).sensitive) {
                            return who + " reads the sensitive input '" + name +
                                   "' in its expression; sensitive inputs cannot be used in conditions";
                        }
                    }
                } else {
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
                }
                for (size_t pos : refs.positions) {
                    const std::string text = "{{step" + std::to_string(pos) + ".output...}}";
                    if (pos == PlaceholderResolver::kPositionOutOfRange) {
                        return who + " refers to a step number that is out of range" + rule;
                    }
                    if (pos == 0) {
                        return who + " refers to step 0 (" + text + "); steps count from 1";
                    }
                    if (pos == top_index + 1) {
                        return top ? who + " refers to its own output (" + text + ")" + rule
                                   : who + " refers to step " + std::to_string(pos) + " (" + text +
                                         "), the block it is part of";
                    }
                    if (pos > top_index + 1) {
                        return who + " refers to step " + std::to_string(pos) + " (" + text +
                               "), which comes after it" + rule;
                    }
                }
                // A while tested after each iteration reads the body just run.
                const bool after_body = step.kind == ActivityKind::While && step.test_after;
                if (after_body) frames.push_back({&step.body, step.body.size(), true});
                struct PopAfter {
                    std::vector<ScopeFrame>& f; bool on;
                    ~PopAfter() { if (on) f.pop_back(); }
                } pop_after{frames, after_body};
                for (const auto& name : refs.names) {
                    bool visible = false;
                    for (size_t f = frames.size(); f-- > 0 && !visible;) {
                        const auto& frame = frames[f];
                        visible = std::any_of(frame.list->begin(),
                                              frame.list->begin() + static_cast<std::ptrdiff_t>(frame.index),
                                              [&](const WorkflowStep& s) { return s.name == name; });
                    }
                    if (visible) continue;
                    const std::string text = "{{steps." + name + ".output...}}";
                    bool enclosing = false;
                    for (size_t f = 0; f + 1 < frames.size(); ++f) {
                        if (frames[f].extra) continue;
                        enclosing = enclosing || (*frames[f].list)[frames[f].index].name == name;
                    }
                    if (enclosing) {
                        return who + " refers to step '" + name + "' (" + text + "), the block it is part of";
                    }
                    if (step.name == name) return who + " refers to its own output (" + text + ")" + rule;
                    return top ? who + " refers to step '" + name + "' (" + text +
                                     "), but no earlier step has that name"
                               : who + " refers to step '" + name + "' (" + text +
                                     "), but no earlier step it can see has that name (names inside "
                                     "other blocks are not visible)";
                }

                // The body frame was for the condition only, not for the body itself.
                if (pop_after.on) {
                    frames.pop_back();
                    pop_after.on = false;
                }

                // The block's own lists.
                const auto check = [&](const std::vector<WorkflowStep>& child, const std::string& part,
                                       const std::string& json_part, bool catching = false) {
                    return check_list_refs(definition, child, frames, path + "." + part + ".", where + "." + json_part,
                                           in_catch || catching, loops);
                };
                // catch / finally also see the try body's names (they may not have run: exists()).
                const auto check_handler = [&](const std::vector<WorkflowStep>& child, const std::string& json_part,
                                               const std::string& part, bool catching) {
                    frames.push_back({&step.body, step.body.size(), true});
                    auto e = check(child, part, json_part, catching);
                    frames.pop_back();
                    return e;
                };
                std::optional<std::string> error;
                switch (step.kind) {
                    case ActivityKind::Sequence: error = check(step.body, "sequence", "sequence"); break;
                    case ActivityKind::If:
                        error = check(step.body, "then", "then");
                        if (!error && step.has_else) error = check(step.else_body, "else", "else");
                        break;
                    case ActivityKind::Switch:
                        for (size_t k = 0; k < step.cases.size() && !error; ++k) {
                            error = check(step.cases[k].steps, "cases." + std::to_string(k) + ".steps",
                                          "cases[" + std::to_string(k) + "].steps");
                        }
                        if (!error && step.default_body) error = check(*step.default_body, "default", "default");
                        break;
                    case ActivityKind::Try:
                        error = check(step.body, "try", "try");
                        if (!error && step.catch_body) {
                            // A catch written as {"on", "steps"} has its list under "steps".
                            error = check_handler(*step.catch_body, step.catch_as_object ? "catch.steps" : "catch",
                                                  "catch", true);
                        }
                        if (!error && step.finally_body) error = check_handler(*step.finally_body, "finally", "finally", false);
                        break;
                    case ActivityKind::Branches:
                        for (size_t k = 0; k < step.branches.size() && !error; ++k) {
                            const auto& b = step.branches[k];
                            const std::string n = std::to_string(k);
                            error = b.as_object ? check(b.steps, "branches." + n + ".steps", "branches[" + n + "].steps")
                                                : check(b.steps, "branches." + n, "branches[" + n + "]");
                        }
                        break;
                    case ActivityKind::Foreach:
                    case ActivityKind::While:
                        loops.push_back(step.name.value_or(""));
                        error = check(step.body, "steps", "steps");
                        loops.pop_back();
                        break;
                    default: break;
                }
                if (error) return error;
            }
            frames.pop_back();
            return std::nullopt;
        }

        // visible_names(): the scope check_list_refs() enforces, as data. It
        // walks the JSON (not a parsed definition) so a definition with
        // problems still gets completions; anything malformed is skipped.
        // Linear in the definition: each list's names are listed once, and
        // each activity points at its list (the designer follows the links).
        bool json_is_block(const Json& item) {
            static const char* const keys[] = {"sequence", "if", "switch", "fail", "branches", "foreach", "while", "try"};
            if (!item.is_object() || item.contains("command")) return false;
            for (const char* k : keys) {
                if (item.contains(k)) return true;
            }
            return false;
        }
        Json json_name(const Json& item) {
            if (item.is_object()) {
                if (const auto it = item.find("name"); it != item.end() && it->is_string() && !it->get<std::string>().empty()) {
                    return *it;
                }
            }
            return nullptr;
        }
        struct ScopeWalk {
            Json activities = Json::object();
            Json lists = Json::object();
            std::vector<std::string> loops;

            /// @p list at @p where, owned by the activity @p parent ("" at the
            /// top); @p sees: a list it sees whole (a try body, for catch/finally).
            void list(const Json& items, const std::string& where, const std::string& parent, const std::string& sees,
                      bool in_catch, size_t top_index, int depth) {
                if (!items.is_array() || depth > kMaxBlockDepth) return;
                Json names = Json::array();
                for (const auto& it : items) names.push_back(json_name(it));
                Json entry = {{"names", std::move(names)}};
                if (!parent.empty()) entry["parent"] = parent;
                if (!sees.empty()) entry["sees"] = sees;
                lists[where] = std::move(entry);
                for (size_t i = 0; i < items.size(); ++i) {
                    activity(items[i], where, i, depth == 0 ? i : top_index, in_catch, depth);
                }
            }

            void activity(const Json& item, const std::string& list_where, size_t i, size_t top_index, bool in_catch,
                          int depth) {
                const std::string where = list_where + "[" + std::to_string(i) + "]";
                Json entry = {{"list", list_where}, {"index", i}, {"positions", top_index}};
                if (!loops.empty()) {
                    Json named = Json::array();
                    for (const auto& n : loops) {
                        if (!n.empty()) named.push_back(n);
                    }
                    entry["loop"] = true;
                    entry["loops"] = std::move(named);
                }
                if (in_catch) entry["error"] = true;
                const bool block = json_is_block(item);
                // A while tested after each iteration: its condition also sees the body.
                if (block && item.contains("while") && item.value("test", Json()) == Json("after") &&
                    item.contains("steps") && item.at("steps").is_array()) {
                    entry["condition_list"] = where + ".steps";
                }
                activities[where] = std::move(entry);
                if (!block) return;

                const auto field = [&](const char* key) -> const Json* {
                    const auto it = item.find(key);
                    return it == item.end() ? nullptr : &*it;
                };
                const auto visit = [&](const Json& child, const std::string& part, bool catching = false,
                                       const std::string& sees = "") {
                    list(child, where + "." + part, where, sees, in_catch || catching, top_index, depth + 1);
                };
                for (const char* key : {"sequence", "then", "else", "default", "try"}) {
                    if (const Json* l = field(key)) visit(*l, key);
                }
                if (const Json* cases = field("cases"); cases && cases->is_array()) {
                    for (size_t k = 0; k < cases->size(); ++k) {
                        const Json& c = (*cases)[k];
                        if (c.is_object() && c.contains("steps")) visit(c.at("steps"), "cases[" + std::to_string(k) + "].steps");
                    }
                }
                // catch / finally see the try body whole (it may not all have run: exists()).
                const Json* body = field("try");
                const std::string try_list = body && body->is_array() ? where + ".try" : "";
                if (const Json* c = field("catch")) {
                    if (c->is_array()) visit(*c, "catch", true, try_list);
                    else if (c->is_object() && c->contains("steps")) visit(c->at("steps"), "catch.steps", true, try_list);
                }
                if (const Json* f = field("finally")) visit(*f, "finally", false, try_list);
                if (const Json* brs = field("branches"); brs && brs->is_array()) {
                    for (size_t k = 0; k < brs->size(); ++k) {
                        const Json& br = (*brs)[k];
                        const std::string n = "branches[" + std::to_string(k) + "]";
                        if (br.is_array()) visit(br, n);
                        else if (br.is_object() && br.contains("steps")) visit(br.at("steps"), n + ".steps");
                    }
                }
                // A loop's own expression is evaluated outside it: only the body is inside.
                if (item.contains("foreach") || item.contains("while")) {
                    const Json n = json_name(item);
                    loops.push_back(n.is_string() ? n.get<std::string>() : "");
                    if (const Json* b = field("steps")) visit(*b, "steps");
                    loops.pop_back();
                }
            }
        };

    } // namespace

    Json visible_names(const Json& definition) {
        ScopeWalk walk;
        if (definition.is_object() && definition.contains("steps")) {
            walk.list(definition.at("steps"), "steps", "", "", false, 0, 0);
        }
        return Json{{"activities", std::move(walk.activities)}, {"lists", std::move(walk.lists)}};
    }

    std::optional<std::string> reference_error(const WorkflowDefinition& definition) {
        const auto undeclared_input = [&](const std::vector<std::string>& names) -> std::optional<std::string> {
            if (!definition.declares_inputs) return std::nullopt;   // plain text there
            for (const auto& name : names) {
                if (!definition.inputs.contains(name)) return name;
            }
            return std::nullopt;
        };
        std::vector<ScopeFrame> frames;
        std::vector<std::string> loops;
        if (auto error = check_list_refs(definition, definition.steps, frames, "", "steps", false, loops)) return error;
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
                add_secret_forms(own, *value);
                add_secret_forms(*secrets, *value);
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

        // Every activity counts, blocks included (a flat workflow: its steps).
        const size_t step_count = count_activities(definition.steps);
        const bool has_blocks = std::ranges::any_of(definition.steps, &WorkflowStep::is_block);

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
        const auto caller_deadline = ExecutionContext::deadline();
        if (caller_deadline && (!run_deadline || *caller_deadline < *run_deadline)) {
            run_deadline = caller_deadline;
            inherited_deadline_binds = true;
        }
        const std::string run_deadline_text = inherited_deadline_binds
            ? "Timed out: the calling step's deadline passed"
            : run_limit ? "Workflow timed out after " + std::to_string(run_limit->count()) + " ms" : std::string();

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
                (has_blocks ? " activities" : " steps") + "; the limit is " +
                std::to_string(options_.max_steps) + " (workflow.max_steps)";
            if (logger_) logger_->warn(result.error_message);
            return result;
        }
        // Concurrency and loop sizes, also before anything runs (§7).
        {
            const auto too_big = definition_limits_error(definition.steps,
                DefinitionLimits{options_.max_strands, options_.max_parallel_steps, options_.max_executed_activities});
            if (too_big) {
                result.success = false;
                result.error_message = *too_big;
                if (logger_) logger_->warn(result.error_message);
                return result;
            }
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

        // One execution of a step list: the top level, or a block's list
        // (docs/wf-phase2-composite-activities.md §4). Lists live in `lists`
        // (a deque: addresses stay valid) until the run's result is built.
        // Each list is a cancellation scope (§5.1), chained to its parent's:
        // a failure stops its own list and each enclosing one up to the try
        // that catches it, or the run.
        struct ListRun;
        struct ActivityRef {
            ListRun* list = nullptr;
            size_t index = 0;
        };
        /// The deadline or limit a failure came under: only a failure of the
        /// activity's own (Own) can be caught; a timeout under a block's
        /// deadline becomes that block's own once it reaches it; the run's
        /// deadline and budgets are never caught (§5.3, §5.4).
        struct Binding {
            enum Kind { Own, Block, Run } kind = Own;
            const ListRun* list = nullptr;   ///< Block: the block's list and index
            size_t index = 0;
        };
        // TryBody / Catch / Finally: a try's lists. Branch / Iteration: a
        // branch, a loop iteration: a failure stops there, and the block decides.
        enum class Role { Plain, TryBody, Catch, Finally, Branch, Iteration };
        struct ListRun {
            const std::vector<WorkflowStep>* steps = nullptr;
            /// By item index; guarded by results_mutex (`parallel: true` steps
            /// run concurrently with the items that follow them).
            std::vector<WorkflowStepResult> results;
            std::vector<char> done;                    ///< result recorded; results_mutex
            std::vector<Orcha::Json> executed_params;  ///< for rollback; results_mutex
            std::vector<Binding> bound;                ///< what each failure came under; results_mutex
            /// Completion signal of each launched `parallel: true` item.
            std::vector<std::shared_future<void>> in_flight;
            std::vector<std::vector<size_t>> deps;
            /// The lists each block item ran, in order (written only by the thread running this list).
            std::vector<std::vector<ListRun*>> children;
            ListRun* parent = nullptr;
            size_t parent_index = 0;       ///< the block item in parent that runs this list
            std::string path_prefix;       ///< "" at the top, "2.then." below
            bool top = false;
            Role role = Role::Plain;
            // Cancellation scope.
            std::stop_source scope;
            std::unique_ptr<std::stop_callback<std::function<void()>>> link;   ///< to the parent's (or shutdown's)
            bool detached = false;         ///< a finally: only shutdown stops it (§5.4)
            bool flagged = false;          ///< stopped by a failure; results_mutex
            std::optional<ActivityRef> reason;   ///< that failure (an activity in it or below); results_mutex
            bool caught_here = false;      ///< a try body whose failure its catch takes; results_mutex
            // This list's own deadline (the run's at the top, its block's
            // timeout_ms below); limits_of() combines it with the enclosing ones.
            std::optional<Clock::time_point> deadline;
            Binding deadline_owner;
            std::string deadline_text;     ///< the error of a step cut off by it
            std::string own_timeout_message;   ///< the block's error when its own deadline bound
            // A finally: when it opened, and when its block's list was
            // stopped (0: not yet; set by a stop callback on any thread).
            Clock::time_point opened{};
            std::optional<std::int64_t> finally_ms;
            std::atomic<Clock::rep> parent_stopped_at{0};
            std::unique_ptr<std::stop_callback<std::function<void()>>> watch;
            bool handler = false;          ///< in catch/finally (or below): not rolled back (§5.6)
            ListRun* extra_scope = nullptr;    ///< catch/finally: the try body, whose names they see
            const Orcha::Json* error = nullptr;   ///< in a catch (or below): {{error.*}}
            Orcha::Json error_value;       ///< a catch's own error
            /// Runs off the run's own thread (a branch, a parallel iteration, or
            /// below one): its commands take a max_parallel_steps slot.
            bool strand = false;
            /// An iteration: {"item", "index"}, and its loop's name ("" if none).
            Orcha::Json loop_value;
            std::string loop_name;
            /// Why its block stopped it, when no failure did ("branch 1
            /// completed"); results_mutex.
            std::string stop_label;
        };
        // Lists are added by the thread running their block (strands too),
        // under lists_mutex; elements never move. Read whole after the run.
        std::deque<ListRun> lists;
        std::mutex lists_mutex;
        std::mutex results_mutex;
        const auto new_list = [&](const std::vector<WorkflowStep>& steps, ListRun* parent, size_t parent_index,
                                  std::string path_prefix) -> ListRun& {
            ListRun& l = [&]() -> ListRun& {
                std::lock_guard lock(lists_mutex);
                return lists.emplace_back();
            }();
            l.steps = &steps;
            l.results.resize(steps.size());
            l.done.resize(steps.size(), 0);
            l.executed_params.resize(steps.size());
            l.bound.resize(steps.size());
            l.in_flight.resize(steps.size());
            l.children.resize(steps.size());
            l.top = parent == nullptr;
            l.deps = step_dependencies(steps, l.top);
            l.parent = parent;
            l.parent_index = parent_index;
            l.path_prefix = std::move(path_prefix);
            return l;
        };
        // "step 3" at the top level (as before), "activity 2.then.0" below.
        const auto label = [](const ListRun& l, size_t i) {
            return l.top ? "step " + std::to_string(i + 1) : "activity " + l.path_prefix + std::to_string(i);
        };
        const auto capitalized = [](std::string s) {
            if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') s[0] = static_cast<char>(s[0] - 'a' + 'A');
            return s;
        };
        // What step idempotency keys are derived from: the 1-based index at
        // the top level (keys of existing workflows do not change), the path below.
        const auto key_id = [](const ListRun& l, size_t i) {
            return l.top ? std::to_string(i + 1) : l.path_prefix + std::to_string(i);
        };
        // Lexical scope: the items before i in its list (and, in catch /
        // finally, the try body's), then those before each enclosing block.
        // Callers hold results_mutex.
        const auto find_named = [](const ListRun& l, size_t i, const std::string& name) -> ActivityRef {
            const ListRun* list = &l;
            size_t upto = i;
            while (list) {
                for (size_t j = upto; j-- > 0;) {
                    if ((*list->steps)[j].name == name) return {const_cast<ListRun*>(list), j};
                }
                if (const ListRun* body = list->extra_scope) {
                    for (size_t j = body->steps->size(); j-- > 0;) {
                        if ((*body->steps)[j].name == name) return {const_cast<ListRun*>(body), j};
                    }
                }
                upto = list->parent_index;
                list = list->parent;
            }
            return {};
        };
        const auto find_position = [](const ListRun& l, size_t pos) -> ActivityRef {
            const ListRun* top = &l;
            while (top->parent) top = top->parent;
            if (pos < 1 || pos > top->results.size()) return {};
            return {const_cast<ListRun*>(top), pos - 1};
        };
        // {{loop.*}} / loop.*: the innermost iteration (name ""), or the
        // iteration of the enclosing loop named @p name.
        const auto loop_of = [](const ListRun& l, const std::string& name) -> const Orcha::Json* {
            for (const ListRun* s = &l; s; s = s->parent) {
                if (s->role == Role::Iteration && (name.empty() || s->loop_name == name)) return &s->loop_value;
            }
            return nullptr;
        };
        const auto lookup_for = [&](const ListRun& l, size_t i) {
            PlaceholderResolver::Lookup lookup;
            lookup.by_position = [&l, &find_position](size_t pos) -> const WorkflowStepResult* {
                const auto ref = find_position(l, pos);
                return ref.list ? &ref.list->results[ref.index] : nullptr;
            };
            lookup.by_name = [&l, i, &find_named](const std::string& name) -> const WorkflowStepResult* {
                const auto ref = find_named(l, i, name);
                return ref.list ? &ref.list->results[ref.index] : nullptr;
            };
            lookup.error = l.error;
            lookup.loop = [&l, &loop_of](const std::string& name) { return loop_of(l, name); };
            return lookup;
        };
        // In catch / finally a name may be a try-body step that did not run
        // or failed: using its output fails the activity (guard with exists()).
        // Callers hold results_mutex.
        const auto unusable_reference = [&](const ListRun& l, size_t i,
                                            const PlaceholderResolver::References& refs) -> std::optional<std::string> {
            for (const auto& name : refs.names) {
                const auto ref = find_named(l, i, name);
                if (!ref.list) continue;
                const bool ran = ref.list->done[ref.index] && !ref.list->results[ref.index].skipped;
                if (!ran || !ref.list->results[ref.index].success) {
                    return "{{steps." + name + ".output...}} refers to step '" + name + "', which " +
                           (ran ? "did not succeed" : "did not run") + "; guard it with exists(steps." + name + ")";
                }
            }
            return std::nullopt;
        };
        // Commands running off the run's own thread now (at most
        // max_parallel_steps): `parallel: true` steps and commands on strands;
        // guarded by slots_mutex, signalled when one finishes (§7).
        std::size_t parallel_running = 0;
        std::mutex slots_mutex;
        std::condition_variable_any slot_freed;
        // Activities started so far (max_executed_activities).
        std::atomic<std::size_t> executed_activities{0};
        const std::string activity_limit_text = "The run started more than " +
            std::to_string(options_.max_executed_activities) + " activities (workflow.max_executed_activities)";
        // Counts one activity; false once the run is past its limit.
        const auto admit_activity = [&] {
            return executed_activities.fetch_add(1) < options_.max_executed_activities;
        };
        // Bytes of step output kept so far (max_run_output_bytes); results_mutex.
        std::size_t run_output_bytes = 0;
        // For rollback: the order command activities succeeded in (their
        // resolved parameters are in their list). Guarded by results_mutex.
        std::vector<ActivityRef> completion_order;
        // Whether an outside cancel (user, shutdown, parent) had already come
        // when the failure that reached the run was recorded: then the run
        // was cancelled, even if that step failed on its own. results_mutex.
        bool cancel_came_first = false;
        // Once the run is stopping, every finally shares one cleanup window
        // from the stop (§5.4): when run_stop was stopped (0: not yet).
        std::atomic<Clock::rep> run_stopped_at{0};
        std::stop_callback on_run_stop(run_stop.get_token(), [&run_stopped_at] {
            Clock::rep expected = 0;
            run_stopped_at.compare_exchange_strong(expected, std::max<Clock::rep>(1, Clock::now().time_since_epoch().count()));
        });
        const auto context = ExecutionContext::capture();

        // Whether try block @p t takes a failure of @p kind that came under @p bind.
        const auto catchable = [](const WorkflowStep& t, StepFailure kind, const Binding& bind) {
            if (bind.kind != Binding::Own) return false;
            switch (kind) {
                case StepFailure::Command: case StepFailure::Validation: case StepFailure::NotFound:
                case StepFailure::CircuitOpen: case StepFailure::Timeout: case StepFailure::Limit: break;
                default: return false;   // a cancel is never caught
            }
            return t.catch_on.empty() || std::find(t.catch_on.begin(), t.catch_on.end(), kind) != t.catch_on.end();
        };
        // A failure at l[i]: stops its list and each enclosing list, up to a
        // try body whose catch takes it (§5.1). Nothing is caught once a
        // scope on the way had been stopped already (§5.4). Call without
        // results_mutex.
        // @p origin: where it really failed, when l[i] (a branches or loop
        // block) reports a failure from one of its strands as its own.
        const auto fail_up = [&](ListRun& l, size_t i, std::optional<ActivityRef> origin = std::nullopt) {
            std::vector<std::stop_source> to_stop;
            {
                std::lock_guard lock(results_mutex);
                const ActivityRef leaf = origin.value_or(ActivityRef{&l, i});
                const StepFailure kind = l.results[i].failure;
                Binding bind = l.bound[i];
                for (ListRun* s = &l;;) {
                    if (s->flagged || (!s->top && s->scope.stop_requested()) ||
                        (s->top && s->scope.stop_requested() && !cancelled_from_outside())) {
                        // Already stopping. After an outside cancel, the first
                        // failure is still the run's error (the run is cancelled).
                        ListRun* root = s;
                        while (root->parent) root = root->parent;
                        if (!root->reason && cancelled_from_outside()) {
                            root->reason = leaf;
                            cancel_came_first = true;
                        }
                        break;
                    }
                    s->flagged = true;
                    s->reason = leaf;
                    to_stop.push_back(s->scope);
                    if (s->top) {
                        cancel_came_first = cancelled_from_outside();
                        break;
                    }
                    if (s->detached) break;   // its block's list is stopping already
                    // A branch or an iteration: its block decides (completion,
                    // the other iterations) and reports the failure as its own.
                    if (s->role == Role::Branch || s->role == Role::Iteration) break;
                    ListRun* parent = s->parent;
                    const size_t bi = s->parent_index;
                    const auto& block = (*parent->steps)[bi];
                    // Past the block whose own deadline it came under, it is that
                    // block's own timeout: catchable by an enclosing try, never by
                    // that block's own catch (§5.3).
                    const bool own_deadline = bind.kind == Binding::Block && bind.list == parent && bind.index == bi;
                    if (own_deadline) bind = Binding{};
                    if (!own_deadline && block.kind == ActivityKind::Try && s->role == Role::TryBody &&
                        block.catch_body && catchable(block, kind, bind)) {
                        // Nothing is caught under a scope already stopping (§5.4),
                        // including one whose stop is still on its way down.
                        bool stopping = false;
                        for (const ListRun* a = parent; a; a = a->detached ? nullptr : a->parent) {
                            if (a->flagged || a->scope.stop_requested()) { stopping = true; break; }
                        }
                        if (!stopping) {
                            s->caught_here = true;
                            break;
                        }
                    }
                    s = parent;
                }
            }
            for (auto& source : to_stop) source.request_stop();
        };
        // Why @p l was stopped: the failure that stopped it or an enclosing
        // list (not past a detached finally), or what its block said
        // ("branch 1 completed"). Callers hold results_mutex.
        struct Cause {
            std::optional<ActivityRef> failed;
            std::string text;
        };
        const auto reason_of = [](const ListRun& l) -> Cause {
            for (const ListRun* s = &l; s; s = s->detached ? nullptr : s->parent) {
                if (!s->stop_label.empty()) return {std::nullopt, s->stop_label};
                if (s->reason) return {s->reason, ""};
            }
            return {};
        };
        // A cancelled activity's error: why it was cancelled, then what it
        // said itself (@p detail, possibly empty). Call without results_mutex.
        const auto cancel_message = [&](const ListRun& l, const std::string& detail) -> std::string {
            Cause cause;
            {
                std::lock_guard lock(results_mutex);
                if (!cancelled_from_outside()) cause = reason_of(l);
            }
            if (cause.failed || !cause.text.empty()) {
                const std::string reason = cause.failed
                    ? "Cancelled: " + label(*cause.failed->list, cause.failed->index) + " failed"
                    : "Cancelled: " + cause.text;
                return detail.empty() ? reason : reason + " (" + detail + ")";
            }
            if (detail.empty()) return "Cancelled";
            return detail.rfind("Cancelled", 0) == 0 ? detail : "Cancelled: " + detail;
        };

        // The deadline that applies inside @p l, whose it is, and the error of
        // a step it cuts off: the earliest of l's own and the enclosing ones.
        // A finally does not run under its try's own timeout_ms; once its
        // block's list is stopping it gets a cleanup window instead (§5.4):
        // the run-wide one when the run is stopping, else one of its own.
        // Evaluated whenever a deadline is needed (a stop may come at any time).
        struct Limits {
            std::optional<Clock::time_point> deadline;
            Binding owner;
            std::string text;          ///< a step cut off by it
            std::string own_message;   ///< the block's error when it bound
        };
        const auto cleanup_text = "Timed out: the cleanup window passed (workflow.cleanup_timeout_ms, " +
                                  std::to_string(options_.cleanup_timeout.count()) + " ms)";
        std::function<Limits(const ListRun&)> limits_of = [&](const ListRun& l) -> Limits {
            const Limits mine{l.deadline, l.deadline_owner, l.deadline_text, l.own_timeout_message};
            if (l.top) return mine;
            const auto earlier = [](Limits a, const Limits& b) {
                return b.deadline && (!a.deadline || *b.deadline < *a.deadline) ? b : a;
            };
            if (l.role != Role::Finally) return earlier(limits_of(*l.parent), mine);
            const ListRun& block_list = *l.parent;
            Limits e;
            bool stopping = true;
            const auto now = Clock::now();
            std::optional<Clock::time_point> run_stop_time;
            if (const auto at = run_stopped_at.load()) run_stop_time = Clock::time_point(Clock::duration(at));
            if (run_deadline && now >= *run_deadline && (!run_stop_time || *run_deadline < *run_stop_time)) {
                run_stop_time = run_deadline;
            }
            if (run_stop_time) {
                e = {*run_stop_time + options_.cleanup_timeout, Binding{Binding::Run}, cleanup_text, ""};
                if (caller_deadline && *caller_deadline < *e.deadline) {
                    e = {caller_deadline, Binding{Binding::Run}, "Timed out: the calling step's deadline passed", ""};
                }
            } else if (const auto at = l.parent_stopped_at.load()) {
                e = {Clock::time_point(Clock::duration(at)) + options_.cleanup_timeout, Binding{Binding::Run},
                     cleanup_text, ""};
                // The top list by its parents: workers must not touch the deque,
                // which the main strand may be growing.
                const ListRun* run_list_top = &l;
                while (run_list_top->parent) run_list_top = run_list_top->parent;
                e = earlier(e, limits_of(*run_list_top));
            } else {
                e = limits_of(block_list);
                stopping = false;
            }
            if (l.finally_ms) {
                const auto own = l.opened + milliseconds(*l.finally_ms);
                if (!e.deadline || own < *e.deadline) {
                    e = {own, stopping ? Binding{Binding::Run} : Binding{Binding::Block, l.parent, l.parent_index},
                         "Timed out: finally passed its finally_timeout_ms (" + std::to_string(*l.finally_ms) + " ms)",
                         l.own_timeout_message};
                }
            }
            return e;
        };

        // One attempt of step i: admission, the command call, the overrun /
        // cancel classification, output limits and the breaker outcome.
        struct Attempt {
            WorkflowStepResult result;
            bool own_deadline_timed_out = false;   // the step's own limit bound (retryable)
            Binding bound;                         // what a failure came under (catchable or not)
            bool plugin_says_final = false;        // output said "retryable": false
            bool invoked = false;                  // the command was called
            std::size_t counted_output_bytes = 0;  // added to run_output_bytes
        };
        auto run_attempt = [&](ListRun& l, size_t i, int attempt, std::optional<Orcha::Json>& resolved_params,
                               const std::string& key) -> Attempt {
            const auto& step = (*l.steps)[i];
            Attempt a;
            WorkflowStepResult& step_result = a.result;
            bool& own_deadline_timed_out = a.own_deadline_timed_out;
            std::size_t& counted_output_bytes = a.counted_output_bytes;
            // The step's deadline is the earlier of its own limit and its
            // list's (the run's, or an enclosing block's).
            const milliseconds step_limit = step.timeout_ms && *step.timeout_ms > 0
                ? milliseconds(*step.timeout_ms) : options_.default_step_timeout;
            const auto step_start = Clock::now();
            const Limits list_limits = limits_of(l);
            std::optional<Clock::time_point> deadline = list_limits.deadline;
            Binding bind = list_limits.owner;
            if (step_limit > milliseconds::zero() &&
                (!deadline || step_start + step_limit < *deadline)) {
                deadline = step_start + step_limit;
                bind = Binding{};
            }
            const auto timeout_message = [&]() -> std::string {
                if (bind.kind == Binding::Own) {
                    return "Step timed out after " + std::to_string(step_limit.count()) + " ms";
                }
                return list_limits.text;
            };

            Core::CircuitBreaker* breaker = definition.circuit_breaker
                ? &breakers_->get_or_create(step.command_name, options_.circuit_breaker_config)
                : nullptr;

            if (l.scope.stop_requested() && attempt == 1) {
                // Stopped before its command was invoked (a dependency it
                // waited for failed, or its thread started late): skipped,
                // with the run's reason filled in at the end.
                step_result.success = false;
                step_result.skipped = true;
                step_result.failure = StepFailure::Cancelled;
                breaker = nullptr;   // nothing was admitted, nothing to record
            } else if (l.scope.stop_requested()) {
                // Stopped between attempts (the backoff wait saw it first
                // in practice; this covers the race).
                step_result.success = false;
                step_result.failure = StepFailure::Cancelled;
                step_result.error_message = cancel_message(l, "");
                breaker = nullptr;
            } else if (deadline && step_start >= *deadline) {
                step_result.success = false;
                step_result.error_message = timeout_message();
                step_result.failure = StepFailure::Timeout;
                a.bound = bind;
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
                const EngineStepHost host(step.command_name, capitalized(label(l, i)), logger_, secret_values);
                const Core::ExecutionControl control(l.scope.get_token(), deadline, attempt,
                                                 key,
                                                 options_.max_step_output_bytes, &host);
                // Whether the stop came before the command returned: only
                // then is its failure the cancel's doing. A step that failed
                // on its own a moment after a sibling keeps its own failure
                // (and still counts against its breaker).
                bool stopped_before_return = false;
                // A nested run (run_job) inherits this list's scope, not the run's.
                ExecutionContext::StopScope step_scope(l.scope.get_token());
                std::optional<std::string> bad_reference;
                try {
                    if (!resolved_params && l.handler) {
                        std::lock_guard lock(results_mutex);
                        bad_reference = unusable_reference(l, i, PlaceholderResolver::references(step.params));
                    }
                    if (bad_reference) throw std::invalid_argument(*bad_reference);
                    if (!resolved_params) {
                        const auto command = registry_->get_command(step.command_name);
                        const bool json_text = command && command->query_extension(Core::kJsonTextParams) != nullptr;
                        std::lock_guard lock(results_mutex);
                        const auto lookup = lookup_for(l, i);
                        resolved_params = PlaceholderResolver::resolve(step.params, lookup, inputs,
                                                                       false, secrets_json, json_text);
                        // run_job "arguments" feed typed inputs: there a
                        // whole-value step placeholder keeps its type (a new
                        // param, so no existing definition changes; user decision).
                        if (step.command_name == "run_job" && step.params.is_object() &&
                            step.params.contains("arguments") && resolved_params->is_object()) {
                            (*resolved_params)["arguments"] = PlaceholderResolver::resolve(
                                step.params.at("arguments"), lookup, inputs, /*typed_steps=*/true,
                                secrets_json);
                        }
                        l.executed_params[i] = *resolved_params;
                    }
                    a.invoked = true;
                    step_result = execute_single_step(step, *resolved_params, l.top ? static_cast<int>(i) : -1,
                                                      control);
                    stopped_before_return = l.scope.stop_requested();
                } catch (const std::exception& ex) {
                    step_result.success = false;
                    step_result.error_message = ex.what();
                    if (bad_reference) {
                        step_result.failure = StepFailure::Validation;   // never invoked
                    } else {
                        a.invoked = true;
                        stopped_before_return = l.scope.stop_requested();
                        step_result.failure = StepFailure::Command;
                    }
                }

                if (deadline && Clock::now() > *deadline) {
                    // Returned after its deadline (it ignored or overran the
                    // control): its result is not trusted.
                    step_result.success = false;
                    step_result.error_message = timeout_message();
                    step_result.failure = StepFailure::Timeout;
                    own_deadline_timed_out = bind.kind == Binding::Own;
                    a.bound = bind;
                } else if (!step_result.success && stopped_before_return && control.stop_may_have_been_seen()) {
                    step_result.failure = StepFailure::Cancelled;
                    step_result.error_message = cancel_message(l, step_result.error_message);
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
                        a.bound = Binding{Binding::Run};   // the run's budget: never caught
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

        // Waits until @p resume_at; false if @p l was stopped first.
        const auto wait_backoff = [&](const ListRun& l, Clock::time_point resume_at) {
            std::mutex backoff_mutex;
            std::condition_variable_any backoff;
            std::unique_lock lock(backoff_mutex);
            auto token = l.scope.get_token();
            (void)backoff.wait_until(lock, token, resume_at, [] { return false; });
            return !l.scope.stop_requested();
        };

        // Runs step i after every step it references has finished, so a
        // reference to a still-running parallel step never sees a blank result.
        auto run_step = [&](ListRun& l, size_t i) -> WorkflowStepResult {
            for (size_t dep : l.deps[i]) {
                if (l.in_flight[dep].valid()) {
                    l.in_flight[dep].wait();
                }
            }

            const auto& step = (*l.steps)[i];
            std::optional<Orcha::Json> resolved_params;   // resolved once, for every attempt
            // The same for every attempt; computed before any breaker admission
            // (an exception here must not leave an admission open).
            const std::string key = step_key(key_run_id, key_id(l, i), step.command_name, "execute");
            std::vector<FailedAttempt> failed_attempts;   // every command attempt but the last
            int invoked = 0;
            Attempt a;
            // Past the run's activity budget: fails, not catchable (§7).
            const bool over_budget = !l.scope.stop_requested() && !admit_activity();
            // On a strand, the command takes a slot while it runs (its retry
            // backoff keeps it); `parallel: true` steps took theirs at launch.
            // Without one (a stop or the deadline came first) the attempt
            // below reports it.
            struct SlotRelease {
                std::size_t& running; std::mutex& m; std::condition_variable_any& cv; bool held = false;
                ~SlotRelease() {
                    if (!held) return;
                    { std::lock_guard g(m); --running; }
                    cv.notify_all();
                }
            } slot{parallel_running, slots_mutex, slot_freed};
            if (!over_budget && l.strand && !step.parallel) {
                std::unique_lock lock(slots_mutex);
                const auto free = [&] { return parallel_running < options_.max_parallel_steps; };
                const auto slot_deadline = limits_of(l).deadline;
                slot.held = slot_deadline ? slot_freed.wait_until(lock, l.scope.get_token(), *slot_deadline, free)
                                          : slot_freed.wait(lock, l.scope.get_token(), free);
                if (slot.held) ++parallel_running;
            }
            for (int attempt = 1; !over_budget; ++attempt) {
                const auto attempt_started = Clock::now();
                a = run_attempt(l, i, attempt, resolved_params, key);
                if (a.invoked) ++invoked;
                if (!step.retry || !a.invoked || !should_retry(*step.retry, a, attempt)) break;

                const auto delay_ms = backoff_delay_ms(*step.retry, attempt);
                const auto resume_at = Clock::now() + milliseconds(delay_ms);
                const Limits list_limits = limits_of(l);
                if (list_limits.deadline && resume_at >= *list_limits.deadline) {
                    a.result.error_message += list_limits.owner.kind != Binding::Run || list_limits.text == cleanup_text
                        ? " (no retry: its block's deadline would pass during backoff)"
                        : inherited_deadline_binds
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
                if (!wait_backoff(l, resume_at)) {
                    // Cancelled during the wait: no further attempt ran.
                    a = Attempt{};
                    a.result.success = false;
                    a.result.failure = StepFailure::Cancelled;
                    break;
                }
            }

            if (over_budget) {
                a.result.success = false;
                a.result.failure = StepFailure::Limit;
                a.result.error_message = activity_limit_text;
                a.bound = Binding{Binding::Run};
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
                        step_result.error_message = cancel_message(l, what);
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
            step_result.step_index = l.top ? static_cast<int>(i) : -1;
            step_result.command_name = step.command_name;
            step_result.name = step.name.value_or("");

            if (!step_result.skipped) {
                log_step_complete(step_result, capitalized(label(l, i)));
            }
            bool failed = false;
            {
                std::lock_guard lock(results_mutex);
                l.results[i] = step_result;
                l.done[i] = 1;
                l.bound[i] = a.bound;
                if (step_result.success) {
                    completion_order.push_back({&l, i});
                } else if (!step_result.skipped) {
                    failed = true;
                }
            }
            // A failure stops its list (steps running beside it are cancelled,
            // no further one starts) and goes up (fail_up).
            if (failed) fail_up(l, i);
            return step_result;
        };

        // An exception that escaped run_step on a parallel task (past the
        // command call: logging, bookkeeping) would otherwise be lost in the
        // future: record it as the step's failure and stop the run.
        auto record_escaped = [&](ListRun& l, size_t i, const std::string& what) {
            bool failed = false;
            {
                std::lock_guard lock(results_mutex);
                auto& r = l.results[i];
                if (!l.done[i]) {
                    r.success = false;
                    r.failure = StepFailure::Command;
                    r.error_message = "Step failed: " + what;
                    r.step_index = l.top ? static_cast<int>(i) : -1;
                    r.command_name = (*l.steps)[i].command_name;
                    r.name = (*l.steps)[i].name.value_or("");
                    l.done[i] = 1;
                    l.bound[i] = Binding{};
                }
                failed = !r.success;
            }
            if (failed) fail_up(l, i);
        };

        // Structured join: a list ends only when its `parallel: true` items
        // have ended too (tasks reference locals of this frame).
        auto wait_list = [](ListRun& l) {
            for (auto& f : l.in_flight) {
                if (f.valid()) {
                    f.wait();
                }
            }
        };

        // Expressions read results through the same scope as placeholders.
        // Built per evaluation; callers hold results_mutex.
        struct ScopeEnv final : ExpressionEnv {
            const std::function<ActivityRef(const std::string&)>& named;
            const std::function<ActivityRef(size_t)>& positioned;
            const Orcha::Json* bound_inputs;
            const Orcha::Json* caught;
            std::function<const Orcha::Json*(const std::string&)> loops;
            ScopeEnv(const std::function<ActivityRef(const std::string&)>& n,
                     const std::function<ActivityRef(size_t)>& p, const Orcha::Json* in, const Orcha::Json* err,
                     std::function<const Orcha::Json*(const std::string&)> lp = {})
                : named(n), positioned(p), bound_inputs(in), caught(err), loops(std::move(lp)) {}
            static const Orcha::Json* output_of(const ActivityRef& ref, std::string& why) {
                if (!ref.list || !ref.list->done[ref.index] || ref.list->results[ref.index].skipped) {
                    why = "has not run";
                    return nullptr;
                }
                const auto& r = ref.list->results[ref.index];
                if (!r.success) {
                    why = "did not succeed";
                    return nullptr;
                }
                return &r.output;
            }
            const Orcha::Json* step_output(const std::string& name, std::string& why) const override {
                return output_of(named(name), why);
            }
            const Orcha::Json* step_output(size_t position, std::string& why) const override {
                return output_of(positioned(position), why);
            }
            const Orcha::Json* inputs() const override { return bound_inputs; }
            const Orcha::Json* error() const override { return caught; }
            const Orcha::Json* loop(const std::string& name) const override { return loops ? loops(name) : nullptr; }
        };

        // Records a block's result; a failure of its own (a condition that
        // cannot be evaluated, a fail activity, no matching case, its list's
        // deadline) goes up like a step's. A failure that came from inside
        // has gone up already.
        const auto record_block = [&](ListRun& l, size_t i, WorkflowStepResult r, bool own_failure, Binding bound,
                                      std::optional<ActivityRef> origin = std::nullopt) {
            if (!r.success) log_step_complete(r, capitalized(label(l, i)));
            {
                std::lock_guard lock(results_mutex);
                l.results[i] = std::move(r);
                l.done[i] = 1;
                l.bound[i] = bound;
            }
            if (own_failure) fail_up(l, i, origin);
        };

        // A block's own deadline (its timeout_ms, §5.3), for its lists
        // (limits_of combines it with the enclosing ones).
        const auto block_limits = [&](ListRun& l, size_t i, Clock::time_point started) {
            const auto& step = (*l.steps)[i];
            Limits lim;
            if (step.timeout_ms && *step.timeout_ms > 0) {
                const std::string who = step.name && !step.name->empty() ? "block '" + *step.name + "'" : label(l, i);
                const std::string ms = std::to_string(*step.timeout_ms);
                lim.deadline = started + milliseconds(*step.timeout_ms);
                lim.owner = Binding{Binding::Block, &l, i};
                lim.text = "Timed out: " + who + " passed its timeout_ms (" + ms + " ms)";
                lim.own_message = capitalized(who) + " timed out after " + ms + " ms";
            }
            return lim;
        };
        // A block's list, in the block's scope; a finally is detached: only
        // shutdown stops it, and it watches its block's list for a stop.
        const auto open_list = [&](const std::vector<WorkflowStep>& steps, ListRun& l, size_t i, const std::string& part,
                                   Role role, const Limits& lim, bool detached) -> ListRun& {
            ListRun& c = new_list(steps, &l, i, l.path_prefix + std::to_string(i) + "." + part + ".");
            c.role = role;
            c.handler = l.handler || role == Role::Catch || role == Role::Finally;
            c.error = l.error;
            c.deadline = lim.deadline;
            c.deadline_owner = lim.owner;
            c.deadline_text = lim.text;
            c.strand = l.strand;
            c.own_timeout_message = lim.own_message;
            c.detached = detached;
            if (detached) {
                c.opened = Clock::now();
                ListRun* self = &c;
                c.watch = std::make_unique<std::stop_callback<std::function<void()>>>(
                    l.scope.get_token(), std::function<void()>([self] {
                        Clock::rep expected = 0;
                        self->parent_stopped_at.compare_exchange_strong(
                            expected, std::max<Clock::rep>(1, Clock::now().time_since_epoch().count()));
                    }));
            }
            c.link = std::make_unique<std::stop_callback<std::function<void()>>>(
                detached ? options_.cancel : l.scope.get_token(),
                std::function<void()>([source = c.scope]() mutable { source.request_stop(); }));
            l.children[i].push_back(&c);
            return c;
        };

        // How a block reports a list that failed: the failure of the item
        // on the way to what stopped the list (or of one that failed on its
        // own after a stop from outside), a timeout under the block's own
        // deadline as the block's own; Cancelled with an empty message when
        // none failed (the caller fills it in). Callers hold results_mutex.
        struct Outcome {
            StepFailure failure = StepFailure::Cancelled;
            std::string message;
            Binding bound;
            std::string path;   ///< where it failed (for {{error.path}})
        };
        const auto outcome_of = [&](const ListRun& c, const ListRun& l, size_t i) -> Outcome {
            const WorkflowStepResult* failed = nullptr;
            Outcome out;
            if (c.reason) {
                const ListRun* x = c.reason->list;
                size_t k = c.reason->index;
                out.path = x->path_prefix + std::to_string(k);
                while (x && x != &c) {
                    k = x->parent_index;
                    x = x->parent;
                }
                if (x == &c) {
                    failed = &c.results[k];
                    out.bound = c.bound[k];
                }
            }
            if (!failed) {
                for (size_t k = 0; k < c.results.size() && !failed; ++k) {
                    const auto& r = c.results[k];
                    if (c.done[k] && !r.success && !r.skipped && r.failure != StepFailure::Cancelled) {
                        failed = &r;
                        out.bound = c.bound[k];
                        out.path = c.path_prefix + std::to_string(k);
                    }
                }
            }
            if (!failed) return Outcome{};
            if (out.bound.kind == Binding::Block && out.bound.list == &l && out.bound.index == i) {
                out.failure = StepFailure::Timeout;
                out.message = c.own_timeout_message;
                out.bound = Binding{};
                return out;
            }
            out.failure = failed->failure;
            out.message = failed->error_message;
            return out;
        };

        std::function<bool(ListRun&)> run_list;

        // A block item (docs/wf-phase2-composite-activities.md §2.2): choose
        // its list(s), run them, and derive the block's outcome and output.
        // A block runs on the thread running its list (the run's, or a strand's);
        // never as a `parallel: true` task.
        auto run_block = [&](ListRun& l, size_t i) -> bool {
            for (size_t dep : l.deps[i]) {
                if (l.in_flight[dep].valid()) {
                    l.in_flight[dep].wait();
                }
            }
            if (l.scope.stop_requested()) return false;   // reported as skipped
            const auto& step = (*l.steps)[i];
            if (logger_) {
                logger_->debug("Starting " + label(l, i) + ": " + activity_kind_name(step.kind));
            }

            WorkflowStepResult r;
            r.kind = activity_kind_name(step.kind);
            r.name = step.name.value_or("");
            r.step_index = l.top ? static_cast<int>(i) : -1;

            const auto started = Clock::now();
            if (const Limits here = limits_of(l); here.deadline && started >= *here.deadline) {
                r.success = false;
                r.failure = StepFailure::Timeout;
                r.error_message = here.text;
                record_block(l, i, std::move(r), true, here.owner);
                return false;
            }
            const Limits lim = block_limits(l, i, started);
            // The block's outcome from a list that failed (outside the lock:
            // a cancel's message reads the scopes).
            const auto failure_of = [&](const ListRun& c) {
                Outcome out;
                {
                    std::lock_guard lock(results_mutex);
                    out = outcome_of(c, l, i);
                }
                if (out.failure == StepFailure::Cancelled && out.message.empty()) out.message = cancel_message(c, "");
                return out;
            };
            const auto last_output = [&](const ListRun& c) {
                std::lock_guard lock(results_mutex);   // the last item in list order (all ran)
                return c.results.empty() ? Orcha::Json(nullptr) : c.results.back().output;
            };
            // Past the run's activity budget: fails, not catchable (§7).
            if (!admit_activity()) {
                r.success = false;
                r.failure = StepFailure::Limit;
                r.error_message = activity_limit_text;
                record_block(l, i, std::move(r), true, Binding{Binding::Run});
                return false;
            }
            // A failure of the block's own (an expression, a limit).
            const auto fail_own = [&](StepFailure kind, std::string message) {
                r.success = false;
                r.failure = kind;
                r.error_message = std::move(message);
                record_block(l, i, std::move(r), true, Binding{});
                return false;
            };
            // Its list was stopped before it finished (nothing in it failed).
            const auto stopped = [&] {
                r.success = false;
                r.failure = StepFailure::Cancelled;
                r.error_message = cancel_message(l, "");
                record_block(l, i, std::move(r), false, Binding{});
                return false;
            };
            // A failed branch or iteration: the block's failure, sent up.
            const auto fail_from = [&](const ListRun& c) {
                const Outcome out = failure_of(c);
                std::optional<ActivityRef> origin;
                {
                    std::lock_guard lock(results_mutex);
                    origin = c.reason;
                }
                r.success = false;
                r.failure = out.failure;
                r.error_message = out.message;
                record_block(l, i, std::move(r), true, out.bound, origin);
                return false;
            };
            // Stops @p c because its block decided ("branch 2 completed",
            // "iteration 3 failed": §11 #5). Not when the block's own list was
            // stopped from outside: the chained stop carries that cause.
            const auto stop_list = [&](ListRun& c, const std::string& text) {
                if (l.scope.stop_requested()) return;
                {
                    std::lock_guard lock(results_mutex);
                    if (!c.reason && c.stop_label.empty()) c.stop_label = text;
                }
                c.scope.request_stop();
            };
            // A failure no block may tolerate or catch (run budget, run deadline):
            // it decides a branches block at once, whatever `completion` says.
            const auto run_bound = [&](const ListRun& c) { return failure_of(c).bound.kind == Binding::Run; };

            // Strands (§7): lists run on threads of their own, each saying
            // when it ends; the block waits for all of them (structured join).
            struct Strands {
                std::mutex m;
                std::condition_variable cv;
                std::vector<int> state;      ///< 0 running (or not started), 1 succeeded, 2 failed
                std::vector<char> fatal;     ///< failed with a run-bound failure
                std::vector<size_t> order;   ///< in the order they ended (reserved: never grows under m)
                size_t running = 0;
                size_t failed = 0;
                std::exception_ptr error;    ///< escaped run_list (the run is aborting)
                std::vector<std::future<void>> tasks;   ///< reserved; declared last: joined before m/cv go
                explicit Strands(size_t n) : state(n, 0), fatal(n, 0) {
                    order.reserve(n);
                    tasks.reserve(n);
                }
            };
            const auto start_strand = [&](Strands& st, ListRun& c, size_t k) {
                {
                    std::lock_guard g(st.m);
                    ++st.running;
                }
                try {
                    st.tasks.push_back(std::async(std::launch::async, [&st, &run_list, &run_bound, &context, list = &c, k] {
                        bool ok = false, fatal = false;
                        std::exception_ptr ex;
                        try {
                            ExecutionContext::Scope scope(context);
                            ok = run_list(*list);
                            fatal = !ok && run_bound(*list);
                        } catch (...) {
                            ex = std::current_exception();
                        }
                        {
                            std::lock_guard g(st.m);   // nothing below throws: order is reserved
                            st.state[k] = ok ? 1 : 2;
                            st.fatal[k] = fatal ? 1 : 0;
                            st.order.push_back(k);
                            if (!ok) ++st.failed;
                            if (ex && !st.error) st.error = ex;
                            --st.running;
                        }
                        st.cv.notify_all();   // st outlives the task: joined below
                    }));
                } catch (...) {
                    std::lock_guard g(st.m);
                    --st.running;
                    throw;
                }
            };
            const auto join_strands = [](Strands& st) {
                for (auto& t : st.tasks) {
                    if (t.valid()) t.wait();   // the task catches everything; its result is st.error
                }
            };
            const auto still_running = [](Strands& st, size_t k) {
                std::lock_guard g(st.m);
                return st.state[k] == 0;
            };

            if (step.kind == ActivityKind::Branches) {
                const size_t count = step.branches.size();
                // Definitions built in C++ skip from_json's checks: 0 or too many means all.
                const size_t need = step.completion_all || step.completion == 0 || step.completion > count
                                        ? count : step.completion;
                const auto branch_label = [&](size_t k) {
                    const auto& n = step.branches[k].name;
                    return n && !n->empty() ? "branch '" + *n + "'" : "branch " + std::to_string(k + 1);   // 1-based, as the dashboard shows it
                };
                std::vector<ListRun*> branch_lists;
                for (size_t k = 0; k < count; ++k) {
                    const auto& b = step.branches[k];
                    ListRun& c = open_list(b.steps, l, i, "branches." + std::to_string(k) + (b.as_object ? ".steps" : ""),
                                           Role::Branch, lim, false);
                    c.strand = true;
                    branch_lists.push_back(&c);
                }
                Strands st(count);
                try {
                    for (size_t k = 0; k < count; ++k) start_strand(st, *branch_lists[k], k);
                } catch (...) {
                    for (auto* c : branch_lists) c->scope.request_stop();
                    join_strands(st);
                    throw;
                }
                // Done as soon as `need` succeeded, or success is impossible (§5.2).
                std::optional<size_t> winner, first_failed;
                {
                    std::unique_lock lock(st.m);
                    st.cv.wait(lock, [&] {
                        size_t ok = 0, bad = 0;
                        winner.reset();
                        first_failed.reset();
                        for (size_t k : st.order) {
                            if (st.fatal[k]) {   // ends the run: no completion tolerates it
                                winner.reset();
                                first_failed = k;
                                return true;
                            }
                        }
                        for (size_t k : st.order) {
                            if (st.state[k] == 1 && ++ok == need) winner = k;
                            if (st.state[k] == 2 && !first_failed) first_failed = k;
                            if (st.state[k] == 2) ++bad;
                        }
                        if (winner) return true;
                        if (bad > count - need) return true;
                        first_failed.reset();
                        return st.error != nullptr || st.running == 0;
                    });
                }
                for (size_t k = 0; k < count; ++k) {
                    if (!still_running(st, k)) continue;
                    if (winner) stop_list(*branch_lists[k], branch_label(*winner) + " completed");
                    else if (first_failed) stop_list(*branch_lists[k], branch_label(*first_failed) + " failed");
                }
                join_strands(st);
                if (st.error) std::rethrow_exception(st.error);
                size_t succeeded = 0;
                Orcha::Json outputs = Orcha::Json::array();
                for (size_t k = 0; k < count; ++k) {
                    const bool ok = st.state[k] == 1;
                    succeeded += ok ? 1 : 0;
                    outputs.push_back(ok ? last_output(*branch_lists[k]) : Orcha::Json(nullptr));
                }
                r.completed_branches = static_cast<int>(succeeded);
                if (winner || count == 0) {
                    r.success = true;
                    r.output = std::move(outputs);
                    record_block(l, i, std::move(r), false, Binding{});
                    return true;
                }
                return fail_from(*branch_lists[first_failed.value_or(st.order.empty() ? 0 : st.order.front())]);
            }

            if (step.kind == ActivityKind::Foreach || step.kind == ActivityKind::While) {
                const std::function<ActivityRef(const std::string&)> named =
                    [&](const std::string& name) { return find_named(l, i, name); };
                const std::function<ActivityRef(size_t)> positioned =
                    [&](size_t pos) { return find_position(l, pos); };
                const auto loops = [&](const std::string& name) { return loop_of(l, name); };
                const auto open_iteration = [&](size_t k, Orcha::Json item, bool strand) -> ListRun& {
                    ListRun& c = open_list(step.body, l, i, "steps@" + std::to_string(k), Role::Iteration, lim, false);
                    c.loop_value = Orcha::Json{{"item", std::move(item)}, {"index", k}};
                    c.loop_name = step.name.value_or("");
                    c.strand = c.strand || strand;
                    return c;
                };
                std::vector<ListRun*> its;
                const char* kind = activity_kind_name(step.kind);

                if (step.kind == ActivityKind::Foreach) {
                    Orcha::Json items;
                    try {
                        const ScopeEnv env(named, positioned, definition.declares_inputs ? &inputs : nullptr, l.error, loops);
                        std::lock_guard lock(results_mutex);
                        items = step.condition->evaluate(env);
                    } catch (const std::exception& ex) {
                        return fail_own(StepFailure::Validation, std::string(kind) + ": " + ex.what());
                    }
                    if (!items.is_array()) {
                        return fail_own(StepFailure::Validation, std::string(kind) + ": the expression gave " +
                                                                     json_type_name(items) + ", not an array");
                    }
                    const size_t n = items.size();
                    std::optional<size_t> failed_k;
                    if (step.max_parallel <= 1) {
                        for (size_t k = 0; k < n; ++k) {
                            if (l.scope.stop_requested()) break;
                            ListRun& c = open_iteration(k, items[k], false);
                            its.push_back(&c);
                            if (!run_list(c)) {
                                failed_k = k;
                                break;
                            }
                        }
                    } else {
                        Strands st(n);
                        try {
                            for (size_t next = 0; next < n;) {
                                {
                                    std::unique_lock lock(st.m);
                                    st.cv.wait(lock, [&] { return st.running < step.max_parallel || st.failed > 0 || st.error; });
                                    if (st.failed > 0 || st.error) break;
                                }
                                if (l.scope.stop_requested()) break;
                                ListRun& c = open_iteration(next, items[next], true);
                                its.push_back(&c);
                                start_strand(st, c, next);
                                ++next;
                            }
                            {
                                std::unique_lock lock(st.m);   // a failure ends the loop at once
                                st.cv.wait(lock, [&] { return st.running == 0 || st.failed > 0 || st.error; });
                                for (size_t k : st.order) {
                                    if (st.state[k] == 2) {
                                        failed_k = k;
                                        break;
                                    }
                                }
                            }
                        } catch (...) {
                            for (auto* c : its) c->scope.request_stop();
                            join_strands(st);
                            throw;
                        }
                        if (failed_k) {
                            for (size_t k = 0; k < its.size(); ++k) {
                                if (still_running(st, k)) stop_list(*its[k], "iteration " + std::to_string(*failed_k + 1) + " failed");
                            }
                        }
                        join_strands(st);
                        if (st.error) std::rethrow_exception(st.error);
                        // A run-bound failure wins (no try may catch it), then the first to fail.
                        for (size_t k : st.order) {
                            if (st.fatal[k]) {
                                failed_k = k;
                                break;
                            }
                        }
                        if (!failed_k) {
                            for (size_t k : st.order) {
                                if (st.state[k] == 2) {
                                    failed_k = k;
                                    break;
                                }
                            }
                        }
                    }
                    r.iterations = static_cast<int>(its.size());
                    if (failed_k) return fail_from(*its[*failed_k]);
                    if (its.size() < n) return stopped();
                    Orcha::Json outputs = Orcha::Json::array();
                    for (const auto* c : its) outputs.push_back(last_output(*c));
                    r.success = true;
                    r.output = std::move(outputs);
                    record_block(l, i, std::move(r), false, Binding{});
                    return true;
                }

                // while (§2.2): tested before each iteration, or after each
                // one (then the condition reads the body just run).
                const auto holds = [&](const ListRun* body) -> std::optional<bool> {
                    const std::function<ActivityRef(const std::string&)> in_body =
                        [&](const std::string& name) -> ActivityRef {
                            if (body) {
                                for (size_t j = body->steps->size(); j-- > 0;) {
                                    if ((*body->steps)[j].name == name) return {const_cast<ListRun*>(body), j};
                                }
                            }
                            return find_named(l, i, name);
                        };
                    const ScopeEnv env(in_body, positioned, definition.declares_inputs ? &inputs : nullptr, l.error, loops);
                    Orcha::Json v;
                    {
                        std::lock_guard lock(results_mutex);
                        v = step.condition->evaluate(env);
                    }
                    if (!v.is_boolean()) {
                        throw ExpressionError("the condition gave " + json_type_name(v) + ", not a boolean");
                    }
                    return v.get<bool>();
                };
                const std::string limit_message = std::string(kind) + ": the condition still holds after " +
                                                  std::to_string(step.max_iterations) + " iterations (max_iterations)";
                for (size_t k = 0;; ++k) {
                    if (!step.test_after) {
                        bool go = false;
                        try {
                            go = *holds(nullptr);
                        } catch (const std::exception& ex) {
                            r.iterations = static_cast<int>(k);
                            return fail_own(StepFailure::Validation, std::string(kind) + ": " + ex.what());
                        }
                        if (!go) break;
                        if (k == step.max_iterations) {
                            r.iterations = static_cast<int>(k);
                            return fail_own(StepFailure::Limit, limit_message);
                        }
                    }
                    if (l.scope.stop_requested()) {
                        r.iterations = static_cast<int>(k);
                        return stopped();
                    }
                    ListRun& c = open_iteration(k, Orcha::Json(nullptr), false);
                    its.push_back(&c);
                    if (!run_list(c)) {
                        r.iterations = static_cast<int>(k + 1);
                        return fail_from(c);
                    }
                    if (step.test_after) {
                        bool go = false;
                        try {
                            go = *holds(&c);
                        } catch (const std::exception& ex) {
                            r.iterations = static_cast<int>(k + 1);
                            return fail_own(StepFailure::Validation, std::string(kind) + ": " + ex.what());
                        }
                        if (!go) break;
                        if (k + 1 == step.max_iterations) {
                            r.iterations = static_cast<int>(k + 1);
                            return fail_own(StepFailure::Limit, limit_message);
                        }
                    }
                }
                r.iterations = static_cast<int>(its.size());
                r.success = true;
                r.output = its.empty() ? Orcha::Json(nullptr) : last_output(*its.back());
                record_block(l, i, std::move(r), false, Binding{});
                return true;
            }

            if (step.kind != ActivityKind::Try) {
                const std::vector<WorkflowStep>* chosen = nullptr;
                std::string part;
                std::optional<std::string> own_error;
                StepFailure own_failure = StepFailure::Validation;
                try {
                    const std::function<ActivityRef(const std::string&)> named =
                        [&](const std::string& name) { return find_named(l, i, name); };
                    const std::function<ActivityRef(size_t)> positioned =
                        [&](size_t pos) { return find_position(l, pos); };
                    const ScopeEnv env(named, positioned, definition.declares_inputs ? &inputs : nullptr, l.error,
                                       [&](const std::string& name) { return loop_of(l, name); });
                    switch (step.kind) {
                        case ActivityKind::Sequence:
                            chosen = &step.body;
                            part = "sequence";
                            break;
                        case ActivityKind::If: {
                            Orcha::Json v;
                            {
                                std::lock_guard lock(results_mutex);
                                v = step.condition->evaluate(env);
                            }
                            if (!v.is_boolean()) {
                                throw ExpressionError("the condition gave " + json_type_name(v) + ", not a boolean");
                            }
                            if (v.get<bool>()) {
                                chosen = &step.body;
                                part = "then";
                                r.branch = "then";
                            } else if (step.has_else) {
                                chosen = &step.else_body;
                                part = "else";
                                r.branch = "else";
                            } else {
                                r.branch = Orcha::Json(nullptr);
                            }
                            break;
                        }
                        case ActivityKind::Switch: {
                            Orcha::Json v;
                            {
                                std::lock_guard lock(results_mutex);
                                v = step.condition->evaluate(env);
                            }
                            for (size_t k = 0; k < step.cases.size() && !chosen; ++k) {
                                const auto& values = step.cases[k].values;
                                if (std::any_of(values.begin(), values.end(),
                                                [&](const Json& e) { return json_equal(e, v); })) {
                                    chosen = &step.cases[k].steps;
                                    part = "cases." + std::to_string(k) + ".steps";
                                    r.branch = k;
                                }
                            }
                            if (!chosen && step.default_body) {
                                chosen = &*step.default_body;
                                part = "default";
                                r.branch = "default";
                            }
                            if (!chosen) {
                                own_error = "switch: no case matches the value " +
                                            utf8_prefix(v.dump(-1, ' ', false, Orcha::Json::error_handler_t::replace), 200) +
                                            " and there is no default";
                            }
                            break;
                        }
                        case ActivityKind::Fail: {
                            Orcha::Json message;
                            {
                                std::lock_guard lock(results_mutex);
                                message = PlaceholderResolver::resolve(step.fail_message, lookup_for(l, i), inputs,
                                                                       false, secrets_json);
                            }
                            own_error = message.is_string() ? message.get<std::string>() : message.dump();
                            own_failure = StepFailure::Command;
                            break;
                        }
                        default:
                            break;
                    }
                } catch (const ExpressionError& ex) {
                    own_error = std::string(activity_kind_name(step.kind)) + ": " + ex.what();
                    own_failure = StepFailure::Validation;
                } catch (const std::exception& ex) {
                    own_error = std::string(activity_kind_name(step.kind)) + ": " + ex.what();
                    own_failure = StepFailure::Command;
                }

                if (own_error) {
                    r.success = false;
                    r.failure = own_failure;
                    r.error_message = *own_error;
                    record_block(l, i, std::move(r), true, Binding{});
                    return false;
                }
                if (!chosen) {   // an if without else whose condition was false
                    r.success = true;
                    record_block(l, i, std::move(r), false, Binding{});
                    return true;
                }
                ListRun& child = open_list(*chosen, l, i, part, Role::Plain, lim, false);
                const bool ok = run_list(child);
                Binding bound;
                if (ok) {
                    r.success = true;
                    r.output = last_output(child);
                } else {
                    const Outcome out = failure_of(child);
                    r.success = false;
                    r.failure = out.failure;
                    r.error_message = out.message;
                    bound = out.bound;
                }
                record_block(l, i, std::move(r), false, bound);
                return ok;
            }

            // try / catch / finally (§5.4).
            ListRun& body = open_list(step.body, l, i, "try", Role::TryBody, lim, false);
            std::optional<Outcome> failure;
            const ListRun* produced = &body;   // whose last output is the block's
            if (!run_list(body)) {
                failure = failure_of(body);
                bool caught = false;
                {
                    std::lock_guard lock(results_mutex);
                    caught = body.caught_here && step.catch_body.has_value() && !l.scope.stop_requested();
                }
                if (caught) {
                    ListRun& c = open_list(*step.catch_body, l, i, "catch", Role::Catch, lim, false);
                    c.error_value = Orcha::Json{{"message", failure->message},
                                                {"failure", failure_kind_name(failure->failure)},
                                                {"path", failure->path}};
                    c.error = &c.error_value;
                    c.extra_scope = &body;
                    if (run_list(c)) {
                        failure.reset();
                        r.caught = true;
                        produced = &c;
                    } else {
                        failure = failure_of(c);
                    }
                }
            }
            bool finally_failed = false;
            // finally: after success, failure, caught failure and every stop
            // but shutdown; detached, under limits_of's finally rule (§5.4).
            if (step.finally_body && !options_.cancel.stop_requested()) {
                Limits fl;   // its own: only finally_timeout_ms (in limits_of)
                if (step.finally_timeout_ms) {
                    const std::string who = step.name && !step.name->empty() ? "block '" + *step.name + "'" : label(l, i);
                    fl.own_message = capitalized(who) + ": finally timed out after " +
                                     std::to_string(*step.finally_timeout_ms) + " ms";
                }
                ListRun& f = open_list(*step.finally_body, l, i, "finally", Role::Finally, fl, true);
                f.finally_ms = step.finally_timeout_ms;
                f.extra_scope = &body;
                if (!run_list(f)) {
                    // A detached list's failure stops at it: the block's own.
                    finally_failed = true;
                    Outcome out = failure_of(f);
                    if (failure && !failure->message.empty()) out.message += " (after: " + failure->message + ")";
                    failure = std::move(out);
                }
            }

            Binding bound;
            if (!failure) {
                r.success = true;
                r.output = last_output(*produced);
            } else {
                r.success = false;
                r.failure = failure->failure;
                r.error_message = failure->message;
                bound = failure->bound;
            }
            const bool ok = r.success;
            record_block(l, i, std::move(r), finally_failed, bound);
            return ok;
        };

        run_list = [&](ListRun& l) -> bool {
            try {
                for (size_t i = 0; i < l.steps->size(); ++i) {
                    // A failure or cancel stopped this list: the rest are skipped.
                    if (l.scope.stop_requested()) {
                        break;
                    }
                    const auto& step = (*l.steps)[i];
                    if (step.is_block()) {
                        if (!run_block(l, i)) break;
                        continue;
                    }
                    log_step_start(step, label(l, i));

                    if (step.parallel) {
                        // Wait for a free slot (max_parallel_steps), but not past
                        // a cancel or the list's deadline: the step then runs here
                        // and records the cancel/timeout itself, starting no thread.
                        bool have_slot = false;
                        {
                            std::unique_lock lock(slots_mutex);
                            const auto free = [&] { return parallel_running < options_.max_parallel_steps; };
                            const auto slot_deadline = limits_of(l).deadline;
                            have_slot = slot_deadline
                                ? slot_freed.wait_until(lock, l.scope.get_token(), *slot_deadline, free)
                                : slot_freed.wait(lock, l.scope.get_token(), free);
                            if (have_slot) ++parallel_running;
                        }
                        if (!have_slot) {
                            if (l.scope.stop_requested()) {
                                break;   // skipped, like the steps after it
                            }
                            (void)run_step(l, i);   // records the timeout
                            continue;
                        }
                        // in_flight is pre-sized and only element i is written
                        // here; tasks read elements < i, so there is no race.
                        ListRun* list = &l;
                        l.in_flight[i] = std::async(std::launch::async,
                                                    [run_step, record_escaped, context, list, i, &parallel_running,
                                                     &slots_mutex, &slot_freed] {
                            // The slot is released however the step ends; the
                            // frame outlives the task (wait_list() before return).
                            struct Release {
                                std::size_t& running; std::mutex& m; std::condition_variable_any& cv;
                                ~Release() { { std::lock_guard l(m); --running; } cv.notify_all(); }
                            } release{parallel_running, slots_mutex, slot_freed};
                            ExecutionContext::Scope scope(context);
                            try {
                                (void)run_step(*list, i);
                            } catch (const std::exception& ex) {
                                record_escaped(*list, i, ex.what());
                            } catch (...) {
                                record_escaped(*list, i, "unknown error");
                            }
                        }).share();
                        continue;
                    }

                    auto step_result = run_step(l, i);
                    // Stop on failure for non-parallel steps
                    if (!step_result.success) {
                        break;
                    }
                }
            } catch (...) {
                l.scope.request_stop();    // don't wait for siblings to finish on their own
                run_stop.request_stop();
                wait_list(l);              // tasks reference locals of this frame
                throw;
            }
            wait_list(l);
            std::lock_guard lock(results_mutex);
            for (size_t i = 0; i < l.results.size(); ++i) {
                if (!l.done[i] || !l.results[i].success) return false;
            }
            return true;
        };

        ListRun& top = new_list(definition.steps, nullptr, 0, "");
        top.scope = run_stop;   // the run's own scope (shares its state)
        top.deadline = run_deadline;
        top.deadline_owner = Binding{Binding::Run};
        top.deadline_text = run_deadline_text;
        (void)run_list(top);

        // All tasks have finished: no more concurrent access to the results.
        // Activities that never started, in every list that ran, are reported
        // as skipped, with the reason their list stopped. Lists that never
        // ran are not listed.
        const auto skip_reason = [&](const ListRun& l) -> std::string {
            const Cause cause = reason_of(l);
            if (!cause.text.empty()) return "Not run: " + cause.text;
            const auto& why = cause.failed;
            if (!why) return "Not run: the run was cancelled";
            const auto& r = why->list->results[why->index];
            if (r.failure == StepFailure::Cancelled) return "Not run: the run was cancelled";
            return "Not run: " + label(*why->list, why->index) +
                   (r.failure == StepFailure::Timeout ? " timed out" : " failed");
        };
        for (auto& l : lists) {
            std::optional<std::string> reason;
            for (size_t i = 0; i < l.results.size(); ++i) {
                auto& r = l.results[i];
                if (!l.done[i] || r.skipped) {
                    if (!reason) reason = skip_reason(l);
                    const auto& step = (*l.steps)[i];
                    r.skipped = true;
                    r.success = false;
                    r.failure = StepFailure::Cancelled;
                    r.step_index = l.top ? static_cast<int>(i) : -1;
                    r.command_name = step.command_name;
                    r.name = step.name.value_or("");
                    r.kind = activity_kind_name(step.kind);
                    r.error_message = *reason;
                }
            }
        }
        // The failure that reached the run, as the top-level item that
        // carries it reports it (a block may report it as its own timeout,
        // or with its finally's failure).
        const WorkflowStepResult* failed = nullptr;
        if (top.reason) {
            const ListRun* x = top.reason->list;
            size_t k = top.reason->index;
            while (x && x != &top) {
                k = x->parent_index;
                x = x->parent;
            }
            if (x == &top) failed = &top.results[k];
        }
        // The run succeeds when its top-level list does (with blocks, a
        // failure absorbed inside one leaves a failed entry in a good run).
        result.success = std::ranges::all_of(top.results,
            [](const auto& r) { return r.success; });
        // Outputs: evaluated once, only when every step succeeded, and held
        // to the same limits as one more step output.
        std::optional<std::string> outputs_error;
        if (result.success && definition.outputs) {
            Orcha::Json outputs = PlaceholderResolver::resolve(*definition.outputs, top.results,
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
                : failed ? failed->error_message
                : std::string("Cancelled");
            // Cancelled only if the cancel came first: a run that failed and
            // was cancelled afterwards (say, while siblings stopped) failed.
            // A step's own failure after a user cancel keeps its error (and
            // breaker effect), but the run was cancelled.
            result.cancelled = !outputs_error &&
                               (!failed || cancel_came_first || failed->failure == StepFailure::Cancelled);
            if (definition.rollback != RollbackStrategy::None && !completion_order.empty()) {
                std::vector<RollbackItem> items;
                items.reserve(completion_order.size());
                for (const auto& ref : completion_order) {
                    items.push_back({&ref.list->results[ref.index], &ref.list->executed_params[ref.index],
                                     key_id(*ref.list, ref.index), capitalized(label(*ref.list, ref.index)),
                                     ref.list->handler});
                }
                // A user cancel (the run's own token) still rolls back; only a
                // server shutdown (the engine token) skips it.
                roll_back(definition, items, options_.cancel.stop_requested(), key_run_id, secret_values);
            }
        }

        // One flat list, depth first in definition order, a block before its
        // children; a workflow without blocks gives exactly one entry per step.
        std::function<void(ListRun&)> emit = [&](ListRun& l) {
            for (size_t i = 0; i < l.results.size(); ++i) {
                auto& r = l.results[i];
                if (has_blocks) r.path = l.path_prefix + std::to_string(i);
                result.step_results.push_back(std::move(r));
                for (ListRun* c : l.children[i]) emit(*c);
            }
        };
        emit(top);

        return result;
    }

    void WorkflowEngine::roll_back(const WorkflowDefinition& definition,
                                   std::vector<RollbackItem>& completion_order,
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
            auto& step_result = *it->result;
            StepRollback rollback;

            if (shutting_down) {
                // Rollback cannot be cancelled; do not hold up shutdown with it.
                rollback.message = "server shutting down";
            } else if (it->handler) {
                // The workflow's own error handling and cleanup (§5.6).
                rollback.message = "in catch/finally";
            } else if (halted) {
                rollback.message = "an earlier rollback failed";
            } else if (auto cmd = registry_->get_command(step_result.command_name); !cmd) {
                rollback.status = StepRollback::Status::Failed;
                rollback.message = "command is no longer registered";
            } else if (!cmd->metadata().supports_rollback) {
                rollback.status = StepRollback::Status::NotSupported;
            } else {
                try {
                    const EngineStepHost host(step_result.command_name, it->label, logger_, secret_values);
                    const Core::ExecutionControl control(options_.cancel, std::nullopt,
                                                         std::max(1, step_result.attempts),
                                                         step_key(key_run_id, it->key_id, step_result.command_name,
                                                                  "rollback"),
                                                         options_.max_step_output_bytes, &host);
                    cmd->rollback_with_control(*it->params, step_result.output, control);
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
                    std::string what = it->label;   // "Step 3" -> "step 3"
                    if (!what.empty() && what[0] >= 'A' && what[0] <= 'Z') what[0] = static_cast<char>(what[0] - 'A' + 'a');
                    logger_->warn("Rollback of " + what + " (" +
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

    std::string WorkflowEngine::step_key(const std::string& key_run_id, const std::string& step_id,
                                         const std::string& command, std::string_view purpose) const {
        static const std::string process_secret = random_idempotency_secret();
        const std::string& secret = options_.idempotency_secret.empty() ? process_secret
                                                                       : options_.idempotency_secret;
        std::string key = idempotency_key(secret, key_run_id, step_id, command, purpose);
        if (logger_) {
            // The only place a key can be traced back to its run and step.
            logger_->debug("Idempotency key " + key + " = run " + key_run_id + " step " +
                           step_id + " (" + command + ", " + std::string(purpose) + ")");
        }
        return key;
    }

    void WorkflowEngine::log_step_start(const WorkflowStep& step, const std::string& label) {
        if (logger_) {
            logger_->debug("Starting " + label +
                          ": " + step.command_name +
                          (step.parallel ? " (parallel)" : ""));
        }
    }

    void WorkflowEngine::log_step_complete(const WorkflowStepResult& result, const std::string& label) {
        if (logger_) {
            if (result.success) {
                logger_->debug(label + " completed successfully");
            } else {
                logger_->warn(label + " failed: " + masked(result.error_message));
            }
        }
    }

} // namespace Orcha::Workflow
