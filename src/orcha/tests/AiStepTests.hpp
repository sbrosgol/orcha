#pragma once

// The built-in `ai` step (docs/ai-steps.md, slice 1) against a local fake
// provider: the exact request sent, replies and failures, masking, keys,
// configuration and the save-time check. No network and no cost.

#include "../ai/AiCommand.hpp"
#include "../ai/OutputSchema.hpp"
#include "../config/ConfigValidator.hpp"
#include "../config/YamlConfiguration.hpp"
#include "../core/CommandRegistry.hpp"
#include "../jobs/JobService.hpp"
#include "../jobs/SqliteJobStore.hpp"
#include "../workflow/WorkflowEngine.hpp"
#include "Assertions.hpp"
#include "TimeoutTests.hpp"

#include <atomic>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <poll.h>
#endif

namespace Orcha::Tests {

#if !defined(_WIN32)
    namespace ai_t {
        using namespace std::chrono_literals;
        using timeouts::Clock;

        /// Plays back raw HTTP replies, one per connection (the last one
        /// again once they run out), and keeps what it was sent. An empty
        /// reply means: say nothing until the client hangs up.
        class FakeProvider {
        public:
            explicit FakeProvider(std::vector<std::string> replies) : replies_(std::move(replies)) {
                worker_ = std::thread([this] { serve(); });
            }
            ~FakeProvider() { stop_ = true; worker_.join(); }

            [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(listener_.port) + "/v1"; }
            [[nodiscard]] std::vector<std::string> requests() const { std::lock_guard lock(mutex_); return requests_; }
            [[nodiscard]] Json body(std::size_t i) const {
                const auto r = requests().at(i);
                return Json::parse(r.substr(r.find("\r\n\r\n") + 4));
            }

        private:
            [[nodiscard]] bool readable(int fd) const {
                while (!stop_) {
                    pollfd p{fd, POLLIN, 0};
                    if (::poll(&p, 1, 20) > 0) return true;
                }
                return false;
            }
            void serve() {
                for (std::size_t n = 0; readable(listener_.fd); ++n) {
                    const int conn = ::accept(listener_.fd, nullptr, nullptr);
                    if (conn < 0) return;
                    std::string in;
                    char buf[4096];
                    std::size_t want = std::string::npos;
                    while (in.size() < want && readable(conn)) {
                        const auto got = ::recv(conn, buf, sizeof buf, 0);
                        if (got <= 0) break;
                        in.append(buf, static_cast<std::size_t>(got));
                        if (const auto end = in.find("\r\n\r\n"); end != std::string::npos && want == std::string::npos) {
                            const auto at = in.find("Content-Length: ");
                            want = end + 4 + (at == std::string::npos ? 0 : std::stoul(in.substr(at + 16)));
                        }
                    }
                    { std::lock_guard lock(mutex_); requests_.push_back(in); }
                    const auto& reply = replies_[std::min(n, replies_.size() - 1)];
                    if (reply.empty()) {
                        if (readable(conn)) (void)::recv(conn, buf, sizeof buf, 0);   // the hang-up
                    } else {
                        (void)::send(conn, reply.data(), reply.size(), 0);
                    }
                    ::close(conn);
                }
            }

            timeouts::SilentServer listener_;
            std::vector<std::string> replies_;
            mutable std::mutex mutex_;
            std::vector<std::string> requests_;
            std::atomic<bool> stop_{false};
            std::thread worker_;
        };

        inline std::string http(int status, const std::string& body, const std::string& headers = "") {
            return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\n" + headers +
                   "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        }
        inline std::string answer(const std::string& text, const char* finish = "stop") {
            return http(200, Json{{"model", "served-model"},
                {"choices", Json::array({{{"index", 0}, {"finish_reason", finish},
                    {"message", {{"role", "assistant"}, {"content", text}, {"reasoning", "private thoughts"}}}}})},
                {"usage", {{"prompt_tokens", 11}, {"completion_tokens", 7}}}}.dump());
        }

        /// Secrets by name.
        struct MapSecrets final : Core::ISecretProvider {
            std::map<std::string, std::string> values;
            explicit MapSecrets(std::map<std::string, std::string> v) : values(std::move(v)) {}
            [[nodiscard]] std::optional<std::string> get(std::string_view name) const override {
                const auto it = values.find(std::string(name));
                return it == values.end() ? std::nullopt : std::optional(it->second);
            }
            [[nodiscard]] std::string describe() const override { return "a test map"; }
        };

        inline Config::AiConfig config_for(const std::string& url, Json extra = Json::object()) {
            Json entry{{"type", "openai_compatible"}, {"base_url", url}, {"models", {"small", "large"}}};
            entry.update(extra);
            Config::YamlConfiguration yaml;
            ORCHA_ASSERT(yaml.load_from_string("ai: {providers: {local: " + entry.dump() + "}}"));
            auto config = Config::AiConfig::from_config(yaml);
            ORCHA_ASSERT(config.errors.empty() && config.providers.size() == 1);
            return config;
        }

        struct Fixture {
            FakeProvider server;
            std::shared_ptr<MapSecrets> secrets = std::make_shared<MapSecrets>(
                std::map<std::string, std::string>{{"ai_key", "sk-test-0123456789"}, {"db", "hunter2-db-pass"}});
            std::shared_ptr<Ai::AiCommand> command;

            explicit Fixture(std::vector<std::string> replies, Json provider = Json::object())
                : server(std::move(replies)) {
                Ai::ModelClient::Options options;
                options.first_delay = 20ms;
                command = std::make_shared<Ai::AiCommand>(
                    std::make_shared<const Ai::ModelClient>(config_for(server.url(), std::move(provider)), secrets, options));
            }
            Json run(Json params, const Core::ExecutionControl& control = {}) const {
                if (!params.contains("provider")) params["provider"] = "local";
                if (!params.contains("prompt")) params["prompt"] = "hello";
                return command->execute_with_control(params, control);
            }
        };

        /// Returns its params, also as the JSON text a shell step might print.
        struct JsonEcho final : Core::ICommand {
            explicit JsonEcho(std::string name) : name_(std::move(name)) {}
            [[nodiscard]] std::string name() const override { return name_; }
            Json execute(const Json& params) override {
                return {{"params", params}, {"text", params.dump()}};
            }
        private:
            std::string name_;
        };

        inline Json plan_schema() {
            return Json::parse(R"({"type":"object","additionalProperties":false,"required":["action"],
                "properties":{"action":{"enum":["restart","none"]}}})");
        }
        inline bool has(const Json& value, const char* text) {
            return value.is_string() && value.get_ref<const std::string&>().find(text) != std::string::npos;
        }
    } // namespace ai_t

    inline void test_ai_request_and_answer() {
        using namespace ai_t;
        Fixture f({answer("Hi there")}, {{"api_key_secret", "ai_key"}});
        const auto out = f.run({{"system", "Be brief"}, {"effort", "low"}, {"max_output_tokens", 50}, {"model", "large"}});
        ORCHA_ASSERT_EQ(out, (Json{{"success", true}, {"text", "Hi there"}, {"provider", "local"}, {"model", "served-model"},
                                   {"usage", {{"input_tokens", 11}, {"output_tokens", 7}}}}));
        const auto raw = f.server.requests().at(0);
        ORCHA_ASSERT(raw.starts_with("POST /v1/chat/completions HTTP/1.1\r\n"));
        ORCHA_ASSERT(raw.find("Authorization: Bearer sk-test-0123456789\r\n") != std::string::npos);
        ORCHA_ASSERT_EQ(f.server.body(0), Json::parse(R"({"model":"large","max_tokens":50,"reasoning_effort":"low",
            "messages":[{"role":"system","content":"Be brief"},{"role":"user","content":"hello"}]})"));

        // Defaults: first model, no key header, nothing optional sent.
        Fixture plain({answer("x")}, {{"max_tokens_field", "max_completion_tokens"}});
        ORCHA_ASSERT(plain.run(Json::object()).at("success") == true);
        ORCHA_ASSERT_EQ(plain.server.body(0), Json::parse(R"({"model":"small","max_completion_tokens":8000,
            "messages":[{"role":"user","content":"hello"}]})"));
        ORCHA_ASSERT(plain.server.requests().at(0).find("Authorization") == std::string::npos);
        std::cout << "[PASS] test_ai_request_and_answer\n";
    }

    inline void test_ai_structured_answer() {
        using namespace ai_t;
        // gemma4 ignored the enum in every run of the design's tests.
        Fixture f({answer(R"({"action":"restart"})"), answer(R"({"action":"reboot the database"})"), answer("Sure!")});
        const Json params{{"output_schema", plan_schema()}};
        const auto good = f.run(params);
        ORCHA_ASSERT_EQ(good.at("json"), (Json{{"action", "restart"}}));
        ORCHA_ASSERT_EQ(f.server.body(0).at("response_format"),
            (Json{{"type", "json_schema"}, {"json_schema", {{"name", "answer"}, {"strict", true}, {"schema", plan_schema()}}}}));

        const auto bad = f.run(params);
        ORCHA_ASSERT(bad.at("success") == false && !bad.contains("json") && !bad.contains("retryable"));
        ORCHA_ASSERT_EQ(bad.at("error").get<std::string>(),
            std::string("The model's answer does not match output_schema: answer.action must be one of the values its enum lists"));
        ORCHA_ASSERT_EQ(bad.at("usage").at("output_tokens"), Json(7));   // it was paid for
        ORCHA_ASSERT_EQ(f.run(params).at("error"), Json("The model's answer is not valid JSON"));

        // A service that ignores schemas is told in words; Markdown fences are dropped.
        Fixture p({answer("```json\n{\"action\": \"none\"}\n```")}, {{"structured_output", "prompt"}});
        ORCHA_ASSERT_EQ(p.run(params).at("json"), (Json{{"action", "none"}}));
        ORCHA_ASSERT(!p.server.body(0).contains("response_format"));
        ORCHA_ASSERT(has(p.server.body(0).at("messages")[0].at("content"), "\"enum\":[\"restart\",\"none\"]"));
        std::cout << "[PASS] test_ai_structured_answer\n";
    }

    // An answer that may be incomplete is never passed on as a success.
    inline void test_ai_incomplete_answers_fail() {
        using namespace ai_t;
        const auto refusal = http(200, R"({"choices":[{"finish_reason":"stop","message":{"content":null,"refusal":"No."}}]})");
        const auto no_reason = http(200, R"({"choices":[{"message":{"content":"half an ans"}}]})");
        const struct { std::string reply; const char* error; bool final; } cases[] = {
            {answer("", "length"), "cut off at max_output_tokens", true},
            {answer("half", "length"), "cut off at max_output_tokens", true},
            {answer("", "content_filter"), "refused to answer", true},
            {refusal, "refused to answer", true},
            {no_reason, "without saying that it is complete", false},
            {answer(""), "answer is empty", false},
            {http(200, "{oops"), "not valid JSON", false},
            {http(200, "{}"), "does not understand", false},
            {http(200, std::string(100, '[') + std::string(100, ']')), "not valid JSON", false},
        };
        for (const auto& c : cases) {
            Fixture f({c.reply});
            const auto out = f.run(Json::object());
            ORCHA_ASSERT(out.at("success") == false);
            ORCHA_ASSERT(has(out.at("error"), c.error));
            ORCHA_ASSERT_EQ(out.contains("retryable"), c.final);
            ORCHA_ASSERT_EQ(f.server.requests().size(), std::size_t(1));   // never asked twice
        }
        std::cout << "[PASS] test_ai_incomplete_answers_fail\n";
    }

    inline void test_ai_provider_errors() {
        using namespace ai_t;
        {   // overloads are tried again, at the pace the provider asks for
            Fixture f({http(429, "{}", "Retry-After: 0\r\n"), http(529, "{}"), answer("ok")});
            ORCHA_ASSERT_EQ(f.run(Json::object()).at("text"), Json("ok"));
            ORCHA_ASSERT_EQ(f.server.requests().size(), std::size_t(3));
        }
        {   // twice at most
            Fixture f({http(503, R"({"error":{"message":"warming up"}})")});
            const auto out = f.run(Json::object());
            ORCHA_ASSERT_EQ(out.at("error"), Json("AI provider 'local' answered HTTP 503: warming up"));
            ORCHA_ASSERT(!out.contains("retryable"));
            ORCHA_ASSERT_EQ(f.server.requests().size(), std::size_t(3));
        }
        {   // a long Retry-After is the step's own retry to wait for
            Fixture f({http(429, "{}", "retry-after: 3600\r\n")});
            const auto start = Clock::now();
            ORCHA_ASSERT(has(f.run(Json::object()).at("error"), "HTTP 429"));
            ORCHA_ASSERT(timeouts::ms_since(start) < 3000);
            ORCHA_ASSERT_EQ(f.server.requests().size(), std::size_t(1));
        }
        {   // a wrong key is final, and never quoted back
            Fixture f({http(401, R"({"error":{"message":"Bad key sk-test-0123456789"}})")}, {{"api_key_secret", "ai_key"}});
            const auto out = f.run(Json::object());
            ORCHA_ASSERT_EQ(out.at("error"), Json("AI provider 'local' answered HTTP 401: Bad key ***"));
            ORCHA_ASSERT_EQ(out.at("retryable"), Json(false));
            ORCHA_ASSERT_EQ(f.server.requests().size(), std::size_t(1));

            // Not even in part, where the message is cut.
            const auto message = std::string(485, 'x') + "sk-test-0123456789 and more text after the key";
            Fixture cut({http(401, Json{{"error", {{"message", message}}}}.dump())}, {{"api_key_secret", "ai_key"}});
            ORCHA_ASSERT(!has(cut.run(Json::object()).at("error"), "sk-"));
            Fixture echo({answer("You sent sk-test-0123456789")}, {{"api_key_secret", "ai_key"}});
            ORCHA_ASSERT_EQ(echo.run(Json::object()).at("text"), Json("You sent ***"));
        }
        {   // the key and the prompt stay with the configured host
            FakeProvider elsewhere({answer("stolen")});
            Fixture f({http(307, "", "Location: " + elsewhere.url() + "/chat/completions\r\n")}, {{"api_key_secret", "ai_key"}});
            ORCHA_ASSERT(has(f.run(Json::object()).at("error"), "redirect, which Orcha does not follow"));
            ORCHA_ASSERT(elsewhere.requests().empty());
        }
        {   // a missing or unusable key: nothing is sent
            Fixture f({answer("x")}, {{"api_key_secret", "nope"}});
            // The name is not shown: it may be the key, pasted there by mistake.
            const auto missing = f.run(Json::object());
            ORCHA_ASSERT(has(missing.at("error"), "api_key_secret was not found") && !has(missing.at("error"), "nope"));
            f.secrets->values["nope"] = "two\r\nX-Injected: lines";
            const auto out = f.run(Json::object());
            ORCHA_ASSERT(has(out.at("error"), "unusable API key") && !has(out.at("error"), "Injected"));
            ORCHA_ASSERT(f.server.requests().empty());
        }
        {   // nobody listens
            int port = 0;
            { timeouts::SilentServer closed; port = closed.port; }
            Ai::ModelClient::Options quick;
            quick.first_delay = 1ms;
            Ai::AiCommand command(std::make_shared<const Ai::ModelClient>(
                config_for("http://127.0.0.1:" + std::to_string(port) + "/v1"), nullptr, quick));
            const auto out = command.execute({{"provider", "local"}, {"prompt", "x"}});
            ORCHA_ASSERT(has(out.at("error"), "AI provider 'local' could not be reached: "));
        }
        std::cout << "[PASS] test_ai_provider_errors\n";
    }

    inline void test_ai_timeout_and_cancel() {
        using namespace ai_t;
        Fixture f({""});   // accepts and stays silent
        auto start = Clock::now();
        const auto late = f.run(Json::object(), Core::ExecutionControl({}, Clock::now() + 300ms));
        ORCHA_ASSERT_EQ(late.at("error"), Json("AI provider 'local' did not answer in time"));
        ORCHA_ASSERT(timeouts::ms_since(start) < 3000);

        std::stop_source stop;
        const Core::ExecutionControl control(stop.get_token(), std::nullopt);
        std::jthread canceller([&] { std::this_thread::sleep_for(200ms); stop.request_stop(); });
        start = Clock::now();
        ORCHA_ASSERT(has(f.run(Json::object(), control).at("error"), "was cancelled"));
        ORCHA_ASSERT(timeouts::ms_since(start) < 3000);
        ORCHA_ASSERT(control.stop_may_have_been_seen());

        // Also while it waits to try again.
        Fixture busy({http(429, "{}", "Retry-After: 20\r\n")});
        std::stop_source stop2;
        std::jthread canceller2([&] { std::this_thread::sleep_for(200ms); stop2.request_stop(); });
        start = Clock::now();
        ORCHA_ASSERT(has(busy.run(Json::object(), Core::ExecutionControl(stop2.get_token(), std::nullopt)).at("error"), "was cancelled"));
        ORCHA_ASSERT(timeouts::ms_since(start) < 3000);
        std::cout << "[PASS] test_ai_timeout_and_cancel\n";
    }

    // Through the engine: what the run treats as secret is never sent, and a
    // workflow cannot read a provider's key under any spelling of its name.
    inline void test_ai_masks_secrets_and_keeps_keys() {
        using namespace ai_t;
        Fixture f({answer("fine")}, {{"api_key_secret", "ai_key"}});
        auto registry = std::make_shared<Core::CommandRegistry>();
        ORCHA_ASSERT(registry->register_command(f.command));
        Workflow::EngineOptions options;
        options.secrets = std::make_shared<Core::ReservedSecretProvider>(f.secrets, std::vector<std::string>{"ai_key"});
        Workflow::WorkflowEngine engine(registry, std::make_shared<Workflow::SyncStepExecutor>(), nullptr, options);

        const auto def = Workflow::WorkflowDefinition::from_json(Json::parse(R"({"secrets":["db"],
            "inputs":{"token":{"type":"string","sensitive":true}},
            "steps":[{"command":"ai","params":{"provider":"local","system":"db is {{secrets.db}}",
                      "prompt":"token {{inputs.token}} and {{secrets.db}}"}}]})"));
        const auto result = engine.execute(def, Json{{"token", "tok-very-private"}});
        ORCHA_ASSERT(result.success);
        ORCHA_ASSERT_EQ(f.server.body(0).at("messages"), Json::parse(R"([{"role":"system","content":"db is ***"},
            {"role":"user","content":"token *** and ***"}])"));

        for (const char* name : {"ai_key", "AI_KEY", "ai-key"}) {
            f.secrets->values[name] = "sk-test-0123456789";
            const auto read = engine.execute(Workflow::WorkflowDefinition::from_json(
                Json{{"secrets", {name}}, {"steps", Json::array()}}));
            ORCHA_ASSERT_FALSE(read.success);
            ORCHA_ASSERT(read.error_message.find("API key of an AI provider") != std::string::npos);
        }
        std::cout << "[PASS] test_ai_masks_secrets_and_keeps_keys\n";
    }

    // A step output in a prompt reaches the model as JSON, and a secret in it
    // stays masked however often it was escaped on the way.
    inline void test_ai_step_outputs_in_prompts() {
        using namespace ai_t;
        Fixture f({answer("fine")});
        f.secrets->values["db"] = "pa\"ss\\word-XYZ";
        auto registry = std::make_shared<Core::CommandRegistry>();
        ORCHA_ASSERT(registry->register_command(f.command));
        ORCHA_ASSERT(registry->register_command(std::make_shared<JsonEcho>("json_echo")));
        Workflow::EngineOptions options;
        options.secrets = f.secrets;
        Workflow::WorkflowEngine engine(registry, std::make_shared<Workflow::SyncStepExecutor>(), nullptr, options);
        const auto result = engine.execute(Workflow::WorkflowDefinition::from_json(Json::parse(R"({"secrets":["db"],"steps":[
            {"name":"a","command":"json_echo","params":{"v":"{{secrets.db}}","n":0.1}},
            {"command":"ai","params":{"provider":"local","prompt":"once {{steps.a.output.text}}"}},
            {"command":"ai","params":{"provider":"local","prompt":"all {{steps.a.output}}"}},
            {"command":"json_echo","params":{"v":"{{steps.a.output}}"}}]})")));
        ORCHA_ASSERT(result.success);
        ORCHA_ASSERT_EQ(f.server.body(0).at("messages")[0].at("content"), Json(R"(once {"n":0.1,"v":"***"})"));
        ORCHA_ASSERT_EQ(f.server.body(1).at("messages")[0].at("content"),
                        Json(R"(all {"params":{"n":0.1,"v":"***"},"text":"{\"n\":0.1,\"v\":\"***\"}"})"));
        // Stored results hide it too; other commands get what they always got.
        ORCHA_ASSERT_EQ(result.step_results.at(0).output.at("text"), Json(R"({"n":0.1,"v":"***"})"));
        ORCHA_ASSERT_EQ(result.step_results.at(3).output.at("params").at("v"), Json("<non-scalar>"));
        std::cout << "[PASS] test_ai_step_outputs_in_prompts\n";
    }

    // A secret that is an everyday word masks text, not the schema's own words.
    inline void test_ai_schema_survives_masking() {
        using namespace ai_t;
        Fixture f({answer(R"({"action":"restart"})")});
        Workflow::ExecutionContext::SecretsScope scope(std::make_shared<const std::vector<std::string>>(
            std::vector<std::string>{"object", "action"}));
        auto schema = plan_schema();
        schema["description"] = "the action to take";
        const auto out = f.run({{"prompt", "pick an action"}, {"output_schema", schema}});
        ORCHA_ASSERT_EQ(out.at("json"), (Json{{"action", "restart"}}));
        schema["description"] = "the *** to take";
        ORCHA_ASSERT_EQ(f.server.body(0).at("response_format").at("json_schema").at("schema"), schema);
        ORCHA_ASSERT_EQ(f.server.body(0).at("messages")[0].at("content"), Json("pick an ***"));
        std::cout << "[PASS] test_ai_schema_survives_masking\n";
    }

    inline void test_ai_odd_provider_values() {
        using namespace ai_t;
        // Counts are added to budgets later: a negative or overflowing one is unknown.
        const auto counts = [](const char* in, const char* out) {
            return Ai::OpenAiCompatible::parse_reply(Json::parse(
                std::string(R"({"choices":[{"finish_reason":"stop","message":{"content":"x"}}],"usage":{"prompt_tokens":)") +
                in + R"(,"completion_tokens":)" + out + "}}"));
        };
        ORCHA_ASSERT(!counts("18446744073709551615", "-5").input_tokens && !counts("1", "-5").output_tokens);
        ORCHA_ASSERT_EQ(counts("3", "1").input_tokens.value_or(0), std::int64_t(3));

        // Step output that is not UTF-8, inside a schema written into the prompt.
        Fixture f({answer(R"({"action":"none"})")}, {{"structured_output", "prompt"}});
        auto schema = plan_schema();
        schema["description"] = "bad \xff byte";
        ORCHA_ASSERT_EQ(f.run({{"output_schema", schema}}).at("success"), Json(true));

        // http://[::1]: accepted as this machine, so it has to work.
        const int fd = ::socket(AF_INET6, SOCK_STREAM, 0);
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_loopback;
        socklen_t len = sizeof addr;
        if (fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 && ::listen(fd, 1) == 0 &&
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            std::thread peer([fd] {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 5000) <= 0) return;
                const int conn = ::accept(fd, nullptr, nullptr);
                char buf[4096];
                (void)::recv(conn, buf, sizeof buf, 0);
                const auto reply = answer("six");
                (void)::send(conn, reply.data(), reply.size(), 0);
                ::close(conn);
            });
            Ai::AiCommand command(std::make_shared<const Ai::ModelClient>(
                config_for("http://[::1]:" + std::to_string(ntohs(addr.sin6_port)) + "/v1"), nullptr));
            const auto out = command.execute({{"provider", "local"}, {"prompt", "x"}});
            peer.join();
            ORCHA_ASSERT_EQ(out.at("text"), Json("six"));
        }
        if (fd >= 0) ::close(fd);
        std::cout << "[PASS] test_ai_odd_provider_values\n";
    }

    inline void test_ai_params_are_checked_first() {
        using namespace ai_t;
        Fixture f({answer("x")});
        const auto refused = [&](const char* param, Json value, const char* message) {
            Json params{{"provider", "local"}, {"prompt", "hi"}};
            params[param] = std::move(value);
            const auto r = f.command->validate(params);
            return !r.is_ok() && r.error().parameter_name == param && r.error().message.find(message) != std::string::npos;
        };
        ORCHA_ASSERT(refused("provider", "openai", "No AI provider is named 'openai'; configured: local"));
        ORCHA_ASSERT(refused("model", "huge", "it offers: small, large"));
        ORCHA_ASSERT(refused("prompt", "", "Is empty"));
        ORCHA_ASSERT(refused("prompt", 5, "string"));
        ORCHA_ASSERT(refused("effort", "max", "low, medium or high"));
        ORCHA_ASSERT(refused("max_output_tokens", 0, "between 1"));
        ORCHA_ASSERT(refused("base_url", "http://evil", "Unknown parameter"));
        ORCHA_ASSERT(refused("output_schema", Json{{"type", "string"}}, "at its root"));
        ORCHA_ASSERT(f.run({{"effort", "max"}}).at("retryable") == false);
        ORCHA_ASSERT(f.server.requests().empty());

        const Ai::AiCommand none(std::make_shared<const Ai::ModelClient>(Config::AiConfig{}, nullptr));
        ORCHA_ASSERT(none.validate({{"provider", "local"}, {"prompt", "x"}}).error().message.find("No AI provider is configured") == 0);
        std::cout << "[PASS] test_ai_params_are_checked_first\n";
    }

    inline void test_ai_mistakes_found_on_save() {
        using namespace ai_t;
        Jobs::JobService service(std::make_shared<Jobs::SqliteJobStore>(":memory:"), nullptr, nullptr);
        service.set_definition_check(Ai::definition_error);
        const auto error = [&](const std::string& step) {
            return service.limits_error(Workflow::WorkflowDefinition::from_json(Json::parse(
                R"({"steps":[{"try":[{"branches":[[)" + step + R"(]]}],"catch":[]}]})"))).value_or("");
        };
        ORCHA_ASSERT_EQ(error(R"({"command":"ai","name":"plan","params":{"provider":"p","prompt":"x","output_schema":{"type":"string"}}})"),
            std::string("ai step 'plan': output_schema must have \"type\": \"object\" at its root"));
        ORCHA_ASSERT_EQ(error(R"({"command":"ai","params":{"provider":"p","prmpt":"x"}})"),
            std::string("ai step: unknown parameter 'prmpt'"));
        // An argument can fill in part of a schema.
        ORCHA_ASSERT_EQ(service.limits_error(Workflow::WorkflowDefinition::from_json(Json::parse(R"({"inputs":{"allowed":{"type":"array"}},
            "steps":[{"command":"ai","params":{"provider":"p","prompt":"x","output_schema":{"type":"object","additionalProperties":false,
                      "properties":{"a":{"enum":"{{inputs.allowed}}"}}}}}]})"))).value_or(""), std::string());
        // Another command's params are its own; a placeholder is checked when the step runs.
        ORCHA_ASSERT_EQ(error(R"({"command":"echo","params":{"prmpt":"x"}})"), std::string());
        ORCHA_ASSERT_EQ(error(R"({"command":"ai","params":{"provider":"p","prompt":"x","output_schema":"{{inputs.s}}"}})").find("output_schema"), std::string::npos);
        // Jobs that were saved before are named at startup.
        Jobs::JobDefinition old;
        old.name = "old";
        old.definition = Json::parse(R"({"steps":[{"command":"ai","params":{"prmpt":"x"}}]})");
        (void)service.store()->create_job(old);
        ORCHA_ASSERT_EQ(service.invalid_jobs().size(), std::size_t(1));
        std::cout << "[PASS] test_ai_mistakes_found_on_save\n";
    }

    inline void test_ai_config() {
        using namespace ai_t;
        const auto errors = [](const std::string& yaml) {
            Config::YamlConfiguration config;
            ORCHA_ASSERT(config.load_from_string(yaml));
            std::string all;
            for (const auto& i : Config::ConfigValidator{}.validate(config).issues) all += i.to_string() + "\n";
            return all;
        };
        const auto entry = [](const std::string& lines) { return "ai:\n  providers:\n    p:\n" + lines; };
        const std::string ok = "      type: openai_compatible\n      models: [\"a:b\"]\n";
        const auto says = [&](const std::string& yaml, const char* text) { return errors(yaml).find(text) != std::string::npos; };

        ORCHA_ASSERT(!says(entry(ok + "      base_url: http://localhost:11434/v1/\n"), "ai.providers"));
        ORCHA_ASSERT(says(entry(ok), "ai.providers.p.base_url"));
        ORCHA_ASSERT(says(entry(ok + "      base_url: ftp://x\n"), "Must start with http"));
        ORCHA_ASSERT(says(entry(ok + "      base_url: https://me:pw@x/v1\n"), "Must not hold a user name"));
        ORCHA_ASSERT(!says(entry(ok + "      base_url: https://me:pw@x/v1\n"), "me:pw"));
        ORCHA_ASSERT(says(entry(ok + "      base_url: http://ai.example/v1\n      api_key_secret: k\n"), "unencrypted"));
        ORCHA_ASSERT(!says(entry(ok + "      base_url: http://127.0.0.1:1/v1\n      api_key_secret: k\n"), "unencrypted"));
        ORCHA_ASSERT(says(entry(ok + "      base_url: https://x/v1\n      api_key_secret: k\n"), "no secrets source"));
        ORCHA_ASSERT(says(entry(ok + "      base_url: https://x/v1\n      api_key: sk-123\n"), "ai.providers.p.api_key"));
        ORCHA_ASSERT(says(entry("      type: magic\n      base_url: https://x/v1\n      models: [a]\n"), "Unknown type 'magic'"));
        ORCHA_ASSERT(says(entry("      type: openai_compatible\n      base_url: https://x/v1\n"), "at least one model"));
        // "127." may start a public name; upper case and IPv6 are still this machine.
        const auto keyed = [&](const std::string& url) { return says(entry(ok + "      base_url: \"" + url + "\"\n      api_key_secret: k\n"), "unencrypted"); };
        ORCHA_ASSERT(keyed("http://127.evil.example/v1") && keyed("http://10.0.0.1/v1") && keyed("http://[2001:db8::1]/v1"));
        ORCHA_ASSERT(!keyed("http://LOCALHOST:1/v1") && !keyed("http://[::1]:1/v1") && !keyed("http://127.8.8.8/v1"));
        // Mistakes the parser throws for are errors like any other (exit 2), and quote nothing.
        for (const char* broken : {"ai:\n  providers:\n    a: {type: sk-1}\n    a: {type: sk-1}\n",
                                   "ai:\n  providers:\n    a: {models: [!!int sk-1]}\n"}) {
            ORCHA_ASSERT(says(broken, "ai.providers") && !says(broken, "sk-1"));
        }
        ORCHA_ASSERT(says("ai:\n  providers: [a]\n", "Must map provider names"));

        // Docker: the whole mapping as JSON in one variable.
        const auto from_env = [](const char* value) {
            ::setenv("ORCHATEST_AI_PROVIDERS", value, 1);
            Config::YamlConfiguration config;
            config.merge_environment("ORCHATEST_");
            ::unsetenv("ORCHATEST_AI_PROVIDERS");
            return Config::AiConfig::from_config(config);
        };
        const auto env = from_env(R"({"local":{"type":"openai_compatible","base_url":"http://host.docker.internal:11434/v1/","models":["m:latest"]}})");
        ORCHA_ASSERT(env.errors.empty());
        ORCHA_ASSERT_EQ(env.providers.at("local").base_url, std::string("http://host.docker.internal:11434/v1"));
        ORCHA_ASSERT_EQ(env.providers.at("local").models, std::vector<std::string>{"m:latest"});
        ORCHA_ASSERT_EQ(from_env("{oops").errors.size(), std::size_t(1));
        ORCHA_ASSERT(from_env("").errors.empty() && from_env("").providers.empty());
        std::cout << "[PASS] test_ai_config\n";
    }
#endif

    inline void test_output_schema() {
        const auto parse = [](const char* s) { return Json::parse(s); };
        const auto schema = parse(R"({"type":"object","additionalProperties":false,"required":["a","list"],"properties":{
            "a":{"type":"integer"},"note":{"type":["string","null"]},
            "list":{"type":"array","items":{"type":"object","additionalProperties":false,"required":["k"],
                    "properties":{"k":{"anyOf":[{"type":"string"},{"const":0}]}}}}}})");
        ORCHA_ASSERT(!Ai::schema_error(schema));
        ORCHA_ASSERT(!Ai::requires_every_property(schema));   // note is optional
        const auto wrong = [&](const char* value) { return Ai::schema_mismatch(schema, parse(value)).value_or(""); };
        ORCHA_ASSERT_EQ(wrong(R"({"a":1,"list":[{"k":"x"},{"k":0}],"note":null})"), std::string());
        ORCHA_ASSERT_EQ(wrong(R"({"a":2.0,"list":[]})"), std::string());
        ORCHA_ASSERT_EQ(wrong(R"({"a":2.5,"list":[]})"), std::string("answer.a must be of type integer"));
        ORCHA_ASSERT_EQ(wrong(R"({"a":"1","list":[]})"), std::string("answer.a must be of type integer"));
        ORCHA_ASSERT_EQ(wrong(R"({"a":1})"), std::string("answer.list is missing"));
        ORCHA_ASSERT_EQ(wrong(R"({"a":1,"list":[],"secret-x":1})"), std::string("answer has a property its schema does not list"));
        ORCHA_ASSERT_EQ(wrong(R"({"a":1,"list":[{"k":"x"},{"k":1}]})"), std::string("answer.list[1].k matches none of its anyOf alternatives"));
        ORCHA_ASSERT_EQ(wrong("[]"), std::string("answer must be of type object"));

        for (const char* bad : {
                 R"({"type":"string"})", R"([])",
                 R"({"type":"object","properties":{}})",                                                      // open
                 R"({"type":"object","additionalProperties":false})",                                         // no properties
                 R"({"type":"object","additionalProperties":false,"properties":{"a":{}}})",                   // says nothing
                 R"({"type":"object","additionalProperties":false,"properties":{"a":{"type":"text"}}})",
                 R"({"type":"object","additionalProperties":false,"properties":{"a":{"type":"array"}}})",
                 R"({"type":"object","additionalProperties":false,"properties":{"a":{"enum":[]}}})",
                 R"({"type":"object","additionalProperties":false,"properties":{"a":{"type":"integer","minimum":1}}})",
                 R"({"type":"object","additionalProperties":false,"properties":{},"required":["b"]})"}) {
            ORCHA_ASSERT(Ai::schema_error(parse(bad)));
        }
        Json deep = parse(R"({"type":"string"})");
        for (int i = 0; i < 40; ++i) deep = Json{{"type", "array"}, {"items", deep}};
        ORCHA_ASSERT(Ai::schema_error(Json{{"type", "object"}, {"additionalProperties", false}, {"properties", {{"d", deep}}}}));

        // Bounded work, whatever the schema and the model make of it.
        Json many = Json::array();
        for (int i = 0; i < 3000; ++i) many.push_back(Json{{"const", i}});
        const Json wide{{"type", "object"}, {"additionalProperties", false},
                        {"properties", {{"l", {{"type", "array"}, {"items", {{"anyOf", many}}}}}}}};
        ORCHA_ASSERT(!Ai::schema_error(wide));
        ORCHA_ASSERT_EQ(Ai::schema_mismatch(wide, Json{{"l", std::vector<int>(5000, 2999)}}).value_or(""),
                        std::string("answer is too large to check"));
        std::cout << "[PASS] test_output_schema\n";
    }

    inline void run_ai_step_tests() {
        std::cout << "\n-- AI steps --\n";
        test_output_schema();
#if !defined(_WIN32)
        test_ai_request_and_answer();
        test_ai_structured_answer();
        test_ai_incomplete_answers_fail();
        test_ai_provider_errors();
        test_ai_timeout_and_cancel();
        test_ai_masks_secrets_and_keeps_keys();
        test_ai_step_outputs_in_prompts();
        test_ai_schema_survives_masking();
        test_ai_odd_provider_values();
        test_ai_params_are_checked_first();
        test_ai_mistakes_found_on_save();
        test_ai_config();
#endif
    }

} // namespace Orcha::Tests
