//
// RunSemanticsTests.hpp - What a run means on its failure paths
//
// Strict timeout_ms parsing; placeholders that refer to no earlier step are
// rejected, and a step whose referenced step failed never runs. Any failure
// ends the run: parallel siblings are cancelled, the run reports the step
// that failed first, and steps that never started are marked skipped. A run
// that failed stays failed when a cancel arrives afterwards.
//

#pragma once

#include "ResilienceTests.hpp"
#include "../agent/routes/JobRoute.hpp"
#include "../agent/routes/WorkflowRoute.hpp"
#include "../jobs/JobService.hpp"
#include "../jobs/RunQueue.hpp"
#include "../jobs/SqliteJobStore.hpp"

#include "Assertions.hpp"
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace semantics {

        /// The std::invalid_argument message from_json throws for @p wf, or
        /// "<accepted>" if it parses.
        inline std::string parse_error(const Json& wf) {
            try {
                (void)Workflow::WorkflowDefinition::from_json(wf);
                return "<accepted>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            } catch (const std::exception& ex) {
                return std::string("<other exception: ") + ex.what() + ">";
            }
        }

    } // namespace semantics

    // timeout_ms was read with get<int>(): 3000000000 wrapped to a negative
    // number (= no limit), 1.5 became 1, and "100" threw nlohmann's type_error
    // instead of the invalid_argument routes report as 400.
    inline void test_timeout_ms_parsed_strictly() {
        using namespace semantics;
        using resilience::step;

        const auto def = Workflow::WorkflowDefinition::from_json(Json{
            {"timeout_ms", 3000000000LL},
            {"steps", Json::array({step("plain"), [] { Json s = step("plain"); s["timeout_ms"] = 4000000000ULL; return s; }()})}});
        ORCHA_ASSERT(def.timeout_ms && *def.timeout_ms == 3000000000LL);
        ORCHA_ASSERT(def.steps[1].timeout_ms && *def.steps[1].timeout_ms == 4000000000LL);

        // Zero and negative keep meaning "no limit".
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 0}, {"steps", Json::array()}}), std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", -1}, {"steps", Json::array()}}), std::string("<accepted>"));

        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 1.5}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be an integer number of milliseconds"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", "100"}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be an integer number of milliseconds"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 31536000001LL}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be at most 31536000000 ms (365 days)"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 18446744073709551615ULL}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be at most 31536000000 ms (365 days)"));

        Json bad_step = step("plain");
        bad_step["timeout_ms"] = true;
        ORCHA_ASSERT_EQ(parse_error(Json{{"steps", Json::array({step("plain"), bad_step})}}),
                        std::string("'steps[1].timeout_ms' must be an integer number of milliseconds"));
        std::cout << "[PASS] test_timeout_ms_parsed_strictly\n";
    }

    // A placeholder that names a later step, itself, step 0 or an unknown
    // name used to resolve silently to "" (or, for a parallel step, to
    // whatever had finished by then). Now it is an invalid definition.
    inline void test_placeholder_references_validated() {
        using namespace semantics;
        using resilience::step;
        const auto wf = [](Json steps) { return Json{{"steps", std::move(steps)}}; };
        const auto named = [](const std::string& name, Json s) { s["name"] = name; return s; };
        const auto starts = [](const std::string& msg, const std::string& prefix) {
            if (msg.rfind(prefix, 0) != 0) throw std::runtime_error("unexpected message: " + msg);
        };

        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{step2.output}}"}}), step("plain")}))),
               "steps[0] refers to step 2 ({{step2.output...}}), which is not an earlier step");
        starts(parse_error(wf(Json::array({step("plain"), step("plain", {{"x", "{{step2.output.a}}"}})}))),
               "steps[1] refers to step 2");
        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{step0.output}}"}})}))),
               "steps[0] refers to step 0");
        starts(parse_error(wf(Json::array({step("plain", {{"deep", {{"list", Json::array({"{{steps.nope.output}}"})}}}})}))),
               "steps[0] refers to step 'nope' ({{steps.nope.output...}}), but no earlier step has that name");
        // A name defined only by a later step does not count.
        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{steps.late.output}}"}}),
                                           named("late", step("plain"))}))),
               "steps[0] refers to step 'late'");

        // Earlier positions and names (duplicates bind to the latest) are fine.
        ORCHA_ASSERT_EQ(parse_error(wf(Json::array({named("a", step("plain")), named("a", step("plain")),
                                                    step("plain", {{"x", "{{step1.output}}{{step2.output.k}}{{steps.a.output}}"}})}))),
                        std::string("<accepted>"));

        // At the HTTP boundary: 400 for a run and for a saved job, nothing queued.
        resilience::Fixture fx;
        auto engine = std::make_shared<Workflow::WorkflowEngine>(fx.registry);
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto service = std::make_shared<Jobs::JobService>(store, [engine] { return engine; });
        auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
        const Json bad = wf(Json::array({step("flaky", {{"n", "{{step2.output.ok}}"}}), step("flaky", {{"n", 1}})}));
        Agent::Routes::WorkflowRoute route(runs);
        ORCHA_ASSERT_EQ(route.handle(resilience::json_request("POST", "/workflow", bad)).status,
                        Agent::status::BadRequest);
        Agent::Routes::JobRoute jobs(service, runs);
        ORCHA_ASSERT_EQ(jobs.handle(resilience::json_request("POST", "/api/jobs",
                                                             Json{{"name", "bad"}, {"definition", bad}})).status,
                        Agent::status::BadRequest);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        ORCHA_ASSERT(store->list_runs(std::nullopt, 10).empty());

        // A definition built in code (not via from_json) fails before any step.
        Workflow::WorkflowDefinition built;
        built.steps.push_back({"flaky", Json{{"n", "{{step2.output}}"}}});
        built.steps.push_back({"flaky", Json{{"n", 1}}});
        auto result = fx.engine().execute(built);
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT(result.error_message.rfind("Invalid workflow: steps[0] refers to step 2", 0) == 0);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        std::cout << "[PASS] test_placeholder_references_validated\n";
    }

    // A step referencing a parallel step that failed ran anyway with "" in
    // place of the missing output.
    inline void test_step_never_runs_on_failed_reference() {
        using resilience::step;
        resilience::Fixture fx;
        Json failing = step("flaky", {{"n", 1}, {"fail", true}});
        failing["parallel"] = true;
        auto result = resilience::run(fx.engine(), Json{{"steps", Json::array({
            failing, step("flaky", {{"n", "{{step1.output.ok}}"}})})}});
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 1);
        ORCHA_ASSERT_FALSE(result.step_results[1].success);
        ORCHA_ASSERT(result.step_results[1].error_message.find("step 1 failed") != std::string::npos);
        std::cout << "[PASS] test_step_never_runs_on_failed_reference\n";
    }

    // A failed step left `parallel: true` siblings running to completion,
    // and the run's error was the first failed step by index (possibly a
    // sibling) rather than the step that failed.
    inline void test_failure_cancels_parallel_siblings() {
        using resilience::step;
        using Clock = std::chrono::steady_clock;
        resilience::Fixture fx;
        Json sibling = step("wait", {{"ms", 5000}});
        sibling["parallel"] = true;
        Json last = step("plain");
        last["name"] = "after";

        const auto start = Clock::now();
        auto result = resilience::run(fx.engine(), Json{{"steps", Json::array({
            sibling, step("flaky", {{"n", 1}, {"fail", true}}), last})}});
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);

        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT(elapsed < std::chrono::milliseconds(1500));
        ORCHA_ASSERT_EQ(result.error_message, std::string("downstream down"));
        ORCHA_ASSERT_EQ(result.step_results[0].error_message, std::string("Cancelled: step 2 failed (stopped)"));
        ORCHA_ASSERT_FALSE(result.step_results[0].skipped);
        ORCHA_ASSERT(result.step_results[2].skipped);
        ORCHA_ASSERT_EQ(result.step_results[2].error_message, std::string("Not run: step 2 failed"));

        // A skipped step is identified in the result (it used to be an
        // anonymous {"success": false, "error_message": ""}).
        const Json skipped = result.to_json()[2];
        ORCHA_ASSERT(skipped["skipped"] == true && skipped["success"] == false);
        ORCHA_ASSERT(skipped["command"] == "plain" && skipped["name"] == "after" && skipped["step"] == 2);
        ORCHA_ASSERT(!result.to_json()[0].contains("skipped"));
        std::cout << "[PASS] test_failure_cancels_parallel_siblings\n";
    }

    // A failed parallel step did not stop the run: the steps after it kept
    // starting, and the run only failed at the end.
    inline void test_parallel_failure_stops_the_run() {
        using resilience::step;
        using Clock = std::chrono::steady_clock;
        resilience::Fixture fx;
        Json failing = step("undoable", {{"id", "A"}, {"ms", 50}, {"fail", true}});
        failing["parallel"] = true;

        const auto start = Clock::now();
        auto result = resilience::run(fx.engine(), Json{{"steps", Json::array({
            failing, step("wait", {{"ms", 5000}}), step("flaky", {{"n", 1}})})}});
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);

        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT(elapsed < std::chrono::milliseconds(1500));
        ORCHA_ASSERT_EQ(result.error_message, std::string("step failed"));
        ORCHA_ASSERT_EQ(result.step_results[1].error_message, std::string("Cancelled: step 1 failed (stopped)"));
        ORCHA_ASSERT(result.step_results[2].skipped);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        std::cout << "[PASS] test_parallel_failure_stops_the_run\n";
    }

    // JobService recorded any non-successful run as cancelled once a cancel
    // had been requested, even if a step had already failed and the cancel
    // only arrived while the run was winding down.
    inline void test_failed_run_stays_failed_when_cancelled_later() {
        using resilience::step;
        using namespace std::chrono_literals;
        resilience::Fixture fx;
        auto engine = std::make_shared<Workflow::WorkflowEngine>(fx.registry);
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        Jobs::JobService service(store, [engine] { return engine; });

        // A sibling that ignores cancellation keeps the run busy for 400 ms
        // after step 2 has failed; the user cancels during that time.
        Json stubborn = step("undoable", {{"id", "S"}, {"ms", 400}});
        stubborn["parallel"] = true;
        const Json wf{{"steps", Json::array({stubborn, step("flaky", {{"n", 1}, {"fail", true}})})}};

        std::stop_source user_cancel;
        auto running = std::async(std::launch::async, [&] {
            Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
            Jobs::RunRecord run;
            run.trigger = "api";
            (void)store->insert_run(run);
            return service.execute(run, wf);
        });
        std::this_thread::sleep_for(150ms);
        user_cancel.request_stop();
        const auto failed = running.get();
        ORCHA_ASSERT_EQ(failed.status, std::string(Jobs::run_status::Failed));
        ORCHA_ASSERT_EQ(failed.error, std::string("downstream down"));

        // A cancel that comes first still makes the run cancelled.
        std::stop_source cancel_first;
        auto waiting = std::async(std::launch::async, [&] {
            Workflow::ExecutionContext::Scope scope({{}, cancel_first.get_token()});
            Jobs::RunRecord run;
            run.trigger = "api";
            (void)store->insert_run(run);
            return service.execute(run, Json{{"steps", Json::array({step("wait", {{"ms", 5000}}), step("plain")})}});
        });
        std::this_thread::sleep_for(100ms);
        cancel_first.request_stop();
        const auto cancelled = waiting.get();
        ORCHA_ASSERT_EQ(cancelled.status, std::string(Jobs::run_status::Cancelled));
        ORCHA_ASSERT_EQ(cancelled.error, std::string("Cancelled: stopped"));
        std::cout << "[PASS] test_failed_run_stays_failed_when_cancelled_later\n";
    }

    inline void run_run_semantics_tests() {
        std::cout << "\n-- Run semantics --\n";
        test_timeout_ms_parsed_strictly();
        test_placeholder_references_validated();
        test_step_never_runs_on_failed_reference();
        test_failure_cancels_parallel_siblings();
        test_parallel_failure_stops_the_run();
        test_failed_run_stays_failed_when_cancelled_later();
    }

} // namespace Orcha::Tests
