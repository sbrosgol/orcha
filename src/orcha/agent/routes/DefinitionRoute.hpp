//
// DefinitionRoute.hpp - Convert workflow definitions between JSON and YAML.
//
// Endpoint (under the admin auth gate):
//   POST /api/definitions/convert
//     body: a definition as YAML (YAML Content-Type) or JSON
//     200:  { "definition": <JSON>, "yaml": "<YAML text>" }
//     400:  { "error", "line"?, "column"? }
//
// The admin job editor uses this for its YAML tab, so the dashboard needs no
// YAML parser of its own and reads YAML exactly as the CLI and jobs API do
// (utils/YamlJson.hpp). Key order is kept in both directions, so bodies are
// capped (kMaxYamlBodyBytes, 10,000 keys per object; 413/400). The definition
// is not validated as a workflow here (the editor converts half-written
// definitions); saving a job does that.
//
//   POST /api/definitions/validate
//     body: a definition as YAML or JSON
//     200:  { "valid": true, "activities": N, "scopes": {...}, "inputs": [...] }
//           { "valid": false, "errors": [{ "message", "path"? }], "scopes", "inputs" }
//     400:  the body is not YAML/JSON or not a mapping
//
// Runs the same checks as saving a job or POST /workflow
// (WorkflowDefinition::from_json: keys, types, expressions, placeholder scope).
// "path" is the definition location the error names ("steps[2].then[0]"), so
// the designer can show it on that activity. One error for now (the parser
// stops at the first); the list leaves room for more. "scopes" says what each
// activity may refer to (Workflow::visible_names), "inputs" the declared
// inputs ({name, type, sensitive}), for the designer's completions.
//
//   GET /admin/designer.js is served by DashboardRoute (no auth, like /admin).
//

#pragma once

#include "../IRouteHandler.hpp"
#include "../HttpBody.hpp"
#include "../HttpJson.hpp"
#include "../../workflow/IWorkflowEngine.hpp"

#include <regex>
#include <string>
#include <vector>

namespace Orcha::Agent::Routes {

    class DefinitionRoute : public IRouteHandler {
    public:
        static constexpr const char* kConvertPath = "/api/definitions/convert";
        static constexpr const char* kValidatePath = "/api/definitions/validate";

        [[nodiscard]] bool can_handle(
            const std::string& method, const std::string& path) const override {
            (void)method;
            return path == kConvertPath || path == kValidatePath;
        }

        /// The first definition location ("steps[2].then[0].if") in @p message.
        static std::string error_path(const std::string& message) {
            static const std::regex location(R"(steps\[\d+\](?:(?:\.[A-Za-z_]+)|(?:\[\d+\]))*)");
            std::smatch m;
            return std::regex_search(message, m, location) ? m.str(0) : std::string();
        }

        [[nodiscard]] HttpResponse handle(const HttpRequest& request) override {
            const bool validate = request.path == kValidatePath;
            if (request.method != "POST") {
                return reply_error(status::MethodNotAllowed,
                                   std::string("Use POST ") + (validate ? kValidatePath : kConvertPath));
            }
            const auto content_type = request.header("Content-Type").value_or("");
            if (!is_yaml_media_type(content_type) && !is_json_media_type(content_type)) {
                return reply_error(status::UnsupportedMediaType,
                                   "Send the definition as application/yaml or application/json");
            }

            nlohmann::ordered_json definition;
            try {
                definition = parse_request_body<nlohmann::ordered_json>(request);
            } catch (const std::exception& ex) {
                return reply_bad_body(request, ex);
            }
            if (!definition.is_object()) {
                return reply_error(status::BadRequest,
                                   "A definition must be a mapping (an object with 'steps')");
            }

            if (validate) {
                const Orcha::Json plain(definition);
                Orcha::Json out = Orcha::Json::object();
                try {
                    // from_json leaves this to run time; saving a job checks it first.
                    if (!definition.contains("steps") || !definition.at("steps").is_array()) {
                        throw std::invalid_argument("A definition must contain a 'steps' array");
                    }
                    const auto def = Workflow::WorkflowDefinition::from_json(plain);
                    out["valid"] = true;
                    out["activities"] = Workflow::count_activities(def.steps);
                } catch (const std::exception& ex) {
                    Orcha::Json error = {{"message", ex.what()}};
                    if (auto where = error_path(ex.what()); !where.empty()) error["path"] = where;
                    out["valid"] = false;
                    out["errors"] = Orcha::Json::array({std::move(error)});
                }
                // Completions, valid or not (a half-written definition is when they help).
                out["scopes"] = Workflow::visible_names(plain);
                Orcha::Json inputs = Orcha::Json::array();
                if (const auto it = definition.find("inputs"); it != definition.end() && it->is_object()) {
                    for (const auto& [name, d] : it->items()) {
                        const bool obj = d.is_object();
                        inputs.push_back({{"name", name},
                                          {"type", obj && d.contains("type") && d.at("type").is_string() ? d.at("type").get<std::string>() : "any"},
                                          {"sensitive", obj && d.contains("sensitive") && d.at("sensitive") == true}});
                    }
                }
                out["inputs"] = std::move(inputs);
                return reply_json(status::OK, out);
            }

            nlohmann::ordered_json out = nlohmann::ordered_json::object();
            try {
                out["yaml"] = Utils::json_to_yaml(definition);
            } catch (const std::exception& ex) {
                return reply_error(status::BadRequest, ex.what());
            }
            out["definition"] = std::move(definition);
            return reply_json(status::OK, out);
        }

        [[nodiscard]] std::vector<RouteInfo> get_routes() const override {
            return {
                {.method = "POST", .path = kConvertPath,
                 .description = "Convert a workflow definition between JSON and YAML"},
                {.method = "POST", .path = kValidatePath,
                 .description = "Check a workflow definition; errors carry the location they name"}
            };
        }
    };

} // namespace Orcha::Agent::Routes
