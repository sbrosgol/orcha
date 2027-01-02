//
// AiCommand.hpp - The built-in `ai` step: one request to a model, answered
// with text or with JSON checked against a schema (docs/ai-steps.md).
//
// Built into the server rather than a plugin: it uses provider keys, which
// plugins are never given. It masks the run's secrets and sensitive inputs in
// everything it sends, whatever the provider.
//

#pragma once

#include "../core/ICommand.hpp"
#include "../workflow/IWorkflowEngine.hpp"
#include "ModelClient.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace Orcha::Ai {

    class AiCommand final : public Core::ICommand {
    public:
        explicit AiCommand(std::shared_ptr<const ModelClient> client) : client_(std::move(client)) {}

        [[nodiscard]] std::string name() const override { return "ai"; }
        [[nodiscard]] Core::CommandMetadata metadata() const override;
        [[nodiscard]] Core::Result<void, Core::ValidationError> validate(const Json& params) const override;
        Json execute(const Json& params) override { return execute_with_control(params, {}); }
        Json execute_with_control(const Json& params, const Core::ExecutionControl& control) override;

        /// A step output put into a prompt is given to the model as JSON.
        [[nodiscard]] void* query_extension(std::string_view id) override {
            return id == Core::kJsonTextParams ? this : nullptr;
        }

    private:
        std::shared_ptr<const ModelClient> client_;
    };

    /// Mistakes in the `ai` steps of @p definition that no argument can cure
    /// (unknown params, an unsupported output_schema), or nothing. For the
    /// moment a definition is saved or submitted.
    [[nodiscard]] std::optional<std::string> definition_error(const Workflow::WorkflowDefinition& definition);

} // namespace Orcha::Ai
