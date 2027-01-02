#include "AiCommand.hpp"

#include "../core/JsonCompat.hpp"
#include "../workflow/ExecutionContext.hpp"
#include "OutputSchema.hpp"

#include <algorithm>

namespace Orcha::Ai {

    namespace {
        constexpr std::int64_t kDefaultMaxOutputTokens = 8000;
        constexpr std::int64_t kMaxOutputTokens = 1'000'000;
        constexpr std::size_t kMaxShownAnswer = 4096;   // of an answer that failed

        using Checked = Core::Result<void, Core::ValidationError>;
        Checked invalid(const std::string& param, const std::string& message) {
            return Checked::Err(Core::ValidationError(param, message));
        }

        /// The first param `ai` does not have, or nothing.
        std::optional<std::string> unknown_param(const Json& params) {
            static constexpr std::string_view kParams[] = {"provider", "prompt", "system", "model", "output_schema",
                                                           "max_output_tokens", "effort"};
            if (!params.is_object()) return std::nullopt;
            for (const auto& [key, _] : params.items()) {
                if (std::find(std::begin(kParams), std::end(kParams), key) == std::end(kParams)) return key;
            }
            return std::nullopt;
        }

        /// The JSON in @p text, without the Markdown fence some models add.
        std::optional<Json> parse_answer(std::string text) {
            const auto trim = [](std::string& s) {
                const auto blank = " \t\r\n";
                s.erase(0, std::min(s.find_first_not_of(blank), s.size()));
                s.erase(s.find_last_not_of(blank) + 1);
            };
            trim(text);
            if (text.starts_with("```") && text.ends_with("```") && text.size() >= 6) {
                text.resize(text.size() - 3);
                const auto line = text.find('\n');
                text = line == std::string::npos ? text.substr(3) : text.substr(line + 1);
                trim(text);
            }
            try {
                return parse_json_bounded(text);
            } catch (const std::exception&) {
                return std::nullopt;
            }
        }

        /// Masks what a schema says in words and values, not the keywords and
        /// property names that make it a schema: those are the definition's own.
        void mask_schema(Json& schema, const std::vector<std::string>& secrets) {
            if (!schema.is_object()) return;
            for (auto& [key, value] : schema.items()) {
                if (key == "description" || key == "enum" || key == "const") {
                    Workflow::mask_secrets(value, secrets);
                } else if (key == "properties") {
                    for (auto& [_, property] : value.items()) mask_schema(property, secrets);
                } else if (key == "items") {
                    mask_schema(value, secrets);
                } else if (key == "anyOf") {
                    for (auto& alternative : value) mask_schema(alternative, secrets);
                }
            }
        }

        /// Whether an argument or an earlier step fills in part of @p value.
        bool has_placeholder(const Json& value) {
            if (value.is_string()) return value.get_ref<const std::string&>().find("{{") != std::string::npos;
            return value.is_structured() && std::any_of(value.begin(), value.end(), has_placeholder);
        }

        std::string shortened(const std::string& text) {
            if (text.size() <= kMaxShownAnswer) return text;
            std::size_t n = kMaxShownAnswer;
            while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) --n;
            return text.substr(0, n) + "...";
        }
    } // namespace

    Core::CommandMetadata AiCommand::metadata() const {
        Core::CommandMetadata meta;
        meta.name = "ai";
        meta.description = "Ask an AI model (local or hosted) and return its answer, as text or as JSON that matches a schema";
        meta.author = "Orcha Team";
        meta.tags = {"ai"};
        const auto add = [&](const char* name, const char* type, bool required, const char* description) -> Core::CommandParameter& {
            Core::CommandParameter p;
            p.name = name;
            p.type = type;
            p.required = required;
            p.description = description;
            meta.parameters.push_back(std::move(p));
            return meta.parameters.back();
        };
        add("provider", "string", true, "A provider from the server's ai.providers");
        add("prompt", "string", true, "What to ask");
        add("system", "string", false, "Instructions that apply to the whole request");
        add("model", "string", false, "One of the provider's models; default: its first");
        add("output_schema", "object", false, "JSON Schema (a subset) the answer must match; it is returned as output.json");
        add("max_output_tokens", "int", false, "Longest answer, the model's reasoning included").default_value =
            std::to_string(kDefaultMaxOutputTokens);
        add("effort", "string", false, "How much the model reasons: low, medium or high; default: the model's own");
        return meta;
    }

    Checked AiCommand::validate(const Json& params) const {
        if (!params.is_object()) return invalid("params", "Must be an object");
        if (auto basic = ICommand::validate(params); !basic.is_ok()) return basic;
        if (const auto key = unknown_param(params)) return invalid(*key, "Unknown parameter");

        const auto name = params.at("provider").get<std::string>();
        const auto* provider = client_->provider(name);
        if (!provider) {
            const auto known = client_->provider_names();
            return invalid("provider", known.empty()
                ? "No AI provider is configured on this server (ai.providers)"
                : "No AI provider is named '" + name + "'; configured: " + known);
        }
        if (params.at("prompt").get_ref<const std::string&>().empty()) return invalid("prompt", "Is empty");
        if (params.contains("model")) {
            const auto model = params.at("model").get<std::string>();
            if (std::find(provider->models.begin(), provider->models.end(), model) == provider->models.end()) {
                std::string known;
                for (const auto& m : provider->models) known += (known.empty() ? "" : ", ") + m;
                return invalid("model", "Provider '" + name + "' does not offer '" + model + "'; it offers: " + known);
            }
        }
        if (params.contains("max_output_tokens")) {
            const auto& v = params.at("max_output_tokens");
            if (v < 1 || v > kMaxOutputTokens) {
                return invalid("max_output_tokens", "Must be between 1 and " + std::to_string(kMaxOutputTokens));
            }
        }
        if (params.contains("effort")) {
            const auto effort = params.at("effort").get<std::string>();
            if (effort != "low" && effort != "medium" && effort != "high") {
                return invalid("effort", "Must be low, medium or high");
            }
        }
        if (params.contains("output_schema")) {
            if (const auto error = schema_error(params.at("output_schema"))) return invalid("output_schema", *error);
        }
        return Checked::Ok();
    }

    Json AiCommand::execute_with_control(const Json& params, const Core::ExecutionControl& control) {
        // The engine validates before it calls; a direct caller may not have.
        if (const auto valid = validate(params); !valid.is_ok()) {
            const auto& e = valid.error();
            return Json{{"success", false}, {"error", "ai: " + e.parameter_name + ": " + e.message}, {"retryable", false}};
        }
        const auto& provider = *client_->provider(params.at("provider").get<std::string>());

        // Nothing the run treats as secret leaves the server.
        const auto& secrets = Workflow::ExecutionContext::secrets();
        ModelRequest request;
        request.model = params.value("model", provider.models.front());
        request.system = Workflow::mask_secrets(params.value("system", std::string()), secrets);
        request.prompt = Workflow::mask_secrets(params.at("prompt").get<std::string>(), secrets);
        request.max_output_tokens = params.value("max_output_tokens", kDefaultMaxOutputTokens);
        request.effort = params.value("effort", std::string());
        if (params.contains("output_schema")) {
            request.output_schema = params.at("output_schema");
            mask_schema(*request.output_schema, secrets);
        }

        ModelReply reply;
        try {
            reply = client_->send(provider, request, control);
        } catch (const ModelError& ex) {
            Json out{{"success", false}, {"error", ex.what()}};
            if (!ex.retryable()) out["retryable"] = false;
            return out;
        }

        Json out{{"success", true},
                 {"text", reply.text},
                 {"provider", provider.name},
                 {"model", reply.model.empty() ? request.model : reply.model},
                 {"usage", {{"input_tokens", reply.input_tokens ? Json(*reply.input_tokens) : Json(nullptr)},
                            {"output_tokens", reply.output_tokens ? Json(*reply.output_tokens) : Json(nullptr)}}}};
        // The tokens were used all the same: a failure still reports them.
        const auto failed = [&](const std::string& error, bool retryable) {
            out["success"] = false;
            out["error"] = error;
            out["text"] = shortened(reply.text);
            if (!retryable) out["retryable"] = false;
            return out;
        };
        if (reply.stop == Stop::Refusal) return failed("The model refused to answer", false);
        if (reply.stop == Stop::MaxTokens) {
            return failed("The answer was cut off at max_output_tokens (" + std::to_string(request.max_output_tokens) +
                          ", reasoning included); raise it", false);
        }
        if (request.output_schema) {
            auto answer = parse_answer(reply.text);
            if (!answer) return failed("The model's answer is not valid JSON", true);
            if (const auto problem = schema_mismatch(*request.output_schema, *answer)) {
                return failed("The model's answer does not match output_schema: " + *problem, true);
            }
            out["json"] = std::move(*answer);
        } else if (reply.text.empty()) {
            return failed("The model's answer is empty", true);
        }
        return out;
    }

    std::optional<std::string> definition_error(const Workflow::WorkflowDefinition& definition) {
        std::optional<std::string> problem;
        Workflow::for_each_step(definition.steps, [&](const Workflow::WorkflowStep& step) {
            if (problem || step.is_block() || step.command_name != "ai" || !step.params.is_object()) return;
            const std::string who = "ai step" + (step.name ? " '" + *step.name + "'" : std::string()) + ": ";
            if (const auto key = unknown_param(step.params)) {
                problem = who + "unknown parameter '" + *key + "'";
            } else if (const auto it = step.params.find("output_schema"); it != step.params.end() && !has_placeholder(*it)) {
                // With a placeholder in it, it is checked when the step runs.
                if (const auto error = schema_error(*it)) problem = who + *error;
            }
        });
        return problem;
    }

} // namespace Orcha::Ai
