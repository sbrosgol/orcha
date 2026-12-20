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
                auto engine = engine_factory_();
                Workflow::ExecutionContext::RunIdScope run_scope(run.id);
                auto result = engine->execute(def);

                run.status = result.success ? run_status::Success
                           : result.cancelled ? run_status::Cancelled
                                              : run_status::Failed;
                run.error = result.error_message;
                run.result = result.to_json();
                if (run.status == run_status::Cancelled && run.error.empty()) run.error = "Cancelled";
            } catch (const std::exception& ex) {
                run.status = cancel_requested() ? run_status::Cancelled : run_status::Failed;
                run.error = ex.what();
                run.result = Orcha::Json(nullptr);
                if (logger_) logger_->error("Run " + run.id + " threw: " + ex.what());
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
         * @return The persisted RunRecord, or nullopt if the job does not exist.
         */
        [[nodiscard]] std::optional<RunRecord> run_job(
            const std::string& job_id, const std::string& trigger) {

            auto job = store_->get_job(job_id);
            if (!job) {
                return std::nullopt;
            }

            RunRecord run;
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
                    (void)Workflow::WorkflowDefinition::from_json(job.definition);
                } catch (const std::exception& ex) {
                    out.push_back({job.id, job.name, ex.what()});
                }
            }
            return out;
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
    };

} // namespace Orcha::Jobs
