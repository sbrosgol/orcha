//
// RunSemanticsTests.hpp - What a run means on its failure paths
//
// Strict timeout_ms parsing.
//

#pragma once

#include "ResilienceTests.hpp"

#include "Assertions.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

namespace Orcha::Tests {

    namespace semantics {

        /// The std::invalid_argument message from_json throws for @p wf, or
        /// "<accepted>" if it parses.
        inline std::string parse_error(const Json& wf) {
            try {
                (void)Workflow::WorkflowDefinition::from_json(wf);
                return "<accepted>";
            } catch (const std::invalid_argument& ex) {
                return ex.what();
            } catch (const std::exception& ex) {
                return std::string("<other exception: ") + ex.what() + ">";
            }
        }

    } // namespace semantics

    // timeout_ms was read with get<int>(): 3000000000 wrapped to a negative
    // number (= no limit), 1.5 became 1, and "100" threw nlohmann's type_error
    // instead of the invalid_argument routes report as 400.
    inline void test_timeout_ms_parsed_strictly() {
        using namespace semantics;
        using resilience::step;

        const auto def = Workflow::WorkflowDefinition::from_json(Json{
            {"timeout_ms", 3000000000LL},
            {"steps", Json::array({step("plain"), [] { Json s = step("plain"); s["timeout_ms"] = 4000000000ULL; return s; }()})}});
        ORCHA_ASSERT(def.timeout_ms && *def.timeout_ms == 3000000000LL);
        ORCHA_ASSERT(def.steps[1].timeout_ms && *def.steps[1].timeout_ms == 4000000000LL);

        // Zero and negative keep meaning "no limit".
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 0}, {"steps", Json::array()}}), std::string("<accepted>"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", -1}, {"steps", Json::array()}}), std::string("<accepted>"));

        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 1.5}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be an integer number of milliseconds"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", "100"}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be an integer number of milliseconds"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 31536000001LL}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be at most 31536000000 ms (365 days)"));
        ORCHA_ASSERT_EQ(parse_error(Json{{"timeout_ms", 18446744073709551615ULL}, {"steps", Json::array()}}),
                        std::string("'timeout_ms' must be at most 31536000000 ms (365 days)"));

        Json bad_step = step("plain");
        bad_step["timeout_ms"] = true;
        ORCHA_ASSERT_EQ(parse_error(Json{{"steps", Json::array({step("plain"), bad_step})}}),
                        std::string("'steps[1].timeout_ms' must be an integer number of milliseconds"));
        std::cout << "[PASS] test_timeout_ms_parsed_strictly\n";
    }

    inline void run_run_semantics_tests() {
        std::cout << "\n-- Run semantics --\n";
        test_timeout_ms_parsed_strictly();
    }

} // namespace Orcha::Tests
