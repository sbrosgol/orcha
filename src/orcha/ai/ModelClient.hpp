//
// ModelClient.hpp - One request to an AI provider, in one shape for every
// provider (docs/ai-steps.md). Providers come from the server configuration;
// a caller only names one. The caller masks secrets before it builds a
// request: what is in a ModelRequest is sent as it is.
//

#pragma once

#include "../config/AiConfig.hpp"
#include "../core/ExecutionControl.hpp"
#include "../core/Json.hpp"
#include "../core/SecretProvider.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace Orcha::Ai {

    struct ModelRequest {
        std::string model;
        std::string system;                  ///< empty: none
        std::string prompt;
        std::optional<Json> output_schema;   ///< a supported one (OutputSchema.hpp)
        std::int64_t max_output_tokens = 0;
        std::string effort;                  ///< empty: not sent
    };

    enum class Stop { End, MaxTokens, Refusal };

    struct ModelReply {
        Stop stop = Stop::End;
        std::string text;
        std::string model;                                    ///< as the provider reports it
        std::optional<std::int64_t> input_tokens, output_tokens;
    };

    /// The request got no usable reply. The message never holds the API key.
    class ModelError : public std::runtime_error {
    public:
        ModelError(const std::string& message, bool retryable)
            : std::runtime_error(message), retryable_(retryable) {}
        /// Whether the same request may succeed later.
        [[nodiscard]] bool retryable() const noexcept { return retryable_; }
    private:
        bool retryable_;
    };

    class ModelClient {
    public:
        struct Options {
            /// Used when the step has no deadline of its own.
            std::chrono::milliseconds default_timeout = std::chrono::minutes(10);
            /// Further tries after a rate limit, an overload or a network error.
            int quick_retries = 2;
            std::chrono::milliseconds first_delay = std::chrono::seconds(1);
            /// A longer Retry-After is left to the step's own "retry".
            std::chrono::milliseconds longest_delay = std::chrono::seconds(30);
        };

        ModelClient(Config::AiConfig config, std::shared_ptr<const Core::ISecretProvider> secrets, Options options);
        ModelClient(Config::AiConfig config, std::shared_ptr<const Core::ISecretProvider> secrets)
            : ModelClient(std::move(config), std::move(secrets), Options{}) {}

        /// The provider, or null.
        [[nodiscard]] const Config::AiProvider* provider(const std::string& name) const;
        /// "local, openai" for messages; empty if none is configured.
        [[nodiscard]] std::string provider_names() const;

        /**
         * @brief Send @p request and wait for the whole reply. Thread-safe.
         * @throws ModelError; on a cancel it has called control.note_stop_observed().
         */
        [[nodiscard]] ModelReply send(const Config::AiProvider& provider, const ModelRequest& request,
                                      const Core::ExecutionControl& control) const;

    private:
        Config::AiConfig config_;
        std::shared_ptr<const Core::ISecretProvider> secrets_;
        Options options_;
    };

    namespace OpenAiCompatible {
        /// The Chat Completions body for @p request.
        [[nodiscard]] Json request_body(const Config::AiProvider& provider, const ModelRequest& request);
        /// Throws ModelError if @p body is not a complete reply.
        [[nodiscard]] ModelReply parse_reply(const Json& body);
    }

} // namespace Orcha::Ai
