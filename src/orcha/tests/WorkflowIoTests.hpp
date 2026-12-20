//
// WorkflowIoTests.hpp - Workflow inputs and outputs (WF's In/OutArguments):
// declarations, binding of "arguments", {{inputs...}} placeholders (typed when
// they are the whole value), outputs evaluated after success under the output
// limits, run_job arguments/outputs, and arguments/outputs encrypted at rest.
//

#pragma once

#include "ResilienceTests.hpp"
#include "../agent/routes/JobRoute.hpp"
#include "../agent/routes/WorkflowRoute.hpp"
#include "../jobs/FieldCipher.hpp"
#include "../jobs/JobScheduler.hpp"
#include "../jobs/JobService.hpp"
#include "../jobs/RunJobCommand.hpp"
#include "../jobs/RunQueue.hpp"
#include "../jobs/SqliteJobStore.hpp"
#include "../utils/YamlJson.hpp"

#include "Assertions.hpp"
#include <sqlite3.h>
#include <unistd.h>
#include <filesystem>
#include <iostream>
#include <string>

namespace Orcha::Tests {

    namespace io {

        /// Returns its params as {"got": params}.
        class EchoCommand : public Core::ICommand {
        public:
            std::atomic<int> calls{0};
            [[nodiscard]] std::string name() const override { return "echo_params"; }
            Json execute(const Json& params) override {
                ++calls;
                if (params.value("fail", false)) return Json{{"success", false}, {"error", "echo failed"}};
                return Json{{"got", params}};
            }
        };

        inline std::string parse_error(const Json& wf) {
            try {
                (void)Workflow::WorkflowDefinition::from_json(wf);
                return "<accepted>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            }
        }

        inline std::string bind_error(const Json& wf, const Json& arguments, std::size_t max = 1 << 20) {
            try {
                (void)Workflow::bind_inputs(Workflow::WorkflowDefinition::from_json(wf), arguments, max);
                return "<bound>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            }
        }

        inline Json echo(Json params) { return Json{{"command", "echo_params"}, {"params", std::move(params)}}; }

        struct Env {
            resilience::Fixture fx;
            std::shared_ptr<EchoCommand> echo_cmd = std::make_shared<EchoCommand>();
            Env() { (void)fx.registry->register_command(echo_cmd); }
        };

        inline std::string temp_db(const char* tag) {
            return (std::filesystem::temp_directory_path() /
                    ("orcha-io-" + std::string(tag) + "-" + std::to_string(::getpid()) + ".db")).string();
        }

        /// Text of column @p col of run @p id, read straight from the file.
        inline std::string raw_column(const std::string& path, const std::string& id, const char* col) {
            sqlite3* db = nullptr;
            ORCHA_ASSERT(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
            sqlite3_stmt* st = nullptr;
            const std::string sql = std::string("SELECT ") + col + " FROM runs WHERE id=?1";
            (void)sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr);
            sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            std::string out = "<no row>";
            if (sqlite3_step(st) == SQLITE_ROW) {
                const auto* p = sqlite3_column_text(st, 0);
                out = p ? reinterpret_cast<const char*>(p) : "<null>";
            }
            sqlite3_finalize(st);
            sqlite3_close(db);
            return out;
        }

        inline void exec_sql(const std::string& path, const std::string& sql) {
            sqlite3* db = nullptr;
            ORCHA_ASSERT(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
            ORCHA_ASSERT(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
        }

    } // namespace io

    inline void test_io_parsing() {
        using io::parse_error;
        const Json steps = Json::array({io::echo(Json::object())});
        const auto with = [&](Json extra) { extra["steps"] = steps; return extra; };
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", Json::array()}})),
                        std::string("'inputs' must be an object mapping input names to declarations"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"1bad", Json::object()}}}})),
                        std::string("'inputs.1bad': input names must match [A-Za-z_][A-Za-z0-9_]* (at most 64 characters)"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{std::string(65, 'a'), Json::object()}}}})).find("at most 64") !=
                            std::string::npos, true);
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"env", "string"}}}})),
                        std::string("'inputs.env' must be an object with optional type, default, description"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"env", {{"typ", "string"}}}}}})),
                        std::string("'inputs.env' has unknown key 'typ'; expected type, default, description, sensitive"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"env", {{"type", "str"}}}}}})),
                        std::string("'inputs.env.type' must be one of string, integer, number, boolean, object, array, any"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"n", {{"type", "integer"}, {"default", "1"}}}}}})),
                        std::string("'inputs.n.default' must be an integer"));
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", {{"n", {{"description", 3}}}}}})),
                        std::string("'inputs.n.description' must be a string"));
        ORCHA_ASSERT_EQ(parse_error(with({{"outputs", Json::array()}})),
                        std::string("'outputs' must be an object mapping output names to values"));
        ORCHA_ASSERT_EQ(parse_error(with({{"outputs", {{"a-b", 1}}}})).rfind("'outputs.a-b': output names must match", 0),
                        static_cast<size_t>(0));
        Json many = Json::object();
        for (int i = 0; i <= 100; ++i) many["i" + std::to_string(i)] = Json::object();
        ORCHA_ASSERT(parse_error(with({{"inputs", many}})).find("at most 100") != std::string::npos);

        // References: inputs must be declared; outputs may refer to any step.
        ORCHA_ASSERT_EQ(parse_error(Json{{"inputs", Json::object()}, {"steps", Json::array({io::echo({{"x", "{{inputs.nope}}"}})})}}),
                        std::string("Step 1 (steps[0]) refers to input 'nope' ({{inputs.nope}}), but the workflow declares no such input"));
        // Without an "inputs" key it is plain text, as before inputs existed
        // (stored jobs with e.g. GitHub Actions "${{inputs.x}}" keep parsing).
        ORCHA_ASSERT_EQ(parse_error(Json{{"steps", Json::array({io::echo({{"x", "echo ${{inputs.version}}"}})})},
                                         {"outputs", {{"o", "{{inputs.v}}"}}}}),
                        std::string("<accepted>"));
        // Values never live in a definition.
        ORCHA_ASSERT(parse_error(with({{"arguments", {{"x", 1}}}})).rfind("'arguments' is not part of a workflow definition", 0) == 0);
        ORCHA_ASSERT_EQ(parse_error(with({{"inputs", Json::object()}, {"outputs", {{"o", "{{inputs.nope.x}}"}}}})),
                        std::string("Output 'o' refers to input 'nope' ({{inputs.nope}}), but the workflow declares no such input"));
        ORCHA_ASSERT_EQ(parse_error(with({{"outputs", {{"image", {{"deep", "{{steps.bulid.output.x}}"}}}}}})),
                        std::string("Output 'image' refers to step 'bulid' ({{steps.bulid.output...}}), but no step has that name"));
        ORCHA_ASSERT_EQ(parse_error(with({{"outputs", {{"o", "{{step2.output}}"}}}})),
                        std::string("Output 'o' refers to step 2 ({{step2.output...}}), but the workflow has 1 step (counted from 1)"));
        ORCHA_ASSERT_EQ(parse_error(with({{"outputs", {{"o", "{{step0.output}}"}}}})),
                        std::string("Output 'o' refers to step 0 ({{step0.output...}}), but the workflow has 1 step (counted from 1)"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"inputs", {{"env", Json::object()}}},
                                         {"steps", Json::array({io::echo({{"x", "{{inputs.env}}"}}),
                                                                Json{{"command", "echo_params"}, {"name", "last"}}})},
                                         {"outputs", {{"a", "{{step2.output}}"}, {"b", "{{steps.last.output.got}}"},
                                                      {"c", "{{inputs.env}}"}}}}),
                        std::string("<accepted>"));

        // Declarations: no default = required; default null = optional; type
        // defaults to any.
        const auto def = Workflow::WorkflowDefinition::from_json(with(
            {{"inputs", {{"env", {{"type", "string"}}}, {"opt", {{"default", nullptr}}}, {"any", Json::object()}}}}));
        ORCHA_ASSERT(def.inputs.at("env").required());
        ORCHA_ASSERT(!def.inputs.at("opt").required());
        ORCHA_ASSERT(def.inputs.at("opt").default_value->is_null());
        ORCHA_ASSERT_EQ(def.inputs.at("any").type, std::string("any"));
        ORCHA_ASSERT_EQ(*Workflow::first_required_input(def), std::string("any"));

        // YAML: an empty "default:" is null, "3" stays a string, and both round-trip.
        const auto yaml = Utils::parse_yaml(
            "inputs:\n  opt: {default: }\n  n: {type: string, default: \"3\"}\n  flag: {type: string, default: 'yes'}\n"
            "steps:\n  - command: echo_params\noutputs:\n  r: \"{{inputs.n}}\"\n");
        const auto ydef = Workflow::WorkflowDefinition::from_json(yaml);
        ORCHA_ASSERT(ydef.inputs.at("opt").default_value->is_null());
        ORCHA_ASSERT_EQ(*ydef.inputs.at("n").default_value, Json("3"));
        ORCHA_ASSERT_EQ(*ydef.inputs.at("flag").default_value, Json("yes"));
        ORCHA_ASSERT_EQ(Utils::parse_yaml(Utils::json_to_yaml(yaml)), yaml);
        std::cout << "[PASS] test_io_parsing\n";
    }

    inline void test_io_binding() {
        const Json wf{{"inputs", {{"env", {{"type", "string"}}},
                                  {"replicas", {{"type", "integer"}, {"default", 1}, {"description", "pods"}}}}},
                      {"steps", Json::array({io::echo(Json::object())})}};
        using io::bind_error;
        ORCHA_ASSERT_EQ(bind_error(wf, Json::array()), std::string("'arguments' must be an object"));
        ORCHA_ASSERT_EQ(bind_error(wf, Json::object()), std::string("input 'env' is required"));
        ORCHA_ASSERT_EQ(bind_error(wf, Json{{"env", "p"}, {"evn", "x"}}),
                        std::string("unknown input 'evn'; the workflow declares: env, replicas"));
        ORCHA_ASSERT_EQ(bind_error(wf, Json{{"env", "p"}, {"replicas", "3"}}),
                        std::string("input 'replicas' must be an integer (got a string)"));
        // The value may be a secret: the message names its type, never the value.
        ORCHA_ASSERT_EQ(bind_error(wf, Json{{"env", 123456}}), std::string("input 'env' must be a string (got an integer)"));
        ORCHA_ASSERT_EQ(bind_error(wf, Json{{"env", "p"}, {"replicas", "hunter2-secret"}}).find("hunter2"),
                        std::string::npos);
        ORCHA_ASSERT_EQ(bind_error(Json{{"steps", Json::array()}}, Json{{"x", 1}}),
                        std::string("the workflow declares no inputs"));
        ORCHA_ASSERT_EQ(bind_error(wf, Json{{"env", std::string(100, 'x')}}, 50),
                        std::string("arguments are 123 bytes; the limit is 50 (workflow.max_step_output_bytes)"));

        const auto def = Workflow::WorkflowDefinition::from_json(wf);
        const Json bound = Workflow::bind_inputs(def, Json{{"env", "prod"}});
        ORCHA_ASSERT_EQ(bound, (Json{{"env", "prod"}, {"replicas", 1}}));
        ORCHA_ASSERT_EQ(Workflow::bind_inputs(def, bound), bound);   // idempotent

        // An optional typed input (default null): binds to null, binds again
        // (the engine binds a queued run's inputs once more), takes an explicit null.
        const auto opt = Workflow::WorkflowDefinition::from_json(
            Json{{"inputs", {{"tag", {{"type", "string"}, {"default", nullptr}}}}}, {"steps", Json::array()}});
        const Json once = Workflow::bind_inputs(opt, Json(nullptr));
        ORCHA_ASSERT_EQ(once, (Json{{"tag", nullptr}}));
        ORCHA_ASSERT_EQ(Workflow::bind_inputs(opt, once), once);
        ORCHA_ASSERT_EQ(Workflow::bind_inputs(opt, Json{{"tag", "v"}}), (Json{{"tag", "v"}}));
        ORCHA_ASSERT_EQ(bind_error(Json{{"inputs", {{"tag", {{"type", "string"}}}}}, {"steps", Json::array()}},
                                   Json{{"tag", nullptr}}),
                        std::string("input 'tag' must be a string (got null)"));   // required: null is not a string
        ORCHA_ASSERT(Workflow::bind_inputs(Workflow::WorkflowDefinition::from_json(Json{{"steps", Json::array()}}),
                                           Json(nullptr)).is_null());

        // The engine binds too: a bad call runs no step.
        io::Env env;
        auto result = env.fx.engine().execute(def, Json{{"replicas", 2}});
        ORCHA_ASSERT_FALSE(result.success);
        ORCHA_ASSERT_EQ(result.error_message, std::string("Invalid arguments: input 'env' is required"));
        ORCHA_ASSERT_EQ(env.echo_cmd->calls.load(), 0);
        std::cout << "[PASS] test_io_binding\n";
    }

    inline void test_io_placeholders_and_outputs() {
        io::Env env;
        const Json wf{
            {"inputs", {{"env", {{"type", "string"}}}, {"n", {{"type", "integer"}, {"default", 1}}},
                        {"cfg", {{"type", "object"}, {"default", {{"a", {{"b", true}}}}}}}}},
            {"steps", Json::array({
                Json{{"command", "echo_params"}, {"name", "first"},
                     {"params", {{"whole", "{{inputs.n}}"}, {"text", "n={{inputs.n}} env={{inputs.env}}"},
                                 {"obj", "{{inputs.cfg}}"}, {"path", "{{inputs.cfg.a.b}}"},
                                 {"missing", "{{inputs.cfg.zz}}"}, {"missing_text", "[{{inputs.cfg.zz}}]"}}}},
                io::echo({{"step_ref", "{{step1.output.got.whole}}"}, {"literal", "{{inputs.env}}"}})})},
            {"outputs", {{"whole_int", "{{step1.output.got.whole}}"}, {"by_name", "{{steps.first.output.got.obj}}"},
                         {"input", "{{inputs.n}}"}, {"text", "env {{inputs.env}}"},
                         {"nested", {{"list", Json::array({"{{inputs.cfg.a}}", 7})}}},
                         {"missing", "{{step2.output.nope}}"}}}};
        const auto def = Workflow::WorkflowDefinition::from_json(wf);
        // The argument looks like a placeholder: substituted literally, never re-scanned.
        auto result = env.fx.engine().execute(def, Json{{"env", "{{steps.first.output}}{{inputs.n}}"}, {"n", 3}});
        ORCHA_ASSERT(result.success);
        const Json got1 = result.step_results[0].output.at("got");
        ORCHA_ASSERT_EQ(got1.at("whole"), Json(3));                       // typed
        ORCHA_ASSERT_EQ(got1.at("text"), Json("n=3 env={{steps.first.output}}{{inputs.n}}"));
        ORCHA_ASSERT_EQ(got1.at("obj"), (Json{{"a", {{"b", true}}}}));
        ORCHA_ASSERT_EQ(got1.at("path"), Json(true));
        ORCHA_ASSERT(got1.at("missing").is_null());
        ORCHA_ASSERT_EQ(got1.at("missing_text"), Json("[]"));
        const Json got2 = result.step_results[1].output.at("got");
        ORCHA_ASSERT_EQ(got2.at("step_ref"), Json("3"));                  // step refs in params: text, as before
        ORCHA_ASSERT_EQ(got2.at("literal"), Json("{{steps.first.output}}{{inputs.n}}"));

        ORCHA_ASSERT_EQ(result.inputs, (Json{{"env", "{{steps.first.output}}{{inputs.n}}"}, {"n", 3},
                                             {"cfg", {{"a", {{"b", true}}}}}}));
        ORCHA_ASSERT_EQ(result.outputs.at("whole_int"), Json(3));         // typed in outputs
        ORCHA_ASSERT_EQ(result.outputs.at("by_name"), (Json{{"a", {{"b", true}}}}));
        ORCHA_ASSERT_EQ(result.outputs.at("input"), Json(3));
        ORCHA_ASSERT_EQ(result.outputs.at("text"), Json("env {{steps.first.output}}{{inputs.n}}"));
        ORCHA_ASSERT_EQ(result.outputs.at("nested"), (Json{{"list", Json::array({{{"b", true}}, 7})}}));
        ORCHA_ASSERT(result.outputs.at("missing").is_null());

        // A definition without inputs/outputs: nothing changes.
        auto plain = resilience::run(env.fx.engine(), Json{{"steps", Json::array({io::echo({{"x", "{{inputs}}"}})})}});
        ORCHA_ASSERT(plain.success && plain.inputs.is_null() && plain.outputs.is_null());
        ORCHA_ASSERT_EQ(plain.step_results[0].output.at("got").at("x"), Json("{{inputs}}"));
        auto literal = resilience::run(env.fx.engine(),
            Json{{"steps", Json::array({io::echo({{"x", "${{inputs.version}}"}, {"w", "{{inputs.version}}"}})})}});
        ORCHA_ASSERT(literal.success);
        ORCHA_ASSERT_EQ(literal.step_results[0].output.at("got").at("x"), Json("${{inputs.version}}"));
        ORCHA_ASSERT_EQ(literal.step_results[0].output.at("got").at("w"), Json("{{inputs.version}}"));

        // Numbers from inputs are substituted exactly.
        auto nums = env.fx.engine().execute(Workflow::WorkflowDefinition::from_json(
            Json{{"inputs", {{"f", Json::object()}, {"big", Json::object()}}},
                 {"steps", Json::array({io::echo({{"t", "{{inputs.f}} {{inputs.big}}"}})})}}),
            Json{{"f", 0.1}, {"big", 18446744073709551615ULL}});
        ORCHA_ASSERT_EQ(nums.step_results[0].output.at("got").at("t"), Json("0.1 18446744073709551615"));
        std::cout << "[PASS] test_io_placeholders_and_outputs\n";
    }

    inline void test_io_outputs_only_on_success_and_limited() {
        io::Env env;
        // Failure: outputs null, inputs kept.
        const Json failing{{"inputs", {{"x", {{"default", 1}}}}},
                           {"steps", Json::array({io::echo({{"fail", true}})})},
                           {"outputs", {{"o", "{{inputs.x}}"}}}};
        auto failed = resilience::run(env.fx.engine(), failing);
        ORCHA_ASSERT_FALSE(failed.success);
        ORCHA_ASSERT(failed.outputs.is_null());
        ORCHA_ASSERT_EQ(failed.inputs, (Json{{"x", 1}}));

        // Cancelled before it starts: outputs null.
        std::stop_source stop;
        Workflow::EngineOptions cancelled;
        cancelled.cancel = stop.get_token();
        stop.request_stop();
        auto c = resilience::run(env.fx.engine(cancelled),
                                 Json{{"steps", Json::array({io::echo(Json::object())})}, {"outputs", {{"o", 1}}}});
        ORCHA_ASSERT(!c.success && c.cancelled && c.outputs.is_null());

        // Outputs over the step limit fail the run (not cancelled) and roll back.
        Workflow::EngineOptions small;
        small.max_step_output_bytes = 200;
        const Json big{{"rollback", "reverse"},
                       {"steps", Json::array({resilience::step("undoable", {{"id", "u1"}}),
                                              io::echo({{"blob", std::string(120, 'b')}})})},
                       {"outputs", {{"a", "{{step2.output}}"}, {"b", "{{step2.output}}"}}}};
        auto over = resilience::run(env.fx.engine(small), big);
        ORCHA_ASSERT_FALSE(over.success);
        ORCHA_ASSERT_FALSE(over.cancelled);
        ORCHA_ASSERT(over.outputs.is_null());
        ORCHA_ASSERT(over.error_message.rfind("Run outputs are ", 0) == 0);
        ORCHA_ASSERT(over.error_message.find("(workflow.max_step_output_bytes)") != std::string::npos);
        ORCHA_ASSERT_EQ(env.fx.log->get(), std::vector<std::string>{"u1"});
        ORCHA_ASSERT_EQ(resilience::rollback_status(over.step_results[0]), std::string("rolled_back"));

        // ... and over what is left of the run's budget.
        Workflow::EngineOptions run_budget;
        run_budget.max_run_output_bytes = 300;
        auto over_run = resilience::run(env.fx.engine(run_budget),
            Json{{"steps", Json::array({io::echo({{"blob", std::string(120, 'b')}})})},
                 {"outputs", {{"a", "{{step1.output}}"}, {"b", "{{step1.output}}"}}}});
        ORCHA_ASSERT_FALSE(over_run.success);
        ORCHA_ASSERT(over_run.error_message.find("(workflow.max_run_output_bytes)") != std::string::npos);

        // A parallel step's output is final by the time outputs are evaluated.
        Json slow = resilience::step("wait", {{"ms", 60}});
        slow["parallel"] = true;
        slow["name"] = "slow";
        auto par = resilience::run(env.fx.engine(),
            Json{{"steps", Json::array({slow})}, {"outputs", {{"o", "{{steps.slow.output}}"}}}});
        ORCHA_ASSERT(par.success);
        ORCHA_ASSERT_EQ(par.outputs.at("o"), Json::object());
        std::cout << "[PASS] test_io_outputs_only_on_success_and_limited\n";
    }

    inline void test_io_field_cipher() {
        const Jobs::FieldCipher a("secret-a"), b("secret-b");
        const std::string sealed = a.seal(R"({"password":"hunter2"})", "run-1");
        ORCHA_ASSERT(sealed.rfind("enc:v1:", 0) == 0);
        ORCHA_ASSERT(sealed.find("hunter2") == std::string::npos);
        ORCHA_ASSERT_EQ(*a.open(sealed, "run-1"), std::string(R"({"password":"hunter2"})"));
        ORCHA_ASSERT(a.seal("x", "run-1") != a.seal("x", "run-1"));    // fresh nonce
        ORCHA_ASSERT(!b.open(sealed, "run-1"));                          // other key
        ORCHA_ASSERT(!a.open(sealed, "run-2"));                          // moved to another run
        std::string tampered = sealed;
        tampered[tampered.size() - 6] = tampered[tampered.size() - 6] == 'A' ? 'B' : 'A';
        ORCHA_ASSERT(!a.open(tampered, "run-1"));
        ORCHA_ASSERT(!a.open("{\"plain\":1}", "run-1"));
        ORCHA_ASSERT(!a.open("enc:v1:!!!!", "run-1"));
        ORCHA_ASSERT_EQ(*a.open(a.seal("", "r"), "r"), std::string());
        std::cout << "[PASS] test_io_field_cipher\n";
    }

    inline void test_io_store_encrypts_and_migrates() {
        const auto path = io::temp_db("store");
        std::filesystem::remove(path);
        // A v1 database (queued_at/owner, no inputs/outputs).
        io::exec_sql(path,
            "CREATE TABLE runs(id TEXT PRIMARY KEY, job_id TEXT, trigger TEXT NOT NULL, status TEXT NOT NULL,"
            " started_at TEXT, finished_at TEXT, result TEXT, error TEXT, queued_at TEXT, owner TEXT);"
            "INSERT INTO runs VALUES('old1',NULL,'api','success','2026-01-01T10:00:00Z','2026-01-01T10:00:01Z',"
            "'[]','','2026-01-01T10:00:00Z',NULL);"
            "PRAGMA user_version=1;");
        std::string id, other;
        {
            Jobs::SqliteJobStore store(path);
            store.set_field_secret("s3cret");
            auto old = store.get_run("old1");
            ORCHA_ASSERT(old && old->inputs.is_null() && old->outputs.is_null());
            ORCHA_ASSERT(old->to_json().contains("inputs") && old->to_json().at("inputs").is_null());

            Jobs::RunRecord run;
            run.trigger = "api";
            run.status = Jobs::run_status::Queued;
            run.inputs = Json{{"password", "hunter2"}};
            ORCHA_ASSERT(store.insert_run(run));
            id = run.id;
            run.status = Jobs::run_status::Success;
            run.outputs = Json{{"token", "tok-123"}};
            ORCHA_ASSERT(store.update_run(run));
            const auto back = store.get_run(id);
            ORCHA_ASSERT_EQ(back->inputs, (Json{{"password", "hunter2"}}));
            ORCHA_ASSERT_EQ(back->outputs, (Json{{"token", "tok-123"}}));
            ORCHA_ASSERT_EQ(store.list_runs(std::nullopt, 10).front().inputs, back->inputs);
            // Inputs are written once: an update without them keeps them.
            Jobs::RunRecord without = *back;
            without.inputs = Json(nullptr);
            without.inputs_stored = false;
            without.status = Jobs::run_status::Running;
            ORCHA_ASSERT(!store.update_run(without));   // already final: untouched anyway

            Jobs::RunRecord second;
            second.trigger = "api";
            second.status = Jobs::run_status::Queued;
            ORCHA_ASSERT(store.insert_run(second));
            other = second.id;
        }
        // At rest: sealed, never the plain value.
        const auto raw_in = io::raw_column(path, id, "inputs");
        const auto raw_out = io::raw_column(path, id, "outputs");
        ORCHA_ASSERT(raw_in.rfind("enc:v1:", 0) == 0 && raw_in.find("hunter2") == std::string::npos);
        ORCHA_ASSERT(raw_out.rfind("enc:v1:", 0) == 0 && raw_out.find("tok-123") == std::string::npos);
        ORCHA_ASSERT_EQ(io::raw_column(path, other, "inputs"), std::string("<null>"));
        ORCHA_ASSERT_EQ(io::raw_column(path, "old1", "inputs"), std::string("<null>"));
        // Copy the sealed value onto another run's row, or into the other
        // column of its own row: it does not open there.
        io::exec_sql(path, "UPDATE runs SET inputs=(SELECT inputs FROM runs WHERE id='" + id +
                           "') WHERE id='" + other + "'");
        io::exec_sql(path, "UPDATE runs SET outputs=inputs WHERE id='" + id + "'");
        {
            Jobs::SqliteJobStore same(path);   // reopening: already v2
            ORCHA_ASSERT(same.set_field_secret("s3cret"));
            ORCHA_ASSERT_EQ(same.get_run(id)->inputs, (Json{{"password", "hunter2"}}));
            ORCHA_ASSERT(same.get_run(id)->outputs.is_null());
            ORCHA_ASSERT(same.get_run(other)->inputs.is_null());
            Jobs::SqliteJobStore wrong(path);
            ORCHA_ASSERT_FALSE(wrong.set_field_secret("another"));   // the key check tells
            ORCHA_ASSERT(wrong.get_run(id)->inputs.is_null());
            ORCHA_ASSERT_EQ(wrong.get_run(id)->status, std::string("success"));

            // A process without the secret stores no inputs at all.
            Jobs::SqliteJobStore cli(path);
            cli.disable_field_storage();
            Jobs::RunRecord nested;
            nested.trigger = "nested";
            nested.status = Jobs::run_status::Running;
            nested.inputs = Json{{"password", "x"}};
            ORCHA_ASSERT(cli.insert_run(nested));
            ORCHA_ASSERT_EQ(io::raw_column(path, nested.id, "inputs"), std::string("<null>"));
        }
        {
            // A live run updated without inputs keeps the stored ones.
            Jobs::SqliteJobStore store(path);
            ORCHA_ASSERT(store.set_field_secret("s3cret"));
            Jobs::RunRecord live;
            live.trigger = "api";
            live.status = Jobs::run_status::Queued;
            live.inputs = Json{{"a", 1}};
            ORCHA_ASSERT(store.insert_run(live));
            const auto sealed_once = io::raw_column(path, live.id, "inputs");
            live.status = Jobs::run_status::Running;
            ORCHA_ASSERT(store.update_run(live));
            ORCHA_ASSERT_EQ(io::raw_column(path, live.id, "inputs"), sealed_once);   // not sealed again
            live.inputs = Json(nullptr);
            live.status = Jobs::run_status::Success;
            ORCHA_ASSERT(store.update_run(live));
            ORCHA_ASSERT_EQ(store.get_run(live.id)->inputs, (Json{{"a", 1}}));
        }
        sqlite3* db = nullptr;
        ORCHA_ASSERT(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        (void)sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &st, nullptr);
        ORCHA_ASSERT(sqlite3_step(st) == SQLITE_ROW);
        ORCHA_ASSERT_EQ(sqlite3_column_int(st, 0), 2);
        sqlite3_finalize(st);
        sqlite3_close(db);
        std::filesystem::remove(path);
        std::cout << "[PASS] test_io_store_encrypts_and_migrates\n";
    }

    inline void test_io_routes() {
        io::Env env;
        auto engine = std::make_shared<Workflow::WorkflowEngine>(env.fx.registry);
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto service = std::make_shared<Jobs::JobService>(store, [engine] { return engine; });
        auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
        Agent::Routes::WorkflowRoute route(runs, nullptr, {}, [service](const auto& d, const auto& a) {
            return service->bind_arguments(d, a);
        });
        const Json wf{{"inputs", {{"env", {{"type", "string"}}}, {"n", {{"type", "integer"}, {"default", 2}}}}},
                      {"steps", Json::array({io::echo({{"e", "{{inputs.env}}"}, {"n", "{{inputs.n}}"}})})},
                      {"outputs", {{"n", "{{step1.output.got.n}}"}}}};

        // Arguments beside the definition: bound, stored with the queued run, removed from it.
        Json body = wf;
        body["arguments"] = {{"env", "prod"}};
        auto reply = route.handle(resilience::json_request("POST", "/workflow", body));
        ORCHA_ASSERT_EQ(reply.status, Agent::status::Accepted);
        const auto id = Json::parse(reply.body).at("id").get<std::string>();
        ORCHA_ASSERT_EQ(Json::parse(reply.body).at("inputs"), (Json{{"env", "prod"}, {"n", 2}}));
        auto done = runs->wait(id, std::chrono::seconds(5));
        ORCHA_ASSERT(done && done->status == "success");
        ORCHA_ASSERT_EQ(done->outputs, (Json{{"n", 2}}));
        ORCHA_ASSERT_EQ(done->inputs, (Json{{"env", "prod"}, {"n", 2}}));

        // Bad arguments: 400, nothing queued, nothing run.
        const auto before = store->list_runs(std::nullopt, 100).size();
        const int calls = env.echo_cmd->calls.load();
        for (const Json& bad : {Json::object(), Json{{"env", 1}}, Json{{"env", "p"}, {"x", 1}}, Json("str")}) {
            Json b = wf;
            b["arguments"] = bad;
            auto r = route.handle(resilience::json_request("POST", "/workflow", b));
            ORCHA_ASSERT_EQ(r.status, Agent::status::BadRequest);
            ORCHA_ASSERT(Json::parse(r.body).at("error").get<std::string>().rfind("Invalid arguments: ", 0) == 0);
        }
        ORCHA_ASSERT_EQ(store->list_runs(std::nullopt, 100).size(), before);
        ORCHA_ASSERT_EQ(env.echo_cmd->calls.load(), calls);

        // Jobs: "Run now" with a body, an empty body, bad arguments.
        Agent::Routes::JobRoute jobs(service, runs);
        auto created = jobs.handle(resilience::json_request("POST", "/api/jobs", Json{{"name", "j"}, {"definition", wf}}));
        ORCHA_ASSERT_EQ(created.status, Agent::status::Created);
        const auto job_id = Json::parse(created.body).at("id").get<std::string>();
        auto run_now = jobs.handle(resilience::json_request("POST", "/api/jobs/" + job_id + "/run",
                                                            Json{{"arguments", {{"env", "dev"}, {"n", 5}}}}));
        ORCHA_ASSERT_EQ(run_now.status, Agent::status::Accepted);
        auto job_run = runs->wait(Json::parse(run_now.body).at("id").get<std::string>(), std::chrono::seconds(5));
        ORCHA_ASSERT(job_run && job_run->status == "success");
        ORCHA_ASSERT_EQ(job_run->outputs, (Json{{"n", 5}}));
        Agent::HttpRequest empty = resilience::json_request("POST", "/api/jobs/" + job_id + "/run", Json());
        empty.body.clear();
        auto missing = jobs.handle(empty);
        ORCHA_ASSERT_EQ(missing.status, Agent::status::BadRequest);   // env is required
        ORCHA_ASSERT_EQ(Json::parse(missing.body).at("error"), Json("Invalid arguments: input 'env' is required"));
        ORCHA_ASSERT_EQ(jobs.handle(resilience::json_request("POST", "/api/jobs/" + job_id + "/run",
                                                             Json::array())).status, Agent::status::BadRequest);
        // A misspelt key is refused, not silently run with the defaults.
        auto typo = jobs.handle(resilience::json_request("POST", "/api/jobs/" + job_id + "/run",
                                                         Json{{"argumnets", {{"env", "dev"}}}}));
        ORCHA_ASSERT_EQ(typo.status, Agent::status::BadRequest);
        ORCHA_ASSERT(Json::parse(typo.body).at("error").get<std::string>().find("argumnets") != std::string::npos);
        // A job definition cannot carry arguments.
        Json with_args = wf;
        with_args["arguments"] = {{"env", "x"}};
        ORCHA_ASSERT_EQ(jobs.handle(resilience::json_request("POST", "/api/jobs",
                                                             Json{{"name", "ja"}, {"definition", with_args}})).status,
                        Agent::status::BadRequest);

        // A typed optional input (default null) runs through the queue: bound
        // at submit, bound again by the engine.
        Json nullable{{"inputs", {{"tag", {{"type", "string"}, {"default", nullptr}}}}},
                      {"steps", Json::array({io::echo({{"t", "{{inputs.tag}}"}})})}};
        auto nreply = route.handle(resilience::json_request("POST", "/workflow", nullable));
        ORCHA_ASSERT_EQ(nreply.status, Agent::status::Accepted);
        auto ndone = runs->wait(Json::parse(nreply.body).at("id").get<std::string>(), std::chrono::seconds(5));
        ORCHA_ASSERT(ndone && ndone->status == "success");
        ORCHA_ASSERT_EQ(ndone->inputs, (Json{{"tag", nullptr}}));

        // An empty body still runs a job whose inputs all have defaults.
        Json optional = wf;
        optional["inputs"]["env"]["default"] = "qa";
        auto job2 = jobs.handle(resilience::json_request("POST", "/api/jobs", Json{{"name", "j2"}, {"definition", optional}}));
        Agent::HttpRequest empty2 = resilience::json_request(
            "POST", "/api/jobs/" + Json::parse(job2.body).at("id").get<std::string>() + "/run", Json());
        empty2.body.clear();
        ORCHA_ASSERT_EQ(jobs.handle(empty2).status, Agent::status::Accepted);

        // A scheduled job must not need arguments.
        auto scheduled = jobs.handle(resilience::json_request("POST", "/api/jobs",
            Json{{"name", "cron"}, {"schedule_cron", "0 3 * * *"}, {"definition", wf}}));
        ORCHA_ASSERT_EQ(scheduled.status, Agent::status::BadRequest);
        ORCHA_ASSERT_EQ(Json::parse(scheduled.body).at("error"),
                        Json("Invalid job: job has a schedule but input 'env' has no default"));
        Jobs::JobDefinition stored;
        stored.name = "stored-cron";
        stored.schedule_cron = "0 3 * * *";
        stored.definition = wf;
        ORCHA_ASSERT(store->create_job(stored));
        const auto invalid = service->invalid_jobs();
        ORCHA_ASSERT(std::ranges::any_of(invalid, [](const auto& j) {
            return j.name == "stored-cron" && j.schedule_only &&
                   j.error == "job has a schedule but input 'env' has no default";
        }));
        // The scheduler does not queue it (no run that can only fail).
        Jobs::JobScheduler sched(service, runs, nullptr, std::chrono::seconds(30));
        std::tm t{}; t.tm_year = 124; t.tm_mon = 0; t.tm_mday = 1; t.tm_hour = 3; t.tm_min = 0;
        ORCHA_ASSERT_EQ(sched.evaluate(t), static_cast<size_t>(0));
        ORCHA_ASSERT(store->list_runs(stored.id, 5).empty());
        std::cout << "[PASS] test_io_routes\n";
    }

    inline void test_io_run_job() {
        io::Env env;
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto registry = env.fx.registry;
        auto service = std::make_shared<Jobs::JobService>(store, [registry] {
            return std::make_shared<Workflow::WorkflowEngine>(registry);
        });
        ORCHA_ASSERT(registry->register_command(std::make_shared<Jobs::RunJobCommand>(service)));

        Jobs::JobDefinition child;
        child.name = "child";
        child.definition = Json{{"inputs", {{"env", {{"type", "string"}}}, {"n", {{"type", "integer"}, {"default", 1}}}}},
                                {"steps", Json::array({io::echo({{"e", "{{inputs.env}}"}})})},
                                {"outputs", {{"image", "img-{{inputs.env}}"}, {"n", "{{inputs.n}}"}}}};
        ORCHA_ASSERT(store->create_job(child));
        Jobs::JobDefinition parent;
        parent.name = "parent";
        parent.definition = Json{
            {"inputs", {{"count", {{"type", "integer"}, {"default", 4}}}}},
            {"steps", Json::array({
                Json{{"command", "run_job"}, {"name", "d"},
                     {"params", {{"job", "child"}, {"arguments", {{"env", "prod"}, {"n", "{{inputs.count}}"}}}}}},
                io::echo({{"img", "{{steps.d.output.outputs.image}}"}})})},
            {"outputs", {{"image", "{{steps.d.output.outputs.image}}"}}}};
        ORCHA_ASSERT(store->create_job(parent));
        auto run = service->run_job(parent.id, "manual");
        ORCHA_ASSERT(run && run->status == "success");
        ORCHA_ASSERT_EQ(run->result.at(0).at("output").at("outputs"), (Json{{"image", "img-prod"}, {"n", 4}}));
        ORCHA_ASSERT_EQ(run->result.at(1).at("output").at("got").at("img"), Json("img-prod"));
        ORCHA_ASSERT_EQ(run->outputs, (Json{{"image", "img-prod"}}));
        const auto child_run_id = run->result.at(0).at("output").at("run_id").get<std::string>();
        ORCHA_ASSERT_EQ(store->get_run(child_run_id)->inputs, (Json{{"env", "prod"}, {"n", 4}}));

        // A step's number reaches a child's integer input with its type
        // (typed in run_job arguments only; elsewhere step refs stay text).
        Jobs::JobDefinition typed;
        typed.name = "typed";
        typed.definition = Json{{"steps", Json::array({
            Json{{"command", "echo_params"}, {"name", "src"}, {"params", {{"n", 7}}}},
            Json{{"command", "run_job"}, {"params", {{"job", "child"},
                 {"arguments", {{"env", "e-{{steps.src.output.got.n}}"}, {"n", "{{steps.src.output.got.n}}"}}}}}},
            io::echo({{"text", "{{steps.src.output.got.n}}"}})})}};
        ORCHA_ASSERT(store->create_job(typed));
        auto typed_run = service->run_job(typed.id, "manual");
        ORCHA_ASSERT(typed_run && typed_run->status == "success");
        ORCHA_ASSERT_EQ(typed_run->result.at(1).at("output").at("outputs"), (Json{{"image", "img-e-7"}, {"n", 7}}));
        ORCHA_ASSERT_EQ(typed_run->result.at(2).at("output").at("got").at("text"), Json("7"));

        // Bad arguments: the step fails, not retryable, and no child row is created.
        Jobs::JobDefinition bad;
        bad.name = "bad";
        bad.definition = Json{{"steps", Json::array({Json{{"command", "run_job"}, {"retry", {{"initial_delay_ms", 0}}},
                                                          {"params", {{"job", "child"}, {"arguments", {{"n", 2}}}}}}})}};
        ORCHA_ASSERT(store->create_job(bad));
        const auto rows_before = store->list_runs(std::nullopt, 100).size();
        auto failed = service->run_job(bad.id, "manual");
        ORCHA_ASSERT(failed && failed->status == "failed");
        ORCHA_ASSERT_EQ(failed->error, std::string("run_job: invalid arguments for job 'child': input 'env' is required"));
        ORCHA_ASSERT_EQ(failed->result.at(0).at("attempts"), Json(1));
        ORCHA_ASSERT_EQ(store->list_runs(std::nullopt, 100).size(), rows_before + 1);   // only the parent

        Jobs::JobDefinition wrong_type;
        wrong_type.name = "wrong_type";
        wrong_type.definition = Json{{"steps", Json::array({Json{{"command", "run_job"},
                                                                 {"params", {{"job", "child"}, {"arguments", "x"}}}}})}};
        ORCHA_ASSERT(store->create_job(wrong_type));
        // Caught by the declared parameter type (a Validation failure: never retried).
        ORCHA_ASSERT(service->run_job(wrong_type.id, "manual")->error.rfind(
                         "Validation failed for parameter 'arguments'", 0) == 0);
        Jobs::RunJobCommand direct(service);
        ORCHA_ASSERT_EQ(direct.execute(Json{{"job", "child"}, {"arguments", 3}}).at("error"),
                        Json("run_job: 'arguments' must be an object"));
        std::cout << "[PASS] test_io_run_job\n";
    }

    inline void run_workflow_io_tests() {
        std::cout << "\n-- Workflow inputs and outputs --\n";
        test_io_parsing();
        test_io_binding();
        test_io_placeholders_and_outputs();
        test_io_outputs_only_on_success_and_limited();
        test_io_field_cipher();
        test_io_store_encrypts_and_migrates();
        test_io_routes();
        test_io_run_job();
    }

} // namespace Orcha::Tests
