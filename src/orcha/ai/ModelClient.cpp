#include "ModelClient.hpp"

#include "../commands/HttpClient.hpp"
#include "../core/JsonCompat.hpp"
#include "../workflow/IWorkflowEngine.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace Orcha::Ai {

    namespace {
        using Clock = std::chrono::steady_clock;
        using std::chrono::milliseconds;

        bool transient(int status) { return status == 408 || status == 429 || status >= 500; }

        /// @p text without the API key: a provider may quote what it was sent.
        std::string without_key(std::string text, const std::string& key) {
            return key.empty() ? text : Workflow::mask_secrets(std::move(text), {key});
        }

        /// The provider's own explanation, shortened; empty if there is none.
        std::string error_text(const std::string& body, const std::string& key) {
            const auto json = [&]() -> Json {
                try { return parse_json_bounded(body); } catch (const std::exception&) { return nullptr; }
            }();
            std::string text;
            if (json.is_object()) {
                const auto error = json.find("error");
                const Json* at = error != json.end() && error->is_object() ? &*error : &json;
                if (error != json.end() && error->is_string()) text = error->get<std::string>();
                else if (const auto m = at->find("message"); m != at->end() && m->is_string()) text = m->get<std::string>();
            }
            text = without_key(std::move(text), key);   // before the cut, which could split the key
            constexpr std::size_t kMax = 500;
            if (text.size() > kMax) {
                std::size_t n = kMax;
                while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) --n;
                text.resize(n);
                text += "...";
            }
            return text;
        }

        /// Retry-After in seconds; nothing if absent or a date.
        std::optional<milliseconds> retry_after(const Http::HeaderList& headers) {
            const auto value = Http::detail::find_header(headers, "retry-after");
            if (value.empty() || value.size() > 6 ||
                !std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c); })) {
                return std::nullopt;
            }
            return std::chrono::seconds(std::stol(value));
        }
    } // namespace

    ModelClient::ModelClient(Config::AiConfig config, std::shared_ptr<const Core::ISecretProvider> secrets,
                             Options options)
        : config_(std::move(config)), secrets_(std::move(secrets)), options_(options) {}

    const Config::AiProvider* ModelClient::provider(const std::string& name) const {
        const auto it = config_.providers.find(name);
        return it == config_.providers.end() ? nullptr : &it->second;
    }

    std::string ModelClient::provider_names() const {
        std::string names;
        for (const auto& [name, _] : config_.providers) names += (names.empty() ? "" : ", ") + name;
        return names;
    }

    ModelReply ModelClient::send(const Config::AiProvider& provider, const ModelRequest& request,
                                 const Core::ExecutionControl& control) const {
        const std::string who = "AI provider '" + provider.name + "' ";

        // Read for each request, so a rotated key works without a restart.
        // Messages never name the secret: it may be the key itself, put there
        // by mistake.
        std::string key;
        if (!provider.api_key_secret.empty()) {
            std::optional<std::string> value;
            try {
                if (secrets_) value = secrets_->get(provider.api_key_secret);
            } catch (const Core::SecretReadError& ex) {
                throw ModelError(who + "has no usable API key: its api_key_secret cannot be used: " + ex.what(), false);
            }
            if (!value || value->empty()) {
                throw ModelError(who + "has no API key: its api_key_secret was not found on the server", false);
            }
            // A line break would end the header; never quote the key.
            if (std::any_of(value->begin(), value->end(), [](unsigned char c) { return c < 0x21 || c > 0x7e; })) {
                throw ModelError(who + "has an unusable API key: it holds spaces or control characters", false);
            }
            key = std::move(*value);
        }
        const auto fail = [&](std::string message, bool retryable) {
            return ModelError(who + without_key(std::move(message), key), retryable);
        };

        Http::Request http;
        http.method = "POST";
        http.url = provider.base_url + "/chat/completions";
        http.headers = {{"Content-Type", "application/json"}, {"Accept", "application/json"}};
        if (!key.empty()) http.headers.emplace_back("Authorization", "Bearer " + key);
        http.body = OpenAiCompatible::request_body(provider, request).dump(-1, ' ', false, Json::error_handler_t::replace);
        http.max_redirects = 0;   // another host would get the key and the prompt
        http.stop = control.unobserved_stop_token();
        // A model may think for minutes before its first byte, so only the
        // deadline bounds the wait.
        http.deadline = control.deadline().value_or(Clock::now() + options_.default_timeout);

        for (int attempt = 0;; ++attempt) {
            std::string problem;
            std::optional<milliseconds> asked;
            http.timeout = std::max(milliseconds(1),
                std::chrono::duration_cast<milliseconds>(*http.deadline - Clock::now()) + milliseconds(1000));
            try {
                const auto response = Http::perform(http);
                if (response.status >= 200 && response.status < 300) {
                    Json body;
                    try {
                        body = parse_json_bounded(response.body);
                    } catch (const std::exception&) {
                        throw fail("sent a reply that is not valid JSON", true);
                    }
                    try {
                        auto reply = OpenAiCompatible::parse_reply(body);
                        reply.text = without_key(std::move(reply.text), key);
                        reply.model = without_key(std::move(reply.model), key);
                        return reply;
                    } catch (const ModelError& ex) {
                        throw fail(ex.what(), ex.retryable());
                    }
                }
                if (Http::detail::is_redirect(response.status)) {
                    throw fail("answered with a redirect, which Orcha does not follow; correct its base_url", false);
                }
                const auto detail = error_text(response.body, key);
                problem = "answered HTTP " + std::to_string(response.status) + (detail.empty() ? "" : ": " + detail);
                if (!transient(response.status)) throw fail(problem, false);
                asked = retry_after(response.headers);
            } catch (const ModelError&) {
                throw;
            } catch (const Http::Cancelled&) {
                control.note_stop_observed();
                throw ModelError("The request to " + who + "was cancelled", false);
            } catch (const Http::BodyTooLarge&) {
                throw fail("sent a reply larger than 16 MiB", false);
            } catch (const boost::system::system_error& ex) {
                problem = "could not be reached: " + ex.code().message();
            } catch (const std::exception& ex) {
                throw fail(Clock::now() >= *http.deadline ? std::string("did not answer in time") : std::string(ex.what()), true);
            }

            const auto delay = asked.value_or(options_.first_delay * (1 << attempt));
            if (attempt >= options_.quick_retries || delay > options_.longest_delay ||
                Clock::now() + delay >= *http.deadline) {
                throw fail(problem, true);
            }
            std::mutex mutex;
            std::condition_variable_any wait;
            std::unique_lock lock(mutex);
            (void)wait.wait_for(lock, control.unobserved_stop_token(), delay, [] { return false; });
            if (control.stop_requested()) throw ModelError("The request to " + who + "was cancelled", false);
        }
    }

} // namespace Orcha::Ai
