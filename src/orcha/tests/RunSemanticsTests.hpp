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
#include <atomic>
#include <memory>
#include <source_location>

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

        /// Runs until stopped, then answers like shell_exec does.
        class TerminatedCommand : public Core::ICommand {
        public:
            std::shared_ptr<std::atomic<bool>> started = std::make_shared<std::atomic<bool>>(false);
            [[nodiscard]] std::string name() const override { return "terminated"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json&, const Core::ExecutionControl& control) override {
                started->store(true);
                while (!control.should_stop()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                return Json{{"success", false}, {"error", "Cancelled; process terminated"}};
            }
        };

        /// Fails once @p started is set.
        class FailAfterCommand : public Core::ICommand {
        public:
            explicit FailAfterCommand(std::shared_ptr<std::atomic<bool>> started) : started_(std::move(started)) {}
            [[nodiscard]] std::string name() const override { return "fail_after"; }
            Json execute(const Json&) override {
                while (!started_->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return Json{{"success", false}, {"error", "broke"}};
            }
        private:
            std::shared_ptr<std::atomic<bool>> started_;
        };

        /// Throws from log() for "Step N failed" warnings.
        class ThrowingLogger : public Utils::ILogger {
        public:
            void log(Utils::LogLevel, const std::string& msg, const Utils::LogContext&,
                     const std::source_location&) override {
                if (msg.rfind("Step ", 0) == 0 && msg.find(" failed") != std::string::npos) {
                    throw std::runtime_error("log disk full");
                }
            }
            void set_level(Utils::LogLevel) override {}
            [[nodiscard]] Utils::LogLevel get_level() const override { return Utils::LogLevel::TRACE; }
            void flush() override {}
        };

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
               "Step 1 (steps[0]) refers to step 2 ({{step2.output...}}), which comes after it");
        starts(parse_error(wf(Json::array({step("plain"), step("plain", {{"x", "{{step2.output.a}}"}})}))),
               "Step 2 (steps[1]) refers to its own output ({{step2.output...}})");
        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{step0.output}}"}})}))),
               "Step 1 (steps[0]) refers to step 0 ({{step0.output...}}); steps count from 1");
        starts(parse_error(wf(Json::array({step("plain", {{"deep", {{"list", Json::array({"{{steps.nope.output}}"})}}}})}))),
               "Step 1 (steps[0]) refers to step 'nope' ({{steps.nope.output...}}), but no earlier step has that name");
        // A name defined only by a later step does not count.
        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{steps.late.output}}"}}),
                                           named("late", step("plain"))}))),
               "Step 1 (steps[0]) refers to step 'late'");

        starts(parse_error(wf(Json::array({named("me", step("plain", {{"x", "{{steps.me.output}}"}}))}))),
               "Step 1 (steps[0]) refers to its own output ({{steps.me.output...}})");
        starts(parse_error(wf(Json::array({step("plain", {{"x", "{{step99999999999999999999.output}}"}})}))),
               "Step 1 (steps[0]) refers to a step number that is out of range");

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
        ORCHA_ASSERT(result.error_message.rfind("Invalid workflow: Step 1 (steps[0]) refers to step 2", 0) == 0);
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
        ORCHA_ASSERT(result.step_results[1].skipped);
        ORCHA_ASSERT_EQ(result.step_results[1].error_message, std::string("Not run: step 1 failed"));

        // Steps waiting on a failing parallel step, sequential or parallel,
        // are skipped (never "Cancelled": their command was never invoked).
        resilience::Fixture fx2;
        Json slow_fail = step("undoable", {{"id", "A"}, {"ms", 100}, {"fail", true}});
        slow_fail["parallel"] = true;
        Json waiting_parallel = step("flaky", {{"n", "{{step1.output.id}}"}});
        waiting_parallel["parallel"] = true;
        auto waited = resilience::run(fx2.engine(), Json{{"steps", Json::array({
            slow_fail, waiting_parallel, step("flaky", {{"n", "{{step1.output.id}}"}}), step("plain")})}});
        ORCHA_ASSERT_EQ(fx2.flaky->calls.load(), 0);
        for (size_t i = 1; i < 4; ++i) {
            ORCHA_ASSERT(waited.step_results[i].skipped);
            ORCHA_ASSERT_EQ(waited.step_results[i].error_message, std::string("Not run: step 1 failed"));
        }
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
        // The sibling was cancelled while running, or, if its thread had not
        // reached the command yet, skipped.
        const auto& sib = result.step_results[0];
        ORCHA_ASSERT(sib.skipped ? sib.error_message == "Not run: step 2 failed"
                                 : sib.error_message == "Cancelled: step 2 failed (stopped)");
        ORCHA_ASSERT(result.step_results[2].skipped);
        ORCHA_ASSERT_EQ(result.step_results[2].error_message, std::string("Not run: step 2 failed"));

        // A skipped step is identified in the result (it used to be an
        // anonymous {"success": false, "error_message": ""}).
        const Json skipped = result.to_json()[2];
        ORCHA_ASSERT(skipped["skipped"] == true && skipped["success"] == false);
        ORCHA_ASSERT(skipped["command"] == "plain" && skipped["name"] == "after" && skipped["step"] == 2);
        ORCHA_ASSERT(result.to_json()[0].contains("skipped") == sib.skipped);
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
        ORCHA_ASSERT(result.step_results[1].error_message.rfind("Cancelled: step 1 failed", 0) == 0);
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
        // Cancel once step 2 has failed, while the sibling still runs.
        while (fx.flaky->calls.load() < 1) std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(20ms);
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

    // A sibling whose plugin reports its own "Cancelled; ..." text (as
    // shell_exec does) still says which step's failure cancelled it.
    inline void test_cancel_reason_does_not_depend_on_plugin_text() {
        using namespace semantics;
        using resilience::step;
        resilience::Fixture fx;
        auto term = std::make_shared<TerminatedCommand>();
        (void)fx.registry->register_command(term);
        (void)fx.registry->register_command(std::make_shared<FailAfterCommand>(term->started));
        Json sibling = step("terminated");
        sibling["parallel"] = true;
        auto result = resilience::run(fx.engine(), Json{{"steps", Json::array({sibling, step("fail_after")})}});
        ORCHA_ASSERT_EQ(result.error_message, std::string("broke"));
        ORCHA_ASSERT_EQ(result.step_results[0].error_message,
                        std::string("Cancelled: step 2 failed (Cancelled; process terminated)"));
        std::cout << "[PASS] test_cancel_reason_does_not_depend_on_plugin_text\n";
    }

    // An exception past the command call (here: the logger) on a parallel
    // task was lost in its future: the step came out "skipped", the run
    // "cancelled", and siblings ran on. On the main thread, siblings were
    // waited for to the end before execute() rethrew.
    inline void test_escaped_exceptions_fail_and_stop_the_run() {
        using namespace semantics;
        using resilience::step;
        using Clock = std::chrono::steady_clock;
        resilience::Fixture fx;
        const auto engine = [&] {
            return Workflow::WorkflowEngine(fx.registry, std::make_shared<Workflow::SyncStepExecutor>(),
                                            std::make_shared<ThrowingLogger>());
        };
        Json sibling = step("wait", {{"ms", 3000}});
        sibling["parallel"] = true;
        Json failing = step("flaky", {{"n", 1}, {"fail", true}});

        Json failing_parallel = failing;
        failing_parallel["parallel"] = true;
        auto start = Clock::now();
        auto result = resilience::run(engine(), Json{{"steps", Json::array({sibling, failing_parallel})}});
        ORCHA_ASSERT(Clock::now() - start < std::chrono::milliseconds(1500));
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT_FALSE(result.cancelled);
        ORCHA_ASSERT_FALSE(result.step_results[1].skipped);
        ORCHA_ASSERT_EQ(result.step_results[1].error_message, std::string("Step failed: log disk full"));

        start = Clock::now();
        bool threw = false;
        try {
            (void)resilience::run(engine(), Json{{"steps", Json::array({sibling, failing})}});
        } catch (const std::runtime_error& ex) {
            threw = std::string(ex.what()) == "log disk full";
        }
        ORCHA_ASSERT(threw);
        ORCHA_ASSERT(Clock::now() - start < std::chrono::milliseconds(1500));
        std::cout << "[PASS] test_escaped_exceptions_fail_and_stop_the_run\n";
    }

    // A step that never ran (its deadline had passed) released the breaker's
    // half-open probe held by another run, letting a second probe through.
    inline void test_unadmitted_step_leaves_breaker_probe_alone() {
        using resilience::step;
        resilience::Fixture fx;
        auto breakers = std::make_shared<Core::CircuitBreakerRegistry>();
        Core::CircuitBreakerConfig config;
        config.failure_threshold = 1;
        config.reset_timeout = std::chrono::milliseconds(1);
        auto& breaker = breakers->get_or_create("flaky", config);
        ORCHA_ASSERT(breaker.allow_request());
        breaker.record_failure();                       // open
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ORCHA_ASSERT(breaker.allow_request());          // another run holds the probe
        ORCHA_ASSERT_FALSE(breaker.allow_request());

        Workflow::EngineOptions options;
        options.circuit_breakers = breakers;
        options.circuit_breaker_config = config;
        auto result = resilience::run(fx.engine(options), Json{{"timeout_ms", 30}, {"circuit_breaker", true},
            {"steps", Json::array({step("wait", {{"ms", 80}}), step("flaky", {{"n", 1}})})}});
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        ORCHA_ASSERT_FALSE(breaker.allow_request());    // the probe is still taken
        std::cout << "[PASS] test_unadmitted_step_leaves_breaker_probe_alone\n";
    }

    // Jobs saved before the reference rule now fail every run; the server
    // lists them at startup (JobService::invalid_jobs).
    inline void test_invalid_saved_jobs_are_listed() {
        using resilience::step;
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        Jobs::JobService service(store, [] { return std::shared_ptr<Workflow::IWorkflowEngine>(); });
        Jobs::JobDefinition good, bad;
        good.name = "good";
        good.definition = Json{{"steps", Json::array({step("plain")})}};
        bad.name = "old";
        bad.definition = Json{{"steps", Json::array({step("plain", {{"x", "{{step2.output}}"}}), step("plain")})}};
        ORCHA_ASSERT(store->create_job(good) && store->create_job(bad));
        const auto invalid = service.invalid_jobs();
        ORCHA_ASSERT_EQ(invalid.size(), static_cast<size_t>(1));
        ORCHA_ASSERT_EQ(invalid[0].name, std::string("old"));
        ORCHA_ASSERT(invalid[0].error.rfind("Step 1 (steps[0]) refers to step 2", 0) == 0);
        std::cout << "[PASS] test_invalid_saved_jobs_are_listed\n";
    }

    inline void run_run_semantics_tests() {
        std::cout << "\n-- Run semantics --\n";
        test_timeout_ms_parsed_strictly();
        test_placeholder_references_validated();
        test_step_never_runs_on_failed_reference();
        test_failure_cancels_parallel_siblings();
        test_parallel_failure_stops_the_run();
        test_failed_run_stays_failed_when_cancelled_later();
        test_cancel_reason_does_not_depend_on_plugin_text();
        test_escaped_exceptions_fail_and_stop_the_run();
        test_unadmitted_step_leaves_breaker_probe_alone();
        test_invalid_saved_jobs_are_listed();
    }

} // namespace Orcha::Tests
