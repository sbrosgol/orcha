#pragma once

// Sensitive workflow inputs ("sensitive": true): the engine runs with the
// real values; runs, results, stored rows, errors and logs show "***".

#include "WorkflowIoTests.hpp"
#include "mocks/MockLogger.hpp"
#include "Assertions.hpp"
#include <iostream>
#include <chrono>
#include <functional>
#include <thread>
#include <mutex>
#include <string>

namespace Orcha::Tests {

    namespace sens {

        /// Records the params it got; echoes them, and puts them in its error
        /// when asked to fail (as a careless command would).
        class SpyCommand : public Core::ICommand {
        public:
            [[nodiscard]] std::string name() const override { return "spy"; }
            Json execute(const Json& params) override {
                {
                    std::lock_guard lock(mutex);
                    seen.push_back(params);
                }
                if (on_call) on_call();
                if (params.value("fail", false)) {
                    return Json{{"success", false}, {"error", "login refused for " + params.dump()}};
                }
                return Json{{"got", params}, {"note", "token=" + params.value("t", std::string())},
                            {"raw", params.dump()}};   // the value as escaped JSON text
            }
            std::mutex mutex;
            std::vector<Json> seen;
            std::function<void()> on_call;   ///< runs inside the step (e.g. to read the store mid-run)
        };

        /// Reports progress (the params) from a thread of its own, as a
        /// command with helper threads may.
        class ProgressCommand : public Core::ICommand {
        public:
            [[nodiscard]] std::string name() const override { return "progress_from_thread"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json& params, const Core::ExecutionControl& control) override {
                std::thread helper([&] {
                    if (const auto* host = control.host()) host->report_progress(Json{{"seen", params}});
                });
                helper.join();
                return Json::object();
            }
        };

        inline Json spy(Json params) { return Json{{"command", "spy"}, {"params", std::move(params)}}; }

        constexpr const char* kSecret = "hunter2-very-secret";

        inline Json secret_workflow(bool fail = false) {
            return Json{{"inputs", {{"token", {{"type", "string"}, {"sensitive", true}}},
                                    {"user", {{"type", "string"}, {"default", "ops"}}}}},
                        {"steps", Json::array({spy({{"t", "{{inputs.token}}"}, {"u", "{{inputs.user}}"}}),
                                               spy({{"t", "{{step1.output.got.t}}"}, {"fail", fail}})})},
                        {"outputs", {{"echo", "{{step1.output.got.t}}"}, {"user", "{{inputs.user}}"}}}};
        }

        /// Whether @p text contains the secret anywhere.
        inline bool leaks(const std::string& text) { return text.find(kSecret) != std::string::npos; }

    } // namespace sens

    inline void test_sensitive_parsing_and_helpers() {
        using io::parse_error;
        const auto with = [](Json decl) {
            return Json{{"inputs", {{"t", std::move(decl)}}}, {"steps", Json::array()}};
        };
        ORCHA_ASSERT_EQ(parse_error(with({{"type", "string"}, {"sensitive", true}})), std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(with({{"sensitive", "yes"}})), std::string("'inputs.t.sensitive' must be true or false"));
        // Strings only (user decision): other values cannot be masked reliably.
        for (const char* type : {"integer", "number", "boolean", "object", "array", "any"}) {
            ORCHA_ASSERT_EQ(parse_error(with({{"type", type}, {"sensitive", true}})),
                            std::string("'inputs.t' is sensitive, so its type must be string"));
        }
        ORCHA_ASSERT_EQ(parse_error(with({{"sensitive", true}})),   // type defaults to any
                        std::string("'inputs.t' is sensitive, so its type must be string"));
        // A default would sit in the stored definition in clear.
        ORCHA_ASSERT(parse_error(with({{"type", "string"}, {"sensitive", true}, {"default", "pw"}}))
                         .find("cannot have a default") != std::string::npos);
        ORCHA_ASSERT_EQ(parse_error(with({{"type", "string"}, {"sensitive", true}, {"default", nullptr}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(with({{"sensitive", false}, {"default", "x"}})), std::string("<accepted>"));

        const auto def = Workflow::WorkflowDefinition::from_json(sens::secret_workflow());
        const Json bound{{"token", sens::kSecret}, {"user", "ops"}};
        ORCHA_ASSERT_EQ(Workflow::sensitive_values(def, bound), std::vector<std::string>{sens::kSecret});
        ORCHA_ASSERT_EQ(Workflow::redact_inputs(def, bound), (Json{{"token", "***"}, {"user", "ops"}}));
        // A value an enclosing run treats as secret is redacted too.
        ORCHA_ASSERT_EQ(Workflow::redact_inputs(def, bound, {"ops"}), (Json{{"token", "***"}, {"user", "***"}}));
        // A secret inside another value (a header, a nested field) is masked.
        ORCHA_ASSERT_EQ(Workflow::redact_inputs(def, Json{{"user", std::string("Bearer ") + sens::kSecret}},
                                                {sens::kSecret}),
                        (Json{{"user", "Bearer ***"}}));
        // A value with quotes or backslashes also counts as it appears in JSON text.
        const Json quoted{{"token", "pa\"ss\\word1"}};
        ORCHA_ASSERT_EQ(Workflow::sensitive_values(def, quoted),
                        (std::vector<std::string>{"pa\"ss\\word1", "pa\\\"ss\\\\word1"}));
        ORCHA_ASSERT_EQ(Workflow::redact_inputs(def, Json{{"token", nullptr}}), (Json{{"token", nullptr}}));   // nothing to hide

        std::vector<std::string> secrets{"abcd", "", "abcdef", "abcd", "xy"};
        Workflow::normalize_secrets(secrets);
        ORCHA_ASSERT_EQ(secrets, (std::vector<std::string>{"abcdef", "abcd", "xy"}));
        // Every occurrence (adjacent ones merge); too short to mask stays.
        ORCHA_ASSERT_EQ(Workflow::mask_secrets("abcdef abcd abcdabcd xy", secrets), std::string("*** *** *** xy"));
        // Overlapping secrets are hidden whole (not "pass***").
        std::vector<std::string> overlap{"password1", "word1XYZsecret"};
        Workflow::normalize_secrets(overlap);
        ORCHA_ASSERT_EQ(Workflow::mask_secrets("x password1XYZsecret y", overlap), std::string("x *** y"));
        // Linear in the text: 1 MiB with ~100k matches (quadratic took seconds).
        {
            std::string big;
            while (big.size() < (1u << 20)) big += "abcd-";
            const auto t0 = std::chrono::steady_clock::now();
            const auto masked = Workflow::mask_secrets(big, std::vector<std::string>{"abcd"});
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            ORCHA_ASSERT(masked.find("abcd") == std::string::npos);
            ORCHA_ASSERT(ms < 3000);
        }
        Json nested{{"a", {"pre-abcd", 3, {{"abcd", "abcdef"}}}}};
        Workflow::mask_secrets(nested, secrets);
        ORCHA_ASSERT_EQ(nested, (Json{{"a", {"pre-***", 3, {{"abcd", "***"}}}}}));   // keys left alone
        std::cout << "[PASS] test_sensitive_parsing_and_helpers\n";
    }

    inline void test_sensitive_engine_masks_results_and_logs() {
        resilience::Fixture fx;
        auto spy = std::make_shared<sens::SpyCommand>();
        ORCHA_ASSERT(fx.registry->register_command(spy));
        auto logger = std::make_shared<Mocks::MockLogger>();
        Workflow::WorkflowEngine engine(fx.registry, std::make_shared<Workflow::SyncStepExecutor>(), logger);
        const Json args{{"token", sens::kSecret}};

        auto ok = engine.execute(Workflow::WorkflowDefinition::from_json(sens::secret_workflow()), args);
        ORCHA_ASSERT(ok.success);
        // The steps got the real value, the second one through step 1's output.
        ORCHA_ASSERT_EQ(spy->seen.at(0).at("t"), Json(sens::kSecret));
        ORCHA_ASSERT_EQ(spy->seen.at(1).at("t"), Json(sens::kSecret));
        // What the run reports does not hold it.
        ORCHA_ASSERT_EQ(ok.inputs, (Json{{"token", "***"}, {"user", "ops"}}));
        ORCHA_ASSERT_EQ(ok.outputs, (Json{{"echo", "***"}, {"user", "ops"}}));
        ORCHA_ASSERT_EQ(ok.step_results.at(0).output.at("note"), Json("token=***"));
        ORCHA_ASSERT(!sens::leaks(ok.to_json().dump()));

        spy->seen.clear();
        auto failed = engine.execute(Workflow::WorkflowDefinition::from_json(sens::secret_workflow(true)), args);
        ORCHA_ASSERT(!failed.success);
        ORCHA_ASSERT_EQ(spy->seen.at(1).at("t"), Json(sens::kSecret));
        ORCHA_ASSERT(failed.error_message.find("login refused") != std::string::npos);
        ORCHA_ASSERT(!sens::leaks(failed.error_message));
        ORCHA_ASSERT(!sens::leaks(failed.to_json().dump()));
        for (const auto& entry : logger->get_entries()) {
            ORCHA_ASSERT(!sens::leaks(entry.message));
        }
        ORCHA_ASSERT(!logger->get_entries_at_level(Utils::LogLevel::WARNING).empty());   // the failure was logged

        // A secret with JSON-special characters is masked as escaped text too.
        const std::string odd = "pa\"ss\\word-1";
        auto esc = engine.execute(Workflow::WorkflowDefinition::from_json(sens::secret_workflow()), Json{{"token", odd}});
        ORCHA_ASSERT(esc.success);
        ORCHA_ASSERT_EQ(esc.step_results.at(0).output.at("got").at("t"), Json("***"));
        ORCHA_ASSERT(esc.step_results.at(0).output.at("raw").get<std::string>().find("ss\\\\word") == std::string::npos);
        ORCHA_ASSERT(esc.to_json().dump().find("word-1") == std::string::npos);

        // A retried attempt's error is cut to 512 bytes after masking, never
        // leaving the start of the secret.
        {
            const std::string head = std::string("login refused for ") + "{\"fail\":true,\"pad\":\"";
            const std::string pad(512 - 7 - head.size() - std::string("\",\"t\":\"").size(), 'x');
            Json step = sens::spy({{"fail", true}, {"pad", pad}, {"t", "{{inputs.token}}"}});
            step["retry"] = {{"max_attempts", 2}, {"initial_delay_ms", 1}, {"jitter", "none"}};
            Json wf{{"inputs", {{"token", {{"type", "string"}, {"sensitive", true}}}}}, {"steps", Json::array({step})}};
            auto retried = engine.execute(Workflow::WorkflowDefinition::from_json(wf), args);
            ORCHA_ASSERT(!retried.success);
            const auto& attempts = retried.step_results.at(0).failed_attempts;
            ORCHA_ASSERT_EQ(attempts.size(), static_cast<size_t>(1));
            ORCHA_ASSERT(attempts[0].error.find("hunter2") == std::string::npos);
            ORCHA_ASSERT(retried.to_json().dump().find("hunter2") == std::string::npos);
        }

        // Progress reported from the command's own thread is logged masked.
        {
            ORCHA_ASSERT(fx.registry->register_command(std::make_shared<sens::ProgressCommand>()));
            Json wf{{"inputs", {{"token", {{"type", "string"}, {"sensitive", true}}}}},
                    {"steps", Json::array({Json{{"command", "progress_from_thread"}, {"params", {{"t", "{{inputs.token}}"}}}}})}};
            const auto before = logger->get_entries().size();
            auto progressed = engine.execute(Workflow::WorkflowDefinition::from_json(wf), args);
            ORCHA_ASSERT(progressed.success);
            const auto entries = logger->get_entries();
            bool saw_progress = false;
            for (std::size_t i = before; i < entries.size(); ++i) {
                ORCHA_ASSERT(!sens::leaks(entries[i].message));
                saw_progress = saw_progress || entries[i].message.find("progress") != std::string::npos;
            }
            ORCHA_ASSERT(saw_progress);
        }

        // Without "sensitive" nothing is masked (no change for other runs).
        Json plain = sens::secret_workflow();
        plain["inputs"]["token"].erase("sensitive");
        auto clear = engine.execute(Workflow::WorkflowDefinition::from_json(plain), args);
        ORCHA_ASSERT_EQ(clear.inputs.at("token"), Json(sens::kSecret));
        std::cout << "[PASS] test_sensitive_engine_masks_results_and_logs\n";
    }

    inline void test_sensitive_never_stored_and_routes() {
        resilience::Fixture fx;
        auto spy = std::make_shared<sens::SpyCommand>();
        ORCHA_ASSERT(fx.registry->register_command(spy));
        const auto path = io::temp_db("sensitive");
        std::filesystem::remove(path);
        {
            auto store = std::make_shared<Jobs::SqliteJobStore>(path);
            ORCHA_ASSERT(store->set_field_secret("s3cret"));
            auto registry = fx.registry;
            auto service = std::make_shared<Jobs::JobService>(store, [registry] {
                return std::make_shared<Workflow::WorkflowEngine>(registry);
            });
            auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
            Agent::Routes::WorkflowRoute route(runs, nullptr, {}, [service](const auto& d, const auto& a) {
                return service->bind_arguments(d, a);
            });
            Json body = sens::secret_workflow();
            body["arguments"] = {{"token", sens::kSecret}};
            auto reply = route.handle(resilience::json_request("POST", "/workflow", body));
            ORCHA_ASSERT_EQ(reply.status, Agent::status::Accepted);
            ORCHA_ASSERT(!sens::leaks(reply.body));   // the 202 shows the queued run, redacted
            const auto id = Json::parse(reply.body).at("id").get<std::string>();
            auto done = runs->wait(id, std::chrono::seconds(5));
            ORCHA_ASSERT(done && done->status == "success");
            ORCHA_ASSERT_EQ(spy->seen.at(0).at("t"), Json(sens::kSecret));   // the run got it
            ORCHA_ASSERT_EQ(done->inputs, (Json{{"token", "***"}, {"user", "ops"}}));
            ORCHA_ASSERT(!sens::leaks(done->to_json().dump()));
            ORCHA_ASSERT(!sens::leaks(route.handle(resilience::json_request("GET", "/workflow/runs/" + id, Json())).body));

            // Nested: a parent's secret passed to a child's plain input is
            // redacted in the child's run and masked in its results.
            ORCHA_ASSERT(fx.registry->register_command(std::make_shared<Jobs::RunJobCommand>(service)));
            Jobs::JobDefinition child;
            child.name = "child";
            child.definition = Json{{"inputs", {{"pw", {{"type", "string"}}}}},
                                    {"steps", Json::array({sens::spy({{"t", "{{inputs.pw}}"}})})},
                                    {"outputs", {{"pw", "{{inputs.pw}}"}}}};
            ORCHA_ASSERT(store->create_job(child));
            Jobs::JobDefinition parent;
            parent.name = "parent";
            parent.definition = Json{{"inputs", {{"token", {{"type", "string"}, {"sensitive", true}}}}},
                                     {"steps", Json::array({Json{{"command", "run_job"},
                                         {"params", {{"job", "child"}, {"arguments", {{"pw", "{{inputs.token}}"}}}}}}})}};
            ORCHA_ASSERT(store->create_job(parent));
            spy->seen.clear();
            // While the child runs, its stored row already hides the value.
            Json child_row_mid_run;
            spy->on_call = [&] { child_row_mid_run = store->list_runs(child.id, 1).at(0).inputs; };
            auto nested = service->run_job(parent.id, "manual", Json{{"token", sens::kSecret}});
            spy->on_call = nullptr;
            ORCHA_ASSERT_EQ(child_row_mid_run, (Json{{"pw", "***"}}));
            ORCHA_ASSERT(nested && nested->status == "success");
            ORCHA_ASSERT_EQ(spy->seen.at(0).at("t"), Json(sens::kSecret));
            ORCHA_ASSERT(!sens::leaks(nested->to_json().dump()));
            const auto children = store->list_runs(child.id, 5);
            ORCHA_ASSERT_EQ(children.size(), static_cast<size_t>(1));
            ORCHA_ASSERT_EQ(children[0].inputs, (Json{{"pw", "***"}}));
            ORCHA_ASSERT(!sens::leaks(children[0].to_json().dump()));
            // Embedded in other values (a header, a nested field), the
            // parent's secret is masked in the child's row too.
            Jobs::JobDefinition hdr;
            hdr.name = "hdr";
            hdr.definition = Json{{"inputs", {{"h", {{"type", "string"}}}, {"cfg", {{"type", "object"}}}}},
                                  {"steps", Json::array({sens::spy({{"t", "{{inputs.h}}"}})})},
                                  {"outputs", {{"auth", "{{inputs.h}}"}, {"cfg", "{{inputs.cfg}}"}}}};
            ORCHA_ASSERT(store->create_job(hdr));
            // The parent uses what the child built from its secret: the real
            // value, as with inline steps (user decision); stored masked.
            Jobs::JobDefinition user;
            user.name = "user";
            user.definition = Json{{"inputs", {{"token", {{"type", "string"}, {"sensitive", true}}}}},
                                   {"steps", Json::array({
                                       Json{{"command", "run_job"}, {"name", "d"},
                                            {"params", {{"job", "hdr"}, {"arguments", {
                                                {"h", "Bearer {{inputs.token}}"}, {"cfg", {{"auth", "{{inputs.token}}"}}}}}}}},
                                       sens::spy({{"t", "{{steps.d.output.outputs.auth}}"}})})},
                                   {"outputs", {{"auth", "{{steps.d.output.outputs.auth}}"}}}};
            ORCHA_ASSERT(store->create_job(user));
            spy->seen.clear();
            auto composed = service->run_job(user.id, "manual", Json{{"token", sens::kSecret}});
            ORCHA_ASSERT(composed && composed->status == "success");
            ORCHA_ASSERT_EQ(spy->seen.back().at("t"), Json(std::string("Bearer ") + sens::kSecret));
            ORCHA_ASSERT(!sens::leaks(composed->to_json().dump()));
            ORCHA_ASSERT_EQ(composed->outputs, (Json{{"auth", "Bearer ***"}}));
            const auto hdr_runs = store->list_runs(hdr.id, 5);
            ORCHA_ASSERT_EQ(hdr_runs.size(), static_cast<size_t>(1));
            ORCHA_ASSERT_EQ(hdr_runs[0].inputs, (Json{{"cfg", {{"auth", "***"}}}, {"h", "Bearer ***"}}));
            ORCHA_ASSERT(!sens::leaks(hdr_runs[0].to_json().dump()));

            // A child's own sensitive values never reach the parent.
            Jobs::JobDefinition vault;
            vault.name = "vault";
            vault.definition = Json{{"inputs", {{"pw", {{"type", "string"}, {"sensitive", true}}}}},
                                    {"steps", Json::array()}, {"outputs", {{"pw", "{{inputs.pw}}"}}}};
            ORCHA_ASSERT(store->create_job(vault));
            Jobs::JobDefinition reader;
            reader.name = "reader";
            reader.definition = Json{{"steps", Json::array({Json{{"command", "run_job"}, {"name", "v"},
                {"params", {{"job", "vault"}, {"arguments", {{"pw", "child-only-secret"}}}}}},
                sens::spy({{"t", "{{steps.v.output.outputs.pw}}"}})})}};
            ORCHA_ASSERT(store->create_job(reader));
            spy->seen.clear();
            auto read = service->run_job(reader.id, "manual");
            ORCHA_ASSERT(read && read->status == "success");
            ORCHA_ASSERT_EQ(spy->seen.back().at("t"), Json("***"));
            runs->stop();
        }
        // Nothing in the database file holds it, sealed or not: the value
        // never reached the store.
        {
            std::ifstream in(path, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            ORCHA_ASSERT(!bytes.empty());
            ORCHA_ASSERT(!sens::leaks(bytes));
        }
        // A field that cannot be decrypted says so (instead of looking empty).
        {
            Jobs::SqliteJobStore other(path);
            ORCHA_ASSERT_FALSE(other.set_field_secret("another"));
            const auto listed = other.list_runs(std::nullopt, 50);
            ORCHA_ASSERT(std::ranges::any_of(listed, [](const Jobs::RunRecord& r) {
                return r.inputs.is_null() && r.to_json().at("unreadable_fields") == Json::array({"inputs", "outputs"});
            }));
            ORCHA_ASSERT(std::ranges::none_of(listed, [](const Jobs::RunRecord& r) {
                return r.unreadable_fields.empty() ? false : !r.inputs.is_null();
            }));
            Jobs::SqliteJobStore same(path);
            ORCHA_ASSERT(same.set_field_secret("s3cret"));
            for (const auto& r : same.list_runs(std::nullopt, 50)) {
                ORCHA_ASSERT(r.unreadable_fields.empty());
                ORCHA_ASSERT(!r.to_json().contains("unreadable_fields"));
            }
        }
        std::filesystem::remove(path);
        std::cout << "[PASS] test_sensitive_never_stored_and_routes\n";
    }

    inline void run_sensitive_inputs_tests() {
        std::cout << "\n-- Sensitive inputs --\n";
        test_sensitive_parsing_and_helpers();
        test_sensitive_engine_masks_results_and_logs();
        test_sensitive_never_stored_and_routes();
    }

} // namespace Orcha::Tests
