//
// AiConfig.hpp - AI providers the `ai` step may use (docs/ai-steps.md).
// Kept separate from YamlConfiguration.hpp (no yaml-cpp), like AdminConfig.hpp.
//
//   ai:
//     providers:
//       local:                                  # the name a step uses
//         type: openai_compatible
//         base_url: http://localhost:11434/v1   # Ollama
//         models: ["qwen3.8:latest"]            # the first is the default
//       mistral:
//         type: openai_compatible
//         base_url: https://api.mistral.ai/v1
//         api_key_secret: mistral_key           # a name in secrets.directory / secrets.env_prefix
//         models: ["<model>"]
//         structured_output: native             # or prompt: the service ignores schemas
//         max_tokens_field: max_tokens          # or max_completion_tokens
//
// ORCHA_AI_PROVIDERS may hold the same mapping as one JSON object (Docker).
// URLs and key names come from here only, never from a workflow.
//

#pragma once

#include "../core/JsonCompat.hpp"
#include "../core/SecretProvider.hpp"
#include "IConfiguration.hpp"

#include <boost/url.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Orcha::Config {

    struct AiProvider {
        enum class StructuredOutput {
            Native,   ///< response_format: json_schema
            Prompt    ///< the schema is written into the instructions
        };

        std::string name;
        std::string type;                    ///< openai_compatible
        std::string base_url;                ///< without a trailing slash
        std::string api_key_secret;          ///< empty: no key is sent
        std::vector<std::string> models;     ///< never empty; the first is the default
        StructuredOutput structured_output = StructuredOutput::Native;
        std::string max_tokens_field = "max_tokens";
    };

    struct AiConfig {
        struct Problem {
            std::string key;
            std::string message;
        };

        std::map<std::string, AiProvider> providers;
        std::vector<Problem> errors;   ///< unusable entries: the server refuses to start

        static AiConfig from_config(const IConfiguration& config) {
            AiConfig out;
            const std::string root = "ai.providers";
            std::optional<Json> json;
            try {
                json = config.get_json(root);
            } catch (const std::exception&) {
                // The parser's message may quote a value.
                out.errors.push_back({root, "Cannot be read: look for a name used twice or a YAML tag (!!...)"});
                return out;
            }
            if (!json || json->is_null()) return out;
            if (json->is_string()) {   // ORCHA_AI_PROVIDERS
                const auto text = json->get<std::string>();
                if (text.empty()) return out;
                try {
                    json = parse_json_bounded(text);
                } catch (const std::exception&) {
                    out.errors.push_back({root, "Is not a JSON object"});
                    return out;
                }
            }
            if (!json->is_object()) {
                out.errors.push_back({root, "Must map provider names to their settings"});
                return out;
            }
            for (const auto& [name, entry] : json->items()) {
                const std::string key = root + "." + name;
                const auto before = out.errors.size();
                auto provider = parse(name, entry, key, out.errors);
                if (out.errors.size() == before) out.providers.emplace(name, std::move(provider));
            }
            return out;
        }

        /// The names of the secrets that hold provider keys (never given to workflows).
        [[nodiscard]] std::vector<std::string> key_names() const {
            std::vector<std::string> names;
            for (const auto& [_, p] : providers) {
                if (!p.api_key_secret.empty()) names.push_back(p.api_key_secret);
            }
            return names;
        }

    private:
        static AiProvider parse(const std::string& name, const Json& entry, const std::string& key,
                                std::vector<Problem>& errors) {
            AiProvider p;
            p.name = name;
            if (!Core::valid_secret_name(name) || name.size() > 64) {
                errors.push_back({key, "A provider name has up to 64 letters, digits, '_', '-' or '.', "
                                       "and starts with a letter or '_'"});
            }
            if (!entry.is_object()) {
                errors.push_back({key, "Must be a mapping with type, base_url and models"});
                return p;
            }
            static constexpr std::string_view kKeys[] = {"type", "base_url", "api_key_secret", "models",
                                                         "structured_output", "max_tokens_field"};
            for (const auto& [k, _] : entry.items()) {
                if (std::find(std::begin(kKeys), std::end(kKeys), k) == std::end(kKeys)) {
                    errors.push_back({key + "." + k, "Unknown setting"});
                }
            }
            const auto text = [&](const char* field, bool required) -> std::string {
                const auto it = entry.find(field);
                if (it == entry.end() || it->is_null()) {
                    if (required) errors.push_back({key + "." + field, "Is required"});
                    return {};
                }
                if (!it->is_string() || it->get_ref<const std::string&>().empty()) {
                    errors.push_back({key + "." + field, "Must be a non-empty string"});
                    return {};
                }
                return it->get<std::string>();
            };

            p.type = text("type", true);
            if (!p.type.empty() && p.type != "openai_compatible") {
                errors.push_back({key + ".type", "Unknown type '" + p.type + "'; use openai_compatible"});
            }

            p.api_key_secret = text("api_key_secret", false);
            if (!p.api_key_secret.empty() && !Core::valid_secret_name(p.api_key_secret)) {
                errors.push_back({key + ".api_key_secret", "Must be the name of a secret, not the key itself"});
            }

            p.base_url = text("base_url", true);
            if (!p.base_url.empty()) {
                while (p.base_url.ends_with('/')) p.base_url.pop_back();
                if (const auto problem = url_problem(p.base_url, !p.api_key_secret.empty()); !problem.empty()) {
                    errors.push_back({key + ".base_url", problem});
                }
            }

            if (const auto it = entry.find("models"); it == entry.end() || !it->is_array() || it->empty()) {
                errors.push_back({key + ".models", "Must list at least one model"});
            } else {
                for (const auto& m : *it) {
                    if (!m.is_string() || m.get_ref<const std::string&>().empty()) {
                        errors.push_back({key + ".models", "Every model must be a non-empty string"});
                        break;
                    }
                    p.models.push_back(m.get<std::string>());
                }
            }

            if (const auto mode = text("structured_output", false); mode == "prompt") {
                p.structured_output = AiProvider::StructuredOutput::Prompt;
            } else if (!mode.empty() && mode != "native") {
                errors.push_back({key + ".structured_output", "Must be native or prompt"});
            }
            if (const auto field = text("max_tokens_field", false); !field.empty()) {
                if (field != "max_tokens" && field != "max_completion_tokens") {
                    errors.push_back({key + ".max_tokens_field", "Must be max_tokens or max_completion_tokens"});
                }
                p.max_tokens_field = field;
            }
            return p;
        }

        static bool is_this_machine(const boost::urls::url_view& url) {
            switch (url.host_type()) {
                case boost::urls::host_type::ipv4: return url.host_ipv4_address().is_loopback();
                case boost::urls::host_type::ipv6: return url.host_ipv6_address().is_loopback();
                default: break;
            }
            auto name = url.host_address();   // "127.example.com" is a name, not an address
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
            return name == "localhost";
        }

        /// Never quotes the URL: a mistaken one may hold a credential.
        static std::string url_problem(const std::string& url, bool sends_key) {
            const auto parsed = boost::urls::parse_uri(url);
            if (!parsed) return "Is not a URL";
            const bool https = parsed->scheme_id() == boost::urls::scheme::https;
            if (!https && parsed->scheme_id() != boost::urls::scheme::http) return "Must start with http:// or https://";
            if (parsed->host().empty()) return "Has no host";
            if (parsed->has_userinfo()) return "Must not hold a user name or password; use api_key_secret";
            if (parsed->has_query() || parsed->has_fragment()) return "Must not have a query or fragment";
            if (sends_key && !https && !is_this_machine(*parsed)) {
                return "Would send the API key unencrypted; use https://";
            }
            return {};
        }
    };

} // namespace Orcha::Config
