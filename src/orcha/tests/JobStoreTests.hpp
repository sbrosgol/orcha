//
// JobStoreTests.hpp - Tests for the jobs subsystem (Phase 2)
//
// Exercises SqliteJobStore against an in-memory database, JobRoute path
// matching, and job-to-job linking via the run_job command.
//
// Uses ORCHA_ASSERT (always-on) rather than <cassert>'s assert(): Release
// builds define NDEBUG, which turns assert() into a no-op that does NOT even
// evaluate its argument — so any side-effecting check (create_job, etc.) would
// silently not run.
//

#pragma once

#include "TestFixtures.hpp"   // ORCHA_ASSERT (throws on failure, NDEBUG-proof)
#include "../jobs/SqliteJobStore.hpp"
#include "../utils/FileMode.hpp"
#include "../jobs/JobService.hpp"
#include "../jobs/RunQueue.hpp"
#include "../jobs/RunJobCommand.hpp"
#include "../jobs/JobScheduler.hpp"
#include "../agent/routes/JobRoute.hpp"
#include "../core/CommandRegistry.hpp"
#include "../workflow/WorkflowEngine.hpp"
#include "mocks/MockCommandRegistry.hpp"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace Orcha::Tests {

    inline Jobs::JobDefinition make_job(const std::string& name) {
        Jobs::JobDefinition d;
        d.name = name;
        d.description = "test job";
        d.definition = Orcha::Json::parse(
            R"({"steps":[{"command":"echo","params":{"message":"a"}},)"
            R"({"command":"echo","params":{"message":"{{step1.output.message}}"}}]})");
        return d;
    }

    // The database (job definitions, step outputs) was created readable by
    // every user of the host.
    inline void test_job_database_is_private() {
#if !defined(_WIN32)
        namespace fs = std::filesystem;
        const auto dir = fs::temp_directory_path() / ("orcha-db-mode-" + Jobs::generate_id());
        fs::create_directories(dir);
        const auto db = (dir / "jobs.db").string();
        const auto mode = [](const std::string& path) { return static_cast<int>(fs::status(path).permissions()); };
        const auto check = [&] {
            Jobs::SqliteJobStore store(db);
            auto job = make_job("private");
            ORCHA_ASSERT(store.create_job(job));
            for (const char* suffix : {"", "-wal", "-shm"}) ORCHA_ASSERT_EQ(mode(db + suffix), 0600);
        };
        check();                                        // new
        const auto open_up = [](const std::string& path) { fs::permissions(path, fs::perms{0644}); };
        open_up(db);
        for (const char* suffix : {"-wal", "-shm"}) {   // as an older version left them after a crash
            std::ofstream(db + suffix).flush();
            open_up(db + suffix);
        }
        {
            Jobs::SqliteJobStore store(db);
            ORCHA_ASSERT_EQ(store.list_jobs().size(), static_cast<size_t>(1));   // still opens, data intact
            for (const char* suffix : {"", "-wal", "-shm"}) ORCHA_ASSERT_EQ(mode(db + suffix), 0600);
        }
        fs::permissions(db, fs::perms{0400});           // stricter: never loosened
        ORCHA_ASSERT_FALSE(static_cast<bool>(Utils::limit_mode(db, Utils::kOwnerOnly)));
        ORCHA_ASSERT_EQ(mode(db), 0400);
        fs::remove_all(dir);
        std::cout << "[PASS] test_job_database_is_private\n";
#else
        std::cout << "[SKIP] test_job_database_is_private\n";
#endif
    }

    inline void test_job_store_crud() {
        Jobs::SqliteJobStore store(":memory:");

        auto job = make_job("alpha");
        ORCHA_ASSERT(store.create_job(job));
        ORCHA_ASSERT(!job.id.empty());
        ORCHA_ASSERT(!job.created_at.empty());

        auto got = store.get_job(job.id);
        ORCHA_ASSERT(got && got->name == "alpha");
        ORCHA_ASSERT(got->definition.at("steps").size() == 2);

        auto byName = store.get_job_by_name("alpha");
        ORCHA_ASSERT(byName && byName->id == job.id);

        ORCHA_ASSERT(store.list_jobs().size() == 1);

        job.description = "updated";
        job.enabled = false;
        ORCHA_ASSERT(store.update_job(job));
        ORCHA_ASSERT(store.get_job(job.id)->description == "updated");
        ORCHA_ASSERT(store.get_job(job.id)->enabled == false);

        ORCHA_ASSERT(store.delete_job(job.id));
        ORCHA_ASSERT(!store.get_job(job.id));
        ORCHA_ASSERT(!store.delete_job(job.id));

        std::cout << "[PASS] test_job_store_crud\n";
    }

    inline void test_job_store_name_unique() {
        Jobs::SqliteJobStore store(":memory:");
        auto a = make_job("dup");
        auto b = make_job("dup");
        ORCHA_ASSERT(store.create_job(a));
        ORCHA_ASSERT(!store.create_job(b));   // duplicate name violates UNIQUE
        ORCHA_ASSERT(store.list_jobs().size() == 1);
        std::cout << "[PASS] test_job_store_name_unique\n";
    }

    inline void test_job_store_runs() {
        Jobs::SqliteJobStore store(":memory:");
        auto job = make_job("withruns");
        ORCHA_ASSERT(store.create_job(job));

        Jobs::RunRecord r1;
        r1.job_id = job.id; r1.trigger = "manual"; r1.status = "success";
        r1.result = Orcha::Json::array();
        ORCHA_ASSERT(store.insert_run(r1));
        ORCHA_ASSERT(!r1.id.empty());

        Jobs::RunRecord r2;  // ad-hoc (no job id)
        r2.trigger = "api"; r2.status = "failed"; r2.error = "boom";
        ORCHA_ASSERT(store.insert_run(r2));

        ORCHA_ASSERT(store.list_runs(job.id, 50).size() == 1);
        ORCHA_ASSERT(store.list_runs(std::nullopt, 50).size() == 2);

        auto got = store.get_run(r2.id);
        ORCHA_ASSERT(got && got->status == "failed" && got->error == "boom" && !got->job_id);

        std::cout << "[PASS] test_job_store_runs\n";
    }

    inline void test_job_route_can_handle() {
        Agent::Routes::JobRoute route(nullptr, nullptr); // can_handle does not deref service
        ORCHA_ASSERT(route.can_handle("GET", "/api/jobs"));
        ORCHA_ASSERT(route.can_handle("POST", "/api/jobs"));
        ORCHA_ASSERT(route.can_handle("GET", "/api/jobs/abc"));
        ORCHA_ASSERT(route.can_handle("POST", "/api/jobs/abc/run"));
        ORCHA_ASSERT(route.can_handle("GET", "/api/jobs/abc/runs"));
        ORCHA_ASSERT(route.can_handle("GET", "/api/runs"));
        ORCHA_ASSERT(route.can_handle("GET", "/api/runs/xyz"));
        ORCHA_ASSERT(!route.can_handle("GET", "/api/plugins"));
        ORCHA_ASSERT(!route.can_handle("GET", "/api/jobsX"));
        std::cout << "[PASS] test_job_route_can_handle\n";
    }

    inline void test_run_job_linking() {
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto registry = std::make_shared<Core::CommandRegistry>();

        // Mock "echo" command: returns { echoed: <message> }.
        ORCHA_ASSERT(registry->register_command(std::make_shared<Mocks::MockCommand>("echo",
            [](const Orcha::Json& p){
                Orcha::Json o = Orcha::Json::object();
                o["echoed"] = p.contains("message")
                    ? p.at("message") : Orcha::Json("");
                return o;
            })));

        auto factory = [registry]() -> std::shared_ptr<Workflow::IWorkflowEngine> {
            return std::make_shared<Workflow::WorkflowEngine>(
                registry, std::make_shared<Workflow::SyncStepExecutor>(), nullptr);
        };
        auto service = std::make_shared<Jobs::JobService>(store, factory, nullptr);
        ORCHA_ASSERT(registry->register_command(std::make_shared<Jobs::RunJobCommand>(service)));

        Jobs::JobDefinition leaf; leaf.name = "leaf";
        leaf.definition = Orcha::Json::parse(
            R"({"steps":[{"command":"echo","params":{"message":"hi"}}]})");
        ORCHA_ASSERT(store->create_job(leaf));

        // Parent runs leaf, then echoes a NESTED reference into the sub-job's
        // last step output -> also exercises the multi-level placeholder fix.
        Jobs::JobDefinition parent; parent.name = "parent";
        parent.definition = Orcha::Json::parse(
            R"({"steps":[{"command":"run_job","params":{"job":"leaf"}},)"
            R"({"command":"echo","params":{"message":"leaf said {{step1.output.last.echoed}}"}}]})");
        ORCHA_ASSERT(store->create_job(parent));

        auto run = service->run_job(parent.id, "manual");
        ORCHA_ASSERT(run && run->status == "success");
        ORCHA_ASSERT(run->result.is_array() && run->result.size() == 2);

        const auto& stepOut = run->result.at(0).at("output");
        ORCHA_ASSERT(stepOut.at("status").get<std::string>() == "success");
        // Nested placeholder {{step1.output.last.echoed}} must resolve fully.
        const auto& step2 = run->result.at(1).at("output");
        ORCHA_ASSERT(step2.at("echoed").get<std::string>() == "leaf said hi");

        // Self-referential job must fail via the cycle guard (not hang/crash).
        Jobs::JobDefinition loop; loop.name = "loop";
        loop.definition = Orcha::Json::parse(
            R"({"steps":[{"command":"run_job","params":{"job":"loop"}}]})");
        ORCHA_ASSERT(store->create_job(loop));
        auto looprun = service->run_job(loop.id, "manual");
        ORCHA_ASSERT(looprun && looprun->status == "failed");

        std::cout << "[PASS] test_run_job_linking\n";
    }

    inline void test_scheduler_fires() {
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto registry = std::make_shared<Core::CommandRegistry>();
        ORCHA_ASSERT(registry->register_command(std::make_shared<Mocks::MockCommand>("echo",
            [](const Orcha::Json&){ return Orcha::Json::object(); })));
        auto factory = [registry]() -> std::shared_ptr<Workflow::IWorkflowEngine> {
            return std::make_shared<Workflow::WorkflowEngine>(
                registry, std::make_shared<Workflow::SyncStepExecutor>(), nullptr);
        };
        auto service = std::make_shared<Jobs::JobService>(store, factory, nullptr);

        const auto def = Orcha::Json::parse(
            R"({"steps":[{"command":"echo","params":{}}]})");

        Jobs::JobDefinition on;   on.name = "tick"; on.enabled = true;
        on.schedule_cron = "* * * * *"; on.definition = def;
        ORCHA_ASSERT(store->create_job(on));

        Jobs::JobDefinition off;  off.name = "off"; off.enabled = false;  // disabled
        off.schedule_cron = "* * * * *"; off.definition = def;
        ORCHA_ASSERT(store->create_job(off));

        Jobs::JobDefinition noon; noon.name = "noon"; noon.enabled = true;
        noon.schedule_cron = "0 12 * * *"; noon.definition = def;
        ORCHA_ASSERT(store->create_job(noon));

        auto runs_queue = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 64});
        Jobs::JobScheduler sched(service, runs_queue, nullptr, std::chrono::seconds(30));

        auto utc = [](int y,int mo,int d,int h,int mi){
            std::tm t{}; t.tm_year=y-1900; t.tm_mon=mo-1; t.tm_mday=d; t.tm_hour=h; t.tm_min=mi;
            time_t e = timegm(&t); std::tm o{}; gmtime_r(&e,&o); return o; };

        // 00:00 -> only "tick" (enabled, matches); "off" disabled; "noon" not due.
        ORCHA_ASSERT(sched.evaluate(utc(2024,1,1,0,0)) == 1);
        ORCHA_ASSERT(sched.evaluate(utc(2024,1,1,0,0)) == 0);   // de-duped within the minute
        ORCHA_ASSERT(sched.evaluate(utc(2024,1,1,0,1)) == 1);   // new minute -> fires again
        ORCHA_ASSERT(sched.evaluate(utc(2024,1,1,12,0)) == 2);  // "tick" + "noon"

        auto runs = store->list_runs(on.id, 10);
        ORCHA_ASSERT(!runs.empty() && runs[0].trigger == "schedule");

        std::cout << "[PASS] test_scheduler_fires\n";
    }

    inline void test_named_step_reference() {
        auto registry = std::make_shared<Core::CommandRegistry>();
        // echo returns { echoed: <message> }
        ORCHA_ASSERT(registry->register_command(std::make_shared<Mocks::MockCommand>("echo",
            [](const Orcha::Json& p){
                Orcha::Json o = Orcha::Json::object();
                o["echoed"] = p.contains("message")
                    ? p.at("message") : Orcha::Json("");
                return o;
            })));

        Workflow::WorkflowEngine engine(
            registry, std::make_shared<Workflow::SyncStepExecutor>(), nullptr);

        // step 2 references step 1 BY NAME ("greet"), not by position.
        auto def = Workflow::WorkflowDefinition::from_json(
            Orcha::Json::parse(
                R"({"steps":[)"
                R"({"name":"greet","command":"echo","params":{"message":"hi"}},)"
                R"({"command":"echo","params":{"message":"got {{steps.greet.output.echoed}}"}}]})"));

        auto res = engine.execute(def);
        ORCHA_ASSERT(res.success);
        ORCHA_ASSERT(res.step_results.size() == 2);
        ORCHA_ASSERT(res.step_results[1].output.at("echoed").get<std::string>() == "got hi");

        // A reference to an unknown step name is an invalid definition (it
        // used to resolve silently to an empty string).
        bool rejected = false;
        try {
            (void)Workflow::WorkflowDefinition::from_json(Orcha::Json::parse(
                R"({"steps":[{"command":"echo","params":{"message":"x {{steps.nope.output.echoed}}"}}]})"));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        ORCHA_ASSERT(rejected);

        std::cout << "[PASS] test_named_step_reference\n";
    }

    // A mistyped field used to be skipped: {"enabled": "false"} created an
    // enabled, scheduled job. Now it is a 400 naming the field.
    inline void test_job_fields_are_strictly_typed() {
        using Jobs::JobDefinition;
        using Orcha::Json;
        const auto rejects = [](const Json& body, const std::string& expected) {
            try {
                (void)JobDefinition::from_json(body);
            } catch (const std::invalid_argument& ex) {
                if (std::string(ex.what()) != expected) {
                    throw std::runtime_error("got: " + std::string(ex.what()));
                }
                return true;
            }
            return false;
        };
        const Json steps = {{"steps", Json::array()}};
        ORCHA_ASSERT(rejects({{"name", "a"}, {"enabled", "false"}, {"definition", steps}},
                             "'enabled' must be true or false (got \"false\")"));
        ORCHA_ASSERT(rejects({{"name", "a"}, {"enabled", 0}}, "'enabled' must be true or false (got 0)"));
        ORCHA_ASSERT(rejects({{"name", 7}}, "'name' must be a string (got 7)"));
        ORCHA_ASSERT(rejects({{"name", "a"}, {"description", Json::array()}},
                             "'description' must be a string (got [])"));
        ORCHA_ASSERT(rejects({{"name", "a"}, {"schedule_cron", 5}},
                             "'schedule_cron' must be a cron string such as \"0 3 * * *\" (got 5)"));
        ORCHA_ASSERT(rejects({{"name", "a"}, {"definition", "steps: []"}},
                             "'definition' must be an object with a 'steps' array (got \"steps: []\")"));
        ORCHA_ASSERT(rejects({{"name", std::string(100, 'x')}, {"enabled", std::string(100, 'y')}},
                             "'enabled' must be true or false (got \"" + std::string(36, 'y') + "...)"));
        ORCHA_ASSERT(rejects(Json::array(), "a job must be an object"));

        // Absent fields keep the defaults; null optional strings are allowed.
        auto ok = JobDefinition::from_json({{"name", "a"}, {"description", nullptr},
                                            {"schedule_cron", nullptr}, {"definition", steps},
                                            {"x_unknown", 1}});
        ORCHA_ASSERT(ok.enabled && !ok.schedule_cron && ok.description.empty());

        // Through the API: 400, and nothing is created.
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto service = std::make_shared<Jobs::JobService>(
            store, [] { return std::shared_ptr<Workflow::IWorkflowEngine>{}; });
        auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
        Agent::Routes::JobRoute route(service, runs);
        Agent::HttpRequest req;
        req.method = "POST";
        req.path = "/api/jobs";
        req.headers.emplace_back("Content-Type", "application/json");
        req.body = R"({"name":"nightly","enabled":"false","schedule_cron":"0 3 * * *","definition":{"steps":[]}})";
        auto resp = route.handle(req);
        ORCHA_ASSERT_EQ(resp.status, Agent::status::BadRequest);
        ORCHA_ASSERT(Json::parse(resp.body)["error"] ==
                     "Invalid job: 'enabled' must be true or false (got \"false\")");
        ORCHA_ASSERT(!store->get_job_by_name("nightly").has_value());
        std::cout << "[PASS] test_job_fields_are_strictly_typed\n";
    }

    inline void run_job_store_tests() {
        std::cout << "\n-- Jobs (Phase 2) --\n";
        test_job_database_is_private();
        test_job_store_crud();
        test_job_store_name_unique();
        test_job_store_runs();
        test_job_route_can_handle();
        test_job_fields_are_strictly_typed();
        test_run_job_linking();
        test_named_step_reference();
        test_scheduler_fires();
    }

} // namespace Orcha::Tests
