// The Chat Completions API as Ollama, vLLM, Gemini, Bedrock, Azure, Mistral
// and others serve it. Only fields they have in common are sent.

#include "ModelClient.hpp"
#include "OutputSchema.hpp"

namespace Orcha::Ai::OpenAiCompatible {

    Json request_body(const Config::AiProvider& provider, const ModelRequest& request) {
        const bool native = provider.structured_output == Config::AiProvider::StructuredOutput::Native;
        std::string system = request.system;
        if (request.output_schema && !native) {
            system += (system.empty() ? "" : "\n\n") +
                      std::string("Answer with one JSON object and nothing else. It must match this JSON Schema:\n") +
                      request.output_schema->dump(-1, ' ', false, Json::error_handler_t::replace);
        }
        Json messages = Json::array();
        if (!system.empty()) messages.push_back({{"role", "system"}, {"content", system}});
        messages.push_back({{"role", "user"}, {"content", request.prompt}});

        Json body{{"model", request.model}, {"messages", std::move(messages)}};
        body[provider.max_tokens_field] = request.max_output_tokens;
        if (!request.effort.empty()) body["reasoning_effort"] = request.effort;
        if (request.output_schema && native) {
            body["response_format"] = {
                {"type", "json_schema"},
                {"json_schema", {{"name", "answer"},
                                 {"schema", *request.output_schema},
                                 // Strict mode refuses schemas with optional properties.
                                 {"strict", requires_every_property(*request.output_schema)}}}};
        }
        return body;
    }

    namespace {
        /// Text, or a list of parts of which the text ones count.
        std::string content_text(const Json& message) {
            const auto it = message.find("content");
            if (it == message.end()) return {};
            if (it->is_string()) return it->get<std::string>();
            std::string text;
            if (it->is_array()) {
                for (const auto& part : *it) {
                    if (part.is_object() && part.value("type", Json()) == "text" && part.contains("text") &&
                        part.at("text").is_string()) {
                        text += part.at("text").get_ref<const std::string&>();
                    }
                }
            }
            return text;
        }

        std::optional<std::int64_t> tokens(const Json& body, const char* field) {
            const auto usage = body.find("usage");
            if (usage == body.end() || !usage->is_object()) return std::nullopt;
            const auto it = usage->find(field);
            if (it == usage->end() || !it->is_number_integer()) return std::nullopt;
            // Counts are added up against budgets: never a negative one.
            const auto n = it->get<std::int64_t>();
            return n < 0 ? std::nullopt : std::optional(n);
        }
    } // namespace

    ModelReply parse_reply(const Json& body) {
        const auto unexpected = [] { return ModelError("sent a reply Orcha does not understand", true); };
        if (!body.is_object() || !body.contains("choices") || !body.at("choices").is_array() ||
            body.at("choices").empty()) {
            throw unexpected();
        }
        const auto& choice = body.at("choices").front();
        if (!choice.is_object() || !choice.contains("message") || !choice.at("message").is_object()) throw unexpected();
        const auto& message = choice.at("message");

        ModelReply reply;
        reply.text = content_text(message);
        if (const auto it = body.find("model"); it != body.end() && it->is_string()) reply.model = it->get<std::string>();
        reply.input_tokens = tokens(body, "prompt_tokens");
        reply.output_tokens = tokens(body, "completion_tokens");

        const auto reason_it = choice.find("finish_reason");
        const std::string reason = reason_it != choice.end() && reason_it->is_string() ? reason_it->get<std::string>() : "";
        const auto refusal = message.find("refusal");
        if (reason == "content_filter" ||
            (refusal != message.end() && refusal->is_string() && !refusal->get_ref<const std::string&>().empty())) {
            reply.stop = Stop::Refusal;
        } else if (reason == "length" || reason == "model_length") {
            reply.stop = Stop::MaxTokens;
        } else if (reason != "stop") {
            // Never pass on an answer that may be incomplete.
            throw ModelError("ended its reply without saying that it is complete", true);
        }
        return reply;
    }

} // namespace Orcha::Ai::OpenAiCompatible
