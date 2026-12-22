//
// LoopTests.hpp - Composite activities, roadmap Phase 2 slice 2c
// (docs/wf-phase2-composite-activities.md §2.2, §4.2, §5.2, §5.5, §7):
// branches, foreach, while, strands and the slot rule, max_executed_activities.
//

#pragma once

#include "TryTests.hpp"

#include "Assertions.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <string>
#include <thread>

namespace Orcha::Tests {

    namespace loop_tests {

        using namespace try_tests;
        using namespace std::chrono_literals;

        /// Expressions have no array literals: arrays come in as inputs.
        inline Json array_inputs() {
            return Json{{"items", {{"type", "array"}, {"default", Json::array()}}},
                        {"nested", {{"type", "array"}, {"default", Json::array()}}}};
        }
        inline Json wf(Json item) { return Json{{"inputs", array_inputs()}, {"steps", Json::array({std::move(item)})}}; }
        inline Json with_inputs(Json w) {
            w["inputs"] = array_inputs();
            return w;
        }
        template <typename Engine>
        Workflow::WorkflowResult run_items(Engine& engine, const Json& w, Json items, Json nested = Json::array()) {
            return engine.execute(Workflow::WorkflowDefinition::from_json(with_inputs(w)),
                                  Json{{"items", std::move(items)}, {"nested", std::move(nested)}});
        }
        inline long long ms_since(std::chrono::steady_clock::time_point t0) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        }

    } // namespace loop_tests

    inline void test_loop_parsing() {
        using namespace loop_tests;
        const Json body = Json::array({val("a")});
        // branches
        ORCHA_ASSERT_EQ(parse_error(wf({{"branches", Json::array({body, {{"name", "b"}, {"steps", body}}})},
                                        {"completion", "any"}, {"timeout_ms", 100}})), std::string("<accepted>"));
        const auto def = Workflow::WorkflowDefinition::from_json(
            wf({{"branches", Json::array({body, body, body})}, {"completion", 2}}));
        ORCHA_ASSERT(def.steps[0].kind == Workflow::ActivityKind::Branches);
        ORCHA_ASSERT_EQ(def.steps[0].completion, size_t{2});
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array()}}), "must be a list of 1 to 64 branches"));
        Json many = Json::array();
        for (int k = 0; k < 65; ++k) many.push_back(body);
        ORCHA_ASSERT(rejected_with(wf({{"branches", many}}), "1 to 64 branches"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({body})}, {"completion", 2}}), "an integer from 1 to 1"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({body})}, {"completion", 0}}), "an integer from 1 to 1"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({body})}, {"completion", "some"}}),
                                   "must be \"all\", \"any\" or how many"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({{{"steps", body}, {"when", 1}}})}}),
                                   "steps[0].branches[0]' has the unknown key 'when' (allowed: name, steps)"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({{{"name", "x"}}})}}), "needs 'steps'"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({"x"})}}), "must be a list of activities or"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({body})}, {"max_parallel", 2}}),
                                   "unknown key 'max_parallel' for a branches block"));
        // foreach
        ORCHA_ASSERT_EQ(parse_error(wf({{"foreach", "inputs.items"}, {"steps", body}, {"max_parallel", 4}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.x"}, {"steps", body}}), "declares no such input"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.items"}}), "needs a 'steps' list"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "x"}, {"steps", body}}), "is not a valid expression"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.items"}, {"steps", body}, {"max_parallel", 0}}),
                                   "max_parallel' must be how many iterations run at once, an integer from 1 to 64"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.items"}, {"steps", body}, {"max_parallel", 65}}), "from 1 to 64"));
        // while
        ORCHA_ASSERT_EQ(parse_error(wf({{"while", "true"}, {"max_iterations", 3}, {"test", "after"}, {"steps", body}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "true"}, {"steps", body}}), "needs 'max_iterations' (1 to 100000)"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "true"}, {"steps", body}, {"max_iterations", 0}}), "from 1 to 100000"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "true"}, {"steps", body}, {"max_iterations", 100001}}), "from 1 to 100000"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "true"}, {"steps", body}, {"max_iterations", 2}, {"test", "during"}}),
                                   "must be \"before\""));
        std::cout << "[PASS] test_loop_parsing\n";
    }

    inline void test_loop_reference_checks() {
        using namespace loop_tests;
        // loop.* only inside a loop; loops.<name> only inside a loop of that name.
        ORCHA_ASSERT(rejected_with(Json{{"steps", Json::array({val("x", "{{loop.item}}")})}},
                                   "uses {{loop.*}}, which is only available inside foreach and while blocks"));
        ORCHA_ASSERT(rejected_with(wf({{"if", "loop.index == 0"}, {"then", Json::array()}}),
                                   "reads loop.* in its expression"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.items"}, {"name", "a"}, {"steps", Json::array({val("x", "{{loops.b.item}}")})}}),
                                   "refers to loop 'b' ({{loops.b...}}), but it is not inside a foreach or while of that name"));
        ORCHA_ASSERT_EQ(parse_error(wf({{"name", "outer"}, {"foreach", "inputs.nested"}, {"steps", Json::array({
                            {{"foreach", "loop.item"}, {"steps", Json::array({val("x", "{{loops.outer.index}}-{{loop.item}}")})}}})}})),
                        std::string("<accepted>"));
        // A loop's own expression reads the enclosing scope: not its own loop.
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "loop.item"}, {"steps", Json::array()}}), "reads loop.* in its expression"));
        // while test: after reads the body; before does not; never itself.
        const Json body = Json::array({val("s", 1, "s")});
        ORCHA_ASSERT_EQ(parse_error(wf({{"while", "steps.s.output.v != 1"}, {"test", "after"}, {"max_iterations", 2}, {"steps", body}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(wf({{"while", "steps.s.output.v != 1"}, {"max_iterations", 2}, {"steps", body}}),
                                   "refers to step 's'"));
        ORCHA_ASSERT(rejected_with(wf({{"name", "w"}, {"while", "steps.w.output != 1"}, {"test", "after"}, {"max_iterations", 2},
                                       {"steps", body}}),
                                   "refers to step 'w' ({{steps.w.output...}}), the block it is part of"));
        // Names inside a branch: visible later in that branch, not after the block.
        ORCHA_ASSERT_EQ(parse_error(wf({{"branches", Json::array({Json::array({val("a", 1, "a"), val("b", "{{steps.a.output.v}}")})})}})),
                        std::string("<accepted>"));
        ORCHA_ASSERT(rejected_with(Json{{"steps", Json::array({{{"branches", Json::array({Json::array({val("a", 1, "a")})})}},
                                                               val("b", "{{steps.a.output.v}}")})}},
                                   "no earlier step has that name"));
        ORCHA_ASSERT(rejected_with(wf({{"branches", Json::array({Json::array({val("a", 1, "a")}), Json::array({val("b", "{{steps.a.output}}")})})}}),
                                   "Activity 0.branches.1.0 (steps[0].branches[1][0])"));
        ORCHA_ASSERT(rejected_with(wf({{"foreach", "inputs.items"}, {"steps", Json::array({val("b", "{{steps.zz.output}}")})}}),
                                   "Activity 0.steps.0 (steps[0].steps[0])"));
        // Strands counted structurally.
        const auto strands = [](const Json& w) { return Workflow::max_strands(Workflow::WorkflowDefinition::from_json(w).steps); };
        const Json three = {{"branches", Json::array({body, body, body})}};
        ORCHA_ASSERT_EQ(strands(wf(three)), size_t{3});
        ORCHA_ASSERT_EQ(strands(wf({{"foreach", "inputs.items"}, {"max_parallel", 4},
                                    {"steps", Json::array({{{"branches", Json::array({body, body})}}})}})), size_t{12});
        ORCHA_ASSERT_EQ(strands(wf({{"foreach", "inputs.items"}, {"steps", Json::array({three})}})), size_t{3});
        // A list's blocks run one after another: the most, not the sum.
        ORCHA_ASSERT_EQ(strands(Json{{"steps", Json::array({three, three})}}), size_t{3});
        std::cout << "[PASS] test_loop_reference_checks\n";
    }

    inline void test_branches_execution() {
        using namespace loop_tests;
        Fixture fx;
        auto engine = fx.engine();
        // all: concurrent, output an array, paths in both branch forms.
        {
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = resilience::run(engine, Json{{"outputs", {{"o", "{{step1.output}}"}}}, {"steps", Json::array({
                {{"branches", Json::array({Json::array({wait_step(300), val("a", "A")}),
                                           {{"name", "second"}, {"steps", Json::array({wait_step(300), val("b", "B")})}}})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT(ms_since(t0) < 550);
            ORCHA_ASSERT_EQ(paths(r), (std::vector<std::string>{"0", "0.branches.0.0", "0.branches.0.1",
                                                                "0.branches.1.steps.0", "0.branches.1.steps.1"}));
            ORCHA_ASSERT_EQ(entry(r, "0").at("completed_branches"), Json(2));
            ORCHA_ASSERT_EQ(r.outputs.at("o"), (Json::array({{{"v", "A"}}, {{"v", "B"}}})));
        }
        // all: the first failure fails the block and cancels the rest.
        {
            const auto r = resilience::run(engine, wf({{"branches", Json::array({Json::array({failing("X", 30)}),
                                                                                  Json::array({wait_step(3000)})})}}));
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(entry(r, "0.branches.1.0").at("error_message"), Json("Cancelled: branch 1 failed (stopped)"));
            ORCHA_ASSERT_EQ(entry(r, "0").at("completed_branches"), Json(0));
        }
        // any: a failure is tolerated; the winner cancels the rest.
        {
            const auto r = resilience::run(engine, Json{{"steps", Json::array({
                {{"completion", "any"}, {"branches", Json::array({Json::array({failing("X")}), Json::array({wait_step(3000)}),
                                                                  Json::array({wait_step(50), val("w", "won")})})}},
                val("after", "{{step1.output}}")})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.branches.0.0").at("success"), Json(false));   // recorded, not the run's error
            ORCHA_ASSERT_EQ(entry(r, "0.branches.1.0").at("error_message"), Json("Cancelled: branch 3 completed (stopped)"));
            ORCHA_ASSERT_EQ(entry(r, "0").at("completed_branches"), Json(1));
            ORCHA_ASSERT(r.error_message.empty());
        }
        // N of C: fails as soon as success is impossible.
        {
            const auto r = resilience::run(engine, wf({{"completion", 2}, {"branches", Json::array({
                Json::array({failing("X")}), Json::array({failing("Y", 50)}), Json::array({wait_step(3000)})})}}));
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT(entry(r, "0.branches.2.0").at("error_message").get<std::string>().rfind("Cancelled: branch 1 failed", 0) == 0);   // the first to fail
        }
        // A try outside catches a branches failure.
        {
            const auto r = resilience::run(engine, wf({{"try", Json::array({{{"branches", Json::array({Json::array({{{"fail", "bad"}}})})}}})},
                                                       {"catch", Json::array({val("c", "{{error.message}}@{{error.path}}")})}}));
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"), Json("bad@0.try.0.branches.0.0"));
        }
        // A user cancel stops every branch; the run is cancelled.
        {
            std::stop_source user_cancel;
            auto running = std::async(std::launch::async, [&] {
                Workflow::ExecutionContext::Scope scope({{}, user_cancel.get_token()});
                return resilience::run(engine, wf({{"branches", Json::array({Json::array({wait_step(5000)}),
                                                                              Json::array({wait_step(5000)})})}}));
            });
            std::this_thread::sleep_for(80ms);
            user_cancel.request_stop();
            const auto r = within(5000ms, "branches under a user cancel", [&] { return running.get(); });
            ORCHA_ASSERT(r.cancelled);
        }
        std::cout << "[PASS] test_branches_execution\n";
    }

    inline void test_foreach_execution() {
        using namespace loop_tests;
        Fixture fx;
        Workflow::EngineOptions options;
        options.idempotency_secret = std::string(64, 'c');
        auto engine = fx.engine(options);
        // In order; loop.item keeps its type; the output is one entry per item.
        {
            Workflow::ExecutionContext::RunIdScope run_id("run-loop");
            const auto r = run_items(engine, Json{{"outputs", {{"o", "{{step1.output}}"}}}, {"steps", Json::array({
                    {{"foreach", "inputs.items"}, {"steps", Json::array({val("x{{loop.item}}", "{{loop.item}}"),
                                                                          val("i{{loop.index}}", "{{loop.index}}")})}}})}},
                Json::array({"a", 2, "c"}));
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"xa", "i0", "x2", "i1", "xc", "i2"}));
            ORCHA_ASSERT_EQ(paths(r), (std::vector<std::string>{"0", "0.steps@0.0", "0.steps@0.1", "0.steps@1.0", "0.steps@1.1",
                                                                "0.steps@2.0", "0.steps@2.1"}));
            ORCHA_ASSERT_EQ(entry(r, "0.steps@1.0").at("output").at("v"), Json(2));   // typed
            ORCHA_ASSERT_EQ(entry(r, "0").at("iterations"), Json(3));
            ORCHA_ASSERT_EQ(r.outputs.at("o"), (Json::array({{{"v", 0}}, {{"v", 1}}, {{"v", 2}}})));
            ORCHA_ASSERT_EQ(fx.value->keys.at("x2"),
                            Workflow::idempotency_key(options.idempotency_secret, "run-loop", "0.steps@1.0", "value", "execute"));
        }
        // Empty: nothing runs, output []; not an array: Validation.
        {
            const auto r = run_items(engine, Json{{"outputs", {{"o", "{{step1.output}}"}}},
                                                  {"steps", Json::array({{{"foreach", "inputs.items"}, {"steps", Json::array({val("x")})}}})}},
                                     Json::array());
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(r.outputs.at("o"), Json::array());
            ORCHA_ASSERT_EQ(paths(r), (std::vector<std::string>{"0"}));
            const auto bad = run_items(engine, wf({{"foreach", "'abc'"}, {"steps", Json::array({val("x")})}}), Json::array());
            ORCHA_ASSERT_EQ(bad.error_message, std::string("foreach: the expression gave string, not an array"));
        }
        // Parallel: max_parallel at once; a failure stops the others.
        {
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = run_items(engine, wf({{"foreach", "inputs.items"}, {"max_parallel", 2},
                                                 {"steps", Json::array({wait_step(200)})}}), Json::array({1, 2, 3, 4}));
            ORCHA_ASSERT(r.success);
            const auto took = ms_since(t0);
            ORCHA_ASSERT(took >= 390 && took < 700);
            const auto f = run_items(engine, wf({{"foreach", "inputs.items"}, {"max_parallel", 3},
                {"steps", Json::array({{{"if", "loop.index == 1"}, {"then", Json::array({failing("X", 30)})},
                                        {"else", Json::array({wait_step(3000)})}}})}}), Json::array({1, 2, 3, 4, 5, 6}));
            ORCHA_ASSERT_FALSE(f.success);
            ORCHA_ASSERT_EQ(f.error_message, std::string("step failed"));
            ORCHA_ASSERT_EQ(entry(f, "0").at("iterations"), Json(3));   // no new one after the failure
            ORCHA_ASSERT_EQ(entry(f, "0.steps@0.0.else.0").at("error_message"),
                            Json("Cancelled: iteration 2 failed (stopped)"));   // §11 #5
        }
        // loops.<name>: an enclosing loop's item.
        {
            fx.value->order.clear();
            const auto r = run_items(engine, wf({{"name", "outer"}, {"foreach", "inputs.items"}, {"steps", Json::array({
                {{"foreach", "inputs.nested"}, {"steps", Json::array({val("{{loops.outer.item}}{{loop.item}}")})}}})}}),
                Json::array({"x", "y"}), Json::array({1, 2}));
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"x1", "x2", "y1", "y2"}));
        }
        std::cout << "[PASS] test_foreach_execution\n";
    }

    inline void test_while_execution() {
        using namespace loop_tests;
        Fixture fx;
        auto engine = fx.engine();
        // test: after reads the iteration just run.
        {
            const auto r = resilience::run(engine, Json{{"outputs", {{"o", "{{step1.output.v}}"}}}, {"steps", Json::array({
                {{"while", "steps.s.output.v != 2"}, {"test", "after"}, {"max_iterations", 10},
                 {"steps", Json::array({val("s{{loop.index}}", "{{loop.index}}", "s")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(fx.value->order, (std::vector<std::string>{"s0", "s1", "s2"}));
            ORCHA_ASSERT_EQ(entry(r, "0").at("iterations"), Json(3));
            ORCHA_ASSERT_EQ(r.outputs.at("o"), Json(2));
        }
        // test: before; false at once: no iteration, output null.
        {
            const auto r = resilience::run(engine, Json{{"outputs", {{"o", "{{step1.output}}"}}}, {"steps", Json::array({
                {{"while", "false"}, {"max_iterations", 3}, {"steps", Json::array({val("never")})}}})}});
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(r.outputs.at("o"), Json(nullptr));
            ORCHA_ASSERT_FALSE(ran(fx, "never"));
        }
        // max_iterations reached: Limit, catchable.
        {
            const auto r = resilience::run(engine, wf({{"try", Json::array({{{"while", "true"}, {"max_iterations", 3},
                                                                            {"steps", Json::array({val("w")})}}})},
                                                       {"catch", Json::array({val("c", "{{error.failure}}: {{error.message}}")})}}));
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT_EQ(entry(r, "0.catch.0").at("output").at("v"),
                            Json("limit: while: the condition still holds after 3 iterations (max_iterations)"));
            ORCHA_ASSERT_EQ(entry(r, "0.try.0").at("iterations"), Json(3));
        }
        // A non-boolean condition fails the block.
        {
            const auto r = resilience::run(engine, wf({{"while", "1"}, {"max_iterations", 3}, {"steps", Json::array({val("w")})}}));
            ORCHA_ASSERT_EQ(r.error_message, std::string("while: the condition gave integer, not a boolean"));
        }
        std::cout << "[PASS] test_while_execution\n";
    }

    inline void test_loop_limits_and_slots() {
        using namespace loop_tests;
        Fixture fx;
        // Executed activities: past the budget the run fails, and no try catches it.
        {
            Workflow::EngineOptions options;
            options.max_executed_activities = 5;
            auto engine = fx.engine(options);
            const auto r = run_items(engine, wf({{"try", Json::array({{{"foreach", "inputs.items"},
                                                                      {"steps", Json::array({val("x")})}}})},
                                                 {"catch", Json::array({val("c")})}}), Json::array({1, 2, 3, 4, 5, 6}));
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(r.error_message, std::string("The run started more than 5 activities (workflow.max_executed_activities)"));
            ORCHA_ASSERT_FALSE(ran(fx, "c"));
        }
        // Checked before the run: strands, foreach width, while size.
        {
            fx.value->order.clear();
            Workflow::EngineOptions options;
            options.max_strands = 2;
            options.max_parallel_steps = 2;
            options.max_executed_activities = 100;
            auto engine = fx.engine(options);
            const Json body = Json::array({val("x")});
            ORCHA_ASSERT(resilience::run(engine, wf({{"branches", Json::array({body, body, body})}})).error_message
                             .find("can run 3 strands") != std::string::npos);
            options.max_strands = 64;   // else the strand count (3) is reported first
            auto wide = fx.engine(options);
            ORCHA_ASSERT(resilience::run(wide, wf({{"foreach", "inputs.items"}, {"max_parallel", 3}, {"steps", body}})).error_message
                             .find("max_parallel 3; the limit is 2 (workflow.max_parallel_steps)") != std::string::npos);
            ORCHA_ASSERT(resilience::run(engine, wf({{"while", "true"}, {"max_iterations", 101}, {"steps", body}})).error_message
                             .find("A while can run 101 activities") != std::string::npos);
            ORCHA_ASSERT_FALSE(ran(fx, "x"));
        }
        // Commands on strands share max_parallel_steps; blocks hold no slot,
        // so a parallel step and branches never deadlock.
        {
            Workflow::EngineOptions options;
            options.max_parallel_steps = 1;
            auto engine = fx.engine(options);
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = within(10000ms, "branches with one slot", [&] {
                return resilience::run(engine, Json{{"steps", Json::array({
                    parallel(wait_step(150)),
                    {{"branches", Json::array({Json::array({wait_step(150)}), Json::array({wait_step(150)})})}},
                    val("main")})}});
            });
            ORCHA_ASSERT(r.success);
            ORCHA_ASSERT(ms_since(t0) >= 440);   // three commands, one slot
        }
        // Rollback undoes commands in branches and iterations.
        {
            Fixture fresh;
            auto engine = fresh.engine();
            const auto r = run_items(engine, Json{{"rollback", "reverse"}, {"steps", Json::array({
                {{"branches", Json::array({Json::array({step("undoable", {{"id", "B"}})})})}},
                {{"foreach", "inputs.items"}, {"steps", Json::array({step("undoable", {{"id", "F{{loop.item}}"}})})}},
                failing("X")})}}, Json::array({"1", "2"}));
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT_EQ(fresh.log->get(), (std::vector<std::string>{"F2", "F1", "B"}));
        }
        // A block deadline on a loop.
        {
            auto engine = fx.engine();
            const auto r = run_items(engine, wf({{"name", "slow"}, {"timeout_ms", 150}, {"foreach", "inputs.items"},
                                                 {"steps", Json::array({wait_step(3000)})}}), Json::array({1, 2, 3}));
            ORCHA_ASSERT_EQ(r.error_message, std::string("Block 'slow' timed out after 150 ms"));
        }
        std::cout << "[PASS] test_loop_limits_and_slots\n";
    }

    // Review findings: run-bound failures, outside stops, C++-built definitions,
    // the 400 on save.
    inline void test_loop_review_regressions() {
        using namespace loop_tests;
        using namespace std::chrono_literals;
        Fixture fx;
        // The activity budget ends the run, even under completion: any and a try.
        {
            Workflow::EngineOptions options;
            options.max_executed_activities = 4;
            auto engine = fx.engine(options);
            const auto r = resilience::run(engine, wf({{"try", Json::array({{{"completion", "any"}, {"branches", Json::array({
                Json::array({val("a"), val("b"), val("c"), val("d")}), Json::array({wait_step(200)})})}}})},
                {"catch", Json::array({val("caught")})}}));
            ORCHA_ASSERT_FALSE(r.success);
            ORCHA_ASSERT(r.error_message.find("more than 4 activities") != std::string::npos);
            ORCHA_ASSERT_FALSE(ran(fx, "caught"));
        }
        // An outer winner stops a parallel foreach: its iterations name the winner.
        {
            auto engine = fx.engine();
            const auto r = run_items(engine, wf({{"completion", "any"}, {"branches", Json::array({
                Json::array({wait_step(100)}),
                Json::array({{{"foreach", "inputs.items"}, {"max_parallel", 2}, {"steps", Json::array({wait_step(3000)})}}})})}}),
                Json::array({1, 2}));
            ORCHA_ASSERT(r.success);
            for (const char* path : {"0.branches.1.0.steps@0.0", "0.branches.1.0.steps@1.0"}) {
                const std::string msg = entry(r, path).at("error_message").get<std::string>();
                ORCHA_ASSERT(msg.rfind("Cancelled: branch 1 completed", 0) == 0);
            }
        }
        // Built in C++ (no from_json checks): completion 0 means all.
        {
            auto engine = fx.engine();
            auto def = Workflow::WorkflowDefinition::from_json(wf({{"branches", Json::array({Json::array({val("p")}),
                                                                                              Json::array({val("q")})})}}));
            def.steps[0].completion = 0;
            def.steps[0].completion_all = false;
            const auto r = engine.execute(def);
            ORCHA_ASSERT(r.success);
        }
        // Over the server's limits: a 400 on POST /workflow and on saving a job.
        {
            auto engine = std::make_shared<Workflow::WorkflowEngine>(fx.registry);
            auto store = std::make_shared<Jobs::SqliteJobStore>(":memory:");
            auto service = std::make_shared<Jobs::JobService>(store, [engine] { return engine; });
            service->set_definition_limits(Workflow::DefinitionLimits{2, 8, 10000});
            auto runs = std::make_shared<Jobs::RunQueue>(service, Jobs::RunQueue::Options{1, 8});
            const Json body = Json::array({val("x")});
            const Json def = {{"steps", Json::array({{{"branches", Json::array({body, body, body})}}})}};
            Agent::Routes::WorkflowRoute route(runs, nullptr, {}, nullptr,
                [service](const Workflow::WorkflowDefinition& d) { return service->limits_error(d); });
            const auto resp = route.handle(resilience::json_request("POST", "/workflow", def));
            ORCHA_ASSERT_EQ(resp.status, Agent::status::BadRequest);
            ORCHA_ASSERT(resp.body.find("workflow.max_strands") != std::string::npos);
            ORCHA_ASSERT(store->list_runs(std::nullopt, 10).empty());
            Agent::Routes::JobRoute jobs(service, runs);
            const auto created = jobs.handle(resilience::json_request("POST", "/api/jobs", Json{{"name", "wide"}, {"definition", def}}));
            ORCHA_ASSERT_EQ(created.status, Agent::status::BadRequest);
            ORCHA_ASSERT(created.body.find("workflow.max_strands") != std::string::npos);
        }
        std::cout << "[PASS] test_loop_review_regressions\n";
    }

    inline void run_loop_tests() {
        std::cout << "\n-- Composite activities: branches, foreach, while, strands (Phase 2c) --\n";
        test_loop_parsing();
        test_loop_reference_checks();
        test_branches_execution();
        test_foreach_execution();
        test_while_execution();
        test_loop_limits_and_slots();
        test_loop_review_regressions();
    }

} // namespace Orcha::Tests
