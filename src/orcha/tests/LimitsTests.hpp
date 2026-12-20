//
// LimitsTests.hpp - Per-run resource limits (workflow.max_*) and the 16 MiB
// backstops of the plugin helpers
//
// max_steps fails a run before any step; max_parallel_steps caps concurrency
// and a step waiting for a slot honours cancel and the run deadline; a step
// output over max_step_output_bytes, or past max_run_output_bytes, fails the
// step and is dropped (measured with invalid UTF-8 replaced, never thrown);
// Process::run_shell keeps at most max_output bytes without blocking the
// child; HttpClient refuses a body over max_body_bytes; the config keys must
// be at least 1.
//

#pragma once

#include "ResilienceTests.hpp"
#include "TimeoutTests.hpp"
#include "../commands/HttpClient.hpp"
#include "../commands/Process.hpp"
#include "../config/ConfigValidator.hpp"
#include "../config/YamlConfiguration.hpp"

#include "Assertions.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace limits {

        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;

        inline long long ms_since(Clock::time_point start) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        }

        /// Records how many instances run at once; each sleeps params.ms.
        class ConcurrencyProbe : public Core::ICommand {
        public:
            std::atomic<int> running{0};
            std::atomic<int> peak{0};
            [[nodiscard]] std::string name() const override { return "probe"; }
            Json execute(const Json& params) override {
                const int now = ++running;
                int seen = peak.load();
                while (now > seen && !peak.compare_exchange_weak(seen, now)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(params.value("ms", 50)));
                --running;
                return Json::object();
            }
        };

        /// Returns {"data": params.text, or params.bytes copies of 'x'}.
        class EmitCommand : public Core::ICommand {
        public:
            [[nodiscard]] std::string name() const override { return "emit"; }
            Json execute(const Json& params) override {
                if (params.contains("text")) return Json{{"data", params.at("text")}};
                return Json{{"data", std::string(params.value("bytes", 0), 'x')}};
            }
        };

        struct Fixture : resilience::Fixture {
            std::shared_ptr<ConcurrencyProbe> probe = std::make_shared<ConcurrencyProbe>();
            Fixture() {
                (void)registry->register_command(probe);
                (void)registry->register_command(std::make_shared<EmitCommand>());
            }
        };

        inline Json parallel(Json step) {
            step["parallel"] = true;
            return step;
        }

    } // namespace limits

    inline void test_max_steps_fails_before_any_step() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_steps = 3;
        Json steps = Json::array();
        for (int i = 0; i < 4; ++i) steps.push_back(step("flaky", {{"n", i}}));
        auto result = resilience::run(fx.engine(options), Json{{"steps", steps}});
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        ORCHA_ASSERT_EQ(result.error_message,
                        std::string("The workflow has 4 steps; the limit is 3 (workflow.max_steps)"));

        // At the limit is fine.
        steps.erase(steps.end() - 1);
        ORCHA_ASSERT(resilience::run(fx.engine(options), Json{{"steps", steps}}).success);
        std::cout << "[PASS] test_max_steps_fails_before_any_step\n";
    }

    inline void test_max_parallel_steps_caps_concurrency() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_parallel_steps = 2;
        Json steps = Json::array();
        for (int i = 0; i < 6; ++i) steps.push_back(parallel(step("probe", {{"ms", 60}})));
        auto result = resilience::run(fx.engine(options), Json{{"steps", steps}});
        ORCHA_ASSERT(result.success);
        ORCHA_ASSERT_EQ(fx.probe->peak.load(), 2);
        std::cout << "[PASS] test_max_parallel_steps_caps_concurrency\n";
    }

    // A step waiting for a parallel slot must not outlive a cancel or the
    // run's deadline.
    inline void test_parallel_slot_wait_honours_cancel_and_deadline() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_parallel_steps = 1;

        std::stop_source user_cancel;
        const auto start = Clock::now();
        auto running = std::async(std::launch::async, [&] {
            Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
            return resilience::run(fx.engine(options), Json{{"steps", Json::array({
                parallel(step("wait", {{"ms", 5000}})), parallel(step("probe", {{"ms", 1}}))})}});
        });
        std::this_thread::sleep_for(100ms);
        user_cancel.request_stop();
        auto cancelled = running.get();
        ORCHA_ASSERT(ms_since(start) < 1500);
        ORCHA_ASSERT(cancelled.cancelled);
        ORCHA_ASSERT(cancelled.step_results[1].skipped);
        ORCHA_ASSERT_EQ(fx.probe->peak.load(), 0);

        const auto started = Clock::now();
        auto timed_out = resilience::run(fx.engine(options), Json{{"timeout_ms", 150}, {"steps", Json::array({
            parallel(step("wait", {{"ms", 5000}})), parallel(step("probe", {{"ms", 1}}))})}});
        ORCHA_ASSERT(ms_since(started) < 1500);
        ORCHA_ASSERT_FALSE(timed_out.success);
        ORCHA_ASSERT_FALSE(timed_out.cancelled);
        ORCHA_ASSERT_FALSE(timed_out.step_results[1].success);
        ORCHA_ASSERT_EQ(fx.probe->peak.load(), 0);
        std::cout << "[PASS] test_parallel_slot_wait_honours_cancel_and_deadline\n";
    }

    inline void test_step_output_limit_fails_step() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_step_output_bytes = 100;
        auto result = resilience::run(fx.engine(options), Json{{"steps", Json::array({
            step("emit", {{"bytes", 10}}), step("emit", {{"bytes", 200}}), step("flaky", {{"n", 1}})})}});
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT(result.step_results[0].success);
        const auto& big = result.step_results[1];
        ORCHA_ASSERT_FALSE(big.success);
        ORCHA_ASSERT(big.output.is_null());
        ORCHA_ASSERT_EQ(big.error_message, std::string(
            "Step failed: its output is 211 bytes; the limit is 100 (workflow.max_step_output_bytes)"));
        ORCHA_ASSERT(result.step_results[2].skipped);
        ORCHA_ASSERT_EQ(fx.flaky->calls.load(), 0);
        std::cout << "[PASS] test_step_output_limit_fails_step\n";
    }

    inline void test_run_output_limit_fails_the_step_that_exceeds_it() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_run_output_bytes = 150;   // each output below is 61 bytes
        auto result = resilience::run(fx.engine(options), Json{{"steps", Json::array({
            step("emit", {{"bytes", 50}}), step("emit", {{"bytes", 50}}), step("emit", {{"bytes", 50}})})}});
        ORCHA_ASSERT(result.step_results[0].success && result.step_results[1].success);
        ORCHA_ASSERT_FALSE(result.step_results[2].success);
        ORCHA_ASSERT(result.step_results[2].output.is_null());
        ORCHA_ASSERT_EQ(result.error_message, std::string(
            "Step failed: with its output the run's step outputs would total 183 bytes; the limit is 150 "
            "(workflow.max_run_output_bytes)"));
        std::cout << "[PASS] test_run_output_limit_fails_the_step_that_exceeds_it\n";
    }

    // Binary output must be measured (as stored: invalid UTF-8 replaced),
    // not throw out of dump().
    inline void test_invalid_utf8_output_is_measured() {
        using namespace limits;
        using resilience::step;
        Fixture fx;
        Workflow::EngineOptions options;
        options.max_step_output_bytes = 100;
        auto ok = resilience::run(fx.engine(options), Json{{"steps", Json::array({
            step("emit", {{"text", std::string("\xff\xfe binary", 9)}})})}});
        ORCHA_ASSERT(ok.success);
        auto over = resilience::run(fx.engine(options), Json{{"steps", Json::array({
            step("emit", {{"text", std::string(120, '\xff')}})})}});
        ORCHA_ASSERT_FALSE(over.success);
        ORCHA_ASSERT(over.error_message.find("workflow.max_step_output_bytes") != std::string::npos);
        std::cout << "[PASS] test_invalid_utf8_output_is_measured\n";
    }

    // The child keeps writing after the limit: it must not block on a full
    // pipe, and only max_output bytes are kept.
    inline void test_process_output_backstop() {
        using namespace limits;
        const auto start = Clock::now();
        const auto run = Process::run_shell("head -c 5000000 /dev/zero | tr '\\0' 'y'; echo done >&2",
                                            true, Core::ExecutionControl{}, 2s, 1000);
        ORCHA_ASSERT(ms_since(start) < 5000);
        ORCHA_ASSERT_EQ(run.exit_code, 0);
        ORCHA_ASSERT(run.output_truncated);
        ORCHA_ASSERT_EQ(run.output.size(), static_cast<size_t>(1000));

        const auto small = Process::run_shell("printf abc", true, Core::ExecutionControl{}, 2s, 1000);
        ORCHA_ASSERT_FALSE(small.output_truncated);
        ORCHA_ASSERT_EQ(small.output, std::string("abc"));
        std::cout << "[PASS] test_process_output_backstop\n";
    }

    // On timeout or cancel shell_exec dropped the output_truncated flag.
    inline void test_shell_exec_reports_truncation_on_timeout() {
#if defined(ORCHA_TEST_SHELLEXEC_PATH) && !defined(_WIN32)
        using namespace limits;
        Core::CommandRegistry registry;
        auto shell = timeouts::load_plugin(registry, ORCHA_TEST_SHELLEXEC_PATH, "shell_exec");
        auto out = shell->execute_with_control(
            Json{{"cmd", "head -c 17000000 /dev/zero | tr '\\0' 'y'; sleep 30"}},
            Core::ExecutionControl(std::stop_token{}, Clock::now() + 3s));
        ORCHA_ASSERT_EQ(out["error"].get<std::string>(), std::string("Timed out; process terminated"));
        ORCHA_ASSERT(out.value("output_truncated", false));
        ORCHA_ASSERT_EQ(out["output"].get<std::string>().size(), Process::kMaxCapturedOutput);
        std::cout << "[PASS] test_shell_exec_reports_truncation_on_timeout\n";
#else
        std::cout << "[SKIP] test_shell_exec_reports_truncation_on_timeout\n";
#endif
    }

#if !defined(_WIN32)
    inline void test_http_body_backstop() {
        using namespace limits;
        timeouts::SilentServer listener;
        std::thread server([fd = listener.fd] {
            for (int i = 0; i < 2; ++i) {
                const int conn = ::accept(fd, nullptr, nullptr);
                if (conn < 0) return;
                char buf[4096];
                (void)::recv(conn, buf, sizeof(buf), 0);
                const std::string body(2000, 'z');
                const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: 2000\r\nConnection: close\r\n\r\n" + body;
                (void)::send(conn, resp.data(), resp.size(), 0);
                ::close(conn);
            }
        });

        Http::Request req;
        req.url = listener.url();
        req.timeout = 2s;
        req.max_body_bytes = 1000;
        std::string error;
        try { (void)Http::perform(req); } catch (const std::exception& ex) { error = ex.what(); }
        ORCHA_ASSERT_EQ(error, std::string("HTTP response body is larger than 1000 bytes"));

        req.max_body_bytes = 2000;
        ORCHA_ASSERT_EQ(Http::perform(req).body.size(), static_cast<size_t>(2000));
        server.join();
        std::cout << "[PASS] test_http_body_backstop\n";
    }
#endif

    inline void test_limit_config_validation() {
        Config::YamlConfiguration config;
        config.load_from_string(R"(
workflow:
  max_parallel_steps: 0
  max_steps: 0
  max_step_output_bytes: -1
  max_run_output_bytes: 0
)");
        auto result = Config::ConfigValidator().validate(config);
        ORCHA_ASSERT_FALSE(result.valid);
        ORCHA_ASSERT_EQ(result.get_error_messages().size(), static_cast<size_t>(4));

        Config::YamlConfiguration fine;
        fine.load_from_string("workflow:\n  max_parallel_steps: 1\n  max_steps: 1\n");
        ORCHA_ASSERT(Config::ConfigValidator().validate(fine).valid);
        std::cout << "[PASS] test_limit_config_validation\n";
    }

    inline void run_limits_tests() {
        std::cout << "\n-- Per-run limits --\n";
        test_max_steps_fails_before_any_step();
        test_max_parallel_steps_caps_concurrency();
        test_parallel_slot_wait_honours_cancel_and_deadline();
        test_step_output_limit_fails_step();
        test_run_output_limit_fails_the_step_that_exceeds_it();
        test_invalid_utf8_output_is_measured();
        test_process_output_backstop();
        test_shell_exec_reports_truncation_on_timeout();
#if !defined(_WIN32)
        test_http_body_backstop();
#endif
        test_limit_config_validation();
    }

} // namespace Orcha::Tests
