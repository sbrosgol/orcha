//
// JobService.hpp - Executes workflow runs and records them (Phase 2)
//
// execute() is the single place a persisted run is executed: it marks the run
// running, runs the workflow through an injected engine factory and persists
// the final status. RunQueue workers call it for every top-level run (API,
// dashboard, scheduler); run_job() creates and executes a run inline, which is
// what nested `run_job` steps use so a child runs in its parent's slot.
//

#pragma once

#include "IJobStore.hpp"
#include "../workflow/ExecutionContext.hpp"
#include "../workflow/IWorkflowEngine.hpp"
#include "../utils/ILogger.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>
#include <string>

namespace Orcha::Jobs {

    /// run_job()'s arguments do not bind to the job's inputs (no run was created).
    class InvalidArguments : public std::invalid_argument {
    public:
        using std::invalid_argument::invalid_argument;
    };

    class JobService {
    public:
        /// Creates a fresh workflow engine per run (engines are not shared across threads).
        using EngineFactory = std::function<std::shared_ptr<Workflow::IWorkflowEngine>()>;

        /**
         * @param shutdown Requested at server shutdown (the engines' cancel
         *                 token); runs it interrupts are recorded as cancelled.
         */
        JobService(std::shared_ptr<IJobStore> store,
                   EngineFactory engine_factory,
                   std::shared_ptr<Utils::ILogger> logger = nullptr,
                   std::stop_token shutdown = {})
            : store_(std::move(store))
            , engine_factory_(std::move(engine_factory))
            , logger_(std::move(logger))
            , shutdown_(std::move(shutdown)) {}

        [[nodiscard]] std::shared_ptr<IJobStore> store() const { return store_; }

        /// Largest bound arguments (workflow.max_step_output_bytes, as the
        /// engine applies when it binds again).
        void set_max_argument_bytes(std::size_t bytes) { max_argument_bytes_ = bytes; }
        /// The engine's concurrency and loop limits, checked when a definition is saved or submitted.
        void set_definition_limits(const Workflow::DefinitionLimits& limits) { definition_limits_ = limits; }

        /// A further check of a definition that is saved or submitted (the
        /// `ai` steps'); set before the service is used.
        using DefinitionCheck = std::function<std::optional<std::string>(const Workflow::WorkflowDefinition&)>;
        void set_definition_check(DefinitionCheck check) { definition_check_ = std::move(check); }

        /// Why @p definition exceeds the server's limits or fails the
        /// definition check (a 400), or nothing.
        [[nodiscard]] std::optional<std::string> limits_error(const Workflow::WorkflowDefinition& definition) const {
            if (auto error = Workflow::definition_limits_error(definition.steps, definition_limits_)) return error;
            return definition_check_ ? definition_check_(definition) : std::nullopt;
        }

        /**
         * @brief @p arguments (an object or null) bound to @p definition's
         *        inputs, for RunQueue::submit (Workflow::bind_inputs).
         * @throws std::invalid_argument if they do not bind.
         */
        [[nodiscard]] Orcha::Json bind_arguments(const Workflow::WorkflowDefinition& definition,
                                                 const Orcha::Json& arguments) const {
            return Workflow::bind_inputs(definition, arguments, max_argument_bytes_);
        }

        /**
         * @brief Execute a run that already exists in the store and persist
         *        its progress (running) and outcome.
         *
         * The run is cancelled through the ExecutionContext stop token of the
         * calling thread (RunQueue installs one per run) or by server
         * shutdown. It is recorded as cancelled only if the cancel ended it
         * (WorkflowResult::cancelled): a run that failed first stays failed. The final status is always persisted (if the
         * result cannot be stored, it is dropped and the error says so).
         * Never throws.
         *
         * @param run        The persisted run (status queued, or new).
         * @param definition Workflow JSON (`{"steps": [...]}` plus settings).
         * @param name       Default workflow name (e.g. the job's name).
         * @return The final record.
         */
        RunRecord execute(RunRecord run, const Orcha::Json& definition, const std::string& name = "") {
            run.status = run_status::Running;
            run.started_at = now_iso_utc();
            (void)store_->update_run(run);

            try {
                auto def = Workflow::WorkflowDefinition::from_json(definition);
                if (def.name.empty()) def.name = name;
                // Ad-hoc runs never get server secrets, however they were
                // submitted (POST /workflow refuses them up front).
                if (def.declares_secrets && !run.job_id) {
                    throw std::invalid_argument(Workflow::kSecretsNeedStoredJob);
                }
                auto engine = engine_factory_();
                Workflow::ExecutionContext::RunIdScope run_scope(run.id);
                // The real values (sensitive ones included) come in memory
                // from submit; run.inputs is the redacted copy.
                auto result = engine->execute(def, run.arguments);
                run.arguments = Orcha::Json(nullptr);
                // With defaults applied (runs queued without binding, e.g.
                // by the scheduler); kept as queued if they did not bind.
                if (!result.inputs.is_null() && result.inputs != run.inputs) {
                    run.inputs = std::move(result.inputs);
                    run.inputs_stored = false;
                }
                run.outputs = std::move(result.outputs);
                run.caller_outputs = std::move(result.caller_outputs);

                run.status = result.success ? run_status::Success
                           : result.cancelled ? run_status::Cancelled
                                              : run_status::Failed;
                run.error = result.error_message;
                run.result = result.to_json();
                if (run.status == run_status::Cancelled && run.error.empty()) run.error = "Cancelled";
            } catch (const std::exception& ex) {
                run.status = cancel_requested() ? run_status::Cancelled : run_status::Failed;
                run.error = ex.what();   // the engine masks the run's secrets out of it
                run.result = Orcha::Json(nullptr);
                if (logger_) logger_->error("Run " + run.id + " threw: " + run.error);
            } catch (...) {
                run.status = cancel_requested() ? run_status::Cancelled : run_status::Failed;
                run.error = "Unknown error while executing the run";
                run.result = Orcha::Json(nullptr);
            }

            run.finished_at = now_iso_utc();
            if (!store_->update_run(run)) {
                // Never leave the run non-terminal: retry without the result.
                if (logger_) logger_->error("Could not store the result of run " + run.id +
                                            "; storing its status without it");
                RunRecord fallback = run;
                fallback.result = Orcha::Json(nullptr);
                fallback.outputs = Orcha::Json(nullptr);
                fallback.inputs_stored = true;   // write nothing more (nothing to seal)
                fallback.error = (run.error.empty() ? "" : run.error + "; ") +
                                 "the run's result could not be stored";
                if (store_->update_run(fallback)) run = std::move(fallback);
            }
            return run;
        }

        /**
         * @brief Run a saved job inline on the calling thread and persist it.
         *
         * Used by nested `run_job` steps: the child runs in its parent's
         * runner slot, under the parent's deadline and cancellation. Top-level
         * runs go through RunQueue instead.
         *
         * @param arguments Values for the job's inputs (an object, or null).
         * @return The persisted RunRecord, or nullopt if the job does not exist.
         * @throws InvalidArguments if @p arguments do not bind (before any
         *         run is stored).
         */
        [[nodiscard]] std::optional<RunRecord> run_job(
            const std::string& job_id, const std::string& trigger,
            const Orcha::Json& arguments = Orcha::Json(nullptr)) {

            auto job = store_->get_job(job_id);
            if (!job) {
                return std::nullopt;
            }

            RunRecord run;
            // An invalid stored definition is left to execute(), which
            // records the failed run as before.
            std::optional<Workflow::WorkflowDefinition> def;
            try {
                def = Workflow::WorkflowDefinition::from_json(job->definition);
            } catch (const std::exception&) {}
            if (def) {
                try {
                    run.arguments = bind_arguments(*def, arguments);
                    // Redacted: its own sensitive inputs, and any value the
                    // parent run treats as secret.
                    run.inputs = Workflow::redact_inputs(*def, run.arguments,
                                                         Workflow::ExecutionContext::secrets());
                } catch (const std::invalid_argument& ex) {
                    throw InvalidArguments(ex.what());
                }
            }
            run.job_id = job_id;
            run.trigger = trigger;
            run.status = run_status::Running;
            (void)store_->insert_run(run);

            if (logger_) logger_->info("Running job '" + job->name + "' (" + trigger + ")");
            return execute(std::move(run), job->definition, job->name);
        }

        /// A saved job whose definition no longer parses, and why.
        struct InvalidJob {
            std::string id;
            std::string name;
            std::string error;
            /// Only its schedule cannot run it (a required input).
            bool schedule_only = false;
        };

        /**
         * @brief Saved jobs whose definitions the current validation rejects
         *        (e.g. saved before a rule was added): every run of them fails.
         *        main() logs them at startup so they can be fixed.
         */
        [[nodiscard]] std::vector<InvalidJob> invalid_jobs() const {
            std::vector<InvalidJob> out;
            for (const auto& job : store_->list_jobs()) {
                try {
                    const auto definition = Workflow::WorkflowDefinition::from_json(job.definition);
                    if (auto error = limits_error(definition)) {
                        out.push_back({job.id, job.name, *error});
                    } else if (auto error = schedule_error(job, definition)) {
                        out.push_back({job.id, job.name, *error, true});
                    }
                } catch (const std::exception& ex) {
                    out.push_back({job.id, job.name, ex.what()});
                }
            }
            return out;
        }

        /// Why @p job cannot be scheduled with @p definition (a scheduled run
        /// supplies no arguments), or nullopt.
        [[nodiscard]] static std::optional<std::string> schedule_error(
            const JobDefinition& job, const Workflow::WorkflowDefinition& definition) {
            if (!job.schedule_cron || job.schedule_cron->empty()) return std::nullopt;
            if (auto input = Workflow::first_required_input(definition)) {
                return "job has a schedule but input '" + *input + "' has no default";
            }
            return std::nullopt;
        }

    private:
        /// A run that threw before reporting how it ended counts as cancelled
        /// if a cancel was requested.
        [[nodiscard]] bool cancel_requested() const {
            return Workflow::ExecutionContext::stop_token().stop_requested() || shutdown_.stop_requested();
        }

        std::shared_ptr<IJobStore> store_;
        EngineFactory engine_factory_;
        std::shared_ptr<Utils::ILogger> logger_;
        std::stop_token shutdown_;
        std::size_t max_argument_bytes_ = 1024 * 1024;
        Workflow::DefinitionLimits definition_limits_;
        DefinitionCheck definition_check_;
    };

} // namespace Orcha::Jobs
