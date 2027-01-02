//
// NewFeaturesTests.hpp - Tests for new architecture features
//

#pragma once

#include "AiStepTests.hpp"
#include "../config/ConfigValidator.hpp"
#include <sstream>
#include "../config/YamlConfiguration.hpp"
#include "../core/CircuitBreaker.hpp"
#include "mocks/MockCommandRegistry.hpp"
#include "mocks/MockLogger.hpp"
#include "Assertions.hpp"
#include "PluginAdminTests.hpp"
#include "JobStoreTests.hpp"
#include "CronTests.hpp"
#include "P0RegressionTests.hpp"
#include "TimeoutTests.hpp"
#include "ShutdownTests.hpp"
#include "ResilienceTests.hpp"
#include "RunSemanticsTests.hpp"
#include "LimitsTests.hpp"
#include "RetryTests.hpp"
#include "AbiV3Tests.hpp"
#include "WorkflowIoTests.hpp"
#include "SensitiveInputsTests.hpp"
#include "SecretsTests.hpp"
#include "CompositeTests.hpp"
#include "TryTests.hpp"
#include "LoopTests.hpp"
#include "RunQueueTests.hpp"
#include "YamlTests.hpp"
#include "PluginUploadTests.hpp"
#include "AdminAccountTests.hpp"
#include <cstdlib>
#include <iostream>
#include <thread>
#include <chrono>

namespace Orcha::Tests {

    // ========== Configuration Validation Tests ==========

    inline void test_config_validation_valid() {
        std::string yaml = R"(
server:
  port: 8080
  host: "0.0.0.0"
  worker_threads: 4

plugins:
  directory: "commands"
  auto_reload: true
  scan_interval_ms: 5000

logging:
  level: "info"
  file: "orcha.log"
)";

        Config::YamlConfiguration config;
        config.load_from_string(yaml);

        Config::ConfigValidator validator;
        auto result = validator.validate(config);

        ORCHA_ASSERT(result.valid && "Valid config should pass validation");
        ORCHA_ASSERT(result.issues.empty() && "Should have no issues");

        std::cout << "[PASS] test_config_validation_valid\n";
    }

    // Regression: navigate_to_key used YAML::Node::operator=, which rebinds the
    // shared node and clobbered root_ on the first lookup, so every later key
    // in the file silently fell back to its default.
    inline void test_config_repeated_lookups_keep_values() {
        Config::YamlConfiguration yaml;
        yaml.load_from_string(R"(
server:
  port: 8091
admin:
  password: "secret"
jobs:
  db_path: "./x.db"
)");
        Config::IMutableConfiguration& config = yaml;
        ORCHA_ASSERT(config.get_int("server.port", 0) == 8091 && "first lookup");
        ORCHA_ASSERT(config.get_string("admin.password", "") == "secret" && "second lookup");
        ORCHA_ASSERT(config.get_string("jobs.db_path", "") == "./x.db" && "third lookup");
        ORCHA_ASSERT(config.get_int("server.port", 0) == 8091 && "repeat lookup");

        config.set_string("admin.username", "root");
        ORCHA_ASSERT(config.get_string("admin.username", "") == "root" && "set then get");
        ORCHA_ASSERT(config.get_string("admin.password", "") == "secret" && "set keeps siblings");
        ORCHA_ASSERT(config.get_int("server.port", 0) == 8091 && "set keeps other sections");

        std::cout << "[PASS] test_config_repeated_lookups_keep_values\n";
    }

    // merge_environment maps every '_' to '.', so ORCHA_JOBS_DB_PATH used to be
    // stored as "jobs.db.path" and never matched the "jobs.db_path" lookup.
    inline void test_config_env_override_underscore_leaf_key() {
        // Unique prefix so the test can't pick up the real ORCHA_* environment.
        ::setenv("ORCHATEST_JOBS_DB_PATH", "/app/data/orcha-jobs.db", 1);
        ::setenv("ORCHATEST_SERVER_PORT", "9000", 1);

        Config::YamlConfiguration yaml;
        yaml.load_from_string(R"(
jobs:
  db_path: "./orcha-jobs.db"
server:
  port: 8070
)");
        yaml.merge_environment("ORCHATEST_");
        Config::IConfiguration& config = yaml;

        ORCHA_ASSERT(config.get_string("jobs.db_path", "") == "/app/data/orcha-jobs.db" && "underscore leaf key overridden");
        ORCHA_ASSERT(config.get_int("server.port", 0) == 9000 && "plain key still overridden");

        ::unsetenv("ORCHATEST_JOBS_DB_PATH");
        ::unsetenv("ORCHATEST_SERVER_PORT");
        std::cout << "[PASS] test_config_env_override_underscore_leaf_key\n";
    }

    inline void test_config_validation_invalid_port() {
        std::string yaml = R"(
server:
  port: 99999
)";

        Config::YamlConfiguration config;
        config.load_from_string(yaml);

        Config::ConfigValidator validator;
        auto result = validator.validate(config);

        ORCHA_ASSERT(!result.valid && "Invalid port should fail validation");
        ORCHA_ASSERT(!result.get_error_messages().empty() && "Should have error messages");

        std::cout << "[PASS] test_config_validation_invalid_port\n";
    }

    // Regression: main never ran the validator, so ORCHA_SERVER_PORT=70000
    // silently listened on 4464 (uint16_t wrap). main now refuses to start.
    inline void test_startup_config_check_refuses_errors() {
        Config::YamlConfiguration bad;
        bad.load_from_string("server:\n  port: 70000\nlogging:\n  level: loud\n");
        std::ostringstream out;
        ORCHA_ASSERT(!Config::check_startup_config(bad, out));
        const auto text = out.str();
        ORCHA_ASSERT(text.find("server.port") != std::string::npos);
        ORCHA_ASSERT(text.find("logging.level") != std::string::npos);   // every error, not just the first
        ORCHA_ASSERT(text.find("Refusing to start") != std::string::npos);

        // Warnings are reported but don't stop startup.
        Config::YamlConfiguration warn;
        warn.load_from_string("server:\n  port: 80\n");
        std::ostringstream wout;
        ORCHA_ASSERT(Config::check_startup_config(warn, wout));
        ORCHA_ASSERT(wout.str().find("[WARN] server.port") != std::string::npos);

        // The shipped example config is valid as is.
        Config::YamlConfiguration example;
        example.load_from_file(ORCHA_SOURCE_DIR "/orcha.yaml.example");
        std::ostringstream eout;
        ORCHA_ASSERT(Config::check_startup_config(example, eout));
        std::cout << "[PASS] test_startup_config_check_refuses_errors\n";
    }

    inline void test_config_validation_invalid_log_level() {
        std::string yaml = R"(
logging:
  level: "invalid_level"
)";

        Config::YamlConfiguration config;
        config.load_from_string(yaml);

        Config::ConfigValidator validator;
        auto result = validator.validate(config);

        ORCHA_ASSERT(!result.valid && "Invalid log level should fail validation");

        std::cout << "[PASS] test_config_validation_invalid_log_level\n";
    }

    inline void test_config_validation_warnings() {
        std::string yaml = R"(
server:
  port: 80
  worker_threads: 100
)";

        Config::YamlConfiguration config;
        config.load_from_string(yaml);

        Config::ConfigValidator validator;
        auto result = validator.validate(config);

        // Port 80 requires root (warning), 100 threads is high (warning)
        ORCHA_ASSERT(!result.get_warning_messages().empty() && "Should have warnings");

        std::cout << "[PASS] test_config_validation_warnings\n";
    }

    // ========== Circuit Breaker Tests ==========

    inline void test_circuit_breaker_closed_state() {
        Core::CircuitBreaker breaker("test", {5, 2, std::chrono::seconds{30}});

        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Closed && "Initial state should be closed");
        ORCHA_ASSERT(breaker.allow_request() && "Should allow requests when closed");

        breaker.record_success();
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Closed && "Should stay closed after success");

        std::cout << "[PASS] test_circuit_breaker_closed_state\n";
    }

    inline void test_circuit_breaker_opens_on_failures() {
        Core::CircuitBreakerConfig config{3, 1, std::chrono::seconds{1}};
        Core::CircuitBreaker breaker("test", config);

        // Record 3 failures (threshold)
        breaker.record_failure();
        breaker.record_failure();
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Closed && "Should still be closed");

        breaker.record_failure();
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Open && "Should be open after threshold");
        ORCHA_ASSERT(!breaker.allow_request() && "Should reject requests when open");

        std::cout << "[PASS] test_circuit_breaker_opens_on_failures\n";
    }

    inline void test_circuit_breaker_half_open_transition() {
        Core::CircuitBreakerConfig config{2, 1, std::chrono::seconds{1}};
        Core::CircuitBreaker breaker("test", config);

        // Trip the breaker
        breaker.record_failure();
        breaker.record_failure();
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Open && "Should be open");

        // Wait for reset timeout
        std::this_thread::sleep_for(std::chrono::seconds{2});

        // Should transition to half-open and allow a request
        ORCHA_ASSERT(breaker.allow_request() && "Should allow request after timeout");
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::HalfOpen && "Should be half-open");

        // Success should close the circuit
        breaker.record_success();
        ORCHA_ASSERT(breaker.state() == Core::CircuitState::Closed && "Should close after success in half-open");

        std::cout << "[PASS] test_circuit_breaker_half_open_transition\n";
    }

    inline void test_circuit_breaker_registry() {
        Core::CircuitBreakerRegistry registry;

        auto& breaker1 = registry.get_or_create("cmd1");
        auto& breaker2 = registry.get_or_create("cmd2");

        ORCHA_ASSERT(registry.exists("cmd1") && "Should exist after creation");
        ORCHA_ASSERT(registry.exists("cmd2") && "Should exist after creation");
        ORCHA_ASSERT(!registry.exists("cmd3") && "Should not exist");

        // Trip one breaker
        for (int i = 0; i < 5; ++i) breaker1.record_failure();

        ORCHA_ASSERT(registry.open_circuit_count() == 1 && "Should have one open circuit");

        auto stats = registry.all_stats();
        ORCHA_ASSERT(stats.size() == 2 && "Should have two breakers");

        std::cout << "[PASS] test_circuit_breaker_registry\n";
    }

    // ========== Run All Tests ==========

    inline void run_new_features_tests() {
        std::cout << "\n=== Running New Features Tests ===\n\n";

        // Config Validation
        std::cout << "-- Configuration Validation --\n";
        test_config_validation_valid();
        test_config_validation_invalid_port();
        test_startup_config_check_refuses_errors();
        test_config_validation_invalid_log_level();
        test_config_validation_warnings();
        test_config_repeated_lookups_keep_values();
        test_config_env_override_underscore_leaf_key();

        // Circuit Breaker
        std::cout << "\n-- Circuit Breaker --\n";
        test_circuit_breaker_closed_state();
        test_circuit_breaker_opens_on_failures();
        test_circuit_breaker_half_open_transition();
        test_circuit_breaker_registry();


        // Admin Dashboard (Phase 1)
        run_plugin_admin_tests();
        run_admin_account_tests();

        // Jobs (Phase 2)
        run_job_store_tests();

        // Cron (Phase 3)
        run_cron_tests();

        // P0 hardening regressions
        run_p0_regression_tests();

        // Timeouts & cancellation
        run_timeout_tests();

        // Shutdown & threading
        run_shutdown_tests();

        // Rollback & circuit breaking
        run_resilience_tests();

        // Run semantics on failure paths
        run_run_semantics_tests();

        // Per-run resource limits
        run_limits_tests();
        run_retry_tests();
        run_abi_v3_tests();
        run_workflow_io_tests();
        run_sensitive_inputs_tests();
        run_secrets_tests();
        run_composite_tests();
        run_try_tests();
        run_loop_tests();
        run_ai_step_tests();

        // Async runs
        run_run_queue_tests();

        // YAML definitions
        std::cout << "\n-- YAML definitions --\n";
        run_yaml_tests();

        run_plugin_upload_tests();

        std::cout << "\n=== All New Features Tests Passed ===\n";
    }

} // namespace Orcha::Tests
