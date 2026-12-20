//
// WorkflowEngine.cpp - Refactored workflow engine implementation
// Created as part of architectural improvements
//

#include "WorkflowEngine.hpp"
#include "../core/Json.hpp"
#include "ExecutionContext.hpp"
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

    Orcha::Json PlaceholderResolver::resolve(
        const Orcha::Json& input,
        const std::vector<WorkflowStepResult>& previous_results) {

        if (input.is_string()) {
            std::string resolved = resolve_string(
                input.get<std::string>(), previous_results);
            return resolved;
        }

        if (input.is_object()) {
            Orcha::Json out = Orcha::Json::object();
            for (const auto& [key, value] : input.items()) {
                out[key] = resolve(value, previous_results);
            }
            return out;
        }

        if (input.is_array()) {
            Orcha::Json out = Orcha::Json::array();
            for (const auto& elem : input) {
                out.push_back(resolve(elem, previous_results));
            }
            return out;
        }

        return input;
    }

    namespace {

        // {{stepN.output.a.b}}  -> group 1 = N
        // {{steps.<name>.output.a.b}} -> group 2 = name ("steps." prefix avoids
        // any clash with the positional "stepN" form). Group 3 = the WHOLE
        // dotted field path (a repeated capturing group would only keep its
        // last iteration).
        const std::regex& placeholder_pattern() {
            static const std::regex re(
                R"(\{\{(?:step(\d+)|steps\.([A-Za-z_]\w*))\.output((?:\.\w+)*)\}\})");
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

    } // namespace

    std::string PlaceholderResolver::resolve_string(
        const std::string& input,
        const std::vector<WorkflowStepResult>& previous_results) {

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
                if ((*it)[1].matched) {
                    // 0 stands for an unusable position ({{step0...}}, overflow).
                    out.positions.push_back(parse_position((*it)[1]).value_or(0));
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

    std::optional<std::string> reference_error(const WorkflowDefinition& definition) {
        for (size_t i = 0; i < definition.steps.size(); ++i) {
            const auto refs = PlaceholderResolver::references(definition.steps[i].params);
            const std::string where = "steps[" + std::to_string(i) + "]";
            for (size_t pos : refs.positions) {
                if (pos == 0 || pos > i) {
                    return where + " refers to step " + std::to_string(pos) +
                           " ({{step" + std::to_string(pos) + ".output...}}), which is not an earlier step: "
                           "placeholders count steps from 1 and can only use the output of steps before them";
                }
            }
            for (const auto& name : refs.names) {
                const bool earlier = std::any_of(definition.steps.begin(),
                                                 definition.steps.begin() + static_cast<std::ptrdiff_t>(i),
                                                 [&](const WorkflowStep& s) { return s.name == name; });
                if (!earlier) {
                    return where + " refers to step '" + name + "' ({{steps." + name +
                           ".output...}}), but no earlier step has that name";
                }
            }
        }
        return std::nullopt;
    }

    WorkflowResult WorkflowEngine::execute(const WorkflowDefinition& definition) {
        using Clock = Core::ExecutionControl::Clock;
        using std::chrono::milliseconds;

        const size_t step_count = definition.steps.size();
        const auto deps = step_dependencies(definition);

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
        const auto context = ExecutionContext::capture();

        // Why a step is cancelled: a cancel from outside, or a failed step.
        const auto cancel_reason = [&]() -> std::string {
            std::lock_guard lock(results_mutex);
            if (first_failure && !cancelled_from_outside()) {
                return "Cancelled: step " + std::to_string(*first_failure + 1) + " failed";
            }
            return "Cancelled";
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
            WorkflowStepResult step_result;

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

            if (run_stop.stop_requested()) {
                step_result.success = false;
                step_result.error_message = cancel_reason();
                step_result.failure = StepFailure::Cancelled;
            } else if (deadline && step_start >= *deadline) {
                step_result.success = false;
                step_result.error_message = timeout_message();
                step_result.failure = StepFailure::Timeout;
            } else if (const auto failed_dep = [&]() -> std::optional<size_t> {
                           std::lock_guard lock(results_mutex);
                           for (size_t dep : deps[i]) {
                               if (!result.step_results[dep].success) return dep;
                           }
                           return std::nullopt;
                       }()) {
                // Its input would be a failed step's (empty) output: never run
                // a step on data that does not exist.
                step_result.success = false;
                step_result.failure = StepFailure::Validation;
                step_result.error_message = "Not run: step " + std::to_string(*failed_dep + 1) +
                                            " failed, and this step uses its output";
                breaker = nullptr;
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
                const Core::ExecutionControl control(run_stop.get_token(), deadline);
                try {
                    Orcha::Json params;
                    {
                        std::lock_guard lock(results_mutex);
                        params = PlaceholderResolver::resolve(step.params, result.step_results);
                        executed_params[i] = params;
                    }
                    step_result = execute_single_step(step, params, static_cast<int>(i), control);
                } catch (const std::exception& ex) {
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
                } else if (!step_result.success && run_stop.stop_requested()) {
                    step_result.failure = StepFailure::Cancelled;
                    if (step_result.error_message.rfind("Cancelled", 0) != 0) {
                        const auto reason = cancel_reason();
                        step_result.error_message = step_result.error_message.empty()
                            ? reason
                            : reason + (reason == "Cancelled" ? ": " : " (") + step_result.error_message +
                                  (reason == "Cancelled" ? "" : ")");
                    }
                }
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
                        over = "output is " + std::to_string(bytes) + " bytes; the limit is " +
                               std::to_string(options_.max_step_output_bytes) + " (workflow.max_step_output_bytes)";
                    } else if (run_output_bytes + bytes > options_.max_run_output_bytes) {
                        over = "the run's step outputs would total " + std::to_string(run_output_bytes + bytes) +
                               " bytes; the limit is " + std::to_string(options_.max_run_output_bytes) +
                               " (workflow.max_run_output_bytes)";
                    } else {
                        run_output_bytes += bytes;
                    }
                }
                if (!over.empty()) {
                    step_result.output = nullptr;
                    if (step_result.success) {
                        step_result.success = false;
                        step_result.failure = StepFailure::Limit;
                        step_result.error_message = "Step failed: its " + over;
                    } else {
                        step_result.error_message += (step_result.error_message.empty() ? "" : "; ") +
                                                     std::string("its output was dropped: ") + over;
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
            step_result.step_index = static_cast<int>(i);
            step_result.command_name = step.command_name;
            step_result.name = step.name.value_or("");

            log_step_complete(step_result, static_cast<int>(i));
            bool stop_the_rest = false;
            {
                std::lock_guard lock(results_mutex);
                result.step_results[i] = step_result;
                if (step_result.success) {
                    completion_order.push_back(i);
                } else if (!first_failure) {
                    first_failure = i;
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
                                              [run_step, context, i, &parallel_running, &slots_mutex, &slot_freed] {
                        // The slot is released however the step ends; the
                        // frame outlives the task (wait_all() before return).
                        struct Release {
                            std::size_t& running; std::mutex& m; std::condition_variable_any& cv;
                            ~Release() { { std::lock_guard l(m); --running; } cv.notify_all(); }
                        } release{parallel_running, slots_mutex, slot_freed};
                        ExecutionContext::Scope scope(context);
                        (void)run_step(i);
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
            wait_all();   // tasks reference locals of this frame
            throw;
        }
        wait_all();

        // All tasks have finished: no more concurrent access to the results.
        // Steps that never started are reported as skipped, with the reason.
        const std::string skip_reason = first_failure && result.step_results[*first_failure].failure != StepFailure::Cancelled
            ? "Not run: step " + std::to_string(*first_failure + 1) + " failed"
            : "Not run: the run was cancelled";
        for (size_t i = 0; i < step_count; ++i) {
            auto& r = result.step_results[i];
            if (r.step_index < 0) {
                r.skipped = true;
                r.success = false;
                r.step_index = static_cast<int>(i);
                r.command_name = definition.steps[i].command_name;
                r.name = definition.steps[i].name.value_or("");
                r.error_message = skip_reason;
            }
        }
        result.success = std::ranges::all_of(result.step_results,
            [](const auto& r) { return r.success; });
        if (!result.success) {
            // The run failed because of the first step to fail, not because
            // of the steps that were cancelled or skipped after it.
            result.error_message = first_failure
                ? result.step_results[*first_failure].error_message
                : std::string("Cancelled");
            // Cancelled only if the cancel came first: a run that failed and
            // was cancelled afterwards (say, while siblings stopped) failed.
            result.cancelled = !first_failure ||
                               result.step_results[*first_failure].failure == StepFailure::Cancelled;
            if (definition.rollback != RollbackStrategy::None && !completion_order.empty()) {
                // A user cancel (the run's own token) still rolls back; only a
                // server shutdown (the engine token) skips it.
                roll_back(definition, result, completion_order, executed_params,
                          options_.cancel.stop_requested());
            }
        }

        return result;
    }

    void WorkflowEngine::roll_back(const WorkflowDefinition& definition,
                                   WorkflowResult& result,
                                   const std::vector<size_t>& completion_order,
                                   const std::vector<Orcha::Json>& executed_params,
                                   bool shutting_down) {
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
                    cmd->rollback(executed_params[*it]);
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
                                  step_result.command_name + ") failed: " + rollback.message);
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
                             " failed: " + result.error_message);
            }
        }
    }

} // namespace Orcha::Workflow
