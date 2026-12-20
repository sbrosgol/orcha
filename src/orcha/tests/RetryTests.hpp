#pragma once

/**
 * @file RetryTests.hpp
 * @brief Step "retry": parsing, which failures are retried, backoff,
 *        deadlines, cancellation, breakers, parallel slots and rollback.
 */

#include "Assertions.hpp"
#include "ResilienceTests.hpp"
#include "../workflow/WorkflowEngine.hpp"
#include "../core/CircuitBreaker.hpp"
#include "../jobs/RunJobCommand.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace retrying {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;

        /// Fails its first params.fail_times calls (in-band, or by sleeping
        /// params.slow_ms past a step deadline when params.slow), then
        /// succeeds with {"call": n}. params.final: fail with retryable:false.
        class CountdownCommand : public Core::ICommand {
        public:
            std::atomic<int> calls{0};
            std::mutex mutex;
            std::vector<int> rolled_back;   // the "call" each rollback received
            [[nodiscard]] std::string name() const override { return "countdown"; }
            Json execute(const Json& params) override { return execute_with_control(params, {}); }
            Json execute_with_control(const Json& params, const Core::ExecutionControl& control) override {
                const int n = ++calls;
                if (n <= params.value("fail_times", 0)) {
                    if (params.value("slow", false)) {
                        const auto until = Clock::now() + std::chrono::milliseconds(params.value("slow_ms", 500));
                        while (Clock::now() < until && !control.should_stop()) std::this_thread::sleep_for(2ms);
                        return Json{{"success", false}, {"error", "slow"}};
                    }
                    Json out{{"success", false}, {"error", "failure " + std::to_string(n)}};
                    if (params.value("final", false)) out["retryable"] = false;
                    return out;
                }
                return Json{{"call", n}};
            }
            void rollback(const Json&) override {
                std::lock_guard lock(mutex);
                rolled_back.push_back(calls.load());
            }
            [[nodiscard]] Core::CommandMetadata metadata() const override {
                Core::CommandMetadata m;
                m.name = name();
                m.supports_rollback = true;
                return m;
            }
        };

        struct Fixture : resilience::Fixture {
            std::shared_ptr<CountdownCommand> countdown = std::make_shared<CountdownCommand>();
            Fixture() { (void)registry->register_command(countdown); }
        };

        inline Json retry_step(Json params, Json retry) {
            Json s = resilience::step("countdown", std::move(params));
            s["retry"] = std::move(retry);
            return s;
        }

        inline Json fast(int max_attempts) {
            return Json{{"max_attempts", max_attempts}, {"initial_delay_ms", 1}, {"jitter", "none"}};
        }

        inline std::string parse_error(const Json& retry) {
            try {
                (void)Workflow::WorkflowDefinition::from_json(
                    Json{{"steps", Json::array({retry_step(Json::object(), retry)})}});
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            }
            return "<accepted>";
        }
    } // namespace retrying

    inline void test_retry_parsing() {
        using retrying::parse_error;
        const auto eq = [](const std::string& got, const std::string& want) { ORCHA_ASSERT_EQ(got, want); };
        eq(parse_error(3), "'steps[0].retry' must be an object");
        eq(parse_error({{"max_attempts", 0}}), "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error({{"max_attempts", 11}}), "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error({{"max_attempts", 2.5}}), "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error({{"initial_delay_ms", -1}}), "'steps[0].retry.initial_delay_ms' must be an integer from 0 to 300000");
        eq(parse_error({{"max_delay_ms", 300001}}), "'steps[0].retry.max_delay_ms' must be an integer from 0 to 300000");
        eq(parse_error({{"initial_delay_ms", 500}, {"max_delay_ms", 100}}),
           "'steps[0].retry.max_delay_ms' must be at least initial_delay_ms");
        eq(parse_error({{"multiplier", 0.5}}), "'steps[0].retry.multiplier' must be a number from 1 to 10");
        eq(parse_error({{"jitter", "half"}}), "'steps[0].retry.jitter' must be \"full\" or \"none\"");
        eq(parse_error({{"retry_on", Json::array()}}),
           "'steps[0].retry.retry_on' must be a non-empty array of \"error\" and \"timeout\"");
        eq(parse_error({{"retry_on", {"error", "error"}}}),
           "'steps[0].retry.retry_on' must be a non-empty array of \"error\" and \"timeout\"");
        eq(parse_error({{"max_attemps", 3}}),
           "'steps[0].retry' has unknown key 'max_attemps'; expected max_attempts, initial_delay_ms, "
           "multiplier, max_delay_ms, jitter, retry_on");
        // As parsed from request text (non-negative numbers are unsigned there).
        eq(parse_error(Json::parse(R"({"max_attempts": 0})")), "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error(Json::parse(R"({"max_attempts": 99})")), "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error(Json::parse(R"({"initial_delay_ms": 500, "max_delay_ms": 100})")),
           "'steps[0].retry.max_delay_ms' must be at least initial_delay_ms");

        eq(parse_error({{"multiplier", std::numeric_limits<double>::quiet_NaN()}}),
           "'steps[0].retry.multiplier' must be a number from 1 to 10");
        eq(parse_error({{"multiplier", true}}), "'steps[0].retry.multiplier' must be a number from 1 to 10");
        eq(parse_error(Json::parse(R"({"max_attempts": 18446744073709551615})")),
           "'steps[0].retry.max_attempts' must be an integer from 1 to 10");
        eq(parse_error({{"multiplier", 2}}), "<accepted>");
        {
            // max_delay_ms defaults to at least initial_delay_ms.
            const auto big = Workflow::WorkflowDefinition::from_json(Json{{"steps", Json::array({
                retrying::retry_step(Json::object(), {{"initial_delay_ms", 60000}})})}});
            ORCHA_ASSERT_EQ(big.steps[0].retry->max_delay_ms, static_cast<std::int64_t>(60000));
        }

        const auto def = Workflow::WorkflowDefinition::from_json(
            Json{{"steps", Json::array({retrying::retry_step(Json::object(), Json::object()),
                                        resilience::step("plain")})}});
        ORCHA_ASSERT(def.steps[0].retry.has_value());
        ORCHA_ASSERT_EQ(def.steps[0].retry->max_attempts, 3);
        ORCHA_ASSERT_EQ(def.steps[0].retry->base_delay_ms(1), static_cast<std::int64_t>(1000));
        ORCHA_ASSERT_EQ(def.steps[0].retry->base_delay_ms(2), static_cast<std::int64_t>(2000));
        ORCHA_ASSERT_EQ(def.steps[0].retry->base_delay_ms(9), static_cast<std::int64_t>(30000));   // capped
        ORCHA_ASSERT_FALSE(def.steps[1].retry.has_value());
        std::cout << "[PASS] test_retry_parsing\n";
    }

    inline void test_retry_until_success_and_until_exhausted() {
        using namespace retrying;
        {
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({retry_step({{"fail_times", 2}}, fast(3))})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 3);
            const auto& s = r.step_results[0];
            ORCHA_ASSERT_EQ(s.attempts, 3);
            ORCHA_ASSERT_EQ(s.failed_attempts.size(), static_cast<size_t>(2));
            ORCHA_ASSERT_EQ(s.failed_attempts[1].error, std::string("failure 2"));
            ORCHA_ASSERT_EQ(s.failed_attempts[0].failure, std::string("error"));
            ORCHA_ASSERT_EQ(s.output["call"].get<int>(), 3);
            ORCHA_ASSERT_EQ(s.to_json()["attempts"].get<int>(), 3);
        }
        {
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({
                retry_step({{"fail_times", 5}}, fast(3)), resilience::step("plain")})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 3);
            ORCHA_ASSERT_EQ(r.step_results[0].error_message, std::string("failure 3 (after 3 attempts)"));
            ORCHA_ASSERT_EQ(r.error_message, std::string("failure 3 (after 3 attempts)"));
            ORCHA_ASSERT(r.step_results[1].skipped);
            ORCHA_ASSERT_FALSE(r.cancelled);
        }
        {
            // Without a policy nothing changes: one call, no attempt fields.
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({
                resilience::step("countdown", {{"fail_times", 1}})})}});
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
            ORCHA_ASSERT_EQ(r.step_results[0].error_message, std::string("failure 1"));
            ORCHA_ASSERT_FALSE(r.step_results[0].to_json().contains("attempts"));
        }
        std::cout << "[PASS] test_retry_until_success_and_until_exhausted\n";
    }

    inline void test_retry_only_own_failures() {
        using namespace retrying;
        {
            // The step's own timeout is retried...
            Fixture fx;
            Json s = retry_step({{"fail_times", 1}, {"slow", true}, {"slow_ms", 2000}}, fast(2));
            s["timeout_ms"] = 50;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({s})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(r.step_results[0].failed_attempts.at(0).failure, std::string("timeout"));
        }
        {
            // ...unless retry_on leaves it out.
            Fixture fx;
            Json policy = fast(3);
            policy["retry_on"] = {"error"};
            Json s = retry_step({{"fail_times", 1}, {"slow", true}, {"slow_ms", 2000}}, policy);
            s["timeout_ms"] = 50;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({s})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
        }
        {
            // The run's deadline is never retried.
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"timeout_ms", 60}, {"steps", Json::array({
                retry_step({{"fail_times", 1}, {"slow", true}, {"slow_ms", 2000}}, fast(3))})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
            ORCHA_ASSERT(r.step_results[0].error_message.rfind("Workflow timed out", 0) == 0);
        }
        {
            // A plugin can say a failure is final.
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({
                retry_step({{"fail_times", 2}, {"final", true}}, fast(3))})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
            ORCHA_ASSERT_EQ(r.step_results[0].attempts, 1);
        }
        {
            // An output over the step limit (Limit) is not retried.
            Fixture fx;
            Workflow::EngineOptions options;
            options.max_step_output_bytes = 5;
            auto r = resilience::run(fx.engine(options), Json{{"steps", Json::array({
                retry_step(Json::object(), fast(3))})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
        }
        std::cout << "[PASS] test_retry_only_own_failures\n";
    }

    inline void test_retry_backoff_deadline_and_cancel() {
        using namespace retrying;
        {
            // A backoff that would outlast the run's deadline gives up at once.
            Fixture fx;
            const auto start = Clock::now();
            auto r = resilience::run(fx.engine(), Json{{"timeout_ms", 2000}, {"steps", Json::array({
                retry_step({{"fail_times", 3}}, {{"max_attempts", 3}, {"initial_delay_ms", 5000}, {"jitter", "none"}})})}});
            ORCHA_ASSERT(Clock::now() - start < 1000ms);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
            ORCHA_ASSERT_EQ(r.step_results[0].error_message,
                            std::string("failure 1 (no retry: the workflow deadline would pass during backoff)"));
        }
        {
            // A user cancel during a long backoff ends it promptly, as a cancel.
            Fixture fx;
            std::stop_source user;
            auto engine = fx.engine();
            const auto def = Workflow::WorkflowDefinition::from_json(Json{{"rollback", "reverse"}, {"steps", Json::array({
                resilience::step("undoable", {{"id", "A"}}),
                retry_step({{"fail_times", 3}}, {{"max_attempts", 3}, {"initial_delay_ms", 10000}, {"jitter", "none"}})})}});
            auto running = std::async(std::launch::async, [&] {
                Workflow::ExecutionContext::Scope scope({{}, user.get_token()});
                return engine.execute(def);
            });
            while (fx.countdown->calls.load() < 1) std::this_thread::sleep_for(1ms);
            std::this_thread::sleep_for(20ms);
            const auto cancelled_at = Clock::now();
            user.request_stop();
            const auto r = running.get();
            ORCHA_ASSERT(Clock::now() - cancelled_at < 500ms);
            ORCHA_ASSERT(r.cancelled);
            ORCHA_ASSERT_EQ(r.step_results[1].error_message,
                            std::string("Cancelled: retry backoff after attempt 1 failed: failure 1"));
            ORCHA_ASSERT_EQ(r.step_results[1].attempts, 1);
            ORCHA_ASSERT(r.step_results[1].failed_attempts.empty());   // every attempt but the last
            ORCHA_ASSERT_EQ(fx.log->get().size(), static_cast<size_t>(1));   // user cancel rolls back
        }
        std::cout << "[PASS] test_retry_backoff_deadline_and_cancel\n";
    }

    inline void test_retry_breaker_slots_and_rollback() {
        using namespace retrying;
        {
            // Each attempt is a breaker call; the circuit opening stops the retries.
            Fixture fx;
            Workflow::EngineOptions options;
            options.circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
            options.circuit_breaker_config.failure_threshold = 2;
            auto r = resilience::run(fx.engine(options), Json{{"circuit_breaker", true}, {"steps", Json::array({
                retry_step({{"fail_times", 9}}, fast(5))})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 2);
            // The circuit is open for longer than the backoff: no wait, no retry.
            ORCHA_ASSERT_EQ(r.step_results[0].attempts, 2);
            ORCHA_ASSERT_EQ(r.step_results[0].error_message,
                            std::string("failure 2 (no retry: the circuit breaker for 'countdown' is open) (after 2 attempts)"));
            ORCHA_ASSERT_EQ(r.step_results[0].failed_attempts.size(), static_cast<size_t>(1));
            ORCHA_ASSERT_EQ(options.circuit_breakers->get_or_create("countdown").stats().failed_calls,
                            static_cast<size_t>(2));
        }
        {
            // A retrying parallel step keeps its slot; a dependent sees the final output.
            Fixture fx;
            Workflow::EngineOptions options;
            options.max_parallel_steps = 1;
            Json retried = retry_step({{"fail_times", 2}}, {{"max_attempts", 3}, {"initial_delay_ms", 40}, {"jitter", "none"}});
            retried["parallel"] = true;
            Json sibling = resilience::step("flaky", {{"n", 1}});
            sibling["parallel"] = true;
            auto r = resilience::run(fx.engine(options), Json{{"steps", Json::array({
                retried, sibling, resilience::step("plain", {{"saw", "{{step1.output.call}}"}})})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 3);
            ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 1);
        }
        {
            // Only the successful attempt is rolled back, once.
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"rollback", "reverse"}, {"steps", Json::array({
                retry_step({{"fail_times", 1}}, fast(3)), resilience::step("undoable", {{"fail", true}})})}});
            ORCHA_ASSERT_FALSE(r.success);
            std::lock_guard lock(fx.countdown->mutex);
            ORCHA_ASSERT_EQ(fx.countdown->rolled_back.size(), static_cast<size_t>(1));
        }
        {
            // Full jitter stays within [0, delay].
            Fixture fx;
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({
                retry_step({{"fail_times", 4}}, {{"max_attempts", 5}, {"initial_delay_ms", 20}, {"multiplier", 1}}) })}});
            ORCHA_ASSERT(r.success);
            for (const auto& a : r.step_results[0].failed_attempts) {
                ORCHA_ASSERT(a.delay_ms >= 0 && a.delay_ms <= 20);
            }
        }
        std::cout << "[PASS] test_retry_breaker_slots_and_rollback\n";
    }

    inline void test_retry_review_regressions() {
        using namespace retrying;
        {
            // "retryable": false still holds when the limit drops the output.
            Fixture fx;
            Workflow::EngineOptions options;
            options.max_step_output_bytes = 20;
            auto r = resilience::run(fx.engine(options), Json{{"steps", Json::array({
                retry_step({{"fail_times", 3}, {"final", true}}, fast(3))})}});
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 1);
            ORCHA_ASSERT(r.step_results[0].error_message.find("output dropped") != std::string::npos);
        }
        {
            // A step that gives up ("no retry") keeps its output counted: a
            // parallel sibling's output that would pass the run's limit fails.
            Fixture fx;
            Workflow::EngineOptions options;
            options.max_run_output_bytes = 70;
            Json giving_up = retry_step({{"fail_times", 3}},
                {{"max_attempts", 3}, {"initial_delay_ms", 5000}, {"jitter", "none"}});
            giving_up["parallel"] = true;
            Json sibling = resilience::step("undoable", {{"id", std::string(40, 'x')}, {"ms", 100}});
            auto r = resilience::run(fx.engine(options), Json{{"timeout_ms", 2000}, {"steps", Json::array({giving_up, sibling})}});
            ORCHA_ASSERT(r.step_results[0].error_message.find("(no retry: the workflow deadline") != std::string::npos);
            ORCHA_ASSERT(r.step_results[1].output.is_null());   // over the run's limit: dropped
        }
        {
            // A sibling's failure during the backoff cancels the retrying step.
            Fixture fx;
            Json retried = retry_step({{"fail_times", 3}}, {{"max_attempts", 3}, {"initial_delay_ms", 10000}, {"jitter", "none"}});
            retried["parallel"] = true;
            const auto start = Clock::now();
            auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({
                retried, resilience::step("undoable", {{"ms", 100}, {"fail", true}})})}});
            ORCHA_ASSERT(Clock::now() - start < 2000ms);
            ORCHA_ASSERT_FALSE(r.cancelled);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(r.step_results[0].error_message,
                            std::string("Cancelled: step 2 failed (retry backoff after attempt 1 failed: failure 1)"));
        }
        {
            // run_job errors that no attempt can change are final.
            Jobs::RunJobCommand cmd({});
            const auto out = cmd.execute(Json::object());
            ORCHA_ASSERT_EQ(out.value("retryable", true), false);
        }
        {
            // attempts counts commands that ran: an open circuit at the first
            // attempt runs none, so the step reports no attempts.
            Fixture fx;
            Workflow::EngineOptions options;
            options.circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
            options.circuit_breaker_config.failure_threshold = 1;
            auto& breaker = options.circuit_breakers->get_or_create("countdown", options.circuit_breaker_config);
            ORCHA_ASSERT(breaker.allow_request());
            breaker.record_failure();   // open for 30 s
            auto r = resilience::run(fx.engine(options), Json{{"circuit_breaker", true}, {"steps", Json::array({
                retry_step(Json::object(), fast(3))})}});
            ORCHA_ASSERT_EQ(fx.countdown->calls.load(), 0);
            ORCHA_ASSERT_EQ(r.step_results[0].attempts, 0);
            ORCHA_ASSERT_FALSE(r.step_results[0].to_json().contains("attempts"));
        }
        std::cout << "[PASS] test_retry_review_regressions\n";
    }

    inline void run_retry_tests() {
        std::cout << "\n-- Step retry --\n";
        test_retry_parsing();
        test_retry_until_success_and_until_exhausted();
        test_retry_only_own_failures();
        test_retry_backoff_deadline_and_cancel();
        test_retry_breaker_slots_and_rollback();
        test_retry_review_regressions();
    }

} // namespace Orcha::Tests
