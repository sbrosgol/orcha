#pragma once

// Server-side secrets: {{secrets.<name>}} from a provider (files in a
// directory, environment variables), only for names a workflow lists in
// "secrets"; read at run start, masked like sensitive inputs.

#include "SensitiveInputsTests.hpp"
#include "../core/SecretProvider.hpp"
#include "Assertions.hpp"
#include "../config/ConfigValidator.hpp"
#include "../config/YamlConfiguration.hpp"
#include <cstdlib>
#include <sstream>
#include <sys/stat.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace Orcha::Tests {

    namespace secrets_t {

        constexpr const char* kValue = "s3cr3t-db-password";

        /// A fresh directory of secret files under the temp dir.
        struct SecretDir {
            std::filesystem::path path = std::filesystem::temp_directory_path() /
                ("orcha-secrets-" + std::to_string(::getpid()));
            SecretDir() {
                std::filesystem::remove_all(path);
                std::filesystem::create_directories(path);
            }
            ~SecretDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
            void write(const std::string& name, const std::string& value) const {
                std::ofstream(path / name, std::ios::binary) << value;
            }
        };

        /// Returns what IStepHost::secret() gives for params "name".
        class HostSecretCommand : public Core::ICommand {
        public:
            [[nodiscard]] std::string name() const override { return "host_secret"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json& params, const Core::ExecutionControl& control) override {
                const auto* host = control.host();
                const auto value = host ? host->secret(params.value("name", std::string())) : std::nullopt;
                return Json{{"found", value.has_value()}, {"value", value ? Json(*value) : Json(nullptr)}};
            }
        };

    } // namespace secrets_t

    inline void test_secret_providers() {
        using namespace Core;
        ORCHA_ASSERT(valid_secret_name("db_password"));
        ORCHA_ASSERT(valid_secret_name("db-password.v2"));
        for (const char* bad : {"", "../etc/passwd", "a/b", ".hidden", "-x", "1abc", "a b"}) {
            ORCHA_ASSERT(!valid_secret_name(bad));
        }
        ORCHA_ASSERT(!valid_secret_name(std::string(129, 'a')));

        secrets_t::SecretDir dir;
        dir.write("db", std::string(secrets_t::kValue) + "\n");    // written with echo
        dir.write("crlf", "v\r\n");
        dir.write("pem", "line1\nline2\n\n");                       // only one newline dropped
        dir.write("big", std::string(kMaxSecretBytes + 1, 'x'));
        std::filesystem::create_directories(dir.path / "sub");
        std::filesystem::create_symlink(dir.path / "db", dir.path / "linked");   // Kubernetes-style
        const DirectorySecretProvider files(dir.path);
        ORCHA_ASSERT_EQ(files.get("db"), std::optional<std::string>(secrets_t::kValue));
        ORCHA_ASSERT_EQ(files.get("crlf"), std::optional<std::string>("v"));
        ORCHA_ASSERT_EQ(files.get("pem"), std::optional<std::string>("line1\nline2\n"));
        ORCHA_ASSERT_EQ(files.get("linked"), std::optional<std::string>(secrets_t::kValue));
        const auto refused = [](const ISecretProvider& p, const char* name) {
            try { (void)p.get(name); } catch (const SecretReadError& ex) { return std::string(ex.what()); }
            return std::string("<not refused>");
        };
        ORCHA_ASSERT_EQ(refused(files, "big"), std::string("its file is larger than 64 KiB"));
        ORCHA_ASSERT_EQ(refused(files, "sub"), std::string("its entry is not a regular file"));
        ORCHA_ASSERT(!files.get("missing"));
        ORCHA_ASSERT(!files.get("../db"));    // never outside the directory

        // The server's own files are refused, also through a link.
        const auto key = dir.path / "server.key";
        dir.write("server.key", "0123abcd");
        std::filesystem::create_symlink(key, dir.path / "via-link");
        const DirectorySecretProvider guarded(dir.path, {key, dir.path / "absent.db"});
        ORCHA_ASSERT_EQ(refused(guarded, "server.key"),
                        std::string("it is a file the server itself uses, which workflows may not read"));
        ORCHA_ASSERT_EQ(refused(guarded, "via-link"),
                        std::string("it is a file the server itself uses, which workflows may not read"));
        ORCHA_ASSERT_EQ(guarded.get("db"), std::optional<std::string>(secrets_t::kValue));   // others still work

        ORCHA_ASSERT_EQ(EnvSecretProvider::variable_for("APP_SECRET_", "db-password.v2"),
                        std::string("APP_SECRET_DB_PASSWORD_V2"));
        ::setenv("ORCHATEST_SECRET_API_KEY", "from-env", 1);
        const EnvSecretProvider env("ORCHATEST_SECRET_");
        ORCHA_ASSERT_EQ(env.get("api_key"), std::optional<std::string>("from-env"));
        ORCHA_ASSERT(!env.get("nope"));
        // Never a configuration variable, whatever the prefix and name.
        ::setenv("ORCHA_TESTONLY_TOKEN", "config-value", 1);
        ORCHA_ASSERT(!EnvSecretProvider("ORCHA").get("_testonly.token"));
        ORCHA_ASSERT(!EnvSecretProvider("O").get("rcha_testonly_token"));
        ORCHA_ASSERT(!EnvSecretProvider("").get("orcha_testonly_token"));
        ::unsetenv("ORCHA_TESTONLY_TOKEN");

        ::setenv("ORCHATEST_SECRET_DB", "env-loses", 1);
        const ChainSecretProvider chain({std::make_shared<DirectorySecretProvider>(dir.path),
                                         std::make_shared<EnvSecretProvider>("ORCHATEST_SECRET_")});
        ORCHA_ASSERT_EQ(chain.get("db"), std::optional<std::string>(secrets_t::kValue));   // files first
        ORCHA_ASSERT_EQ(chain.get("api_key"), std::optional<std::string>("from-env"));
        ORCHA_ASSERT(chain.describe().find("secrets.directory") != std::string::npos);
        ORCHA_ASSERT(chain.describe().find("ORCHATEST_SECRET_<NAME>") != std::string::npos);
        // A file that exists but cannot be used never falls back to the variable.
        ::setenv("ORCHATEST_SECRET_BIG", "stale-env", 1);
        ORCHA_ASSERT_EQ(refused(chain, "big"), std::string("its file is larger than 64 KiB"));
        if (::geteuid() != 0) {   // root reads anything
            dir.write("locked", "x1x2x3");
            ::chmod((dir.path / "locked").c_str(), 0);
            ::setenv("ORCHATEST_SECRET_LOCKED", "stale-env", 1);
            ORCHA_ASSERT_EQ(refused(chain, "locked"), std::string("its file cannot be read"));
            ::unsetenv("ORCHATEST_SECRET_LOCKED");
        }
        ::unsetenv("ORCHATEST_SECRET_BIG");
        ::unsetenv("ORCHATEST_SECRET_API_KEY");
        ::unsetenv("ORCHATEST_SECRET_DB");
        std::cout << "[PASS] test_secret_providers\n";
    }

    inline void test_secret_parsing() {
        using io::parse_error;
        const auto wf = [](Json secrets, Json params, Json outputs = nullptr) {
            Json j{{"secrets", std::move(secrets)}, {"steps", Json::array({sens::spy(std::move(params))})}};
            if (!outputs.is_null()) j["outputs"] = std::move(outputs);
            return j;
        };
        ORCHA_ASSERT_EQ(parse_error(wf({"db"}, {{"p", "{{secrets.db}}"}})), std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(wf("db", Json::object())), std::string("'secrets' must be an array of secret names"));
        ORCHA_ASSERT(parse_error(wf({"../x"}, Json::object())).rfind("'secrets' entries must be names", 0) == 0);
        ORCHA_ASSERT_EQ(parse_error(wf({"db", "db"}, Json::object())), std::string("'secrets' lists 'db' twice"));
        ORCHA_ASSERT_EQ(parse_error(wf({"db"}, {{"p", "{{secrets.other}}"}})),
                        std::string("Step 1 (steps[0]) refers to secret 'other' ({{secrets.other}}), but the "
                                    "workflow does not list it in \"secrets\""));
        ORCHA_ASSERT_EQ(parse_error(wf({"db"}, Json::object(), {{"o", "x{{secrets.db}}"}})),
                        std::string("Output 'o' refers to secret 'db': outputs are returned to callers, so they "
                                    "cannot hold secrets"));
        // Without the key: plain text (stored jobs predate secrets).
        ORCHA_ASSERT_EQ(parse_error(Json{{"steps", Json::array({sens::spy({{"p", "${{secrets.TOKEN}}"}})})}}),
                        std::string("<accepted>"));
        std::cout << "[PASS] test_secret_parsing\n";
    }

    inline void test_secret_runs() {
        resilience::Fixture fx;
        auto spy = std::make_shared<sens::SpyCommand>();
        ORCHA_ASSERT(fx.registry->register_command(spy));
        ORCHA_ASSERT(fx.registry->register_command(std::make_shared<secrets_t::HostSecretCommand>()));
        secrets_t::SecretDir dir;
        dir.write("db", secrets_t::kValue);
        dir.write("unlisted", "never-given-out");
        auto logger = std::make_shared<Mocks::MockLogger>();
        Workflow::EngineOptions options;
        options.secrets = std::make_shared<Core::DirectorySecretProvider>(dir.path);
        Workflow::WorkflowEngine engine(fx.registry, std::make_shared<Workflow::SyncStepExecutor>(), logger, options);
        const auto leaks = [](const std::string& text) { return text.find(secrets_t::kValue) != std::string::npos; };

        const Json wf{{"secrets", {"db"}},
                      {"steps", Json::array({sens::spy({{"t", "{{secrets.db}}"}, {"url", "pg://app:{{secrets.db}}@db"}}),
                                             Json{{"command", "host_secret"}, {"params", {{"name", "db"}}}},
                                             Json{{"command", "host_secret"}, {"params", {{"name", "unlisted"}}}},
                                             sens::spy({{"t", "{{step1.output.got.t}}"}, {"fail", true}})})}};
        auto run = engine.execute(Workflow::WorkflowDefinition::from_json(wf));
        ORCHA_ASSERT(!run.success);   // step 4 fails, with the value in its error
        // Steps got the real value, and plugins the listed secret only.
        ORCHA_ASSERT_EQ(spy->seen.at(0).at("t"), Json(secrets_t::kValue));
        ORCHA_ASSERT_EQ(spy->seen.at(0).at("url"), Json(std::string("pg://app:") + secrets_t::kValue + "@db"));
        ORCHA_ASSERT_EQ(spy->seen.at(1).at("t"), Json(secrets_t::kValue));
        ORCHA_ASSERT_EQ(run.step_results.at(1).output.at("found"), Json(true));
        ORCHA_ASSERT_EQ(run.step_results.at(2).output.at("found"), Json(false));
        // Nothing the run reports or logs holds it.
        ORCHA_ASSERT_EQ(run.step_results.at(0).output.at("got").at("url"), Json("pg://app:***@db"));
        ORCHA_ASSERT_EQ(run.step_results.at(1).output.at("value"), Json("***"));
        ORCHA_ASSERT(!leaks(run.to_json().dump()));
        ORCHA_ASSERT(!leaks(run.error_message));
        for (const auto& e : logger->get_entries()) ORCHA_ASSERT(!leaks(e.message));

        // A missing secret fails the run before any step, naming where it was looked for.
        spy->seen.clear();
        const Json missing{{"secrets", {"db", "absent"}}, {"steps", Json::array({sens::spy({{"t", "{{secrets.db}}"}})})}};
        auto no = engine.execute(Workflow::WorkflowDefinition::from_json(missing));
        ORCHA_ASSERT(!no.success);
        // The caller is not told the server's paths; the log is.
        ORCHA_ASSERT_EQ(no.error_message,
                        std::string("Secret 'absent' is not available (the server log says where it was looked for)"));
        ORCHA_ASSERT(no.error_message.find(dir.path.string()) == std::string::npos);
        bool logged_where = false;
        for (const auto& e : logger->get_entries()) {
            logged_where = logged_where || (e.message.find("'absent'") != std::string::npos &&
                                            e.message.find(dir.path.string()) != std::string::npos);
        }
        ORCHA_ASSERT(logged_where);
        ORCHA_ASSERT(spy->seen.empty());
        // An unusable secret also fails before any step.
        dir.write("huge", std::string(Core::kMaxSecretBytes + 1, 'h'));
        auto unusable = engine.execute(Workflow::WorkflowDefinition::from_json(
            Json{{"secrets", {"huge"}}, {"steps", Json::array({sens::spy({{"t", "x"}})})}}));
        ORCHA_ASSERT_EQ(unusable.error_message, std::string("Secret 'huge' cannot be used: its file is larger than 64 KiB"));
        ORCHA_ASSERT(spy->seen.empty());
        // No provider configured at all.
        Workflow::WorkflowEngine bare(fx.registry, std::make_shared<Workflow::SyncStepExecutor>());
        auto none = bare.execute(Workflow::WorkflowDefinition::from_json(missing));
        ORCHA_ASSERT(none.error_message.find("no secrets provider is configured") != std::string::npos);

        // A rotated value is used by the next run.
        dir.write("db", "rotated-value-2");
        auto rotated = engine.execute(Workflow::WorkflowDefinition::from_json(
            Json{{"secrets", {"db"}}, {"steps", Json::array({sens::spy({{"t", "{{secrets.db}}"}})})}}));
        ORCHA_ASSERT(rotated.success);
        ORCHA_ASSERT_EQ(spy->seen.back().at("t"), Json("rotated-value-2"));
        ORCHA_ASSERT_EQ(rotated.step_results.at(0).output.at("got").at("t"), Json("***"));
        dir.write("db", secrets_t::kValue);

        // Also as it appears inside JSON text, such as a step that prints JSON.
        dir.write("key", "line one\nsays \"hi\"");
        auto escaped = engine.execute(Workflow::WorkflowDefinition::from_json(
            Json{{"secrets", {"key"}}, {"steps", Json::array({sens::spy({{"t", R"({"k":"line one\nsays \"hi\""})"}})})}}));
        ORCHA_ASSERT_EQ(escaped.step_results.at(0).output.at("got").at("t"), Json(R"({"k":"***"})"));

        // Without a "secrets" key: plain text, nothing read.
        auto plain = engine.execute(Workflow::WorkflowDefinition::from_json(
            Json{{"steps", Json::array({sens::spy({{"t", "{{secrets.db}}"}})})}}));
        ORCHA_ASSERT(plain.success);
        ORCHA_ASSERT_EQ(spy->seen.back().at("t"), Json("{{secrets.db}}"));
        std::cout << "[PASS] test_secret_runs\n";
    }

    inline void test_secret_nested_run_job() {
        resilience::Fixture fx;
        auto spy = std::make_shared<sens::SpyCommand>();
        ORCHA_ASSERT(fx.registry->register_command(spy));
        secrets_t::SecretDir dir;
        dir.write("db", secrets_t::kValue);
        Workflow::EngineOptions options;
        options.secrets = std::make_shared<Core::DirectorySecretProvider>(dir.path);
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto registry = fx.registry;
        auto service = std::make_shared<Jobs::JobService>(store, [registry, options] {
            return std::make_shared<Workflow::WorkflowEngine>(registry, std::make_shared<Workflow::SyncStepExecutor>(),
                                                              nullptr, options);
        });
        ORCHA_ASSERT(registry->register_command(std::make_shared<Jobs::RunJobCommand>(service)));
        // The parent passes its secret to a child with a plain input.
        Jobs::JobDefinition child;
        child.name = "child";
        child.definition = Json{{"inputs", {{"pw", {{"type", "string"}}}}},
                                {"steps", Json::array({sens::spy({{"t", "{{inputs.pw}}"}})})}};
        ORCHA_ASSERT(store->create_job(child));
        Jobs::JobDefinition parent;
        parent.name = "parent";
        parent.schedule_cron = "0 3 * * *";   // scheduled: no arguments needed
        parent.definition = Json{{"secrets", {"db"}},
                                 {"steps", Json::array({Json{{"command", "run_job"},
                                     {"params", {{"job", "child"}, {"arguments", {{"pw", "{{secrets.db}}"}}}}}}})}};
        ORCHA_ASSERT(store->create_job(parent));
        ORCHA_ASSERT(Jobs::JobService::schedule_error(parent, Workflow::WorkflowDefinition::from_json(parent.definition))
                         == std::nullopt);
        auto run = service->run_job(parent.id, "schedule");
        ORCHA_ASSERT(run && run->status == "success");
        ORCHA_ASSERT_EQ(spy->seen.at(0).at("t"), Json(secrets_t::kValue));
        const auto children = store->list_runs(child.id, 5);
        ORCHA_ASSERT_EQ(children.size(), static_cast<size_t>(1));
        ORCHA_ASSERT_EQ(children[0].inputs, (Json{{"pw", "***"}}));
        for (const auto& r : store->list_runs(std::nullopt, 20)) {
            ORCHA_ASSERT(r.to_json().dump().find(secrets_t::kValue) == std::string::npos);
        }

        // Parent and child list the same secret: the child's outputs reach the
        // parent with the real value (the parent masks what it stores), as
        // run_job returns real values.
        Jobs::JobDefinition child2;
        child2.name = "child2";
        child2.definition = Json{{"secrets", {"db"}},
                                 {"steps", Json::array({sens::spy({{"t", "Bearer {{secrets.db}}"}})})},
                                 {"outputs", {{"auth", "{{step1.output.got.t}}"}}}};
        ORCHA_ASSERT(store->create_job(child2));
        auto* host_spy = spy.get();
        Jobs::JobDefinition parent2;
        parent2.name = "parent2";
        parent2.definition = Json{{"secrets", {"db"}},
                                  {"steps", Json::array({Json{{"command", "run_job"}, {"params", {{"job", "child2"}}}},
                                                         sens::spy({{"t", "{{step1.output.outputs.auth}}"}})})}};
        ORCHA_ASSERT(store->create_job(parent2));
        auto run2 = service->run_job(parent2.id, "manual");
        ORCHA_ASSERT(run2 && run2->status == "success");
        ORCHA_ASSERT_EQ(host_spy->seen.back().at("t"), Json(std::string("Bearer ") + secrets_t::kValue));
        ORCHA_ASSERT(run2->to_json().dump().find(secrets_t::kValue) == std::string::npos);
        std::cout << "[PASS] test_secret_nested_run_job\n";
    }

    // User decision: only stored jobs may declare secrets.
    inline void test_secrets_stored_jobs_only() {
        resilience::Fixture fx;
        auto spy = std::make_shared<sens::SpyCommand>();
        ORCHA_ASSERT(fx.registry->register_command(spy));
        secrets_t::SecretDir dir;
        dir.write("db", secrets_t::kValue);
        Workflow::EngineOptions options;
        options.secrets = std::make_shared<Core::DirectorySecretProvider>(dir.path);
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto registry = fx.registry;
        auto service = std::make_shared<Jobs::JobService>(store, [registry, options] {
            return std::make_shared<Workflow::WorkflowEngine>(registry, std::make_shared<Workflow::SyncStepExecutor>(),
                                                              nullptr, options);
        });
        auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
        const Json def{{"secrets", {"db"}}, {"steps", Json::array({sens::spy({{"t", "{{secrets.db}}"}})})}};

        // POST /workflow: 400, nothing queued or run.
        Agent::Routes::WorkflowRoute route(runs);
        auto resp = route.handle(resilience::json_request("POST", "/workflow", def));
        ORCHA_ASSERT_EQ(resp.status, Agent::status::BadRequest);
        ORCHA_ASSERT(resp.body.find("can only be declared by a stored job") != std::string::npos);
        ORCHA_ASSERT(store->list_runs(std::nullopt, 10).empty());

        // An ad-hoc run that reaches the service anyway fails before any step.
        Jobs::RunRecord adhoc;
        adhoc.trigger = "api";
        ORCHA_ASSERT(store->insert_run(adhoc));
        auto failed = service->execute(adhoc, def);
        ORCHA_ASSERT_EQ(failed.status, std::string(Jobs::run_status::Failed));
        ORCHA_ASSERT_EQ(failed.error, std::string(Workflow::kSecretsNeedStoredJob));
        ORCHA_ASSERT(spy->seen.empty());

        // The same definition as a stored job runs, with the value.
        Jobs::JobDefinition job;
        job.name = "uses-secret";
        job.definition = def;
        ORCHA_ASSERT(store->create_job(job));
        auto ok = service->run_job(job.id, "manual");
        ORCHA_ASSERT(ok && ok->status == "success");
        ORCHA_ASSERT_EQ(spy->seen.back().at("t"), Json(secrets_t::kValue));
        runs->stop();
        std::cout << "[PASS] test_secrets_stored_jobs_only\n";
    }

    inline void test_secret_config_validation() {
        secrets_t::SecretDir dir;
        const auto check = [](const std::string& yaml) {
            Config::YamlConfiguration c;
            c.load_from_string(yaml);
            std::ostringstream out;
            const bool ok = Config::check_startup_config(c, out);
            return std::make_pair(ok, out.str());
        };
        const std::string d = dir.path.string();
        // The server secret inside secrets.directory: refused at start.
        auto [k1, t1] = check("secrets:\n  directory: \"" + d + "\"\njobs:\n  secret_file: \"" + d + "/server.key\"\n");
        ORCHA_ASSERT(!k1 && t1.find("Holds the server secret") != std::string::npos);
        auto [k2, t2] = check("secrets:\n  directory: \"" + d + "\"\njobs:\n  db_path: \"" + d + "/jobs.db\"\n");
        ORCHA_ASSERT(!k2 && t2.find("Holds the server secret") != std::string::npos);
        auto [k3, t3] = check("secrets:\n  directory: \"" + d + "\"\njobs:\n  db_path: \"" + d + "/../jobs.db\"\n");
        ORCHA_ASSERT(k3);
        // A prefix that reaches configuration variables: refused.
        for (const char* p : {"ORCHA_", "ORCHA_X_", "ORCHA", "O"}) {
            auto [ok, text] = check(std::string("secrets:\n  env_prefix: \"") + p + "\"\n");
            ORCHA_ASSERT(!ok && text.find("Overlaps ORCHA_") != std::string::npos);
        }
        auto [k4, t4] = check("secrets:\n  env_prefix: \"APP_SECRET_\"\n");
        ORCHA_ASSERT(k4);
        std::cout << "[PASS] test_secret_config_validation\n";
    }

    inline void run_secrets_tests() {
        std::cout << "\n-- Secrets --\n";
        test_secret_providers();
        test_secret_parsing();
        test_secret_runs();
        test_secret_nested_run_job();
        test_secrets_stored_jobs_only();
        test_secret_config_validation();
    }

} // namespace Orcha::Tests
