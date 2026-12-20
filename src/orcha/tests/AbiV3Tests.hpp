#pragma once

/**
 * @file AbiV3Tests.hpp
 * @brief Plugin ABI 3: the attempt number and idempotency key in
 *        ExecutionControl, whether a command saw the stop, and
 *        rollback_with_control.
 */

#include "Assertions.hpp"
#include "ResilienceTests.hpp"
#include "../workflow/WorkflowEngine.hpp"
#include "../workflow/ExecutionContext.hpp"
#include "../core/CircuitBreaker.hpp"
#include "../workflow/IdempotencyKey.hpp"
#include <filesystem>
#include <set>
#if !defined(_WIN32)
#include "../commands/Process.hpp"
#endif

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Orcha::Tests {

    namespace abiv3 {
        using namespace std::chrono_literals;

        /// Records each call's attempt and key; fails the first params.fail_times
        /// calls; rollback records the output and key it was given.
        class RecorderCommand : public Core::ICommand {
        public:
            std::mutex mutex;
            std::vector<std::pair<int, std::string>> calls;
            std::vector<Json> rollback_outputs;
            std::vector<std::string> rollback_keys;
            bool rollback_had_host = false;
            std::size_t last_output_limit = 0;
            [[nodiscard]] std::string name() const override { return "recorder"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json& params, const Core::ExecutionControl& control) override {
                std::lock_guard lock(mutex);
                calls.emplace_back(control.attempt(), control.idempotency_key());
                last_output_limit = control.max_output_bytes();
                if (static_cast<int>(calls.size()) <= params.value("fail_times", 0)) {
                    return Json{{"success", false}, {"error", "not yet"}};
                }
                return Json{{"created", "res-" + std::to_string(calls.size())}};
            }
            void rollback_with_control(const Json&, const Json& output, const Core::ExecutionControl& control) override {
                std::lock_guard lock(mutex);
                rollback_outputs.push_back(output);
                rollback_keys.push_back(control.idempotency_key());
                rollback_had_host = control.host() != nullptr;
            }
            [[nodiscard]] Core::CommandMetadata metadata() const override {
                Core::CommandMetadata m;
                m.name = name();
                m.supports_rollback = true;
                return m;
            }
        };

        /// Says it started, then fails after params.ms without ever looking
        /// at its control.
        class LateFailCommand : public Core::ICommand {
        public:
            std::atomic<bool> started{false};
            [[nodiscard]] std::string name() const override { return "late_fail"; }
            Json execute(const Json& params) override {
                started = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(params.value("ms", 80)));
                return Json{{"success", false}, {"error", "late boom"}};
            }
        };

        /// Waits until late_fail has started (so it is not skipped), then fails.
        class FailAfterStartCommand : public Core::ICommand {
        public:
            explicit FailAfterStartCommand(std::shared_ptr<LateFailCommand> late) : late_(std::move(late)) {}
            [[nodiscard]] std::string name() const override { return "fail_after_start"; }
            Json execute(const Json&) override {
                const auto give_up = std::chrono::steady_clock::now() + 10s;
                while (!late_->started && std::chrono::steady_clock::now() < give_up) {
                    std::this_thread::sleep_for(1ms);
                }
                throw std::runtime_error("step failed");
            }
        private:
            std::shared_ptr<LateFailCommand> late_;
        };

        /// Fails as a plugin does whose output would pass the step's limit.
        class OverLimitCommand : public Core::ICommand {
        public:
            std::atomic<int> calls{0};
            [[nodiscard]] std::string name() const override { return "over_limit"; }
            Json execute(const Json&) override {
                ++calls;
                return Json{{"success", false}, {"error", "body too large"}, {"output_limit_exceeded", true}};
            }
        };

        struct Fixture : resilience::Fixture {
            std::shared_ptr<RecorderCommand> recorder = std::make_shared<RecorderCommand>();
            std::shared_ptr<LateFailCommand> late = std::make_shared<LateFailCommand>();
            std::shared_ptr<OverLimitCommand> over = std::make_shared<OverLimitCommand>();
            Fixture() {
                (void)registry->register_command(recorder);
                (void)registry->register_command(late);
                (void)registry->register_command(std::make_shared<FailAfterStartCommand>(late));
                (void)registry->register_command(over);
            }
        };
    } // namespace abiv3

    inline void test_execution_control_v3() {
        std::stop_source stop;
        Core::ExecutionControl control(stop.get_token(), std::nullopt, 3, "orcha:r1:step2");
        ORCHA_ASSERT_EQ(control.attempt(), 3);
        ORCHA_ASSERT_EQ(control.idempotency_key(), std::string("orcha:r1:step2"));
        ORCHA_ASSERT_FALSE(control.should_stop());
        ORCHA_ASSERT_FALSE(control.stop_may_have_been_seen());   // looked, but no stop yet
        stop.request_stop();
        ORCHA_ASSERT_FALSE(control.stop_may_have_been_seen());   // stopped, not looked at
        ORCHA_ASSERT(control.should_stop());
        ORCHA_ASSERT(control.stop_may_have_been_seen());
        const Core::ExecutionControl copy = control;
        ORCHA_ASSERT(copy.stop_may_have_been_seen());
        ORCHA_ASSERT_EQ(copy.attempt(), 3);

        // Copies share what was observed: a helper polling its own copy
        // tells the engine's control.
        Core::ExecutionControl original(stop.get_token(), std::nullopt);
        std::thread([c = original] { (void)c.stop_requested(); }).join();
        ORCHA_ASSERT(original.stop_may_have_been_seen());

        Core::ExecutionControl handed(stop.get_token(), std::nullopt);
        (void)handed.stop_token();   // given to a helper: may act on it
        ORCHA_ASSERT(handed.stop_may_have_been_seen());

        Core::ExecutionControl quiet(stop.get_token(), std::nullopt);
        ORCHA_ASSERT(quiet.unobserved_stop_token().stop_requested());
        ORCHA_ASSERT_FALSE(quiet.stop_may_have_been_seen());
        quiet.note_stop_observed();
        ORCHA_ASSERT(quiet.stop_may_have_been_seen());
        ORCHA_ASSERT_EQ(Core::ExecutionControl{}.attempt(), 1);
        std::cout << "[PASS] test_execution_control_v3\n";
    }

    inline void test_idempotency_key_derivation() {
        // Golden vector (Python: hmac sha256 over length-prefixed fields, first
        // 20 bytes, RFC 4648 base32 lower case).
        ORCHA_ASSERT_EQ(Workflow::idempotency_key("secret", "run-1", "2", "http_request", "execute"),
                        std::string("orcha-cinjgt7udcnnqmfuwds2tqydublsgetf"));
        ORCHA_ASSERT(Workflow::idempotency_key("secret", "run-1", "2", "http_request", "rollback") !=
                     Workflow::idempotency_key("secret", "run-1", "2", "http_request", "execute"));
        ORCHA_ASSERT(Workflow::idempotency_key("other", "run-1", "2", "http_request", "execute") !=
                     Workflow::idempotency_key("secret", "run-1", "2", "http_request", "execute"));
        // Fields cannot run into each other.
        ORCHA_ASSERT(Workflow::idempotency_key("s", "run-1", "23", "x", "execute") !=
                     Workflow::idempotency_key("s", "run-12", "3", "x", "execute"));
        ORCHA_ASSERT_EQ(Workflow::random_idempotency_secret().size(), static_cast<size_t>(64));

        // The server's secret is created once (0600) and then read back.
        const auto dir = std::filesystem::temp_directory_path() /
            ("orcha-idem-" + Workflow::random_idempotency_secret().substr(0, 12));
        std::filesystem::create_directories(dir);
        const auto first = Workflow::load_or_create_idempotency_secret(dir / "db.key", nullptr);
        ORCHA_ASSERT_EQ(Workflow::load_or_create_idempotency_secret(dir / "db.key", nullptr), first);
        ORCHA_ASSERT((std::filesystem::status(dir / "db.key").permissions() &
                      (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
                     std::filesystem::perms::none);
        std::filesystem::remove_all(dir);
        std::cout << "[PASS] test_idempotency_key_derivation\n";
    }

    inline void test_attempt_and_idempotency_key_reach_the_command() {
        using namespace abiv3;
        Json retried = resilience::step("recorder", {{"fail_times", 2}});
        retried["retry"] = {{"max_attempts", 3}, {"initial_delay_ms", 1}, {"jitter", "none"}};
        const Json wf{{"steps", Json::array({resilience::step("plain"), retried, resilience::step("recorder")})}};
        Workflow::EngineOptions options;
        options.idempotency_secret = "test-secret";
        const auto keys_of = [&](Fixture& fx, const std::string& run_id, Workflow::EngineOptions opts) {
            Workflow::ExecutionContext::RunIdScope run(run_id);
            auto r = resilience::run(fx.engine(std::move(opts)), wf);
            ORCHA_ASSERT(r.success);
            std::lock_guard lock(fx.recorder->mutex);
            return fx.recorder->calls;
        };
        Fixture fx;
        const auto calls = keys_of(fx, "run-42", options);
        ORCHA_ASSERT_EQ(calls.size(), static_cast<size_t>(4));
        for (int k = 0; k < 3; ++k) {
            ORCHA_ASSERT_EQ(calls[k].first, k + 1);            // attempts 1, 2, 3 ...
            ORCHA_ASSERT_EQ(calls[k].second, calls[0].second); // ... one key
        }
        ORCHA_ASSERT_EQ(calls[0].second, Workflow::idempotency_key("test-secret", "run-42", "2", "recorder", "execute"));
        ORCHA_ASSERT_EQ(calls[3].first, 1);
        ORCHA_ASSERT(calls[3].second != calls[0].second);
        ORCHA_ASSERT(calls[0].second.rfind("orcha-", 0) == 0 && calls[0].second.size() <= 64);
        ORCHA_ASSERT(calls[0].second.find("run-42") == std::string::npos);   // opaque

        // Same secret and run: same keys (a restart); another run: others.
        Fixture again;
        ORCHA_ASSERT_EQ(keys_of(again, "run-42", options)[0].second, calls[0].second);
        Fixture next;
        ORCHA_ASSERT(keys_of(next, "run-43", options)[0].second != calls[0].second);

        // Outside a stored run each run gets a fresh id, so fresh keys.
        Fixture other;
        (void)resilience::run(other.engine(), Json{{"steps", Json::array({resilience::step("recorder")})}});
        (void)resilience::run(other.engine(), Json{{"steps", Json::array({resilience::step("recorder")})}});
        std::lock_guard lock2(other.recorder->mutex);
        ORCHA_ASSERT(other.recorder->calls[0].second.rfind("orcha-", 0) == 0);
        ORCHA_ASSERT(other.recorder->calls[0].second != other.recorder->calls[1].second);
        std::cout << "[PASS] test_attempt_and_idempotency_key_reach_the_command\n";
    }

    // Commands get the engine's services (IStepHost) and can be asked for
    // optional interfaces; metadata carries the idempotency declaration.
    inline void test_extension_points() {
        using namespace abiv3;
        Fixture fx;
        struct HostProbe : Core::ICommand {
            int host_version = 0;
            bool config_empty = false;
            [[nodiscard]] std::string name() const override { return "host_probe"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json&, const Core::ExecutionControl& control) override {
                if (const auto* host = control.host()) {
                    host_version = host->version();
                    host->report_progress(Json{{"done", 1}});
                    host->heartbeat();
                    config_empty = !host->config("model") && !host->secret("api_key");
                }
                return Json::object();
            }
        };
        auto probe = std::make_shared<HostProbe>();
        (void)fx.registry->register_command(probe);
        auto r = resilience::run(fx.engine(), Json{{"steps", Json::array({resilience::step("host_probe")})}});
        ORCHA_ASSERT(r.success);
        ORCHA_ASSERT_EQ(probe->host_version, Core::IStepHost::kVersion);
        ORCHA_ASSERT(probe->config_empty);
        ORCHA_ASSERT(probe->query_extension("orcha.anything/1") == nullptr);
        ORCHA_ASSERT(Core::ExecutionControl{}.host() == nullptr);

        Core::CommandMetadata meta;
        meta.name = "x";
        ORCHA_ASSERT_EQ(meta.to_json()["idempotency"].get<std::string>(), std::string("unknown"));
        meta.idempotency = Core::CommandMetadata::Idempotency::Keyed;
        meta.extensions["orcha.ai"] = Json{{"providers", Json::array({"ollama"})}};
        ORCHA_ASSERT_EQ(meta.to_json()["idempotency"].get<std::string>(), std::string("keyed"));
        ORCHA_ASSERT(meta.to_json()["extensions"].contains("orcha.ai"));
        std::cout << "[PASS] test_extension_points\n";
    }

    // A command that fails on its own while a sibling's failure has already
    // stopped the run, without ever looking at the stop, keeps its failure:
    // not relabelled "Cancelled", and still counted against its breaker.
    inline void test_failure_beside_a_stop_stays_own() {
        using namespace abiv3;
        Fixture fx;
        Workflow::EngineOptions options;
        options.circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
        Json late = resilience::step("late_fail", {{"ms", 80}});
        late["parallel"] = true;
        auto r = resilience::run(fx.engine(options), Json{{"circuit_breaker", true}, {"steps", Json::array({
            late, resilience::step("fail_after_start")})}});
        ORCHA_ASSERT_FALSE(r.success);
        ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
        ORCHA_ASSERT_EQ(r.step_results[0].error_message, std::string("late boom"));
        ORCHA_ASSERT_EQ(options.circuit_breakers->get_or_create("late_fail").stats().failed_calls,
                        static_cast<size_t>(1));
        std::cout << "[PASS] test_failure_beside_a_stop_stays_own\n";
    }

    inline void test_rollback_with_control_gets_output_and_key() {
        using namespace abiv3;
        Fixture fx;
        Workflow::ExecutionContext::RunIdScope run("run-7");
        auto r = resilience::run(fx.engine(), Json{{"rollback", "reverse"}, {"steps", Json::array({
            resilience::step("recorder"), resilience::step("undoable", {{"fail", true}})})}});
        ORCHA_ASSERT_FALSE(r.success);
        std::lock_guard lock(fx.recorder->mutex);
        ORCHA_ASSERT_EQ(fx.recorder->rollback_outputs.size(), static_cast<size_t>(1));
        ORCHA_ASSERT_EQ(fx.recorder->rollback_outputs[0]["created"].get<std::string>(), std::string("res-1"));
        // Its own key: a provider must not answer the undo with the cached
        // result of the original call.
        ORCHA_ASSERT(fx.recorder->rollback_keys[0].rfind("orcha-", 0) == 0);
        ORCHA_ASSERT(fx.recorder->rollback_keys[0] != fx.recorder->calls[0].second);
        ORCHA_ASSERT(fx.recorder->rollback_had_host);   // secrets for the undo, too
        std::cout << "[PASS] test_rollback_with_control_gets_output_and_key\n";
    }

    // A user cancel that came before the first failure makes the run
    // cancelled, even when that step then failed on its own (it keeps its
    // error and counts against its breaker).
    inline void test_cancel_first_run_is_cancelled() {
        using namespace abiv3;
        Fixture fx;
        std::stop_source user;
        Workflow::EngineOptions options;
        options.cancel = user.get_token();
        options.circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
        std::jthread canceller([&] {
            while (!fx.late->started) std::this_thread::sleep_for(1ms);
            user.request_stop();
        });
        auto r = resilience::run(fx.engine(options), Json{{"circuit_breaker", true}, {"steps", Json::array({
            resilience::step("late_fail", {{"ms", 60}})})}});
        ORCHA_ASSERT_FALSE(r.success);
        ORCHA_ASSERT(r.cancelled);
        ORCHA_ASSERT_EQ(r.step_results[0].error_message, std::string("late boom"));
        ORCHA_ASSERT_EQ(options.circuit_breakers->get_or_create("late_fail").stats().failed_calls,
                        static_cast<size_t>(1));
        std::cout << "[PASS] test_cancel_first_run_is_cancelled\n";
    }

    // "output_limit_exceeded": true is a Limit failure: not retried, not a
    // breaker failure.
    inline void test_output_limit_marker() {
        using namespace abiv3;
        Fixture fx;
        Workflow::EngineOptions options;
        options.circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
        Json s = resilience::step("over_limit");
        s["retry"] = {{"max_attempts", 3}, {"initial_delay_ms", 1}};
        auto r = resilience::run(fx.engine(options), Json{{"circuit_breaker", true}, {"steps", Json::array({s})}});
        ORCHA_ASSERT_FALSE(r.success);
        ORCHA_ASSERT(r.step_results[0].failure == Workflow::StepFailure::Limit);
        ORCHA_ASSERT_EQ(fx.over->calls.load(), 1);
        ORCHA_ASSERT_EQ(options.circuit_breakers->get_or_create("over_limit").stats().failed_calls,
                        static_cast<size_t>(0));
        std::cout << "[PASS] test_output_limit_marker\n";
    }

    // The step's output limit reaches the command, and the shared helpers
    // stop keeping output there instead of at their 16 MiB backstop.
    inline void test_output_limit_reaches_plugins() {
        using namespace abiv3;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_step_output_bytes = 4096;
        (void)resilience::run(fx.engine(options), Json{{"steps", Json::array({resilience::step("recorder")})}});
        {
            std::lock_guard lock(fx.recorder->mutex);
            ORCHA_ASSERT_EQ(fx.recorder->last_output_limit, static_cast<std::size_t>(4096));
        }
        const Core::ExecutionControl capped(std::stop_token{}, std::nullopt, 1, "", 100);
        ORCHA_ASSERT_EQ(capped.output_cap(16u << 20), static_cast<std::size_t>(100));
        ORCHA_ASSERT_EQ(Core::ExecutionControl{}.output_cap(16u << 20), static_cast<std::size_t>(16u << 20));
#if !defined(_WIN32)
        const auto run = Process::run_shell("head -c 5000 /dev/zero | tr '\\0' a", true, capped);
        ORCHA_ASSERT_EQ(run.output.size(), static_cast<std::size_t>(100));
        ORCHA_ASSERT(run.output_truncated);
#endif
        std::cout << "[PASS] test_output_limit_reaches_plugins\n";
    }

    inline void run_abi_v3_tests() {
        std::cout << "\n-- Plugin ABI 3 --\n";
        test_execution_control_v3();
        test_idempotency_key_derivation();
        test_extension_points();
        test_attempt_and_idempotency_key_reach_the_command();
        test_failure_beside_a_stop_stays_own();
        test_rollback_with_control_gets_output_and_key();
        test_output_limit_reaches_plugins();
        test_cancel_first_run_is_cancelled();
        test_output_limit_marker();
    }

} // namespace Orcha::Tests
