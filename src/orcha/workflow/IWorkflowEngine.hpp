//
// IWorkflowEngine.hpp - Workflow engine interfaces
// Created as part of architectural improvements
//

#pragma once

#include "../core/Json.hpp"
#include <vector>
#include <string>
#include <memory>
#include <optional>
#include <stdexcept>
#include <cstdint>
#include "../core/ICommandRegistry.hpp"
#include "../core/ICommand.hpp"
#include "../core/Result.hpp"

namespace Orcha::Workflow {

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

        [[nodiscard]] Json to_json() const {
            Json obj = Json::object();
            obj["success"] = success;
            obj["error_message"] = error_message;
            obj["output"] = output;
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
     * @struct WorkflowStep
     * @brief Definition of a single workflow step.
     */
    struct WorkflowStep {
        std::string command_name;
        Json params;
        bool parallel = false;
        std::optional<std::string> name;  // Optional step name for reference
        std::optional<std::int64_t> timeout_ms;  // Per-step limit; <= 0 means none
    };

    struct WorkflowDefinition;

    /**
     * @brief Why the placeholders of @p definition cannot all resolve, or
     *        nullopt if they can: every {{stepN.output...}} must name an
     *        earlier step (N counts from 1) and every
     *        {{steps.<name>.output...}} a name an earlier step has.
     *        Defined in WorkflowEngine.cpp.
     */
    [[nodiscard]] std::optional<std::string> reference_error(const WorkflowDefinition& definition);

    /**
     * @struct WorkflowDefinition
     * @brief Complete workflow definition.
     */
    struct WorkflowDefinition {
        std::string name;
        std::string description;
        std::vector<WorkflowStep> steps;
        std::optional<std::int64_t> timeout_ms;  // Whole-run limit; <= 0 means none
        RollbackStrategy rollback = RollbackStrategy::None;
        bool circuit_breaker = false;     // Consult per-command circuit breakers

        /**
         * @brief Build from JSON.
         * @throws std::invalid_argument for an invalid "timeout_ms",
         *         "rollback" or "circuit_breaker" setting or a placeholder
         *         that refers to no earlier step (see reference_error());
         *         nlohmann exceptions for other wrongly typed fields.
         */
        static WorkflowDefinition from_json(const Json& json) {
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

                    def.steps.push_back(step);
                }
            }

            if (auto error = reference_error(def)) {
                throw std::invalid_argument(*error);
            }
            return def;
        }
    };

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
         * @return Workflow execution result.
         */
        [[nodiscard]] virtual WorkflowResult execute(const WorkflowDefinition& definition) = 0;

        /**
         * @brief Execute a workflow from JSON.
         * @param workflow_json JSON workflow definition.
         * @return JSON result (array of step results).
         */
        [[nodiscard]] virtual Json execute_json(const Json& workflow_json) = 0;
    };

} // namespace Orcha::Workflow
