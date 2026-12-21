//
// YamlTests.hpp - YAML <-> JSON conversion (utils/YamlJson.hpp), YAML request
// bodies (agent/HttpBody.hpp), the definition conversion endpoint and YAML job
// bodies on the jobs API.
//

#pragma once

#include "../agent/HttpBody.hpp"
#include "../agent/routes/DashboardRoute.hpp"
#include "../agent/routes/DefinitionRoute.hpp"
#include "../agent/routes/JobRoute.hpp"
#include "../jobs/RunQueue.hpp"
#include "../jobs/SqliteJobStore.hpp"
#include "../utils/YamlJson.hpp"

#include "Assertions.hpp"
#include <algorithm>
#include <chrono>
#include <clocale>
#include <iostream>
#include <limits>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace yaml_tests {
        using OJson = nlohmann::ordered_json;

        inline Agent::HttpRequest request(const std::string& method, const std::string& path,
                                          const std::string& content_type, std::string body) {
            Agent::HttpRequest r;
            r.method = method;
            r.path = path;
            r.body = std::move(body);
            if (!content_type.empty()) r.headers.emplace_back("Content-Type", content_type);
            return r;
        }

        /// Runs @p fn, which must throw a YamlError; returns it.
        template <class Fn>
        Utils::YamlError expect_yaml_error(Fn&& fn) {
            try {
                fn();
            } catch (const Utils::YamlError& ex) {
                return ex;
            }
            throw std::runtime_error("expected a YamlError");
        }
    } // namespace yaml_tests

    // ========== Scalar resolution ==========

    inline void test_yaml_scalars_follow_core_schema() {
        using Utils::parse_yaml;
        const auto doc = parse_yaml(
            "int: 42\nneg: -7\nplus: +3\nhex: 0x1F\noct: 0o17\nfloat: 1.5\nexp: 1e3\ndot: .5\n"
            "t: true\nT: True\nf: FALSE\nn: null\ntilde: ~\nempty:\n"
            "yes: yes\non: on\ninf: .inf\nnan: .nan\nword: 12ab\nbig: 99999999999999999999\n"
            "q1: '5'\nq2: \"true\"\nq3: \"null\"\nstr: !!str 7\nblock: |\n  5\n");
        ORCHA_ASSERT(doc["int"] == 42 && doc["int"].is_number_integer());
        ORCHA_ASSERT(doc["neg"] == -7);
        ORCHA_ASSERT(doc["plus"] == 3);
        ORCHA_ASSERT(doc["hex"] == 31);
        ORCHA_ASSERT(doc["oct"] == 15);
        ORCHA_ASSERT(doc["float"] == 1.5);
        ORCHA_ASSERT(doc["exp"] == 1000.0 && doc["exp"].is_number_float());
        ORCHA_ASSERT(doc["dot"] == 0.5);
        ORCHA_ASSERT(doc["t"] == true && doc["T"] == true && doc["f"] == false);
        ORCHA_ASSERT(doc["n"].is_null() && doc["tilde"].is_null() && doc["empty"].is_null());
        // YAML 1.1 booleans, inf/nan (no JSON form) and near-numbers stay strings.
        ORCHA_ASSERT(doc["yes"] == "yes" && doc["on"] == "on");
        ORCHA_ASSERT(doc["inf"] == ".inf" && doc["nan"] == ".nan");
        ORCHA_ASSERT(doc["word"] == "12ab");
        ORCHA_ASSERT(doc["big"].is_number_float());
        // Quoted, explicitly tagged and block scalars are strings.
        ORCHA_ASSERT(doc["q1"] == "5" && doc["q2"] == "true" && doc["q3"] == "null");
        ORCHA_ASSERT(doc["str"] == "7");
        ORCHA_ASSERT(doc["block"] == "5\n");

        // Explicit core tags are honoured and checked; others are rejected.
        const auto tagged = parse_yaml("i: !!int 5\nf: !!float 5\nb: !!bool true\n");
        ORCHA_ASSERT(tagged["i"] == 5 && tagged["f"].is_number_float() && tagged["b"] == true);
        (void)yaml_tests::expect_yaml_error([] { (void)parse_yaml("x: !!bool yes\n"); });
        (void)yaml_tests::expect_yaml_error([] { (void)parse_yaml("x: !custom 5\n"); });

        // Floats do not depend on the C locale (strtod would give 1 under de_DE).
        if (const char* old = std::setlocale(LC_NUMERIC, nullptr); old) {
            const std::string saved = old;
            if (std::setlocale(LC_NUMERIC, "de_DE.UTF-8") || std::setlocale(LC_NUMERIC, "de_DE")) {
                const auto localized = parse_yaml("x: 1.5\n");
                std::setlocale(LC_NUMERIC, saved.c_str());
                ORCHA_ASSERT(localized["x"] == 1.5);
            }
        }
        std::cout << "[PASS] test_yaml_scalars_follow_core_schema\n";
    }

    // ========== Round trip ==========

    inline void test_yaml_round_trip_is_lossless() {
        using namespace yaml_tests;
        OJson tricky = OJson::array();
        for (const char* s : {"123", "-4", "1.5", "1e5", "0x1F", "true", "False", "null", "~", "",
                              ".inf", "yes", "{{steps.greet.output.echoed}}", "a: b", "a #b", "#c",
                              "- x", "-", "?", "*alias", "&anchor", "!tag", "%x", "@x", "`x", "key:",
                              " lead", "trail ", "http://example.com/a?b=c#d", "it's \"quoted\"",
                              "line1\nline2", "line1\nline2\n", "a\n\n", "\nstarts with newline",
                              "  indented\nnext", "tab\there", "ctrl\x01" "char", "crlf\r\nline",
                              "ünïcödé 日本語 ✓", "end\n  \n"}) {
            tricky.push_back(s);
        }
        OJson value = {
            {"name", "deploy"},
            {"timeout_ms", 30000},
            {"ratio", 1.0},
            {"tiny", 1.5e-7},
            {"huge", std::numeric_limits<std::uint64_t>::max()},
            {"negative", std::numeric_limits<std::int64_t>::min()},
            {"enabled", false},
            {"nothing", nullptr},
            {"empty_map", OJson::object()},
            {"empty_list", OJson::array()},
            {"nested", OJson::array({OJson::array({1, OJson::array({2, 3})}), OJson::object()})},
            {"strings", tricky},
            {"", "empty key"}, {"123", "numeric key"}, {"null", "null key"}, {"a: b", "colon key"},
            {"- k", "dash key"}, {"multi\nline key", 1},
            {"steps", OJson::array({
                OJson{{"name", "greet"}, {"command", "echo"},
                      {"params", {{"message", "Hello"}, {"tags", OJson::array({"a", "b"})}}}},
                OJson{{"command", "shell_exec"}, {"params", {{"command", "echo one\necho two"}}}}})}
        };
        const auto text = Utils::json_to_yaml(value);
        const auto back = Utils::parse_yaml<OJson>(text);
        ORCHA_ASSERT(back == value && "YAML round trip must be lossless, key order included");
        ORCHA_ASSERT(back.dump() == value.dump());

        // Every string survives on its own too (exercises the top-level scalar path).
        for (const auto& s : tricky) {
            ORCHA_ASSERT(Utils::parse_yaml<OJson>(Utils::json_to_yaml(s)) == s);
        }
        std::cout << "[PASS] test_yaml_round_trip_is_lossless\n";
    }

    inline void test_yaml_emitter_output_is_readable() {
        using namespace yaml_tests;
        const OJson def = {
            {"rollback", "reverse"},
            {"steps", OJson::array({
                OJson{{"name", "greet"}, {"command", "echo"},
                      {"params", {{"message", "Hello, {{steps.x.output}}"}, {"count", 3}}}},
                OJson{{"command", "shell_exec"},
                      {"params", {{"command", "echo one\necho two"}, {"env", OJson::object()}}}}})}
        };
        const std::string expected =
            "rollback: reverse\n"
            "steps:\n"
            "  - name: greet\n"
            "    command: echo\n"
            "    params:\n"
            "      message: Hello, {{steps.x.output}}\n"
            "      count: 3\n"
            "  - command: shell_exec\n"
            "    params:\n"
            "      command: |-\n"
            "        echo one\n"
            "        echo two\n"
            "      env: {}\n";
        const auto text = Utils::json_to_yaml(def);
        if (text != expected) std::cerr << "Got:\n" << text;
        ORCHA_ASSERT(text == expected);
        // Placeholders at the start of a value need quotes ('{' opens a flow map).
        ORCHA_ASSERT(Utils::json_to_yaml(OJson{{"m", "{{step1.output}}"}}) ==
                     "m: \"{{step1.output}}\"\n");
        ORCHA_ASSERT(Utils::json_to_yaml(OJson{{"port", "8080"}}) == "port: \"8080\"\n");
        // Quoted for YAML 1.1 readers too (booleans, dates).
        ORCHA_ASSERT(Utils::json_to_yaml(OJson{{"a", "yes"}, {"b", "Off"}, {"c", "2024-01-01"}}) ==
                     "a: \"yes\"\nb: \"Off\"\nc: \"2024-01-01\"\n");
        std::cout << "[PASS] test_yaml_emitter_output_is_readable\n";
    }

    // ========== Errors and limits ==========

    inline void test_yaml_errors_carry_positions() {
        using namespace yaml_tests;
        auto syntax = expect_yaml_error([] { (void)Utils::parse_yaml("steps:\n  - a\n  b: [1, 2\n"); });
        ORCHA_ASSERT(syntax.line() > 0 && syntax.column() > 0);

        auto dup = expect_yaml_error([] { (void)Utils::parse_yaml("name: a\nsteps: []\nname: b\n"); });
        ORCHA_ASSERT(dup.line() == 3 && dup.column() == 1);
        ORCHA_ASSERT(dup.message().find("Duplicate key 'name'") != std::string::npos);

        auto docs = expect_yaml_error([] { (void)Utils::parse_yaml("a: 1\n---\nb: 2\n"); });
        ORCHA_ASSERT(docs.message().find("Expected one YAML document") != std::string::npos);

        auto key = expect_yaml_error([] { (void)Utils::parse_yaml("? [a, b]\n: c\n"); });
        ORCHA_ASSERT(key.message().find("Mapping keys must be strings") != std::string::npos);

        ORCHA_ASSERT(Utils::parse_yaml("").is_null());
        ORCHA_ASSERT(Utils::parse_yaml("# only a comment\n").is_null());
        std::cout << "[PASS] test_yaml_errors_carry_positions\n";
    }

    inline void test_yaml_limits_bound_untrusted_input() {
        using namespace yaml_tests;
        // Nesting: 64 levels are fine, 65 are not (as for JSON bodies).
        const auto nested = [](int n) { return std::string(n, '[') + std::string(n, ']'); };
        ORCHA_ASSERT(Utils::parse_yaml(nested(64)).is_array());
        auto deep = expect_yaml_error([&] { (void)Utils::parse_yaml(nested(65)); });
        ORCHA_ASSERT(deep.message().find("maximum depth of 64") != std::string::npos);
        // Past yaml-cpp's own recursion guard: a clean error, not a crash.
        (void)expect_yaml_error([&] { (void)Utils::parse_yaml(nested(5000)); });

        // "Billion laughs": aliases expand exponentially; the node cap stops it.
        std::string bomb = "a: &a [x, x, x, x, x, x, x, x, x, x]\n";
        for (char c = 'b'; c <= 'j'; ++c) {
            const char prev = static_cast<char>(c - 1);
            bomb += std::string(1, c) + ": &" + c + " [*" + prev + ", *" + prev + ", *" + prev +
                    ", *" + prev + ", *" + prev + ", *" + prev + ", *" + prev + ", *" + prev +
                    ", *" + prev + ", *" + prev + "]\n";
        }
        auto big = expect_yaml_error([&] { (void)Utils::parse_yaml(bomb); });
        ORCHA_ASSERT(big.message().find("too large") != std::string::npos);
        std::cout << "[PASS] test_yaml_limits_bound_untrusted_input\n";
    }

    inline void test_yaml_merge_keys() {
        using namespace yaml_tests;
        const auto doc = Utils::parse_yaml<OJson>(
            "base: &base {command: echo, timeout_ms: 100, params: {message: hi}}\n"
            "extra: &extra {timeout_ms: 999, parallel: true}\n"
            "one:\n  <<: *base\n  timeout_ms: 5\n"
            "two:\n  <<: [*extra, *base]\n"
            "literal:\n  \"<<\": kept\n");
        // The mapping's own keys win; merged keys keep the source's order.
        ORCHA_ASSERT(doc["one"].dump() == R"({"command":"echo","params":{"message":"hi"},"timeout_ms":5})");
        // Earlier sources win over later ones.
        ORCHA_ASSERT(doc["two"]["timeout_ms"] == 999 && doc["two"]["parallel"] == true &&
                     doc["two"]["command"] == "echo");
        // A quoted "<<" is an ordinary key, and the emitter quotes it.
        ORCHA_ASSERT(doc["literal"]["<<"] == "kept");
        const OJson literal = {{"<<", "kept"}};
        ORCHA_ASSERT(Utils::json_to_yaml(literal) == "\"<<\": kept\n");
        ORCHA_ASSERT(Utils::parse_yaml<OJson>(Utils::json_to_yaml(literal)) == literal);

        // A merged mapping counts at its own level: 63 sequences + a map is
        // within the 64-level limit with or without the merge.
        const std::string open(63, '['), close(63, ']');
        ORCHA_ASSERT(Utils::parse_yaml(open + "{x: 1}" + close).is_array());
        ORCHA_ASSERT(Utils::parse_yaml(open + "{<<: {x: 1}}" + close).is_array());

        auto bad = expect_yaml_error([] { (void)Utils::parse_yaml("a:\n  <<: 5\n"); });
        ORCHA_ASSERT(bad.message().find("merge key") != std::string::npos);
        std::cout << "[PASS] test_yaml_merge_keys\n";
    }

    // Regression: a mapping that merged itself recursed until the stack ran out
    // (merge sources don't add depth), crashing the server from any YAML body.
    inline void test_yaml_recursive_merges_are_errors() {
        using namespace yaml_tests;
        // Request workers run on secondary threads, whose stacks are much
        // smaller than the main thread's (512 KiB on macOS): test there, and
        // carry a failed assertion back instead of terminating the suite.
        std::exception_ptr failure;
        std::thread([&failure] { try {
            const auto message_of = [](const std::string& text) {
                return expect_yaml_error([&] { (void)Utils::parse_yaml(text); }).message();
            };
            const auto contains = [](const std::string& s, const char* part) {
                return s.find(part) != std::string::npos;
            };
            // Directly, and through a mapping nested inside the merged one.
            ORCHA_ASSERT(contains(message_of("a: &x {k: 1, <<: *x}\n"), "contains it"));
            ORCHA_ASSERT(contains(message_of("a: &x\n  k: 1\n  <<: *x\n"), "contains it"));
            ORCHA_ASSERT(contains(message_of("a: &x {b: {<<: *x}}\n"), "contains it"));
            ORCHA_ASSERT(contains(message_of("a: &x {b: [{<<: [{}, *x]}]}\n"), "contains it"));

            // A chain of anchors, each merging the previous one. Converting nN
            // nests N merges: 16 is fine, 17 is an error, and so is a chain of
            // thousands (a stack overflow before the fix).
            const auto chain = [](int n) {
                std::string doc = "n0: &n0 {v: 0}\n";
                for (int i = 1; i <= n; ++i) {
                    doc += "n" + std::to_string(i) + ": &n" + std::to_string(i) +
                           " {<<: *n" + std::to_string(i - 1) + "}\n";
                }
                return doc;
            };
            ORCHA_ASSERT(Utils::parse_yaml(chain(16))["n16"]["v"] == 0);
            ORCHA_ASSERT(contains(message_of(chain(17)), "nested more than 16"));
            ORCHA_ASSERT(contains(message_of(chain(3000)), "nested more than 16"));

            // The deepest accepted input combines both limits: 64 levels of
            // mappings, the innermost merging the end of a 16-merge chain
            // (`deep` itself adds the 16th merge to n15's 15).
            // Level 1 is the document; `deep` opens levels 2..levels.
            const auto deepest = [&](int levels) {
                std::string doc = chain(15) + "deep: ";
                for (int i = 2; i < levels; ++i) doc += "{a: ";
                return doc + "{<<: *n15}" + std::string(levels - 2, '}') + "\n";
            };
            ORCHA_ASSERT(Utils::parse_yaml(deepest(64)).contains("deep"));
            ORCHA_ASSERT(contains(message_of(deepest(65)), "maximum depth of 64"));

            // An anchor merged many times side by side is not recursion.
            std::string wide = "base: &b {v: 1}\n";
            for (int i = 0; i < 500; ++i) wide += "k" + std::to_string(i) + ": {<<: *b}\n";
            ORCHA_ASSERT(Utils::parse_yaml(wide)["k499"]["v"] == 1);
        } catch (...) { failure = std::current_exception(); } }).join();
        if (failure) std::rethrow_exception(failure);
        std::cout << "[PASS] test_yaml_recursive_merges_are_errors\n";
    }

    inline void test_yaml_large_inputs_are_bounded_and_linear() {
        using namespace yaml_tests;
        // Size: refused before yaml-cpp builds its (~100x larger) node tree.
        const std::string big(Utils::YamlLimits{}.max_bytes + 1, '#');
        auto too_big = expect_yaml_error([&] { (void)Utils::parse_yaml(big); });
        ORCHA_ASSERT(too_big.message().find("too large") != std::string::npos);

        // A wide mapping keeps its order and converts in linear time
        // (ordered_json's operator[] made this quadratic: ~3 s for 50k keys).
        // Compare growth, not a fixed budget: 4x the keys takes ~4x the time
        // when linear and ~16x when quadratic, in any build. A fixed 1 s
        // failed under TSan (~1.1 s) and was close in a debug build (~0.75 s).
        const auto wide = [](int keys) {
            std::string text;
            for (int i = 0; i < keys; ++i) text += "k" + std::to_string(i) + ": " + std::to_string(i) + "\n";
            return text;
        };
        const auto convert_time = [](const std::string& text, OJson& out) {
            Utils::YamlLimits roomy;
            roomy.max_bytes = text.size();
            auto best = std::chrono::steady_clock::duration::max();
            for (int attempt = 0; attempt < 2; ++attempt) {   // best of two: less scheduler noise
                const auto start = std::chrono::steady_clock::now();
                out = Utils::parse_yaml<OJson>(text, roomy);
                best = std::min(best, std::chrono::steady_clock::now() - start);
            }
            return std::chrono::duration<double>(best).count();
        };
        OJson small, doc;
        const double t_small = convert_time(wide(12'500), small);
        const double t_large = convert_time(wide(50'000), doc);
        ORCHA_ASSERT(small.size() == 12'500);
        ORCHA_ASSERT(doc.size() == 50'000 && doc.begin().key() == "k0" && doc["k49999"] == 49999);
        ORCHA_ASSERT(t_large < 8 * t_small);

        // JSON into ordered_json: keys per object are capped.
        ORCHA_ASSERT(parse_json_bounded<OJson>(R"({"a":1,"b":{"c":2,"d":3}})", 64, 2).size() == 2);
        bool threw = false;
        try { (void)parse_json_bounded<OJson>(R"({"a":1,"b":2,"c":3})", 64, 2); }
        catch (const std::exception&) { threw = true; }
        ORCHA_ASSERT(threw);
        std::cout << "[PASS] test_yaml_large_inputs_are_bounded_and_linear\n";
    }

    // ========== HTTP ==========

    inline void test_yaml_media_types() {
        using Agent::is_yaml_media_type;
        ORCHA_ASSERT(is_yaml_media_type("application/yaml"));
        ORCHA_ASSERT(is_yaml_media_type("Application/YAML; charset=utf-8"));
        ORCHA_ASSERT(is_yaml_media_type("application/x-yaml"));
        ORCHA_ASSERT(is_yaml_media_type("text/yaml"));
        ORCHA_ASSERT(is_yaml_media_type(" text/x-yaml "));
        ORCHA_ASSERT(!is_yaml_media_type("application/json"));
        ORCHA_ASSERT(!is_yaml_media_type("text/plain"));
        ORCHA_ASSERT(!is_yaml_media_type(""));
        std::cout << "[PASS] test_yaml_media_types\n";
    }

    inline void test_definition_validate_route() {
        using namespace yaml_tests;
        Agent::Routes::DefinitionRoute route;
        const std::string path = "/api/definitions/validate";
        ORCHA_ASSERT(route.can_handle("POST", path));
        const auto body_of = [](const Agent::HttpResponse& r) { return Json::parse(r.body); };

        auto ok = route.handle(request("POST", path, "application/yaml",
            "steps:\n  - name: a\n    command: echo\n  - if: \"steps.a.output.echoed == 'x'\"\n    then:\n      - command: echo\n"));
        ORCHA_ASSERT_EQ(ok.status, Agent::status::OK);
        {
            const auto j = body_of(ok);
            ORCHA_ASSERT_EQ(j.at("valid"), Json(true));
            ORCHA_ASSERT_EQ(j.at("activities"), Json(3));
            ORCHA_ASSERT_EQ(j.at("scopes").at("activities").at("steps[1].then[0]"),
                            (Json{{"list", "steps[1].then"}, {"index", 0}, {"positions", 1}}));
            ORCHA_ASSERT_EQ(j.at("inputs"), Json::array());
        }

        // An invalid definition is a 200 naming where the problem is.
        auto bad = route.handle(request("POST", path, "application/json",
            R"({"steps":[{"command":"echo"},{"if":"true","then":[{"command":"echo","params":{"m":"{{steps.nope.output}}"}}]}]})"));
        ORCHA_ASSERT_EQ(bad.status, Agent::status::OK);
        const auto b = body_of(bad);
        ORCHA_ASSERT_EQ(b.at("valid"), Json(false));
        ORCHA_ASSERT_EQ(b.at("errors").size(), static_cast<size_t>(1));
        ORCHA_ASSERT_EQ(b.at("errors")[0].at("path"), Json("steps[1].then[0]"));
        ORCHA_ASSERT(b.at("errors")[0].at("message").get<std::string>().find("Activity 1.then.0") != std::string::npos);

        auto syntax = route.handle(request("POST", path, "application/json", R"({"steps":[{"if":"1 ===","then":[]}]})"));
        ORCHA_ASSERT_EQ(body_of(syntax).at("errors")[0].at("path"), Json("steps[0].if"));
        // A message naming no location has no path.
        auto nosteps = route.handle(request("POST", path, "application/json", R"({"steps":"x"})"));
        ORCHA_ASSERT_EQ(body_of(nosteps).at("valid"), Json(false));
        ORCHA_ASSERT_FALSE(body_of(nosteps).at("errors")[0].contains("path"));
        // Not a definition at all: 400, as for convert.
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "application/json", "[1]")).status, Agent::status::BadRequest);
        ORCHA_ASSERT_EQ(route.handle(request("GET", path, "application/json", "")).status, Agent::status::MethodNotAllowed);
        std::cout << "[PASS] test_definition_validate_route\n";
    }

    // The designer's completions: what each activity may refer to (§4.3), for
    // valid and invalid definitions alike, linear in the definition.
    inline void test_definition_scopes() {
        using namespace yaml_tests;
        Agent::Routes::DefinitionRoute route;
        const auto validate = [&](const std::string& json) {
            return route.handle(request("POST", "/api/definitions/validate", "application/json", json));
        };
        const auto scopes_of = [&](const std::string& json) { return Json::parse(validate(json).body); };
        // The names an activity sees, following the links as the designer does.
        const auto names_at = [](const Json& scopes, const std::string& where) {
            const auto& acts = scopes.at("activities");
            const auto& lists = scopes.at("lists");
            Json out = Json::array();
            const auto add = [&](const Json& n) {
                if (n.is_string() && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
            };
            std::string list = acts.at(where).at("list");
            size_t upto = acts.at(where).at("index");
            while (true) {
                const auto& l = lists.at(list);
                for (size_t k = 0; k < upto; ++k) add(l.at("names")[k]);
                if (l.contains("sees")) {
                    for (const auto& n : lists.at(l.at("sees").get<std::string>()).at("names")) add(n);
                }
                if (!l.contains("parent")) break;
                const auto& parent = acts.at(l.at("parent").get<std::string>());
                list = parent.at("list");
                upto = parent.at("index");
            }
            return out;
        };
        const auto j = scopes_of(R"({"inputs":{"zz":{"type":"array"},"pw":{"type":"string","sensitive":true}},"steps":[
            {"name":"a","command":"echo"},
            {"name":"each","foreach":"inputs.zz","steps":[
                {"name":"b","command":"echo"},
                {"try":[{"name":"c","command":"echo"}],"catch":{"on":["command"],"steps":[{"if":"true","then":[{"command":"echo"}]}]},"finally":[{"command":"echo"}]}]},
            {"branches":[[{"name":"x","command":"echo"},{"command":"echo"}],{"name":"n","steps":[{"command":"echo"}]}]},
            {"while":"steps.w.output != 1","test":"after","max_iterations":3,"steps":[{"name":"w","command":"echo"}]}]})");
        ORCHA_ASSERT_EQ(j.at("valid"), Json(true));
        const auto& s = j.at("scopes");
        ORCHA_ASSERT_EQ(names_at(s, "steps[1].steps[1]"), (Json{"b", "a"}));
        ORCHA_ASSERT_EQ(s.at("activities").at("steps[1].steps[1]"),
                        (Json{{"list", "steps[1].steps"}, {"index", 1}, {"positions", 1}, {"loop", true}, {"loops", {"each"}}}));
        // A loop's own expression is outside it.
        ORCHA_ASSERT_FALSE(s.at("activities").at("steps[1]").contains("loop"));
        // catch sees the try body (guarded by exists()) and error.*, down into nested blocks; finally sees the body without error.*.
        ORCHA_ASSERT_EQ(names_at(s, "steps[1].steps[1].catch.steps[0]"), (Json{"c", "b", "a"}));
        ORCHA_ASSERT_EQ(s.at("activities").at("steps[1].steps[1].catch.steps[0].then[0]").at("error"), Json(true));
        ORCHA_ASSERT_FALSE(s.at("activities").at("steps[1].steps[1].finally[0]").contains("error"));
        ORCHA_ASSERT_EQ(names_at(s, "steps[1].steps[1].finally[0]"), (Json{"c", "b", "a"}));
        // Branches in both forms; a branch never sees another's names.
        ORCHA_ASSERT_EQ(names_at(s, "steps[2].branches[0][1]"), (Json{"x", "a", "each"}));
        ORCHA_ASSERT_EQ(names_at(s, "steps[2].branches[1].steps[0]"), (Json{"a", "each"}));
        // A while tested after each iteration: its condition also sees the body.
        ORCHA_ASSERT_EQ(s.at("activities").at("steps[3]").at("condition_list"), Json("steps[3].steps"));
        ORCHA_ASSERT_EQ(s.at("activities").at("steps[3]").at("positions"), Json(3));
        ORCHA_ASSERT_EQ(s.at("activities").at("steps[1].steps[1].try[0]").at("positions"), Json(1));
        ORCHA_ASSERT_EQ(j.at("inputs"), (Json{{{"name", "zz"}, {"type", "array"}, {"sensitive", false}},
                                              {{"name", "pw"}, {"type", "string"}, {"sensitive", true}}}));
        // Invalid (an empty expression, an unknown name, a non-object item): scopes still come back.
        const auto bad = scopes_of(R"({"steps":[{"name":"a","command":"echo"},{"if":"","then":[{"command":"echo","params":{"m":"{{steps.zz.output}}"}}]},"junk"]})");
        ORCHA_ASSERT_EQ(bad.at("valid"), Json(false));
        ORCHA_ASSERT_EQ(names_at(bad.at("scopes"), "steps[1].then[0]"), (Json{"a"}));
        ORCHA_ASSERT_EQ(names_at(bad.at("scopes"), "steps[2]"), (Json{"a"}));
        // A half-written input is a problem, never a 500.
        const auto odd = validate(R"({"inputs":{"p":{"type":"string","sensitive":"yes"},"q":3},"steps":[]})");
        ORCHA_ASSERT_EQ(odd.status, Agent::status::OK);
        ORCHA_ASSERT_EQ(Json::parse(odd.body).at("inputs"), (Json{{{"name", "p"}, {"type", "string"}, {"sensitive", false}},
                                                                  {{"name", "q"}, {"type", "any"}, {"sensitive", false}}}));
        // Linear: 15,000 named steps (the body limit allows about that many) answer small and fast.
        {
            std::string big = R"({"steps":[)";
            for (int k = 0; k < 15000; ++k) big += std::string(k ? "," : "") + R"({"name":"s)" + std::to_string(k) + R"(","command":"x"})";
            big += "]}";
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = validate(big);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            ORCHA_ASSERT_EQ(r.status, Agent::status::OK);
            // The size proves linear output; the time bound only catches the
            // old quadratic/cubic walk (hours here), with room for sanitizers.
            ORCHA_ASSERT(r.body.size() < 4 * 1024 * 1024);
            ORCHA_ASSERT(ms < 60000);
        }
        std::cout << "[PASS] test_definition_scopes\n";
    }

    // GET /admin/designer.js: the designer script the admin page loads.
    inline void test_designer_asset_route() {
        Agent::Routes::DashboardRoute route;
        ORCHA_ASSERT(route.can_handle("GET", "/admin/designer.js"));
        ORCHA_ASSERT_FALSE(route.can_handle("POST", "/admin/designer.js"));
        Agent::HttpRequest req;
        req.method = "GET";
        req.path = "/admin/designer.js";
        const auto r = route.handle(req);
        ORCHA_ASSERT_EQ(r.status, Agent::status::OK);
        ORCHA_ASSERT(r.content_type.rfind("text/javascript", 0) == 0);
        ORCHA_ASSERT(r.body.find("window.OrchaDesigner") != std::string::npos);
        ORCHA_ASSERT(std::string(Agent::kDashboardHtml).find("<script src=\"/admin/designer.js\"></script>") != std::string::npos);
        std::cout << "[PASS] test_designer_asset_route\n";
    }

    inline void test_definition_convert_route() {
        using namespace yaml_tests;
        Agent::Routes::DefinitionRoute route;
        const std::string path = "/api/definitions/convert";
        ORCHA_ASSERT(route.can_handle("POST", path));
        ORCHA_ASSERT(!route.can_handle("POST", "/api/definitions"));

        // YAML -> JSON keeps the author's key order.
        auto from_yaml = route.handle(request("POST", path, "application/yaml",
            "steps:\n  - name: greet\n    command: echo\n    params: {message: '42'}\nrollback: reverse\n"));
        ORCHA_ASSERT_EQ(from_yaml.status, Agent::status::OK);
        ORCHA_ASSERT(from_yaml.body.find(R"("definition":{"steps":[{"name":"greet","command":"echo","params":{"message":"42"}}],"rollback":"reverse"})") != std::string::npos);

        // JSON -> YAML.
        auto from_json = route.handle(request("POST", path, "application/json; charset=utf-8",
            R"({"steps":[{"name":"a","command":"echo","params":{"n":"7"}}]})"));
        ORCHA_ASSERT_EQ(from_json.status, Agent::status::OK);
        const auto body = Json::parse(from_json.body);
        // "n" is quoted too: YAML 1.1 readers take a bare n for false.
        ORCHA_ASSERT(body["yaml"] == "steps:\n  - name: a\n    command: echo\n    params:\n      \"n\": \"7\"\n");

        // Syntax errors report where.
        auto bad = route.handle(request("POST", path, "text/yaml", "steps:\n  - [unclosed\n"));
        ORCHA_ASSERT_EQ(bad.status, Agent::status::BadRequest);
        const auto err = Json::parse(bad.body);
        ORCHA_ASSERT(err.contains("line") && err.contains("column"));
        ORCHA_ASSERT(err["error"].get<std::string>().rfind("Invalid YAML body: ", 0) == 0);

        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "application/yaml", "- a\n- b\n")).status,
                        Agent::status::BadRequest);   // not a mapping
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "text/plain", "steps: []")).status,
                        Agent::status::UnsupportedMediaType);
        ORCHA_ASSERT_EQ(route.handle(request("GET", path, "", "")).status,
                        Agent::status::MethodNotAllowed);
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "Application/JSON", R"({"steps":[]})")).status,
                        Agent::status::OK);

        // Size caps apply to both formats here (ordered JSON is costly to build).
        const std::string huge(Agent::kMaxYamlBodyBytes + 1, ' ');
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "application/yaml", huge)).status,
                        Agent::status::PayloadTooLarge);
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "application/json", huge)).status,
                        Agent::status::PayloadTooLarge);
        std::string many = R"({"steps":[],"params":{)";
        for (int i = 0; i <= 10'000; ++i) many += (i ? "," : "") + std::string("\"k") + std::to_string(i) + "\":0";
        many += "}}";
        ORCHA_ASSERT_EQ(route.handle(request("POST", path, "application/json", many)).status,
                        Agent::status::BadRequest);
        std::cout << "[PASS] test_definition_convert_route\n";
    }

    inline void test_job_api_accepts_yaml_bodies() {
        using namespace yaml_tests;
        auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
        auto service = std::make_shared<Jobs::JobService>(
            store, [] { return std::shared_ptr<Workflow::IWorkflowEngine>{}; });
        auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
        Agent::Routes::JobRoute route(service, runs);

        auto created = route.handle(request("POST", "/api/jobs", "application/yaml",
            "name: nightly\n"
            "schedule_cron: 0 3 * * *\n"
            "enabled: true\n"
            "definition:\n"
            "  rollback: best_effort\n"
            "  steps:\n"
            "    - name: greet\n"
            "      command: echo\n"
            "      params:\n"
            "        message: |-\n"
            "          line one\n"
            "          line two\n"));
        ORCHA_ASSERT_EQ(created.status, Agent::status::Created);
        auto job = store->get_job_by_name("nightly");
        ORCHA_ASSERT(job.has_value());
        ORCHA_ASSERT(job->schedule_cron == "0 3 * * *");
        ORCHA_ASSERT(job->definition["rollback"] == "best_effort");
        ORCHA_ASSERT(job->definition["steps"][0]["params"]["message"] == "line one\nline two");

        // Update with YAML; a bad document is a 400 with its position, not a 500.
        auto updated = route.handle(request("PUT", "/api/jobs/" + job->id, "application/yaml",
            "name: nightly\ndefinition:\n  steps: []\nenabled: false\n"));
        ORCHA_ASSERT_EQ(updated.status, Agent::status::OK);
        ORCHA_ASSERT(store->get_job(job->id)->enabled == false);

        auto bad = route.handle(request("PUT", "/api/jobs/" + job->id, "application/yaml",
            "name: nightly\nname: again\n"));
        ORCHA_ASSERT_EQ(bad.status, Agent::status::BadRequest);
        ORCHA_ASSERT(Json::parse(bad.body)["line"] == 2);

        // `enabled: no` is the string "no": a field error, not an enabled job.
        auto yes_no = route.handle(request("POST", "/api/jobs", "application/yaml",
            "name: wordy\nenabled: no\ndefinition:\n  steps: []\n"));
        ORCHA_ASSERT_EQ(yes_no.status, Agent::status::BadRequest);
        ORCHA_ASSERT(Json::parse(yes_no.body)["error"] ==
                     "Invalid job: 'enabled' must be true or false (got \"no\")");
        ORCHA_ASSERT(!store->get_job_by_name("wordy").has_value());

        // JSON bodies are unchanged (no or JSON Content-Type).
        auto json_job = route.handle(request("POST", "/api/jobs", "",
            R"({"name":"plain","definition":{"steps":[]}})"));
        ORCHA_ASSERT_EQ(json_job.status, Agent::status::Created);
        std::cout << "[PASS] test_job_api_accepts_yaml_bodies\n";
    }

    inline void run_yaml_tests() {
        test_yaml_scalars_follow_core_schema();
        test_yaml_round_trip_is_lossless();
        test_yaml_emitter_output_is_readable();
        test_yaml_errors_carry_positions();
        test_yaml_limits_bound_untrusted_input();
        test_yaml_merge_keys();
        test_yaml_recursive_merges_are_errors();
        test_yaml_large_inputs_are_bounded_and_linear();
        test_yaml_media_types();
        test_definition_convert_route();
        test_definition_validate_route();
        test_definition_scopes();
        test_designer_asset_route();
        test_job_api_accepts_yaml_bodies();
    }

} // namespace Orcha::Tests
