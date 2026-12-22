//
// RunJobCommand.hpp - Built-in command that runs another job as a sub-workflow
// (Phase 2 follow-up: job-to-job linking).
//
// Usage inside a job definition:
//   { "command": "run_job", "params": { "job": "<name-or-id>", "arguments": {...} } }
//
// "arguments" (optional) are bound to the job's inputs before its run is
// created; the job's "outputs" come back as this step's output "outputs".
//
// The referenced job runs synchronously; its result is returned as this step's
// output, so later steps can reference it via {{stepN.output.status}},
// {{stepN.output.last.<field>}}, etc. A failed sub-job fails this step.
//
// Holds a weak_ptr to JobService: the registry owns this command and JobService
// (via its engine factory) owns the registry, so a strong ref would form a cycle.
//

#pragma once

#include "../core/ICommand.hpp"
#include "JobService.hpp"
#include "../workflow/ExecutionContext.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Orcha::Jobs {

    class RunJobCommand : public Core::ICommand {
    public:
        explicit RunJobCommand(std::weak_ptr<JobService> service)
            : service_(std::move(service)) {}

        [[nodiscard]] std::string name() const override { return "run_job"; }

        [[nodiscard]] Core::CommandMetadata metadata() const override {
            Core::CommandMetadata meta;
            meta.name = "run_job";
            meta.description = "Run another saved job as a sub-workflow and return its result";
            meta.tags = {"jobs", "control-flow"};
            Core::CommandParameter p;
            p.name = "job";
            p.type = "string";
            p.required = true;
            p.description = "Name or id of the job to run";
            meta.parameters.push_back(p);
            Core::CommandParameter args;
            args.name = "arguments";
            args.type = "object";
            args.required = false;
            args.description = "Values for the job's inputs";
            meta.parameters.push_back(args);
            return meta;
        }

        Orcha::Json execute(const Orcha::Json& params) override {
            return execute_with_control(params, {});
        }

        // The sub-job runs inline in this step, so it inherits the step's
        // deadline (and, through the ExecutionContext, its cancellation).
        Orcha::Json execute_with_control(const Orcha::Json& params,
                                         const Core::ExecutionControl& control) override {
            Workflow::ExecutionContext::DeadlineScope inherit(control.deadline());
            // Errors that another attempt cannot change are final, so a step
            // with "retry" does not repeat them.
            const auto final_error = [](const std::string& message) {
                return Orcha::Json{{"success", false}, {"error", message}, {"retryable", false}};
            };
            if (!params.contains("job") || !params.at("job").is_string()) {
                return final_error("run_job: required string parameter 'job' is missing");
            }
            const std::string ref = params.at("job").get<std::string>();
            const Orcha::Json arguments = params.contains("arguments") ? params.at("arguments") : Orcha::Json(nullptr);
            if (!arguments.is_null() && !arguments.is_object()) {
                return final_error("run_job: 'arguments' must be an object");
            }
            auto svc = service_.lock();
            if (!svc) {
                throw std::runtime_error("run_job: job service is unavailable");
            }

            // Resolve by id first, then by name.
            auto job = svc->store()->get_job(ref);
            if (!job) job = svc->store()->get_job_by_name(ref);
            if (!job) {
                return final_error("run_job: no job named or with id '" + ref + "'");
            }

            // Recursion / cycle guard. The stack lives in the workflow
            // ExecutionContext, which engines propagate to the threads they
            // spawn, so `parallel: true` steps cannot bypass it.
            const auto& stack = Workflow::ExecutionContext::job_stack();
            if (std::find(stack.begin(), stack.end(), job->id) != stack.end()) {
                return final_error("run_job: cycle detected involving job '" + job->name + "'");
            }
            if (stack.size() >= kMaxDepth) {
                return final_error("run_job: maximum nesting depth (" + std::to_string(kMaxDepth) + ") exceeded");
            }

            std::optional<RunRecord> run;
            {
                Workflow::ExecutionContext::JobFrame frame(job->id);
                try {
                    run = svc->run_job(job->id, "nested", arguments);
                } catch (const InvalidArguments& ex) {
                    return final_error("run_job: invalid arguments for job '" + job->name + "': " + ex.what());
                }
            }

            if (!run) {
                throw std::runtime_error("run_job: job '" + ref + "' could not be run");
            }
            // The nested run stops with this step (through the run's token,
            // which the engine propagates): it ended because of the stop.
            if (run->status == "cancelled") {
                control.note_stop_observed();
            }
            if (run->status != "success") {
                throw std::runtime_error(
                    "run_job: sub-job '" + job->name + "' failed: " + run->error);
            }

            Orcha::Json out = Orcha::Json::object();
            out["job"] = job->name;
            out["run_id"] = run->id;
            out["status"] = run->status;
            out["result"] = run->result;
            // The parent may use the values it passed in (it masks what it
            // stores); the child's own sensitive values stay hidden.
            out["outputs"] = run->caller_outputs.is_null() ? run->outputs : run->caller_outputs;
            // Convenience: surface the sub-job's last step output as "last".
            if (run->result.is_array() && run->result.size() > 0) {
                const auto& arr = run->result;
                const auto& last_step = arr.at(arr.size() - 1);
                if (last_step.contains("output")) {
                    out["last"] = last_step.at("output");
                }
            }
            return out;
        }

    private:
        static constexpr size_t kMaxDepth = 16;
        std::weak_ptr<JobService> service_;
    };

} // namespace Orcha::Jobs
