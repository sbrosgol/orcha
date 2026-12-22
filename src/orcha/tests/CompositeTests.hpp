//
// CompositeTests.hpp - Composite activities, roadmap Phase 2 slice 2a
// (docs/wf-phase2-composite-activities.md): the expression language,
// sequence / if / switch / fail blocks, lexical scope, block outputs, path IDs
// in a flat result[], rollback and idempotency keys of nested activities, and
// that a workflow without blocks runs exactly as before.
//

#pragma once

#include "ResilienceTests.hpp"
#include "../workflow/Expression.hpp"
#include "../workflow/ExecutionContext.hpp"
#include "../workflow/IdempotencyKey.hpp"

#include "Assertions.hpp"
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <string>

namespace Orcha::Tests {

    namespace composite {

        using resilience::step;

        /// Returns {"v": params.v}; fails when params.fail; records each
        /// call's params.id with its idempotency key.
        class ValueCommand : public Core::ICommand {
        public:
            std::mutex mutex;
            std::vector<std::string> order;
            std::map<std::string, std::string> keys;
            [[nodiscard]] std::string name() const override { return "value"; }
            Json execute(const Json& p) override { return execute_with_control(p, {}); }
            Json execute_with_control(const Json& p, const Core::ExecutionControl& control) override {
                {
                    std::lock_guard lock(mutex);
                    order.push_back(p.value("id", ""));
                    keys[p.value("id", "")] = control.idempotency_key();
                }
                if (p.value("fail", false)) return Json{{"success", false}, {"error", "value failed"}};
                return Json{{"v", p.contains("v") ? p.at("v") : Json(nullptr)}};
            }
        };

        struct Fixture : resilience::Fixture {
            std::shared_ptr<ValueCommand> value = std::make_shared<ValueCommand>();
            Fixture() { (void)registry->register_command(value); }
        };

        inline Json val(const std::string& id, Json v = nullptr, const std::string& name = "") {
            Json s = step("value", {{"id", id}, {"v", std::move(v)}});
            if (!name.empty()) s["name"] = name;
            return s;
        }

        inline std::string parse_error(const Json& wf) {
            try {
                (void)Workflow::WorkflowDefinition::from_json(wf);
                return "<accepted>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            } catch (const std::exception& ex) {
                return std::string("<other: ") + ex.what() + ">";
            }
        }
        inline bool rejected_with(const Json& wf, const std::string& part) {
            const auto e = parse_error(wf);
            if (e.find(part) == std::string::npos) {
                std::cerr << "  parse error was: " << e << "\n";
                return false;
            }
            return true;
        }

        /// Results by path.
        inline std::map<std::string, Json> by_path(const Workflow::WorkflowResult& r) {
            std::map<std::string, Json> m;
            for (const auto& s : r.step_results) m[s.path] = s.to_json();
            return m;
        }
        inline std::vector<std::string> paths(const Workflow::WorkflowResult& r) {
            std::vector<std::string> p;
            for (const auto& s : r.step_results) p.push_back(s.path);
            return p;
        }

        /// Evaluates @p text against inputs and named outputs.
        class MapEnv : public Workflow::ExpressionEnv {
        public:
            Json in = Json::object();
            std::map<std::string, Json> outputs;
            std::map<std::string, std::string> missing;   // name -> why
            const Json* step_output(const std::string& name, std::string& why) const override {
                if (auto it = missing.find(name); it != missing.end()) {
                    why = it->second;
                    return nullptr;
                }
                const auto it = outputs.find(name);
                if (it == outputs.end()) {
                    why = "has not run";
                    return nullptr;
                }
                return &it->second;
            }
            const Json* step_output(size_t pos, std::string& why) const override {
                return step_output("#" + std::to_string(pos), why);
            }
            const Json* inputs() const override { return &in; }
        };
        inline Json eval(const std::string& text, const MapEnv& env) {
            return Workflow::Expression::parse(text)->evaluate(env);
        }
        inline std::string eval_error(const std::string& text, const MapEnv& env) {
            try {
                (void)eval(text, env);
                return "<no error>";
            } catch (const Workflow::ExpressionError& ex) {
                return ex.what();
            }
        }
        inline std::string syntax_error(const std::string& text) {
            try {
                (void)Workflow::Expression::parse(text);
                return "<parsed>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            }
        }

    } // namespace composite

    // ========== Expressions ==========

    inline void test_expression_evaluation() {
        using namespace composite;
        MapEnv env;
        env.in = Json{{"n", 3}, {"env", "prod"}, {"hosts", Json::array({"a", "b"})}};
        env.outputs["check"] = Json{{"status", 200}, {"body", {{"items", Json::array({1, 2, 3})}}}, {"name", "Zoë"}};
        env.outputs["#1"] = Json{{"ok", true}};
        env.missing["broken"] = "did not succeed";

        ORCHA_ASSERT_EQ(eval("steps.check.output.status == 200", env), Json(true));
        ORCHA_ASSERT_EQ(eval("step1.output.ok", env), Json(true));
        ORCHA_ASSERT_EQ(eval("inputs.n >= 3 && inputs.env != 'dev'", env), Json(true));
        ORCHA_ASSERT_EQ(eval("1 == 1.0", env), Json(true));                         // numbers by value
        ORCHA_ASSERT_EQ(eval("'3' == 3", env), Json(false));                        // never coerced
        ORCHA_ASSERT_EQ(eval("\"b\" in inputs.hosts", env), Json(true));
        ORCHA_ASSERT_EQ(eval("'ro' in inputs.env", env), Json(true));               // substring
        ORCHA_ASSERT_EQ(eval("len(steps.check.output.body.items) > 2", env), Json(true));
        ORCHA_ASSERT_EQ(eval("len(steps.check.output.name)", env), Json(3));        // code points
        ORCHA_ASSERT_EQ(eval("steps.check.output.body.items[2]", env), Json(3));
        ORCHA_ASSERT_EQ(eval("steps.check.output['status']", env), Json(200));
        ORCHA_ASSERT_EQ(eval("upper(inputs.env)", env), Json("PROD"));
        ORCHA_ASSERT_EQ(eval("lower('ÀB')", env), Json("Àb"));                     // ASCII only
        ORCHA_ASSERT_EQ(eval("starts_with(inputs.env, 'pr')", env), Json(true));
        ORCHA_ASSERT_EQ(eval("contains(inputs.hosts, 'c')", env), Json(false));
        ORCHA_ASSERT_EQ(eval("!(inputs.n < 2) || false", env), Json(true));
        ORCHA_ASSERT_EQ(eval("-1 < 0 && 2.5e1 == 25", env), Json(true));
        ORCHA_ASSERT_EQ(eval("null == null", env), Json(true));
        // exists() never fails; && short-circuits so a guarded path is safe.
        ORCHA_ASSERT_EQ(eval("exists(steps.check.output.missing)", env), Json(false));
        ORCHA_ASSERT_EQ(eval("exists(steps.broken.output)", env), Json(false));
        ORCHA_ASSERT_EQ(eval("exists(steps.nope.output.x) && steps.nope.output.x == 1", env), Json(false));

        // Runtime errors name paths and types, never values.
        ORCHA_ASSERT(eval_error("steps.check.output.missing == 1", env).find("steps.check.output.missing does not exist") != std::string::npos);
        ORCHA_ASSERT(eval_error("steps.broken.output.x", env).find("steps.broken did not succeed") != std::string::npos);
        ORCHA_ASSERT(eval_error("inputs.env < 3", env).find("cannot compare string with integer") != std::string::npos);
        ORCHA_ASSERT(eval_error("!inputs.n", env).find("needs a boolean, got integer") != std::string::npos);
        ORCHA_ASSERT(eval_error("inputs.n && true", env).find("needs booleans") != std::string::npos);
        ORCHA_ASSERT(eval_error("inputs.hosts[5]", env).find("does not exist (2 elements)") != std::string::npos);
        ORCHA_ASSERT(eval_error("len(inputs.n)", env).find("len() needs") != std::string::npos);

        // Integers compare exactly across signedness (review finding).
        env.outputs["big"] = Json{{"v", std::numeric_limits<std::uint64_t>::max()}, {"list", Json::array({std::numeric_limits<std::uint64_t>::max()})}};
        ORCHA_ASSERT_EQ(eval("steps.big.output.v == -1", env), Json(false));
        ORCHA_ASSERT_EQ(eval("steps.big.output.v != -1", env), Json(true));
        ORCHA_ASSERT_EQ(eval("-1 in steps.big.output.list", env), Json(false));
        ORCHA_ASSERT_EQ(eval("steps.big.output.v == 18446744073709551615", env), Json(true));
        ORCHA_ASSERT_EQ(eval("steps.big.output.v == 18446744073709551614", env), Json(false));
        ORCHA_ASSERT(Workflow::json_equal(Json::parse(R"({"a":[1,2.0]})"), Json::parse(R"({"a":[1.0,2]})")));
        std::cout << "[PASS] test_expression_evaluation\n";
    }

    inline void test_expression_syntax() {
        using namespace composite;
        ORCHA_ASSERT(syntax_error("a == 1").find("unknown name 'a'") != std::string::npos);
        ORCHA_ASSERT(syntax_error("1 < 2 < 3").find("cannot be chained") != std::string::npos);
        ORCHA_ASSERT(syntax_error("steps.x == 1").find("expected '.output'") != std::string::npos);
        ORCHA_ASSERT(syntax_error("len(1, 2)").find("len() takes 1 argument") != std::string::npos);
        ORCHA_ASSERT(syntax_error("exists('x')").find("exists() takes a path") != std::string::npos);
        ORCHA_ASSERT(syntax_error("eval('x')").find("unknown function 'eval'") != std::string::npos);
        ORCHA_ASSERT_EQ(syntax_error("loop.item == 1 && loops.outer.index == 0"), std::string("<parsed>"));
        ORCHA_ASSERT(syntax_error("loop.value").find("'loop' has item and index, not 'value'") != std::string::npos);
        // error.* parses (the definition check allows it only in a catch).
        ORCHA_ASSERT_EQ(syntax_error("error.message == 'x'"), std::string("<parsed>"));
        ORCHA_ASSERT(syntax_error("error.code").find("'error' has message, failure and path") != std::string::npos);
        // exists() may name a step without ".output" (ran and succeeded).
        ORCHA_ASSERT_EQ(syntax_error("exists(steps.vm) && exists(step1)"), std::string("<parsed>"));
        ORCHA_ASSERT(syntax_error("len(steps.vm) > 0").find("expected '.output'") != std::string::npos);
        ORCHA_ASSERT(syntax_error("'open").find("unterminated string") != std::string::npos);
        ORCHA_ASSERT(syntax_error("1 +").find("at position") != std::string::npos);
        // A multi-byte character is quoted whole, never split.
        ORCHA_ASSERT(syntax_error("1 == \xC3\xA9").find("unexpected '\xC3\xA9'") != std::string::npos);
        ORCHA_ASSERT(syntax_error(std::string(1025, ' ')).find("at most 1024") != std::string::npos);
        ORCHA_ASSERT(syntax_error(std::string(40, '(') + "1" + std::string(40, ')')).find("nesting deeper than 32") != std::string::npos);
        // References are collected for the parse-time checks.
        const auto e = Workflow::Expression::parse("steps.a.output.x == step2.output && inputs.k in secrets.s.x");
        ORCHA_ASSERT_EQ(e->references().names, std::vector<std::string>{"a"});
        ORCHA_ASSERT_EQ(e->references().positions, std::vector<size_t>{2});
        ORCHA_ASSERT_EQ(e->references().inputs, std::vector<std::string>{"k"});
        ORCHA_ASSERT_EQ(e->references().secrets, std::vector<std::string>{"s"});
        std::cout << "[PASS] test_expression_syntax\n";
    }

    // ========== Parsing ==========

    inline void test_composite_parsing() {
        using namespace composite;
        const Json ok = {{"steps", Json::array({
            val("a", 1, "a"),
            {{"name", "pick"}, {"if", "steps.a.output.v == 1"},
             {"then", Json::array({val("b")})}, {"else", Json::array({{{"fail", "no"}}})}},
            {{"switch", "steps.a.output.v"}, {"cases", Json::array({{{"when", Json::array({1, 2})}, {"steps", Json::array({val("c")})}}})},
             {"default", Json::array()}},
            {{"sequence", Json::array({val("d")})}, {"description", "group"}}})}};
        ORCHA_ASSERT_EQ(parse_error(ok), std::string("<accepted>"));
        const auto def = Workflow::WorkflowDefinition::from_json(ok);
        ORCHA_ASSERT(def.has_blocks);
        ORCHA_ASSERT(def.steps[1].kind == Workflow::ActivityKind::If);
        ORCHA_ASSERT(def.steps[1].has_else);
        ORCHA_ASSERT(def.steps[2].cases[0].values.size() == 2);
        ORCHA_ASSERT(def.steps[3].body.size() == 1);

        // An item with "command" is always a command step (stored jobs keep running).
        Json legacy = step("value", {{"id", "x"}});
        legacy["if"] = "whatever";
        legacy["try"] = Json::array();
        const auto ldef = Workflow::WorkflowDefinition::from_json(Json{{"steps", Json::array({legacy})}});
        ORCHA_ASSERT(ldef.steps[0].kind == Workflow::ActivityKind::Command);
        ORCHA_ASSERT_FALSE(ldef.has_blocks);

        const auto wf = [](Json item) { return Json{{"steps", Json::array({std::move(item)})}}; };
        ORCHA_ASSERT(rejected_with(wf({{"if", "true"}, {"switch", "1"}}), "has both 'if' and 'switch'"));
        ORCHA_ASSERT(rejected_with(wf({{"if", "true"}, {"then", Json::array()}, {"els", Json::array()}}),
                                   "unknown key 'els' for a if block"));
        ORCHA_ASSERT(rejected_with(wf({{"sequence", Json::array()}, {"retry", {{"max_attempts", 2}}}}),
                                   "retry applies to command steps only"));
        ORCHA_ASSERT(rejected_with(wf({{"sequence", Json::array()}, {"parallel", true}}), "not supported yet"));
        ORCHA_ASSERT_EQ(parse_error(wf({{"sequence", Json::array()}, {"timeout_ms", 10}})), std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(wf({{"fail", "x"}, {"timeout_ms", 10}}), "does not apply to a fail block"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "true"}}), "needs a 'steps' list"));
        ORCHA_ASSERT(rejected_with(wf({{"if", "true"}}), "needs a 'then' list"));
        ORCHA_ASSERT(rejected_with(wf({{"if", 1}, {"then", Json::array()}}), "must be an expression"));
        ORCHA_ASSERT(rejected_with(wf({{"if", "1 ==="}, {"then", Json::array()}}), "steps[0].if' is not a valid expression"));
        ORCHA_ASSERT(rejected_with(wf({{"fail", 3}}), "must be a message"));
        ORCHA_ASSERT(rejected_with(wf({{"sequence", Json::array({7})}}), "'steps[0].sequence[0]' must be an object"));
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array()}}), "non-empty list"));
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array({
            {{"when", "a"}, {"steps", Json::array()}}, {{"when", Json::array({"b", "a"})}, {"steps", Json::array()}}})}}),
                                   "appears in two cases"));
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array({{{"when", Json::object()}, {"steps", Json::array()}}})}}),
                                   "strings, numbers, booleans or null"));
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array({{{"when", 1}, {"steps", Json::array()}, {"x", 1}}})}}),
                                   "unknown key 'x' (allowed: when, steps)"));
        // A switch lists at most kMaxSwitchValues values; -1 and UINT64_MAX are distinct.
        Json many = Json::array();
        for (size_t v = 0; v <= Workflow::kMaxSwitchValues; ++v) many.push_back(v);
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array({{{"when", many}, {"steps", Json::array()}}})}}),
                                   "more than 256 'when' values"));
        ORCHA_ASSERT_EQ(parse_error(wf({{"switch", "1"}, {"cases", Json::array({{{"when", Json::array({-1, std::numeric_limits<std::uint64_t>::max()})}, {"steps", Json::array()}}})}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(wf({{"switch", "1"}, {"cases", Json::array({{{"when", Json::array({1, 1.0})}, {"steps", Json::array()}}})}}),
                                   "lists 1 twice"));
        // Nesting is bounded.
        Json deep = val("leaf");
        for (int i = 0; i < Workflow::kMaxBlockDepth + 1; ++i) deep = Json{{"sequence", Json::array({deep})}};
        ORCHA_ASSERT(rejected_with(wf(deep), "nested more than"));
        std::cout << "[PASS] test_composite_parsing\n";
    }

    inline void test_composite_reference_checks() {
        using namespace composite;
        const auto wf = [](Json steps) { return Json{{"steps", std::move(steps)}}; };
        // Visible: earlier items in the enclosing lists.
        ORCHA_ASSERT_EQ(parse_error(wf(Json::array({
            val("a", 1, "a"),
            {{"sequence", Json::array({val("b", "{{steps.a.output.v}}"), val("c", "{{step1.output.v}}")})}}}))),
                        std::string("<accepted>"));
        // Names inside a block are invisible outside it.
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"sequence", Json::array({val("in", 1, "inner")})}},
            val("after", "{{steps.inner.output.v}}")})), "no earlier step has that name"));
        // A block's own name and step<N> are visible after it.
        ORCHA_ASSERT_EQ(parse_error(wf(Json::array({
            {{"name", "grp"}, {"sequence", Json::array({val("in", 1)})}},
            val("after", "{{steps.grp.output.v}} {{step1.output.v}}")}))), std::string("<accepted>"));
        // Not across sibling blocks either.
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"if", "true"}, {"then", Json::array({val("t", 1, "t")})},
             {"else", Json::array({val("e", "{{steps.t.output.v}}")})}}})), "names inside other blocks are not visible"));
        // No reference to an enclosing activity (it would wait for itself).
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"sequence", Json::array({val("x", "{{step1.output.v}}")})}}})), "the block it is part of"));
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"name", "outer"}, {"sequence", Json::array({val("x", "{{steps.outer.output.v}}")})}}})),
                                   "the block it is part of"));
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"if", "step2.output.v == 1"}, {"then", Json::array()}}, val("later", 1)})), "which comes after it"));
        // Expressions: no secrets, no sensitive inputs, only declared inputs.
        ORCHA_ASSERT(rejected_with(Json{{"secrets", Json::array({"tok"})}, {"steps", Json::array({
            {{"if", "secrets.tok == 'x'"}, {"then", Json::array()}}})}}, "secrets cannot be used in conditions"));
        ORCHA_ASSERT(rejected_with(Json{{"inputs", {{"pw", {{"type", "string"}, {"sensitive", true}}}}}, {"steps", Json::array({
            {{"if", "len(inputs.pw) > 3"}, {"then", Json::array()}}})}}, "sensitive inputs cannot be used in conditions"));
        ORCHA_ASSERT(rejected_with(wf(Json::array({{{"if", "inputs.env == 'x'"}, {"then", Json::array()}}})),
                                   "declares no such input"));
        // Messages name the nested activity by path and JSON location.
        ORCHA_ASSERT(rejected_with(wf(Json::array({
            {{"if", "true"}, {"then", Json::array({val("t", "{{steps.zz.output}}")})}}})),
                                   "Activity 0.then.0 (steps[0].then[0])"));
        // Flat definitions keep their exact messages.
        ORCHA_ASSERT_EQ(parse_error(wf(Json::array({val("a", "{{step2.output}}"), val("b")}))),
                        std::string("Step 1 (steps[0]) refers to step 2 ({{step2.output...}}), which comes after it; "
                                    "a placeholder can only use the output of an earlier step"));
        std::cout << "[PASS] test_composite_reference_checks\n";
    }

    // ========== Execution ==========

    inline void test_composite_if_switch_and_outputs() {
        using namespace composite;
        Fixture fx;
        auto engine = fx.engine();
        const Json wf = {
            {"inputs", {{"region", {{"type", "string"}}}}},
            {"outputs", {{"chosen", "{{steps.route.output.v}}"}, {"pick", "{{step2.output.v}}"}}},
            {"steps", Json::array({
                val("a", 5, "a"),
                {{"name", "pick"}, {"if", "steps.a.output.v > 3"},
                 {"then", Json::array({val("t1", "low"), val("t2", "big")})},
                 {"else", Json::array({val("e1", "small")})}},
                {{"name", "route"}, {"switch", "inputs.region"},
                 {"cases", Json::array({{{"when", "eu"}, {"steps", Json::array({val("eu", "EU")})}},
                                        {{"when", Json::array({"us", "ca"})}, {"steps", Json::array({val("na", "NA")})}}})},
                 {"default", Json::array({val("other", "??")})}},
                {{"if", "false"}, {"then", Json::array({val("never")})}},
                val("last", "{{steps.pick.output.v}}/{{step3.output.v}}")})}};
        const auto r = engine.execute(Workflow::WorkflowDefinition::from_json(wf), Json{{"region", "ca"}});
        ORCHA_ASSERT(r.success);
        // Depth first, a block before its children; untaken branches not listed.
        ORCHA_ASSERT_EQ(paths(r), (std::vector<std::string>{"0", "1", "1.then.0", "1.then.1", "2",
                                                            "2.cases.1.steps.0", "3", "4"}));
        const auto m = by_path(r);
        ORCHA_ASSERT_EQ(m.at("1").at("kind"), Json("if"));
        ORCHA_ASSERT_EQ(m.at("1").at("branch"), Json("then"));
        ORCHA_ASSERT_FALSE(m.at("1").contains("output"));              // derived, not stored twice
        ORCHA_ASSERT_EQ(m.at("2").at("branch"), Json(1));
        ORCHA_ASSERT_EQ(m.at("3").at("branch"), Json(nullptr));         // if without else, false
        ORCHA_ASSERT_EQ(m.at("0").at("step"), Json(0));                 // top level keeps "step"
        ORCHA_ASSERT_FALSE(m.at("1.then.0").contains("step"));
        // Block output = the last item's output, by name and by position.
        ORCHA_ASSERT_EQ(m.at("4").at("output").at("v"), Json("big/NA"));
        ORCHA_ASSERT_EQ(r.outputs, (Json{{"chosen", "NA"}, {"pick", "big"}}));
        // Only the chosen branches ran.
        ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"a", "t1", "t2", "na", "last"}));

        // The default branch.
        const auto d = engine.execute(Workflow::WorkflowDefinition::from_json(wf), Json{{"region", "jp"}});
        ORCHA_ASSERT(d.success);
        ORCHA_ASSERT_EQ(by_path(d).at("2").at("branch"), Json("default"));
        ORCHA_ASSERT_EQ(d.outputs.at("chosen"), Json("??"));
        std::cout << "[PASS] test_composite_if_switch_and_outputs\n";
    }

    inline void test_composite_failures() {
        using namespace composite;
        Fixture fx;
        auto engine = fx.engine();

        // switch with no match and no default fails (Validation), naming the value.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                val("a", "x", "a"),
                {{"switch", "steps.a.output.v"}, {"cases", Json::array({{{"when", "y"}, {"steps", Json::array({val("y")})}}})}},
                val("after")})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("switch: no case matches the value \"x\" and there is no default"));
            ORCHA_ASSERT(r.step_results[1].failure == Workflow::StepFailure::Validation);
            ORCHA_ASSERT(r.step_results[2].skipped);
            ORCHA_ASSERT_EQ(r.step_results[2].error_message, std::string("Not run: step 2 failed"));
        }
        // fail resolves placeholders; the run's error is its message.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                val("a", 42, "a"),
                {{"if", "steps.a.output.v != 1"}, {"then", Json::array({{{"fail", "bad value {{steps.a.output.v}}"}}})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("bad value 42"));
            const auto m = by_path(r);
            ORCHA_ASSERT_EQ(m.at("1.then.0").at("kind"), Json("fail"));
            ORCHA_ASSERT_FALSE(m.at("1.then.0").contains("output"));        // blocks, fail too, have none
            ORCHA_ASSERT_EQ(m.at("1").at("error_message"), Json("bad value 42"));   // the block fails with it
        }
        // A failure inside a block fails the block and the run; the rest of
        // the entered list is listed as skipped, with the nested label.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"sequence", Json::array({val("s1"), step("value", {{"id", "s2"}, {"fail", true}}), val("s3")})}},
                val("after")})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("value failed"));
            const auto m = by_path(r);
            ORCHA_ASSERT_EQ(m.at("0").at("success"), Json(false));
            ORCHA_ASSERT_EQ(m.at("0").at("error_message"), Json("value failed"));
            ORCHA_ASSERT_EQ(m.at("0.sequence.2").at("skipped"), Json(true));
            ORCHA_ASSERT_EQ(m.at("0.sequence.2").at("error_message"), Json("Not run: activity 0.sequence.1 failed"));
            ORCHA_ASSERT_EQ(m.at("1").at("error_message"), Json("Not run: activity 0.sequence.1 failed"));
        }
        // A condition that cannot be evaluated fails the block (Validation).
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                val("a", "text", "a"),
                {{"if", "steps.a.output.v > 3"}, {"then", Json::array()}},
                {{"if", "steps.a.output.v"}, {"then", Json::array()}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT(r.error_message.find("if: cannot compare string with integer") == 0);
            const auto r2 = resilience::run(engine, Json{{"steps", Json::array({
                val("a", "text", "a"), {{"if", "steps.a.output.v"}, {"then", Json::array()}}})}});
            ORCHA_ASSERT_EQ(r2.error_message, std::string("if: the condition gave string, not a boolean"));
        }
        std::cout << "[PASS] test_composite_failures\n";
    }

    inline void test_composite_parallel_join_and_rollback() {
        using namespace composite;
        Fixture fx;
        auto engine = fx.engine();
        // A parallel item inside a block is joined before the block ends, and
        // a later sibling that references it waits for it.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"name", "grp"}, {"sequence", Json::array({
                    Json{{"command", "wait"}, {"params", {{"ms", 60}}}, {"parallel", true}},
                    {{"command", "value"}, {"params", {{"id", "slow"}, {"v", "late"}}}, {"parallel", true}, {"name", "p"}},
                    val("uses", "{{steps.p.output.v}}")})}},
                val("after", "{{steps.grp.output.v}}")})}});
            ORCHA_ASSERT(r.success);
            const auto m = by_path(r);
            ORCHA_ASSERT_EQ(m.at("0.sequence.0").at("success"), Json(true));   // joined, not abandoned
            ORCHA_ASSERT_EQ(m.at("1").at("output").at("v"), Json("late"));
        }
        // Rollback covers command activities inside blocks, in reverse order.
        {
            const auto r = resilience::run(engine, Json{{"rollback", "reverse"}, {"steps", Json::array({
                step("undoable", {{"id", "A"}}),
                {{"if", "true"}, {"then", Json::array({step("undoable", {{"id", "B"}}),
                                                        {{"sequence", Json::array({step("undoable", {{"id", "C"}})})}}})}},
                step("undoable", {{"id", "D"}, {"fail", true}})})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fx.log->get(), (std::vector<std::string>{"C", "B", "A"}));
            ORCHA_ASSERT_EQ(by_path(r).at("1.then.1.sequence.0").at("rollback").at("status"), Json("rolled_back"));
            ORCHA_ASSERT_FALSE(by_path(r).at("1").contains("rollback"));   // blocks have none of their own
        }
        // A name a block's own list defines is not a dependency on an outer
        // sibling of that name: the block does not wait for it (review finding).
        {
            fx.value->order.clear();
            Json outer = step("undoable", {{"id", "X"}, {"ms", 200}, {"fail", true}});
            outer["parallel"] = true;
            outer["name"] = "x";
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                outer,
                {{"sequence", Json::array({val("in", 1, "x"), val("uses", "{{steps.x.output.v}}")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"in", "uses"}));   // ran beside x
            ORCHA_ASSERT_EQ(by_path(r).at("1.sequence.1").at("output").at("v").dump(), std::string("\"1\""));   // the inner x, as text
        }
        // A child that fails on its own after another step stopped the run
        // keeps its outcome on the block too, not "Cancelled" (review finding).
        {
            Json first = step("undoable", {{"id", "F"}, {"ms", 20}, {"fail", true}});
            first["parallel"] = true;
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                first,
                {{"sequence", Json::array({step("undoable", {{"id", "Q"}, {"ms", 150}, {"fail", true}})})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            const Workflow::WorkflowStepResult* block = nullptr;
            for (const auto& e : r.step_results) if (e.path == "1") block = &e;
            ORCHA_ASSERT(block != nullptr);
            ORCHA_ASSERT(block->failure != Workflow::StepFailure::Cancelled);
            ORCHA_ASSERT_EQ(block->error_message, std::string("step failed"));
        }
        std::cout << "[PASS] test_composite_parallel_join_and_rollback\n";
    }

    inline void test_composite_keys_and_flat_compat() {
        using namespace composite;
        Fixture fx;
        Workflow::EngineOptions options;
        options.idempotency_secret = std::string(64, 'a');
        auto engine = fx.engine(options);
        const std::string secret = options.idempotency_secret;
        // Top-level keys use the 1-based index (unchanged); nested ones their path.
        {
            Workflow::ExecutionContext::RunIdScope run_id("run-keys");
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                val("top"), {{"sequence", Json::array({val("inner")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.value->keys.at("top"),
                            Workflow::idempotency_key(secret, "run-keys", "1", "value", "execute"));
            ORCHA_ASSERT_EQ(fx.value->keys.at("inner"),
                            Workflow::idempotency_key(secret, "run-keys", "1.sequence.0", "value", "execute"));
        }
        // A workflow without blocks: no path or kind in its result entries.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({val("x"), val("y", "{{step1.output.v}}")})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(r.step_results.size(), static_cast<size_t>(2));
            const auto j = r.to_json();
            for (const auto& e : j) {
                ORCHA_ASSERT_FALSE(e.contains("path"));
                ORCHA_ASSERT_FALSE(e.contains("kind"));
                ORCHA_ASSERT(e.contains("output"));
            }
            ORCHA_ASSERT_EQ(j[1].at("step"), Json(1));
        }
        // max_steps counts every activity, blocks included.
        {
            Workflow::EngineOptions small;
            small.max_steps = 2;
            auto limited = fx.engine(small);
            const auto r = resilience::run(limited, Json{{"steps", Json::array({
                {{"sequence", Json::array({val("a"), val("b")})}}})}});
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT(r.error_message.find("The workflow has 3 activities; the limit is 2") == 0);
        }
        std::cout << "[PASS] test_composite_keys_and_flat_compat\n";
    }

    inline void test_composite_yaml() {
        using namespace composite;
        Fixture fx;
        auto engine = fx.engine();
        const auto r = engine.execute_yaml_string(R"YAML(
steps:
  - name: a
    command: value
    params: {id: a, v: 7}
  - if: "!(steps.a.output.v < 5) && exists(steps.a.output)"
    then:
      - command: value
        params: {id: big}
    else:
      - fail: "too small"
)YAML");
        ORCHA_ASSERT(r.success);
        ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"a", "big"}));
        std::cout << "[PASS] test_composite_yaml\n";
    }

    inline void run_composite_tests() {
        std::cout << "\n-- Composite activities (Phase 2a) --\n";
        test_expression_evaluation();
        test_expression_syntax();
        test_composite_parsing();
        test_composite_reference_checks();
        test_composite_if_switch_and_outputs();
        test_composite_failures();
        test_composite_parallel_join_and_rollback();
        test_composite_keys_and_flat_compat();
        test_composite_yaml();
    }

} // namespace Orcha::Tests
