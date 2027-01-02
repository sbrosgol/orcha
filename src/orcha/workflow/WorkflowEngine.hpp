//
// WorkflowEngine.hpp - Refactored workflow engine
// Created as part of architectural improvements
//

#pragma once

#include "../core/SecretProvider.hpp"
#include "IWorkflowEngine.hpp"
#include "../core/CircuitBreaker.hpp"
#include "../core/ICommandRegistry.hpp"
#include "../core/Json.hpp"
#include "../utils/ILogger.hpp"
#include <chrono>
#include <functional>
#include <mutex>
#include <future>
#include <stop_token>
#include <string>
#include <string_view>

namespace Orcha::Workflow {

    /**
     * @class SyncStepExecutor
     * @brief Synchronous step executor.
     *
     * A step fails if the command throws, fails validation, or returns an
     * object whose "success" field is false (see ICommand::execute).
     */
    class SyncStepExecutor : public IStepExecutor {
    public:
        [[nodiscard]] WorkflowStepResult execute_step(
            const std::shared_ptr<Core::ICommand>& cmd,
            const Orcha::Json& params,
            const Core::ExecutionControl& control) override;
    };

    /**
     * @class PlaceholderResolver
     * @brief Resolves placeholders in workflow step parameters.
     *
     * Supports syntax like {{step1.output.field}} for referencing
     * previous step outputs.
     */
    class PlaceholderResolver {
    public:
        /**
         * @struct References
         * @brief Step references found in a parameter tree.
         */
        static constexpr size_t kPositionOutOfRange = static_cast<size_t>(-1);

        struct References {
            /// From {{stepN.output...}}: N as written (1-based); 0 for
            /// {{step0...}}, kPositionOutOfRange if N does not fit.
            std::vector<size_t> positions;
            std::vector<std::string> names;  ///< from {{steps.<name>.output...}}
            std::vector<std::string> inputs; ///< from {{inputs.<name>...}}
            std::vector<std::string> secrets; ///< from {{secrets.<name>}}
            bool error = false;               ///< {{error.*}} (catch blocks only)
            bool loop = false;                ///< {{loop.item|index}} (inside a loop only)
            std::vector<std::string> loop_names;   ///< {{loops.<name>.item|index}}
        };

        /// Where step placeholders find their results: by 1-based position
        /// ({{stepN}}) and by name ({{steps.<name>}}); nullptr = no such step.
        struct Lookup {
            std::function<const WorkflowStepResult*(size_t)> by_position;
            std::function<const WorkflowStepResult*(const std::string&)> by_name;
            /// {{error.message|failure|path}} inside a catch; nullptr elsewhere.
            const Orcha::Json* error = nullptr;
            /// {{loop.*}} (name "") and {{loops.<name>.*}}: {"item", "index"}
            /// of that loop's iteration, or nullptr; unset outside loops.
            std::function<const Orcha::Json*(const std::string&)> loop;
        };

        /**
         * @brief Collect every step referenced by placeholders in @p input.
         */
        [[nodiscard]] static References references(const Orcha::Json& input);

        /**
         * @brief Resolve placeholders in a JSON value, in one pass (text that
         *        was substituted is never scanned again).
         * @param input Input JSON with placeholders.
         * @param previous_results Results from previous steps.
         * @param inputs The run's bound inputs, for {{inputs...}} (null: none).
         * @param secrets The run's declared secrets by name, for
         *        {{secrets.<name>}} (null: none declared, plain text).
         * @param typed_steps Whether a string that is exactly one step
         *        placeholder becomes the referenced value with its type (as
         *        in "outputs"). A string that is exactly one {{inputs...}}
         *        placeholder always does; every other placeholder is
         *        substituted as text.
         * @return JSON with placeholders resolved.
         */
        [[nodiscard]] static Orcha::Json resolve(
            const Orcha::Json& input,
            const std::vector<WorkflowStepResult>& previous_results,
            const Orcha::Json& inputs = Orcha::Json(nullptr),
            bool typed_steps = false,
            const Orcha::Json& secrets = Orcha::Json(nullptr));

        /// resolve() with results found through @p lookup (a nested
        /// activity's scope, docs/wf-phase2-composite-activities.md §4.3).
        /// @param json_text Objects and lists inside text become JSON, with
        ///        the run's secrets masked (Core::kJsonTextParams), instead
        ///        of "<non-scalar>".
        [[nodiscard]] static Orcha::Json resolve(
            const Orcha::Json& input,
            const Lookup& lookup,
            const Orcha::Json& inputs,
            bool typed_steps,
            const Orcha::Json& secrets,
            bool json_text = false);

        /// The value at a dotted field path (".a.b") under @p output; null
        /// when a field is missing.
        [[nodiscard]] static Orcha::Json navigate_output(
            const Orcha::Json& output,
            const std::string& field_path);

    private:
        [[nodiscard]] static std::string resolve_string(
            const std::string& input,
            const Lookup& lookup,
            const Orcha::Json& inputs,
            const Orcha::Json& secrets,
            bool json_text);

        static void collect_references(const Orcha::Json& input, References& out);

        [[nodiscard]] static std::string json_value_to_string(
            const Orcha::Json& value);
    };

    /**
     * @struct EngineOptions
     * @brief Engine-wide execution limits.
     */
    struct EngineOptions {
        /// Applied to steps without their own timeout_ms; zero means none.
        std::chrono::milliseconds default_step_timeout{0};
        /// Cancels every run of this engine when requested (server shutdown).
        std::stop_token cancel;
        /// Per-command breakers consulted by workflows with "circuit_breaker":
        /// true. Share one registry across engines so state persists between
        /// runs; if null the engine keeps its own.
        std::shared_ptr<Core::CircuitBreakerRegistry> circuit_breakers;
        /// Thresholds for breakers created by this engine.
        Core::CircuitBreakerConfig circuit_breaker_config;

        // Per-run resource limits (workflow.* config keys). Each run, nested
        // run_job runs included, gets its own budget.
        /// Commands running at once off the run's own thread (`parallel: true`
        /// steps, and commands in branches or parallel foreach iterations);
        /// more wait for a free slot. Blocks hold none.
        std::size_t max_parallel_steps = 8;
        /// Strands (branches, parallel foreach iterations) a definition can
        /// have alive at once; more fails the run before it starts.
        std::size_t max_strands = 64;
        /// Activities one run may start, loops and branches included; the
        /// activity past it fails the run (not catchable).
        std::size_t max_executed_activities = 10000;
        /// A workflow with more steps fails before any step runs.
        std::size_t max_steps = 500;
        /// A step whose output serializes to more bytes fails (output dropped).
        std::size_t max_step_output_bytes = 1024 * 1024;
        /// All step outputs of a run together (what run history stores); the
        /// step that would exceed it fails (output dropped).
        std::size_t max_run_output_bytes = 16 * 1024 * 1024;
        /// Once a run is stopping, every `finally` that runs shares this one
        /// window, counted from the stop (workflow.cleanup_timeout_ms).
        std::chrono::milliseconds cleanup_timeout{30000};
        /// Secret behind step idempotency keys (load_or_create_idempotency_secret);
        /// empty: a random one for this process.
        std::string idempotency_secret;
        /// Where {{secrets.<name>}} values come from (secrets.* config);
        /// null: none, so a workflow that declares secrets fails at start.
        std::shared_ptr<const Core::ISecretProvider> secrets;
    };

    /**
     * @class WorkflowEngine
     * @brief Refactored workflow execution engine.
     *
     * Uses strategy pattern for step execution.
     *
     * Timeouts and cancellation: each step runs with an ExecutionControl whose
     * deadline is the earliest of the step's timeout_ms (or the engine default)
     * and the workflow's timeout_ms. A step that returns after its deadline
     * fails as timed out; once the run is cancelled or past its deadline, no
     * further steps start. The run is cancelled when EngineOptions::cancel
     * or the enclosing run's token (nested run_job) is stopped.
     *
     * Per-workflow resilience settings:
     * - "rollback": when the run fails, times out or is cancelled by a user,
     *   completed steps are rolled back in reverse completion order with the
     *   parameters they ran with; outcomes are reported per step. Skipped
     *   only when EngineOptions::cancel fires (server shutdown).
     * - "circuit_breaker": each step consults its command's breaker. An open
     *   circuit rejects the step without running it; command failures and
     *   timeouts count against the breaker, other failures do not.
     */
    class WorkflowEngine : public IWorkflowEngine {
    public:
        /**
         * @brief Construct with dependencies.
         */
        WorkflowEngine(std::shared_ptr<Core::ICommandRegistry> registry,
                       std::shared_ptr<IStepExecutor> executor,
                       std::shared_ptr<Utils::ILogger> logger = nullptr,
                       EngineOptions options = {});

        /**
         * @brief Construct with registry only (uses default executor).
         */
        explicit WorkflowEngine(std::shared_ptr<Core::ICommandRegistry> registry);

        // IWorkflowEngine interface
        using IWorkflowEngine::execute;
        [[nodiscard]] WorkflowResult execute(const WorkflowDefinition& definition,
                                             const Orcha::Json& arguments) override;

        [[nodiscard]] Orcha::Json execute_json(
            const Orcha::Json& workflow_json) override;

    private:
        /// The run itself; execute() masks the run's secrets out of its result.
        [[nodiscard]] WorkflowResult run_workflow(const WorkflowDefinition& definition,
                                                  const Orcha::Json& arguments,
                                                  const std::shared_ptr<const Orcha::Json>& secret_values);
        /// @p text with the current run's secrets masked (for logs).
        [[nodiscard]] static std::string masked(std::string text);

    public:

        /**
         * @brief Execute workflow from YAML file path.
         */
        [[nodiscard]] WorkflowResult execute_yaml(const std::string& yaml_path);

        /**
         * @brief Execute workflow from YAML string content.
         */
        [[nodiscard]] WorkflowResult execute_yaml_string(const std::string& yaml_content);

    private:
        [[nodiscard]] WorkflowStepResult execute_single_step(
            const WorkflowStep& step,
            const Orcha::Json& resolved_params,
            int step_index,
            const Core::ExecutionControl& control);

        /// A command activity that succeeded, for rollback.
        struct RollbackItem {
            WorkflowStepResult* result;
            const Orcha::Json* params;   ///< the resolved parameters it ran with
            std::string key_id;          ///< see step_key()
            std::string label;           ///< "Step 3", "Activity 2.then.0" (logs)
            bool handler = false;        ///< in catch/finally: not rolled back
        };
        /// Rolls back @p completion_order (oldest first) in reverse.
        void roll_back(const WorkflowDefinition& definition,
                       std::vector<RollbackItem>& completion_order,
                       bool shutting_down,
                       const std::string& key_run_id,
                       const std::shared_ptr<const Orcha::Json>& secret_values);
        /// ExecutionControl::idempotency_key() of an activity: @p step_id is
        /// the 1-based index of a top-level step (as before blocks existed,
        /// so keys do not change) or the path of a nested one ("2.then.0").
        [[nodiscard]] std::string step_key(const std::string& key_run_id, const std::string& step_id,
                                           const std::string& command, std::string_view purpose) const;

        void log_step_start(const WorkflowStep& step, const std::string& label);
        void log_step_complete(const WorkflowStepResult& result, const std::string& label);

        std::shared_ptr<Core::ICommandRegistry> registry_;
        std::shared_ptr<IStepExecutor> executor_;
        std::shared_ptr<Utils::ILogger> logger_;
        EngineOptions options_;
        std::shared_ptr<Core::CircuitBreakerRegistry> breakers_;
    };

} // namespace Orcha::Workflow
