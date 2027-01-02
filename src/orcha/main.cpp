//
// main.cpp - Orcha application entry point
// Updated to use new architecture with DI and configuration
//

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stop_token>
#include <thread>
#ifdef _WIN32
#include <io.h>
#define orcha_isatty _isatty
#define orcha_fileno _fileno
#else
#include <unistd.h>
#define orcha_isatty ::isatty
#define orcha_fileno ::fileno
#endif

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/signal_set.hpp>

// Core
#include "core/CommandRegistry.hpp"
#include "core/PluginManager.hpp"
#include "core/PluginDenylist.hpp"
#include "core/PluginInstaller.hpp"
#include "core/ServiceLocator.hpp"

// Config
#include "config/YamlConfiguration.hpp"
#include "config/AiConfig.hpp"
#include "config/PluginUploadConfig.hpp"
#include "config/ConfigValidator.hpp"

// Agent
#include "agent/CommandAgent.hpp"

// Workflow
#include "workflow/WorkflowEngine.hpp"
#include "workflow/IdempotencyKey.hpp"

// Jobs
#include "jobs/SqliteJobStore.hpp"
#include "jobs/JobService.hpp"
#include "jobs/RunJobCommand.hpp"
#include "ai/AiCommand.hpp"
#include "jobs/JobScheduler.hpp"
#include "jobs/RunQueue.hpp"

// Utils
#include "utils/Logger.hpp"

// Version
#include "core/Version.hpp"

#if defined(__linux__)
  #include <sys/prctl.h>
#endif

namespace fs = std::filesystem;

/**
 * @brief Bootstrap application services into the service locator.
 * @param run_cancel Cancels every workflow run when stopped (shutdown).
 */
/// The server secret's file (idempotency keys, run input/output encryption):
/// jobs.secret_file, else beside the job database; empty for an in-memory
/// database without one (nothing outlives the process then).
static std::string server_secret_path(const Orcha::Config::IConfiguration& config) {
    if (auto file = config.get_string("jobs.secret_file", ""); !file.empty()) return file;
    const auto db = config.get_string("jobs.db_path", "./orcha-jobs.db");
    return db.empty() || db == ":memory:" ? std::string() : db + ".key";
}

void bootstrap_services(Orcha::Core::ServiceLocator& services,
                       const Orcha::Config::IConfiguration& config,
                       std::stop_token run_cancel,
                       bool server_mode) {
    using namespace Orcha;

    // Logger (singleton)
    auto& logger = Utils::Logger::instance();
    auto logging_config = Config::LoggingConfig::from_config(config);
    logger.set_log_file(logging_config.file);
    logger.set_console_output(logging_config.console_output);
    if (auto level = Utils::parse_log_level(logging_config.level)) {
        logger.set_level(*level);
    } else {
        logger.warn("Unknown logging.level '" + logging_config.level + "'; using INFO");
    }

    // For DI, we wrap the singleton in a shared_ptr
    auto logger_ptr = std::shared_ptr<Utils::ILogger>(&logger, [](Utils::ILogger*){});
    services.register_singleton<Utils::ILogger>(logger_ptr);

    // Command Registry (singleton)
    auto registry = std::make_shared<Core::CommandRegistry>(logger_ptr);
    services.register_singleton<Core::ICommandRegistry>(registry);
    services.register_singleton<Core::IMutableCommandRegistry>(registry);

    // Plugin Discovery (singleton)
    auto discovery = std::make_shared<Core::PluginDiscoveryService>();
    services.register_singleton<Core::IPluginDiscovery>(discovery);

    // Plugin Manager (singleton)
    auto plugin_manager = std::make_shared<Core::PluginManager>(
        registry, discovery, logger_ptr);
    services.register_singleton<Core::PluginManager>(plugin_manager);

    // Persistent plugin denylist: disabled plugins stay unloaded across restarts.
    auto denylist = std::make_shared<Core::FilePluginDenylist>(
        config.get_string("plugins.denylist_path", "./orcha-disabled-plugins.txt"));
    services.register_singleton<Core::IPluginDenylist>(denylist);
    plugin_manager->set_denylist(denylist);

    // Plugin uploads from the dashboard: off unless configured (fail closed).
    {
        const auto upload = Config::PluginUploadConfig::from_config(config);
        Core::PluginUploadOptions options;
        options.enabled = upload.enabled;
        options.bundled_directory = Config::PluginConfig::from_config(config).directory;
        options.upload_directory = upload.directory;
        for (const auto& k : upload.public_keys) options.public_keys.push_back({k.key, k.plugins, k.override_bundled});
        options.config_errors = upload.errors;
        options.max_bytes = static_cast<std::uint64_t>(std::max<int64_t>(1, upload.max_bytes));
        // As the agent applies it: auth_required=false is ignored on an exposed bind.
        options.admin_auth_required = Config::AdminConfig::from_config(config)
            .for_bind(!Config::ServerConfig::from_config(config).is_loopback()).auth_required;
        services.register_singleton<Core::PluginInstaller>(std::make_shared<Core::PluginInstaller>(
            std::move(options), plugin_manager, discovery, denylist, logger_ptr, nullptr));
    }

    // Workflow Engine (factory - creates new instances)
    Workflow::EngineOptions engine_options;
    engine_options.default_step_timeout = std::chrono::milliseconds(
        std::max<int64_t>(0, config.get_int("workflow.default_timeout_ms", 0)));
    engine_options.cancel = run_cancel;
    // Per-run budgets (validated >= 1 at startup, so the casts are safe).
    const auto limit = [&](const char* key, std::int64_t fallback) {
        return static_cast<std::size_t>(std::max<std::int64_t>(1, config.get_int(key, fallback)));
    };
    engine_options.max_parallel_steps = limit("workflow.max_parallel_steps", 8);
    engine_options.max_steps = limit("workflow.max_steps", 500);
    engine_options.max_step_output_bytes = limit("workflow.max_step_output_bytes", 1024 * 1024);
    engine_options.max_run_output_bytes = limit("workflow.max_run_output_bytes", 16 * 1024 * 1024);
    // One window for every `finally` that runs once a run is stopping.
    engine_options.cleanup_timeout = std::chrono::milliseconds(limit("workflow.cleanup_timeout_ms", 30000));
    engine_options.max_strands = limit("workflow.max_strands", 64);
    engine_options.max_executed_activities = limit("workflow.max_executed_activities", 10000);
    // Step idempotency keys stay the same across restarts for a stored run:
    // their secret lives beside the job database (unless that is in memory).
    // CLI runs are never resumed (random run ids), so they create no file.
    // jobs.secret_file keeps it elsewhere (another volume, a Docker secret).
    const auto secret_file = server_secret_path(config);
    if (server_mode && !secret_file.empty()) {
        engine_options.idempotency_secret =
            Workflow::load_or_create_idempotency_secret(secret_file, logger_ptr);
    }

    // Circuit breakers are per command and shared by every engine, so their
    // state persists across runs; workflows opt in with "circuit_breaker": true.
    auto circuit_breakers = std::make_shared<Core::CircuitBreakerRegistry>();
    services.register_singleton<Core::CircuitBreakerRegistry>(circuit_breakers);
    // {{secrets.<name>}}: files in secrets.directory, then environment
    // variables with secrets.env_prefix. Neither set: no secrets.
    {
        std::vector<std::shared_ptr<const Orcha::Core::ISecretProvider>> providers;
        if (const auto dir = config.get_string("secrets.directory", ""); !dir.empty()) {
            // Files the server itself uses are never workflow secrets, even
            // in (or linked from) that directory.
            std::vector<std::filesystem::path> protected_files{"orcha.yaml", "config/orcha.yaml",
                config.get_string("admin.credentials_file", "./orcha-admin.json")};
            if (const auto key = server_secret_path(config); !key.empty()) protected_files.emplace_back(key);
            if (const auto db = config.get_string("jobs.db_path", "./orcha-jobs.db"); !db.empty() && db != ":memory:") {
                for (const char* suffix : {"", "-wal", "-shm", "-journal"}) protected_files.emplace_back(db + suffix);
            }
            providers.push_back(std::make_shared<Orcha::Core::DirectorySecretProvider>(dir, std::move(protected_files)));
        }
        if (const auto prefix = config.get_string("secrets.env_prefix", ""); !prefix.empty()) {
            providers.push_back(std::make_shared<Orcha::Core::EnvSecretProvider>(prefix));
        }
        if (!providers.empty()) {
            engine_options.secrets = std::make_shared<Orcha::Core::ChainSecretProvider>(std::move(providers));
        }
    }
    // AI providers read their keys from the same place; workflows may not.
    auto ai_config = Config::AiConfig::from_config(config);
    const auto ai_client = std::make_shared<const Ai::ModelClient>(ai_config, engine_options.secrets);
    if (const auto keys = ai_config.key_names(); engine_options.secrets && !keys.empty()) {
        for (const auto& [name, provider] : ai_config.providers) {
            if (provider.api_key_secret.empty()) continue;
            std::string problem = "was not found in secrets.directory or secrets.env_prefix";
            try {
                if (const auto key = engine_options.secrets->get(provider.api_key_secret); key && !key->empty()) continue;
            } catch (const Orcha::Core::SecretReadError& ex) {
                problem = std::string("cannot be used: ") + ex.what();
            }
            // Not its value: a key may have been put there by mistake.
            logger.warn("The secret that ai.providers." + name + ".api_key_secret names " + problem);
        }
        engine_options.secrets = std::make_shared<Orcha::Core::ReservedSecretProvider>(engine_options.secrets, keys);
    }
    engine_options.circuit_breakers = circuit_breakers;
    engine_options.circuit_breaker_config.failure_threshold = static_cast<size_t>(
        std::max<int64_t>(1, config.get_int("workflow.circuit_breaker.failure_threshold", 5)));
    engine_options.circuit_breaker_config.success_threshold = static_cast<size_t>(
        std::max<int64_t>(1, config.get_int("workflow.circuit_breaker.success_threshold", 1)));
    engine_options.circuit_breaker_config.reset_timeout = std::chrono::milliseconds(
        std::max<int64_t>(0, config.get_int("workflow.circuit_breaker.reset_timeout_ms", 30000)));
    auto engine_factory = [registry, logger_ptr, engine_options]() {
        return std::make_shared<Workflow::WorkflowEngine>(
            registry,
            std::make_shared<Workflow::SyncStepExecutor>(),
            logger_ptr,
            engine_options);
    };
    services.register_factory<Workflow::IWorkflowEngine>(
        std::function<std::shared_ptr<Workflow::IWorkflowEngine>()>(engine_factory));

    // Jobs store. Every run is recorded, so the server always needs one: if
    // the configured database cannot be opened, fall back to an in-memory
    // store (jobs and run history then do not survive a restart).
    auto jobs_db = config.get_string("jobs.db_path", "./orcha-jobs.db");
    std::shared_ptr<Jobs::SqliteJobStore> job_store;
    try {
        job_store = std::make_shared<Jobs::SqliteJobStore>(jobs_db, logger_ptr);
    } catch (const std::exception& ex) {
        logger.error(std::string("Job store unavailable: ") + ex.what() +
                     "; using an in-memory store - jobs and run history will not persist");
        job_store = std::make_shared<Jobs::SqliteJobStore>(":memory:", logger_ptr);
    }
    job_store->set_max_runs(static_cast<size_t>(
        std::max<int64_t>(0, config.get_int("jobs.max_runs", 10000))));
    // Run arguments and outputs are stored encrypted, under the same secret
    // (otherwise the store's own random one: they would not survive a restart,
    // like an in-memory store's runs).
    if (job_store->persistent()) {
        if (!engine_options.idempotency_secret.empty()) {
            (void)job_store->set_field_secret(engine_options.idempotency_secret);
        } else if (auto secret = secret_file.empty() ? std::nullopt
                                                     : Workflow::read_idempotency_secret(secret_file)) {
            // The CLI shares the database but never creates the secret.
            (void)job_store->set_field_secret(*secret);
        } else {
            job_store->disable_field_storage();
        }
    }
    services.register_singleton<Jobs::IJobStore>(job_store);
    auto job_service = std::make_shared<Jobs::JobService>(
        job_store, engine_factory, logger_ptr, run_cancel);
    job_service->set_max_argument_bytes(engine_options.max_step_output_bytes);
    job_service->set_definition_limits(Workflow::DefinitionLimits{
        engine_options.max_strands, engine_options.max_parallel_steps, engine_options.max_executed_activities});
    services.register_singleton<Jobs::JobService>(job_service);

    // Every top-level run (API, dashboard, scheduler) is admitted through the
    // bounded run queue and executed by its own runner threads.
    Jobs::RunQueue::Options queue_options;
    queue_options.max_concurrent = static_cast<size_t>(
        std::max<int64_t>(1, config.get_int("workflow.max_concurrent_runs", 4)));
    queue_options.max_queued = static_cast<size_t>(
        std::max<int64_t>(0, config.get_int("workflow.max_queued_runs", 64)));
    services.register_singleton<Jobs::RunQueue>(
        std::make_shared<Jobs::RunQueue>(job_service, queue_options, logger_ptr));

    // Register the built-in run_job command so workflows can invoke other
    // jobs as sub-workflows (inline, in the parent's runner slot). Holds a
    // weak_ptr to JobService (no ref cycle).
    if (!registry->register_command(
            std::make_shared<Jobs::RunJobCommand>(job_service))) {
        logger.warn("Could not register the 'run_job' command");
    }

    // The built-in ai step (docs/ai-steps.md): always there, so that a server
    // without providers says what is missing.
    if (!registry->register_command(std::make_shared<Ai::AiCommand>(ai_client))) {
        logger.warn("Could not register the 'ai' command");
    }
    const auto ai_keys = std::make_shared<const Orcha::Core::ReservedSecretProvider>(nullptr, ai_config.key_names());
    job_service->set_definition_check([ai_keys](const Workflow::WorkflowDefinition& d) -> std::optional<std::string> {
        for (const auto& name : d.secrets) {
            if (ai_keys->is_reserved(name)) {
                return "secret '" + name + "' is an API key of an AI provider (ai.providers), which workflows may not read";
            }
        }
        return Ai::definition_error(d);
    });
}

/**
 * @brief Load plugins from the configured directory.
 */
size_t load_plugins(Orcha::Core::ServiceLocator& services,
                   const Orcha::Config::IConfiguration& config,
                   bool server_mode) {
    using namespace Orcha;

    auto plugin_config = Config::PluginConfig::from_config(config);
    auto plugin_manager = services.get<Core::PluginManager>();
    auto logger = services.get<Utils::ILogger>();

    // Ensure commands directory exists
    if (!fs::exists(plugin_config.directory)) {
        logger->info("Creating missing commands directory: " + plugin_config.directory);
        fs::create_directories(plugin_config.directory);
    }

    // Server start: undo a plugin install the previous server did not finish
    // (e.g. the new plugin crashed it while loading) before anything is
    // loaded. Not in CLI mode, which must never touch a live server's install.
    if (auto installer = services.try_get<Core::PluginInstaller>(); installer && server_mode) {
        installer->recover_interrupted();
    }

    // Load bundled and uploaded plugins (an upload overrides a bundled plugin
    // of the same name), with dependency resolution across both.
    Core::PluginSources sources{plugin_config.directory,
                                Config::PluginUploadConfig::from_config(config).directory};
    if (sources.overlapping()) {
        logger->error("plugins.upload.directory and plugins.directory must not be inside each other; "
                      "loading only " + plugin_config.directory);
        sources.uploaded.clear();
    }
    auto result = plugin_manager->load_plugins(sources);

    // Handle dependency errors
    if (result.has_dependency_error()) {
        const auto& error = result.dependency_error.value();
        logger->error("Plugin dependency error: " + error.message);

        if (error.type == Core::DependencyError::Type::CircularDependency) {
            logger->error("Cannot proceed with circular dependencies. "
                         "Please fix plugin dependencies and restart.");
        }
    }

    if (result.loaded_count == 0) {
        logger->warn("No command plugins found in " + plugin_config.directory +
                    ". Place plugin libraries here to extend Orcha.");
    }

    // Log load order if plugins were loaded
    if (!result.load_order.empty()) {
        logger->info("Plugin load order: ");
        for (const auto& name : result.load_order) {
            logger->info("  - " + name);
        }
    }

    // Optionally start watching for changes
    if (plugin_config.auto_reload) {
        plugin_manager->start_watching(
            plugin_config.directory,
            std::chrono::milliseconds(plugin_config.scan_interval_ms));
    }

    return result.loaded_count;
}

/**
 * @brief Run in CLI mode - execute a workflow from a YAML file.
 */
int run_cli_mode(Orcha::Core::ServiceLocator& services, const std::string& yaml_path) {
    using namespace Orcha;

    auto logger = services.get<Utils::ILogger>();
    auto engine = services.get<Workflow::IWorkflowEngine>();

    logger->info("Running workflow from: " + yaml_path);

    // Use the new WorkflowEngine directly
    auto workflow_engine = std::dynamic_pointer_cast<Workflow::WorkflowEngine>(engine);
    if (!workflow_engine) {
        // Fallback: create one directly
        auto registry = services.get<Core::ICommandRegistry>();
        workflow_engine = std::make_shared<Workflow::WorkflowEngine>(registry);
    }

    auto result = workflow_engine->execute_yaml(yaml_path);

    // Print results
    for (size_t i = 0; i < result.step_results.size(); ++i) {
        const auto& step = result.step_results[i];
        // With blocks, entries are depth first: name each by its path.
        if (step.path.empty()) {
            std::cout << "Step " << (i + 1) << ": ";
        } else {
            std::cout << "Activity " << step.path << (step.kind.empty() ? "" : " (" + step.kind + ")") << ": ";
        }
        std::cout << "success=" << (step.success ? "true" : "false")
                  << " error=" << step.error_message
                  << " output=" << (step.kind.empty() ? step.output.dump() : std::string("-"))
                  << std::endl;
    }

    if (!result.success) {
        logger->error("Workflow failed: " + result.error_message);
        return 1;
    }

    logger->info("Workflow completed successfully");
    return 0;
}

/**
 * @brief Run in server mode - start HTTP server.
 */
int run_server_mode(Orcha::Core::ServiceLocator& services,
                   const Orcha::Config::IConfiguration& config,
                   std::stop_source& run_cancel) {
    using namespace Orcha;

    auto server_config = Config::ServerConfig::from_config(config);
    auto plugin_config = Config::PluginConfig::from_config(config);
    auto admin_config = Config::AdminConfig::from_config(config);
    auto logger = services.get<Utils::ILogger>();
    auto registry = services.get<Core::ICommandRegistry>();
    auto runs = services.get<Jobs::RunQueue>();
    auto plugins = services.get<Core::PluginManager>();
    auto discovery = services.get<Core::IPluginDiscovery>();
    auto job_service = services.get<Jobs::JobService>();
    auto denylist = services.try_get<Core::IPluginDenylist>();
    auto circuit_breakers = services.try_get<Core::CircuitBreakerRegistry>();
    auto plugin_installer = services.try_get<Core::PluginInstaller>();

    // Create agent with injected dependencies (including the admin dashboard).
    Agent::CommandAgent agent(
        registry, runs, logger,
        plugins, discovery, admin_config,
        plugin_config.directory,
        std::chrono::milliseconds(plugin_config.scan_interval_ms),
        job_service, denylist, server_config, circuit_breakers, plugin_installer);

    try {
        agent.start();
    } catch (const std::exception&) {
        // CommandAgent::start already reported the cause (e.g. address in use
        // or an invalid server.host); exit cleanly instead of std::terminate.
        return 1;
    }

    // Runs a previous server left queued/running can never finish now. Done
    // only once this server owns the port (a second instance that failed to
    // bind must not touch the live one's runs), and never to this process's
    // own runs.
    if (const auto n = job_service->store()->mark_interrupted_runs(
            "Interrupted: the server stopped before the run finished"); n > 0) {
        logger->warn("Marked " + std::to_string(n) +
                     " unfinished run(s) from a previous server as interrupted");
    }

    // Jobs saved before a validation rule existed fail every run; say so once.
    for (const auto& bad : job_service->invalid_jobs()) {
        if (bad.schedule_only) {
            logger->warn("Saved job '" + bad.name + "' (" + bad.id + ") is not run by its schedule: " +
                         bad.error + "; runs started with arguments still work");
        } else {
            logger->warn("Saved job '" + bad.name + "' (" + bad.id + ") is no longer a valid workflow and "
                         "every run of it will fail; edit or delete it: " + bad.error);
        }
    }

    // Cron scheduler (Phase 3): fire enabled jobs whose schedule_cron is due.
    std::unique_ptr<Jobs::JobScheduler> scheduler;
    const bool scheduler_enabled = config.get_bool("jobs.scheduler_enabled", true);
    const auto scheduler_tick =
        std::chrono::seconds(config.get_int("jobs.scheduler_tick_seconds", 30));
    if (scheduler_enabled) {
        scheduler = std::make_unique<Jobs::JobScheduler>(job_service, runs, logger, scheduler_tick);
        scheduler->start();
    }

    const auto admin_account = agent.admin_account();
    const bool admin_on = admin_config.enabled && admin_account->serves() && plugins && discovery;

    std::cout << "[Orcha] Listening on http://" << server_config.host
              << ":" << server_config.port << "/\n";
    std::cout << "[Orcha] Available endpoints:\n";
    std::cout << "  GET  /          - Health check\n";
    std::cout << "  POST /workflow  - Submit a workflow run (202; poll /workflow/runs/{id})"
              << (!server_config.api_token.empty() ? " (Bearer token)"
                  : server_config.is_loopback() ? " (local clients only)"
                  : " (DISABLED: set server.api_token)") << "\n";
    std::cout << "  GET  /commands  - List commands\n";
    std::cout << "  GET  /swagger   - API documentation\n";
    if (admin_on) {
        using Mode = Agent::AdminAccount::Mode;
        const auto mode = admin_account->mode();
        std::cout << "  GET  /admin     - Admin dashboard"
                  << (mode == Mode::Open ? " (no login: loopback only)"
                      : mode == Mode::Setup ? " (FIRST RUN: open it to create the admin account)"
                      : " (admin login)") << "\n";
        std::cout << "  *    /api/plugins - Plugin admin API\n";
        std::cout << "  *    /api/circuit-breakers - Circuit breaker state/reset\n";
        std::cout << "  *    /api/jobs, /api/runs - Jobs and run history admin API\n";
    } else {
        std::cout << "  (admin dashboard disabled - see logs)\n";
    }
    if (scheduler) {
        std::cout << "  [scheduler] cron scheduling active (tick "
                  << scheduler_tick.count() << "s)\n";
    }
    // Wait for shutdown: SIGTERM/SIGINT, or Enter on an interactive stdin. In a
    // detached environment (Docker `up -d`, systemd, nohup) stdin is closed and
    // only signals apply. Signals are delivered through asio::signal_set, which
    // handles them outside signal context (a raw handler may only touch
    // lock-free atomics, so it cannot wake a waiting thread safely).
    // Shared ownership: the detached stdin thread may outlive this function.
    auto shutdown_ioc = std::make_shared<boost::asio::io_context>();
    boost::asio::signal_set signals(*shutdown_ioc, SIGINT, SIGTERM);
    std::string shutdown_reason = "stdin";
    signals.async_wait([&shutdown_reason, shutdown_ioc](const boost::system::error_code& ec, int sig) {
        if (!ec) {
            shutdown_reason = (sig == SIGINT) ? "SIGINT" : "SIGTERM";
        }
        shutdown_ioc->stop();
    });

    const bool interactive = orcha_isatty(orcha_fileno(stdin)) != 0;
    if (interactive) {
        std::cout << "[Orcha] Press Enter (or Ctrl-C) to exit...\n";
        std::thread([shutdown_ioc] {
            std::cin.get();
            boost::asio::post(*shutdown_ioc, [shutdown_ioc] { shutdown_ioc->stop(); });
        }).detach();
    } else {
        std::cout << "[Orcha] Running detached; send SIGTERM to exit.\n";
    }

    shutdown_ioc->run();   // returns on the first signal or Enter

    // Restore default dispositions: a second Ctrl-C now terminates immediately
    // if a graceful shutdown ever gets stuck.
    boost::system::error_code ignored;
    signals.clear(ignored);
    logger->info("Shutdown requested (" + shutdown_reason + ")");

    logger->info("Shutting down Orcha...");
    // Stop submitting; cancel every run (engines then skip rollback); stop the
    // run queue (queued runs are cancelled, runners joined); then drain the
    // HTTP server. Cancelling before runs->stop() makes the runs see a
    // shutdown, not a user cancel, so they are not rolled back.
    if (scheduler) scheduler->stop();
    run_cancel.request_stop();
    runs->stop();
    agent.stop();

    std::cout << "[Orcha] Shutdown complete.\n";
    return 0;
}

/**
 * @brief Keep this process's environment and memory from the programs its
 *        steps start: they run as the same user, so on Linux they could read
 *        /proc/<pid>/environ (admin password, API token, env secrets) or
 *        attach to it. Also turns off core dumps, which would hold the same.
 */
void hide_process_from_steps() {
#if defined(__linux__)
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        std::cerr << "[Orcha] Warning: could not hide the server process from workflow steps: "
                  << std::strerror(errno) << "\n";
    }
#endif
}

auto main(int argc, char* argv[]) -> int {
    using namespace Orcha;

    hide_process_from_steps();

    // Load configuration
    auto config = Config::YamlConfiguration::create_default();

    // Try to load from config file if it exists
    if (fs::exists("orcha.yaml")) {
        config->load_from_file("orcha.yaml");
    } else if (fs::exists("config/orcha.yaml")) {
        config->load_from_file("config/orcha.yaml");
    }

    // Apply environment variable overrides
    config->merge_environment("ORCHA_");

    // Validate the merged configuration before anything starts: errors exit 2
    // (a port of 70000 would otherwise wrap), warnings are reported.
    if (!Config::check_startup_config(*config, std::cerr)) {
        return 2;
    }

    // Create service locator and bootstrap services
    Core::ServiceLocator services;
    std::stop_source run_cancel;
    bootstrap_services(services, *config, run_cancel.get_token(), /*server_mode=*/argc <= 1);

    auto logger = services.get<Utils::ILogger>();
    logger->info("Starting Orcha v" + std::string(Orcha::kVersion) + "...");

    // Load plugins
    size_t plugin_count = load_plugins(services, *config, /*server_mode=*/argc <= 1);
    logger->info("Loaded " + std::to_string(plugin_count) + " plugins");

    // CLI mode if workflow path provided
    if (argc > 1) {
        int result = run_cli_mode(services, argv[1]);
        // Release all shared_ptrs before static destruction to avoid
        // destructor-order issues with Logger singleton
        services.clear();
        return result;
    }

    // Otherwise, run server mode
    int result = run_server_mode(services, *config, run_cancel);
    services.clear();
    return result;
}
