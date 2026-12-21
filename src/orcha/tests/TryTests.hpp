//
// TryTests.hpp - Composite activities, roadmap Phase 2 slice 2b
// (docs/wf-phase2-composite-activities.md §5.1, §5.3, §5.4, §5.6):
// cancellation scopes, block timeout_ms, try / catch / finally.
//

#pragma once

#include "CompositeTests.hpp"

#include "Assertions.hpp"
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace try_tests {

        using namespace composite;
        using namespace std::chrono_literals;

        inline Json wait_step(int ms, const std::string& name = "") {
            Json s = step("wait", {{"ms", ms}});
            if (!name.empty()) s["name"] = name;
            return s;
        }
        inline Json failing(const std::string& id, int ms = 0) {
            return step("undoable", {{"id", id}, {"ms", ms}, {"fail", true}});
        }
        inline Json parallel(Json s) {
            s["parallel"] = true;
            return s;
        }
        inline Json entry(const Workflow::WorkflowResult& r, const std::string& path) {
            for (const auto& s : r.step_results) {
                if (s.path == path) return s.to_json();
            }
            std::cerr << "  no result entry at path " << path << "\n";
            return nullptr;
        }
        inline bool has_entry(const Workflow::WorkflowResult& r, const std::string& path) {
            return std::any_of(r.step_results.begin(), r.step_results.end(),
                               [&](const auto& s) { return s.path == path; });
        }
        inline bool ran(const Fixture& fx, const std::string& id) {
            return std::find(fx.value->order.begin(), fx.value->order.end(), id) != fx.value->order.end();
        }

        /// Runs @p body on a thread; a run that does not finish in @p limit
        /// is a hang: report and exit (a deadlocked engine cannot be joined).
        template <typename F>
        auto within(std::chrono::milliseconds limit, const char* what, F body) {
            auto promise = std::make_shared<std::promise<decltype(body())>>();
            auto future = promise->get_future();
            std::thread([promise, body]() mutable {
                try {
                    promise->set_value(body());
                } catch (...) {
                    promise->set_exception(std::current_exception());
                }
            }).detach();
            if (future.wait_for(limit) != std::future_status::ready) {
                std::cerr << "[FAIL] " << what << " did not finish in " << limit.count() << " ms (hang)\n";
                std::_Exit(1);
            }
            return future.get();
        }

    } // namespace try_tests

    inline void test_try_parsing() {
        using namespace try_tests;
        const auto wf = [](Json item) { return Json{{"steps", Json::array({std::move(item)})}}; };
        const Json body = Json::array({val("a")});
        ORCHA_ASSERT_EQ(parse_error(wf({{"try", body}, {"catch", Json::array()}, {"finally", Json::array()},
                                        {"finally_timeout_ms", 500}, {"timeout_ms", 1000}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(wf({{"try", body}, {"catch", {{"on", Json::array({"timeout", "command"})},
                                                                   {"steps", Json::array()}}}})),
                        std::string("<accepted>"));
        const auto def = Workflow::WorkflowDefinition::from_json(wf({{"try", body}, {"catch", {{"on", Json::array({"timeout"})}, {"steps", Json::array()}}}}));
        ORCHA_ASSERT(def.steps[0].kind == Workflow::ActivityKind::Try);
        ORCHA_ASSERT(def.steps[0].catch_on == std::vector<Workflow::StepFailure>{Workflow::StepFailure::Timeout});
        ORCHA_ASSERT(rejected_with(wf({{"try", body}}), "needs a 'catch' or a 'finally'"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"on", Json::array({"oops"})}, {"steps", Json::array()}}}}),
                                   "failure kinds are command, validation"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"on", Json::array({"cancelled"})}, {"steps", Json::array()}}}}),
                                   "failure kinds are"));   // a cancel is never caught
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"on", Json::array({"limit", "limit"})}, {"steps", Json::array()}}}}),
                                   "lists \"limit\" twice"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"on", Json::array()}, {"steps", Json::array()}}}}),
                                   "must be a non-empty list"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"when", 1}, {"steps", Json::array()}}}}),
                                   "unknown key 'when' (allowed: on, steps)"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", {{"on", Json::array({"command"})}}}}), "needs 'steps'"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"catch", Json::array()}, {"finally_timeout_ms", 10}}),
                                   "needs a 'finally'"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"finally", Json::array()}, {"finally_timeout_ms", 300001}}),
                                   "from 1 to 300000"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"finally", Json::array()}, {"fianlly", Json::array()}}),
                                   "unknown key 'fianlly' for a try block"));
        ORCHA_ASSERT(rejected_with(wf({{"try", body}, {"finally", Json::array()}, {"parallel", true}}), "not supported yet"));
        std::cout << "[PASS] test_try_parsing\n";
    }

    inline void test_try_reference_checks() {
        using namespace try_tests;
        const auto wf = [](Json item) { return Json{{"steps", Json::array({std::move(item)})}}; };
        // catch and finally see the try body's names.
        ORCHA_ASSERT_EQ(parse_error(wf({{"try", Json::array({val("vm", 1, "vm")})},
                                        {"catch", Json::array({val("c", "{{steps.vm.output.v}} {{error.message}}")})},
                                        {"finally", Json::array({{{"if", "exists(steps.vm)"}, {"then", Json::array({val("f")})}}})}})),
                        std::string("<accepted>"));
        // Not names inside the body's own blocks.
        ORCHA_ASSERT(rejected_with(wf({{"try", Json::array({{{"sequence", Json::array({val("in", 1, "inner")})}}})},
                                       {"finally", Json::array({val("f", "{{steps.inner.output}}")})}}),
                                   "names inside other blocks are not visible"));
        // error.* only inside a catch (also not in finally, nor outside the try).
        ORCHA_ASSERT(rejected_with(wf({{"try", Json::array({val("a")})}, {"finally", Json::array({val("f", "{{error.message}}")})}}),
                                   "uses {{error.*}}, which is only available inside a catch block"));
        ORCHA_ASSERT(rejected_with(Json{{"steps", Json::array({val("x", "{{error.path}}")})}}, "only available inside a catch"));
        ORCHA_ASSERT(rejected_with(wf({{"if", "error.failure == 'timeout'"}, {"then", Json::array()}}),
                                   "reads error.* in its expression"));
        ORCHA_ASSERT_EQ(parse_error(wf({{"try", Json::array({val("a")})},
                                        {"catch", Json::array({{{"if", "error.failure == 'timeout'"},
                                                                {"then", Json::array({val("t", "{{error.path}}")})}}})}})),
                        std::string("<accepted>"));
        // Messages name the catch's JSON location in both forms.
        ORCHA_ASSERT(rejected_with(wf({{"try", Json::array()}, {"catch", {{"steps", Json::array({val("c", "{{steps.zz.output}}")})}}}}),
                                   "Activity 0.catch.0 (steps[0].catch.steps[0])"));
        ORCHA_ASSERT(rejected_with(wf({{"try", Json::array()}, {"catch", Json::array({val("c", "{{steps.zz.output}}")})}}),
                                   "Activity 0.catch.0 (steps[0].catch[0])"));
        std::cout << "[PASS] test_try_reference_checks\n";
    }

    inline void test_try_catch_and_finally() {
        using namespace try_tests;
        Fixture fx;
        auto engine = fx.engine();
        // Caught: the block succeeds with the catch's output; error.* describe the failure.
        {
            const auto r = resilience::run(engine, Json{{"outputs", {{"o", "{{step1.output.v}}"}}}, {"steps", Json::array({
                {{"try", Json::array({val("a", 1, "a"), {{"fail", "boom {{steps.a.output.v}}"}}, val("never")})},
                 {"catch", Json::array({val("c", "{{error.message}}|{{error.failure}}|{{error.path}}")})},
                 {"finally", Json::array({val("f")})}},
                val("after")})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(paths(r), (std::vector<std::string>{"0", "0.try.0", "0.try.1", "0.try.2", "0.catch.0",
                                                                "0.finally.0", "1"}));
            ORCHA_ASSERT_EQ(entry(r, "0").at("caught"), Json(true));
            ORCHA_ASSERT_EQ(entry(r, "0.try.1").at("success"), Json(false));      // recorded, not the run's error
            ORCHA_ASSERT_EQ(entry(r, "0.try.2").at("error_message"), Json("Not run: activity 0.try.1 failed"));
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"), Json("boom 1|command|0.try.1"));
            ORCHA_ASSERT_EQ(r.outputs.at("o"), Json("boom 1|command|0.try.1"));   // the block's output: the catch's
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"a", "c", "f", "after"}));
        }
        // No catch: not caught; finally runs; the run fails with the body's error.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({{{"fail", "bad"}}})}, {"finally", Json::array({val("f")})}}, val("after")})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("bad"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
            ORCHA_ASSERT_EQ(entry(r, "1").at("error_message"), Json("Not run: activity 0.try.0 failed"));
        }
        // catch {on: [timeout]} does not take a command failure.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({failing("X")})},
                 {"catch", {{"on", Json::array({"timeout"})}, {"steps", Json::array({val("c")})}}},
                 {"finally", Json::array({val("f")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
            ORCHA_ASSERT_FALSE(has_entry(r, "0.catch.0"));
        }
        // A failing catch fails the block with its failure; finally still runs.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({{{"fail", "first"}}})}, {"catch", Json::array({{{"fail", "rethrown: {{error.message}}"}}})},
                 {"finally", Json::array({val("f")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("rethrown: first"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
        }
        // A failing finally fails the block; after an earlier failure it says so.
        {
            const auto ok_then_bad = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({val("t")})}, {"finally", Json::array({{{"fail", "cleanup failed"}}})}}})}});
            ORCHA_ASSERT_FALSE(ok_then_bad.success);
            ORCHA_ASSERT_EQ(ok_then_bad.error_message, std::string("cleanup failed"));
            const auto bad_then_bad = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({{{"fail", "first"}}})}, {"finally", Json::array({{{"fail", "cleanup failed"}}})}}})}});
            ORCHA_ASSERT_EQ(bad_then_bad.error_message, std::string("cleanup failed (after: first)"));
        }
        // finally reads the try body's names; one that failed needs exists().
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({val("vm", 7, "vm"), failing("boom"), val("late", 1, "late")})},
                 {"catch", Json::array({val("c", "{{steps.vm.output.v}}")})},
                 {"finally", Json::array({
                     {{"if", "exists(steps.late)"}, {"then", Json::array({val("guarded")})}},
                     val("unguarded", "{{steps.late.output.v}}")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"), Json("7"));
            ORCHA_ASSERT_EQ(entry(r, "0.finally.0").at("branch"), Json(nullptr));   // late did not run
            ORCHA_ASSERT_FALSE(ran(fx, "guarded"));
            ORCHA_ASSERT_FALSE(ran(fx, "unguarded"));
            const auto unguarded = entry(r, "0.finally.1");
            ORCHA_ASSERT(unguarded.at("error_message").get<std::string>().find("refers to step 'late', which did not run") != std::string::npos);
            ORCHA_ASSERT(r.error_message.find("refers to step 'late'") != std::string::npos);
        }
        std::cout << "[PASS] test_try_catch_and_finally\n";
    }

    inline void test_block_timeouts() {
        using namespace try_tests;
        Fixture fx;
        auto engine = fx.engine();
        // A block's own deadline: it fails Timeout as its own; an outer try catches it.
        {
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({{{"name", "grp"}, {"timeout_ms", 100}, {"sequence", Json::array({wait_step(3000)})}}})},
                 {"catch", Json::array({val("c", "{{error.failure}}: {{error.message}}")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT(std::chrono::steady_clock::now() - t0 < 2s);
            ORCHA_ASSERT_EQ(entry(r, "0.try.0").at("error_message"), Json("Block 'grp' timed out after 100 ms"));
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"), Json("timeout: Block 'grp' timed out after 100 ms"));
        }
        // A try inside the block cannot catch the block's own deadline.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"timeout_ms", 100}, {"sequence", Json::array({
                    {{"try", Json::array({wait_step(3000)})}, {"catch", Json::array({val("inner")})}}})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("Step 1 timed out after 100 ms"));
            ORCHA_ASSERT_FALSE(ran(fx, "inner"));
        }
        // The run's deadline is never caught; finally still runs (detached).
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"timeout_ms", 150}, {"steps", Json::array({
                {{"try", Json::array({wait_step(3000)})}, {"catch", Json::array({val("c")})},
                 {"finally", Json::array({val("f")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("Workflow timed out after 150 ms"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
        }
        // A step's own timeout inside try is caught (error.failure = timeout).
        {
            Json slow = wait_step(3000);
            slow["timeout_ms"] = 50;
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({slow})}, {"catch", Json::array({val("c", "{{error.failure}}")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"), Json("timeout"));
        }
        std::cout << "[PASS] test_block_timeouts\n";
    }

    inline void test_try_scopes_and_stops() {
        using namespace try_tests;
        Fixture fx;
        auto engine = fx.engine();
        // A sibling's failure stops the try from outside: nothing is caught,
        // catch does not run, finally runs detached.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                parallel(failing("S", 30)),
                {{"try", Json::array({wait_step(3000)})}, {"catch", Json::array({val("c")})},
                 {"finally", Json::array({val("f")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
            ORCHA_ASSERT_EQ(entry(r, "1.try.0").at("error_message"), Json("Cancelled: step 1 failed (stopped)"));
        }
        // Regression (2a): a block whose list is cancelled by a sibling's
        // failure reports the cancel (it used to take results_mutex twice).
        {
            const auto r = within(10000ms, "block cancelled by a sibling", [&] {
                return resilience::run(engine, Json{{"steps", Json::array({
                    parallel(failing("S", 30)), {{"sequence", Json::array({wait_step(3000)})}}})}});
            });
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(entry(r, "1").at("error_message"), Json("Cancelled: step 1 failed"));
        }
        // A caught failure stops only the try body: its parallel sibling is
        // cancelled, the run goes on.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({parallel(wait_step(3000)), failing("X", 20)})}, {"catch", Json::array({val("c")})}},
                val("after")})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.try.0").at("error_message"), Json("Cancelled: activity 0.try.1 failed (stopped)"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"c", "after"}));
        }
        // A user cancel: not caught; finally runs; the run is cancelled.
        {
            fx.value->order.clear();
            std::stop_source user_cancel;
            auto running = std::async(std::launch::async, [&] {
                Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
                return resilience::run(engine, Json{{"steps", Json::array({
                    {{"try", Json::array({wait_step(5000)})}, {"catch", Json::array({val("c")})},
                     {"finally", Json::array({val("f")})}}})}});
            });
            std::this_thread::sleep_for(80ms);
            user_cancel.request_stop();
            const auto r = running.get();
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT(r.cancelled);
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
        }
        // The cleanup window bounds a finally after a stop.
        {
            Workflow::EngineOptions options;
            options.cleanup_timeout = 100ms;
            auto short_cleanup = fx.engine(options);
            std::stop_source user_cancel;
            const auto t0 = std::chrono::steady_clock::now();
            auto running = std::async(std::launch::async, [&] {
                Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
                return resilience::run(short_cleanup, Json{{"steps", Json::array({
                    {{"try", Json::array({wait_step(5000)})}, {"finally", Json::array({wait_step(5000)})}}})}});
            });
            std::this_thread::sleep_for(50ms);
            user_cancel.request_stop();
            const auto r = running.get();
            ORCHA_ASSERT(std::chrono::steady_clock::now() - t0 < 2s);
            ORCHA_ASSERT(entry(r, "0.finally.0").at("error_message").get<std::string>().find("cleanup window") != std::string::npos);
        }
        // Shutdown: no finally (as no rollback).
        {
            fx.value->order.clear();
            std::stop_source shutdown;
            Workflow::EngineOptions options;
            options.cancel = shutdown.get_token();
            auto stopping = fx.engine(options);
            auto running = std::async(std::launch::async, [&] {
                return resilience::run(stopping, Json{{"steps", Json::array({
                    {{"try", Json::array({wait_step(5000)})}, {"finally", Json::array({val("f")})}}})}});
            });
            std::this_thread::sleep_for(50ms);
            shutdown.request_stop();
            const auto r = running.get();
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_FALSE(ran(fx, "f"));
            ORCHA_ASSERT_FALSE(has_entry(r, "0.finally.0"));
        }
        std::cout << "[PASS] test_try_scopes_and_stops\n";
    }

    inline void test_try_rollback_and_keys() {
        using namespace try_tests;
        Fixture fx;
        Workflow::EngineOptions options;
        options.idempotency_secret = std::string(64, 'b');
        auto engine = fx.engine(options);
        // Rollback skips catch/finally steps and undoes the rest, the try body included.
        {
            const auto r = resilience::run(engine, Json{{"rollback", "reverse"}, {"steps", Json::array({
                {{"try", Json::array({step("undoable", {{"id", "A"}}), failing("X")})},
                 {"catch", Json::array({step("undoable", {{"id", "C"}})})},
                 {"finally", Json::array({step("undoable", {{"id", "F"}})})}},
                failing("D")})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.log->get(), (std::vector<std::string>{"A"}));
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("rollback").at("status"), Json("skipped"));
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("rollback").at("message"), Json("in catch/finally"));
            ORCHA_ASSERT_EQ(entry(r, "0.finally.0").at("rollback").at("status"), Json("skipped"));
            ORCHA_ASSERT_EQ(entry(r, "0.try.0").at("rollback").at("status"), Json("rolled_back"));
        }
        // Keys of catch steps use their path.
        {
            Workflow::ExecutionContext::RunIdScope run_id("run-try");
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"try", Json::array({{{"fail", "x"}}})}, {"catch", Json::array({val("in_catch")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.value->keys.at("in_catch"),
                            Workflow::idempotency_key(options.idempotency_secret, "run-try", "0.catch.0", "value", "execute"));
        }
        std::cout << "[PASS] test_try_rollback_and_keys\n";
    }

    // Review findings: a finally is stopped only by shutdown, does not run
    // under its try's own timeout_ms, and the run-wide cleanup window opens
    // only when the run is stopping.
    inline void test_finally_scope_and_window() {
        using namespace try_tests;
        Fixture fx;
        // An inner failure that an outer try catches does not open the run's
        // cleanup window: a later finally still runs under normal deadlines.
        {
            Workflow::EngineOptions options;
            options.cleanup_timeout = 100ms;
            auto engine = fx.engine(options);
            const auto outer = [](const std::string& f) {
                return Json{{"try", Json::array({{{"try", Json::array({{{"fail", "x"}}})},
                                                  {"finally", Json::array({val(f)})}}})},
                            {"catch", Json::array()}};
            };
            const auto r = resilience::run(engine, Json{{"steps", Json::array({outer("f1"), wait_step(300), outer("f2")})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT(ran(fx, "f1"));
            ORCHA_ASSERT(ran(fx, "f2"));
        }
        auto engine = fx.engine();
        // A try's own timeout_ms is not caught by its own catch; finally
        // still runs, and not under that expired deadline.
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"name", "t"}, {"timeout_ms", 100}, {"try", Json::array({wait_step(3000)})},
                 {"catch", Json::array({val("c")})}, {"finally", Json::array({val("f")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("Block 't' timed out after 100 ms"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"f"}));
            const auto empty_catch = resilience::run(engine, Json{{"steps", Json::array({
                {{"timeout_ms", 100}, {"try", Json::array({wait_step(3000)})}, {"catch", Json::array()}}})}});
            ORCHA_ASSERT_FALSE(empty_catch.success);   // not swallowed
            const auto slow_finally = resilience::run(engine, Json{{"steps", Json::array({
                {{"timeout_ms", 200}, {"try", Json::array({wait_step(150)})}, {"finally", Json::array({wait_step(100)})}}})}});
            ORCHA_ASSERT(slow_finally.success);
        }
        // A stop that arrives while finally runs does not cancel it.
        {
            fx.value->order.clear();
            std::stop_source user_cancel;
            auto running = std::async(std::launch::async, [&] {
                Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
                return resilience::run(engine, Json{{"steps", Json::array({
                    {{"try", Json::array({val("t")})}, {"finally", Json::array({wait_step(300), val("f2")})}}})}});
            });
            std::this_thread::sleep_for(80ms);
            user_cancel.request_stop();
            const auto r = running.get();
            // Nothing was left to cancel: the try body had finished and its
            // finally is not cancellable, so the run completes.
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.finally.0").at("success"), Json(true));
            ORCHA_ASSERT(ran(fx, "f2"));
        }
        {
            fx.value->order.clear();
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                parallel(failing("S", 100)),
                {{"try", Json::array({val("t")})}, {"finally", Json::array({wait_step(300), val("f2")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT(ran(fx, "f2"));
        }
        std::cout << "[PASS] test_finally_scope_and_window\n";
    }

    inline void run_try_tests() {
        std::cout << "\n-- Composite activities: try / catch / finally, scopes, block timeouts (Phase 2b) --\n";
        test_try_parsing();
        test_try_reference_checks();
        test_try_catch_and_finally();
        test_block_timeouts();
        test_try_scopes_and_stops();
        test_try_rollback_and_keys();
        test_finally_scope_and_window();
    }

} // namespace Orcha::Tests
