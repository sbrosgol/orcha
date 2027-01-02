//
// IWorkflowEngine.hpp - Workflow engine interfaces
// Created as part of architectural improvements
//

#pragma once

#include "../core/Json.hpp"
#include <vector>
#include <map>
#include <limits>
#include <string>
#include <string_view>
#include <memory>
#include <functional>
#include <optional>
#include <stdexcept>
#include <cstdint>
#include "../core/ICommandRegistry.hpp"
#include "../core/ICommand.hpp"
#include "../core/Result.hpp"

namespace Orcha::Workflow {

    class Expression;

    /**
     * @enum StepFailure
     * @brief Why a step failed. Decides whether the failure counts against the
     *        command's circuit breaker (only Command and Timeout do).
     */
    enum class StepFailure {
        None,
        Command,      ///< The command threw or reported {"success": false}
        Validation,   ///< Parameters failed the command's validation
        NotFound,     ///< No such command registered
        Timeout,      ///< Step or workflow deadline passed
        Cancelled,    ///< The run was cancelled
        CircuitOpen,  ///< Rejected by an open circuit breaker
        Limit         ///< Exceeded a per-run resource limit (e.g. output size)
    };

    /**
     * @struct StepRollback
     * @brief Outcome of rolling back one completed step.
     */
    struct StepRollback {
        enum class Status {
            RolledBack,     ///< rollback() returned normally
            Failed,         ///< rollback() threw (message holds the error)
            Skipped,        ///< not attempted (message holds the reason)
            NotSupported    ///< the command does not support rollback
        };

        Status status = Status::Skipped;
        std::string message;

        [[nodiscard]] Json to_json() const {
            Json obj = Json::object();
            switch (status) {
                case Status::RolledBack:   obj["status"] = "rolled_back"; break;
                case Status::Failed:       obj["status"] = "failed"; break;
                case Status::Skipped:      obj["status"] = "skipped"; break;
                case Status::NotSupported: obj["status"] = "not_supported"; break;
            }
            if (!message.empty()) {
                obj["message"] = message;
            }
            return obj;
        }
    };

    /// Longest accepted timeout_ms (365 days): far below where adding it to a
    /// clock would overflow.
    inline constexpr std::int64_t kMaxTimeoutMs = 365LL * 24 * 60 * 60 * 1000;

    /**
     * @brief Parse a workflow or step "timeout_ms": an integer number of
     *        milliseconds; zero or negative means no limit.
     * @throws std::invalid_argument for a non-integer or a value above
     *         kMaxTimeoutMs (never narrowed or wrapped).
     */
    [[nodiscard]] inline std::int64_t parse_timeout_ms(const Json& value, const std::string& where) {
        const auto out_of_range = [&] {
            return std::invalid_argument("'" + where + "' must be at most " +
                                         std::to_string(kMaxTimeoutMs) + " ms (365 days)");
        };
        if (!value.is_number_integer()) {
            throw std::invalid_argument("'" + where + "' must be an integer number of milliseconds");
        }
        if (value.is_number_unsigned()) {
            const auto ms = value.get<std::uint64_t>();
            if (ms > static_cast<std::uint64_t>(kMaxTimeoutMs)) throw out_of_range();
            return static_cast<std::int64_t>(ms);
        }
        const auto ms = value.get<std::int64_t>();
        if (ms > kMaxTimeoutMs) throw out_of_range();
        return ms;
    }

    /// One failed attempt of a step with a retry policy that was retried.
    struct FailedAttempt {
        int attempt = 0;            ///< 1-based
        std::string failure;        ///< "error" or "timeout"
        std::string error;          ///< At most 512 bytes
        std::int64_t duration_ms = 0;
        std::int64_t delay_ms = 0;  ///< Backoff waited before the next attempt

        [[nodiscard]] Json to_json() const {
            return Json{{"attempt", attempt}, {"failure", failure}, {"error", error},
                        {"duration_ms", duration_ms}, {"delay_ms", delay_ms}};
        }
    };

    /**
     * @struct WorkflowStepResult
     * @brief Result of executing a single workflow step.
     */
    struct WorkflowStepResult {
        bool success = false;
        std::string error_message;
        Json output;
        std::string command_name;
        std::string name;          // Optional step name (for {{steps.<name>.output}} refs)
        int step_index = -1;
        StepFailure failure = StepFailure::None;   // Not serialized
        std::optional<StepRollback> rollback;      // Set when the run was rolled back
        /// Never started: an earlier failure or a cancel ended the run first
        /// (error_message says which). success is false.
        bool skipped = false;
        /// Attempts made, for a step with a retry policy that ran (0 = no
        /// policy: not serialized).
        int attempts = 0;
        /// The retried (non-final) failed attempts, oldest first.
        std::vector<FailedAttempt> failed_attempts;
        /// Where the activity is in the definition ("2.then.0"); set on every
        /// entry of a definition that has blocks, empty (not serialized) otherwise.
        std::string path;
        /// Block kind ("sequence", "if", "switch", "try", "fail"); empty for a command.
        std::string kind;
        /// if/switch: the branch taken ("then", "else", a case index, "default",
        /// or null when an if without else did not run anything).
        std::optional<Json> branch;
        /// try: the body failed and catch handled it (the block succeeded).
        bool caught = false;
        /// foreach / while: iterations started.
        std::optional<int> iterations;
        /// branches: branches that succeeded.
        std::optional<int> completed_branches;

        [[nodiscard]] Json to_json() const {
            Json obj = Json::object();
            obj["success"] = success;
            obj["error_message"] = error_message;
            // A block's output is derived from its children (not stored twice).
            if (kind.empty()) {   // blocks, fail included, have no output of their own
                obj["output"] = output;
            }
            if (!path.empty()) {
                obj["path"] = path;
            }
            if (!kind.empty()) {
                obj["kind"] = kind;
            }
            if (branch) {
                obj["branch"] = *branch;
            }
            if (caught) {
                obj["caught"] = true;
            }
            if (iterations) {
                obj["iterations"] = *iterations;
            }
            if (completed_branches) {
                obj["completed_branches"] = *completed_branches;
            }
            if (!command_name.empty()) {
                obj["command"] = command_name;
            }
            if (!name.empty()) {
                obj["name"] = name;
            }
            if (step_index >= 0) {
                obj["step"] = step_index;
            }
            if (rollback) {
                obj["rollback"] = rollback->to_json();
            }
            if (skipped) {
                obj["skipped"] = true;
            }
            if (attempts > 0) {
                obj["attempts"] = attempts;
            }
            if (!failed_attempts.empty()) {
                Json list = Json::array();
                for (const auto& a : failed_attempts) list.push_back(a.to_json());
                obj["failed_attempts"] = std::move(list);
            }
            return obj;
        }
    };

    /**
     * @enum RollbackStrategy
     * @brief What to do with completed steps when a run fails.
     */
    enum class RollbackStrategy {
        None,        ///< Leave completed steps as they are (default)
        Reverse,     ///< Undo in reverse completion order; stop at the first rollback failure
        BestEffort   ///< Undo in reverse completion order; continue past rollback failures
    };

    /**
     * @brief Parse "none" / "reverse" / "best_effort".
     * @throws std::invalid_argument for any other value.
     */
    [[nodiscard]] inline RollbackStrategy parse_rollback_strategy(const std::string& value) {
        if (value == "none") return RollbackStrategy::None;
        if (value == "reverse") return RollbackStrategy::Reverse;
        if (value == "best_effort") return RollbackStrategy::BestEffort;
        throw std::invalid_argument("Invalid 'rollback' value '" + value +
                                    "': expected none, reverse or best_effort");
    }

    /**
     * @struct RetryPolicy
     * @brief A step's "retry" setting: re-run the command after a failure of
     *        its own (an error, or its own step deadline), with exponential
     *        backoff. Retried steps run at least once per attempt: only use it
     *        for commands that are safe to repeat.
     */
    struct RetryPolicy {
        static constexpr int kMaxAttempts = 10;
        static constexpr std::int64_t kMaxDelayMs = 300000;

        int max_attempts = 3;                ///< Every attempt, the first included
        std::int64_t initial_delay_ms = 1000;
        double multiplier = 2.0;
        std::int64_t max_delay_ms = 30000;
        bool full_jitter = true;             ///< Uniform in [0, delay]; false = exact
        bool retry_on_error = true;
        bool retry_on_timeout = true;

        /// Backoff before attempt @p failed + 1 (without jitter).
        [[nodiscard]] std::int64_t base_delay_ms(int failed) const;

        /// @throws std::invalid_argument naming @p where for a bad value.
        [[nodiscard]] static RetryPolicy from_json(const Json& json, const std::string& where);
    };

    /**
     * @struct WorkflowStep
     * @brief Definition of a single workflow step.
     */
    /// What an activity is (docs/wf-phase2-composite-activities.md §2).
    enum class ActivityKind {
        Command,    ///< a command step ("command")
        Sequence,   ///< "sequence": run a list
        If,         ///< "if" / "then" / "else"
        Switch,     ///< "switch" / "cases" / "default"
        Fail,       ///< "fail": fail with a message
        Try,        ///< "try" / "catch" / "finally"
        Branches,   ///< "branches": lists run concurrently, "completion"
        Foreach,    ///< "foreach": the body once per array item
        While       ///< "while": the body while a condition holds
    };

    struct SwitchCase;
    struct Branch;

    struct WorkflowStep {
        std::string command_name;
        Json params;
        bool parallel = false;
        std::optional<std::string> name;  // Optional step name for reference
        std::optional<std::int64_t> timeout_ms;  // Per-step (or per-block) limit; <= 0 means none
        std::optional<RetryPolicy> retry;        // Per attempt: timeout_ms applies to each

        // Composite activities (Phase 2). Only an item without "command" is
        // a block; a command step keeps kind Command whatever else it carries.
        ActivityKind kind = ActivityKind::Command;
        /// if / switch / while: the condition or value; foreach: the array
        /// (parsed once, at from_json).
        std::shared_ptr<const Expression> condition;
        /// sequence: its list; if: "then"; try: "try"; foreach / while: "steps".
        std::vector<WorkflowStep> body;
        /// if: "else" (has_else tells an absent else from an empty one).
        std::vector<WorkflowStep> else_body;
        bool has_else = false;
        /// switch: the cases, in order, and "default".
        std::vector<SwitchCase> cases;
        std::optional<std::vector<WorkflowStep>> default_body;
        /// fail: the message (a string; placeholders are resolved as text).
        Json fail_message;
        /// try: "catch" (absent: failures are not caught) and the kinds it
        /// catches ("on"; empty: every catchable failure), "finally", and
        /// finally's own time budget.
        std::optional<std::vector<WorkflowStep>> catch_body;
        std::vector<StepFailure> catch_on;
        bool catch_as_object = false;   ///< written {"on", "steps"}: its list is at catch.steps
        std::optional<std::vector<WorkflowStep>> finally_body;
        std::optional<std::int64_t> finally_timeout_ms;
        /// branches: the branches and how many must succeed (all = their count).
        std::vector<Branch> branches;
        size_t completion = 0;
        bool completion_all = true;   ///< written "all" (or absent)
        /// foreach: iterations at once (1: in order).
        size_t max_parallel = 1;
        /// while: at most this many iterations; the condition is tested
        /// after each one (test: after) instead of before.
        size_t max_iterations = 0;
        bool test_after = false;

        [[nodiscard]] bool is_block() const { return kind != ActivityKind::Command; }
    };

    /// One branch of a "branches" block: a list, or {"name", "steps"}.
    struct Branch {
        std::optional<std::string> name;
        std::vector<WorkflowStep> steps;
        bool as_object = false;   ///< written {"steps": [...]}: paths say ".steps."
    };

    /// One "cases" entry of a switch: runs when the value equals one of
    /// @p values (scalars, compared as JSON; 1 == 1.0).
    struct SwitchCase {
        std::vector<Json> values;
        std::vector<WorkflowStep> steps;
    };

    /// The block kind's name in results and messages ("if"); "" for a command.
    [[nodiscard]] const char* activity_kind_name(ActivityKind kind);

    /// The name of a failure kind as written in catch "on" and {{error.failure}}
    /// ("command", "validation", "not_found", "timeout", "cancelled",
    /// "circuit_open", "limit"; "" for None).
    [[nodiscard]] const char* failure_kind_name(StepFailure failure);

    /// Longest finally_timeout_ms (5 minutes).
    constexpr std::int64_t kMaxFinallyTimeoutMs = 300000;

    /// Most "when" values one switch may list, all cases together.
    constexpr size_t kMaxSwitchValues = 256;

    /// Activities in @p steps, blocks and everything inside them included.
    [[nodiscard]] size_t count_activities(const std::vector<WorkflowStep>& steps);

    /// Deepest block nesting accepted in a definition.
    inline constexpr int kMaxBlockDepth = 32;

    /// Most branches in one "branches" block.
    inline constexpr size_t kMaxBranches = 64;
    /// Highest "max_parallel" of a foreach (also held to max_parallel_steps).
    inline constexpr size_t kMaxForeachParallel = 64;
    /// Highest "max_iterations" of a while.
    inline constexpr size_t kMaxWhileIterations = 100000;

    /// Calls @p visit with every activity in @p steps, nested ones included,
    /// each block before its contents.
    void for_each_step(const std::vector<WorkflowStep>& steps, const std::function<void(const WorkflowStep&)>& visit);

    /// Strands (threads besides the one running the run) the definition can
    /// have alive at once: branches and parallel foreach iterations, multiplied
    /// down nested blocks (docs/wf-phase2-composite-activities.md §7).
    /// `parallel: true` steps are not counted: max_parallel_steps bounds them.
    [[nodiscard]] size_t max_strands(const std::vector<WorkflowStep>& steps);

    /// The largest `max_iterations` × activities in the body of any while in
    /// @p steps (nested ones included): a while that could never fit in
    /// max_executed_activities fails the run before it starts.
    [[nodiscard]] size_t max_while_activities(const std::vector<WorkflowStep>& steps);

    /// The server limits a definition's concurrency and loops are held to.
    struct DefinitionLimits {
        size_t max_strands = 64;                ///< workflow.max_strands
        size_t max_parallel_steps = 8;          ///< workflow.max_parallel_steps (foreach max_parallel)
        size_t max_executed_activities = 10000; ///< workflow.max_executed_activities (while size)
    };
    /// Why @p steps exceed @p limits (§7: a 400 on save, checked again when a
    /// run starts), or nothing.
    [[nodiscard]] std::optional<std::string> definition_limits_error(const std::vector<WorkflowStep>& steps,
                                                                     const DefinitionLimits& limits);

    /**
     * @struct WorkflowInput
     * @brief One declared workflow input (WF's InArgument). Required unless
     *        it has a default (`default: null` makes it optional and null).
     */
    struct WorkflowInput {
        /// string | integer | number | boolean | object | array | any
        std::string type = "any";
        std::optional<Json> default_value;
        std::string description;
        /// Values are secrets: shown and stored as "***", masked in step
        /// output, errors and logs. Only on type string; never has a
        /// non-null default (it would sit in the definition in clear).
        bool sensitive = false;

        [[nodiscard]] bool required() const { return !default_value.has_value(); }
        /// Whether @p value has this input's type (never coerced: "3" is a
        /// string); null too when the default is null.
        [[nodiscard]] bool accepts(const Json& value) const;
    };

    /// At most this many inputs and this many outputs per workflow.
    inline constexpr std::size_t kMaxWorkflowInputs = 100;
    /// Longest input or output name.
    inline constexpr std::size_t kMaxInputNameLength = 64;

    struct WorkflowDefinition;

    /**
     * @brief Why the placeholders of @p definition cannot all resolve, or
     *        nullopt if they can: every {{stepN.output...}} must name an
     *        earlier step (N counts from 1), every
     *        {{steps.<name>.output...}} a name an earlier step has, and every
     *        {{inputs.<name>...}} a declared input. Placeholders in "outputs"
     *        may refer to any step.
     */
    [[nodiscard]] std::optional<std::string> reference_error(const WorkflowDefinition& definition);

    /**
     * @brief What each activity of @p definition (JSON, valid or not) may
     *        refer to, for the designer's completions: the scope rules of
     *        reference_error(), applied to the tree as written (malformed
     *        parts are skipped; nothing is validated).
     *
     * Linear in the definition: {"activities": {location: {"list": list
     * location, "index": i, "positions": N ({{step1..N}}), "loop": true and
     * "loops": [names] inside a loop, "error": true inside a catch,
     * "condition_list": its body's list for a while tested after each
     * iteration}}, "lists": {location: {"names": [name or null per item],
     * "parent": the activity holding the list (absent at the top), "sees": a
     * list visible whole (the try body, for catch/finally)}}}. An activity
     * sees the names before it in its list, then the "sees" list, then the
     * same from its parent activity, up to the top.
     */
    [[nodiscard]] Json visible_names(const Json& definition);

    /**
     * @struct WorkflowDefinition
     * from_json() and reference_error() are defined in WorkflowEngine.cpp:
     * use them from targets that link the `workflow` library.
     * @brief Complete workflow definition.
     */
    struct WorkflowDefinition {
        std::string name;
        std::string description;
        std::vector<WorkflowStep> steps;
        std::optional<std::int64_t> timeout_ms;  // Whole-run limit; <= 0 means none
        RollbackStrategy rollback = RollbackStrategy::None;
        bool circuit_breaker = false;     // Consult per-command circuit breakers
        /// Declared inputs ("inputs"), by name; empty = none declared.
        std::map<std::string, WorkflowInput> inputs;
        /// Whether the definition has an "inputs" key. Without one,
        /// "{{inputs...}}" is plain text, as it was before inputs existed.
        bool declares_inputs = false;
        /// Server-side secrets the workflow uses ("secrets"), by name: read
        /// at run start from EngineOptions::secrets, for {{secrets.<name>}}
        /// and IStepHost::secret(). Without the key, "{{secrets...}}" is text.
        std::vector<std::string> secrets;
        bool declares_secrets = false;
        /// "outputs": names to values that may hold placeholders, evaluated
        /// once after every step succeeded; nullopt = none declared.
        std::optional<Json> outputs;
        /// Whether any item is a block (then every result entry has a path).
        bool has_blocks = false;

        /**
         * @brief Build from JSON.
         * @throws std::invalid_argument for an invalid "timeout_ms",
         *         "rollback", "circuit_breaker", "inputs" or "outputs"
         *         setting or a placeholder
         *         that refers to no earlier step (see reference_error());
         *         nlohmann exceptions for other wrongly typed fields.
         */
        [[nodiscard]] static WorkflowDefinition from_json(const Json& json);
    };

    /**
     * @brief Bind @p arguments (an object, or null for none) to the inputs
     *        @p definition declares: defaults filled in, nothing coerced.
     *        Idempotent: binding the result again returns it unchanged.
     * @param max_bytes Largest serialized size of the bound object.
     * @return The bound object, or null if the workflow declares no inputs.
     * @throws std::invalid_argument for a non-object, an unknown or mistyped
     *         argument, a missing required input or an oversized result.
     */
    [[nodiscard]] Json bind_inputs(const WorkflowDefinition& definition, const Json& arguments,
                                   std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

    /// What stands in for a sensitive value in runs, results and logs.
    inline constexpr std::string_view kRedacted = "***";
    /// Shorter secrets are redacted in inputs but not masked inside text
    /// (masking "a" would garble every output).
    /// Server secrets are for stored jobs only (user decision): an ad-hoc
    /// definition (POST /workflow) that declares "secrets" is refused.
    inline constexpr const char* kSecretsNeedStoredJob =
        "\"secrets\" can only be declared by a stored job: save the workflow as a job "
        "(POST /api/jobs, admin) and run that";

    inline constexpr std::size_t kMinMaskedSecretLength = 4;

    /// The values of @p definition's sensitive inputs in @p bound (bound
    /// arguments), each also as escaped inside JSON text when that differs.
    [[nodiscard]] std::vector<std::string> sensitive_values(const WorkflowDefinition& definition,
                                                            const Json& bound);
    /// @p bound with each sensitive input's value, and each value equal to a
    /// secret (its own or one of @p inherited, an enclosing run's), replaced
    /// by "***"; secrets inside other values masked (mask_secrets).
    [[nodiscard]] Json redact_inputs(const WorkflowDefinition& definition, const Json& bound,
                                     const std::vector<std::string>& inherited = {});
    /// Sorted longest first, without duplicates or empty values, so a secret
    /// containing another is masked whole.
    void normalize_secrets(std::vector<std::string>& secrets);
    /// Every occurrence of a (normalized) secret of at least
    /// kMinMaskedSecretLength bytes replaced by "***".
    [[nodiscard]] std::string mask_secrets(std::string text, const std::vector<std::string>& secrets);
    /// mask_secrets() applied to every string in @p value (not to keys).
    void mask_secrets(Json& value, const std::vector<std::string>& secrets);

    /// The first input (by name) that has no default, if any: a run that
    /// supplies no arguments (the scheduler, the CLI) cannot bind it.
    [[nodiscard]] std::optional<std::string> first_required_input(const WorkflowDefinition& definition);

    /**
     * @struct WorkflowResult
     * @brief Complete result of workflow execution.
     */
    struct WorkflowResult {
        bool success = false;
        std::vector<WorkflowStepResult> step_results;
        std::string error_message;
        /// The run ended because it was cancelled (by the user or shutdown),
        /// not because a step failed first. Not serialized.
        bool cancelled = false;
        /// The bound inputs (bind_inputs), or null when none are declared or
        /// the arguments did not bind. Not serialized.
        Json inputs = Json(nullptr);
        /// The evaluated "outputs", or null unless the run succeeded and the
        /// workflow declares outputs. Not serialized.
        Json outputs = Json(nullptr);
        /// outputs as handed to a calling run (run_job): masked only for this
        /// run's own sensitive values, not the caller's. Not serialized.
        Json caller_outputs = Json(nullptr);

        [[nodiscard]] Json to_json() const {
            Json arr = Json::array();
            for (const auto& step_result : step_results) {
                arr.push_back(step_result.to_json());
            }
            return arr;
        }
    };

    /**
     * @interface IStepExecutor
     * @brief Strategy interface for step execution.
     */
    class IStepExecutor {
    public:
        virtual ~IStepExecutor() = default;

        /**
         * @brief Execute a single step.
         * @param cmd The command to execute.
         * @param params Resolved parameters.
         * @param control Cancellation token and deadline for this step.
         * @return Step execution result.
         */
        [[nodiscard]] virtual WorkflowStepResult execute_step(
            const std::shared_ptr<Core::ICommand>& cmd,
            const Json& params,
            const Core::ExecutionControl& control) = 0;
    };

    /**
     * @interface IWorkflowEngine
     * @brief Interface for workflow execution engines.
     */
    class IWorkflowEngine {
    public:
        virtual ~IWorkflowEngine() = default;

        /**
         * @brief Execute a workflow synchronously.
         * @param definition The workflow to execute.
         * @param arguments  Values for its inputs (an object, or null for
         *                   defaults only); bound with bind_inputs(). If they
         *                   do not bind, no step runs and the run fails with
         *                   "Invalid arguments: ...".
         * @return Workflow execution result.
         */
        [[nodiscard]] virtual WorkflowResult execute(const WorkflowDefinition& definition,
                                                     const Json& arguments) = 0;

        /// execute() with no arguments (defaults only).
        [[nodiscard]] WorkflowResult execute(const WorkflowDefinition& definition) {
            return execute(definition, Json(nullptr));
        }

        /**
         * @brief Execute a workflow from JSON.
         * @param workflow_json JSON workflow definition.
         * @return JSON result (array of step results).
         */
        [[nodiscard]] virtual Json execute_json(const Json& workflow_json) = 0;
    };

} // namespace Orcha::Workflow
