#pragma once

// Server-side secrets for {{secrets.<name>}} (see WorkflowDefinition::secrets):
// read from files in a directory (Docker / Kubernetes secrets, e.g.
// /run/secrets) and/or environment variables with a prefix. Read at each run,
// so a rotated value is picked up without a restart. Values are never logged
// or stored: the engine masks them like sensitive inputs.

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Orcha::Core {

    /// Larger secret files are refused (a secret, not a data file).
    inline constexpr std::size_t kMaxSecretBytes = 64 * 1024;
    inline constexpr std::size_t kMaxSecretNameLength = 128;

    /// [A-Za-z_][A-Za-z0-9_.-]* up to 128 characters: a plain file name (no
    /// path separators, never "." or ".."), as Docker secret names are.
    [[nodiscard]] inline bool valid_secret_name(std::string_view name) {
        if (name.empty() || name.size() > kMaxSecretNameLength) return false;
        const auto alpha = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; };
        if (!alpha(name.front())) return false;
        for (char c : name) {
            if (!(alpha(c) || std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == '-')) return false;
        }
        return true;
    }

    /// A secret that exists but cannot be used (unreadable, too large, not a
    /// file, a file the server itself uses). Fails the run rather than falling
    /// through to the next provider. The message names no path or value.
    class SecretReadError : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };

    /// Environment variables configuration reads (YamlConfiguration's
    /// merge_environment): never handed out as secrets.
    inline constexpr std::string_view kConfigEnvPrefix = "ORCHA_";

    class ISecretProvider {
    public:
        virtual ~ISecretProvider() = default;
        /// The secret's value, or nullopt if this provider does not have it.
        /// Throws SecretReadError if it has it but cannot use it. Thread-safe.
        [[nodiscard]] virtual std::optional<std::string> get(std::string_view name) const = 0;
        /// Where values come from, for error messages (never values).
        [[nodiscard]] virtual std::string describe() const = 0;
    };

    /// One file per secret: `<directory>/<name>`. One trailing newline is
    /// dropped (files written with `echo`); symlinks are followed (Kubernetes
    /// mounts use them). Files the server itself uses (@p protected_files:
    /// the server secret, the job database, the admin account, the config
    /// file) are refused even when they sit in, or are linked from, the
    /// directory.
    class DirectorySecretProvider final : public ISecretProvider {
    public:
        explicit DirectorySecretProvider(std::filesystem::path directory,
                                         std::vector<std::filesystem::path> protected_files = {})
            : directory_(std::move(directory)), protected_(std::move(protected_files)) {}

        [[nodiscard]] std::optional<std::string> get(std::string_view name) const override {
            if (!valid_secret_name(name)) return std::nullopt;
            const auto path = directory_ / std::string(name);
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) return std::nullopt;
            if (!std::filesystem::is_regular_file(path, ec)) throw SecretReadError("its entry is not a regular file");
            for (const auto& p : protected_) {
                std::error_code eq;
                if (std::filesystem::equivalent(path, p, eq) && !eq) {
                    throw SecretReadError("it is a file the server itself uses, which workflows may not read");
                }
            }
            std::ifstream in(path, std::ios::binary);
            if (!in) throw SecretReadError("its file cannot be read");
            std::string value(kMaxSecretBytes + 1, '\0');
            in.read(value.data(), static_cast<std::streamsize>(value.size()));
            value.resize(static_cast<std::size_t>(in.gcount()));
            if (value.size() > kMaxSecretBytes) throw SecretReadError("its file is larger than 64 KiB");
            if (value.ends_with('\n')) value.pop_back();
            if (value.ends_with('\r')) value.pop_back();
            return value;
        }

        [[nodiscard]] std::string describe() const override {
            return "a file in secrets.directory (" + directory_.string() + ")";
        }

    private:
        std::filesystem::path directory_;
        std::vector<std::filesystem::path> protected_;
    };

    /// Environment variables: `<prefix><NAME>` with the name upper-cased and
    /// '.' and '-' turned into '_' (db-password -> <prefix>DB_PASSWORD).
    /// Never a configuration variable (ORCHA_*), whatever the prefix.
    class EnvSecretProvider final : public ISecretProvider {
    public:
        explicit EnvSecretProvider(std::string prefix) : prefix_(std::move(prefix)) {}

        [[nodiscard]] static std::string variable_for(std::string_view prefix, std::string_view name) {
            std::string var(prefix);
            for (char c : name) {
                var += (c == '.' || c == '-') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            }
            return var;
        }

        [[nodiscard]] std::optional<std::string> get(std::string_view name) const override {
            if (!valid_secret_name(name)) return std::nullopt;
            const auto var = variable_for(prefix_, name);
            if (var.starts_with(kConfigEnvPrefix)) return std::nullopt;
            const char* value = std::getenv(var.c_str());
            if (!value) return std::nullopt;
            if (std::string_view(value).size() > kMaxSecretBytes) {
                throw SecretReadError("its environment variable is larger than 64 KiB");
            }
            return std::string(value);
        }

        [[nodiscard]] std::string describe() const override {
            return "an environment variable " + prefix_ + "<NAME> (secrets.env_prefix)";
        }

    private:
        std::string prefix_;
    };

    /// The first provider that has the secret wins.
    class ChainSecretProvider final : public ISecretProvider {
    public:
        explicit ChainSecretProvider(std::vector<std::shared_ptr<const ISecretProvider>> providers)
            : providers_(std::move(providers)) {}

        [[nodiscard]] std::optional<std::string> get(std::string_view name) const override {
            for (const auto& p : providers_) {
                if (auto v = p->get(name)) return v;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::string describe() const override {
            std::string out;
            for (const auto& p : providers_) out += (out.empty() ? "" : " or ") + p->describe();
            return out.empty() ? "no provider (set secrets.directory or secrets.env_prefix)" : out;
        }

        [[nodiscard]] bool empty() const { return providers_.empty(); }

    private:
        std::vector<std::shared_ptr<const ISecretProvider>> providers_;
    };

    /// Another provider without the names the server keeps for itself (AI
    /// provider keys): a workflow that lists one fails instead of reading it.
    /// Names are compared as EnvSecretProvider maps them, so another spelling
    /// of the same variable (or file, where case does not count) is refused too.
    class ReservedSecretProvider final : public ISecretProvider {
    public:
        ReservedSecretProvider(std::shared_ptr<const ISecretProvider> inner, const std::vector<std::string>& reserved)
            : inner_(std::move(inner)) {
            for (const auto& name : reserved) reserved_.push_back(EnvSecretProvider::variable_for("", name));
        }

        [[nodiscard]] std::optional<std::string> get(std::string_view name) const override {
            if (is_reserved(name)) {
                throw SecretReadError("it is an API key of an AI provider (ai.providers), which workflows may not read");
            }
            return inner_->get(name);
        }

        [[nodiscard]] bool is_reserved(std::string_view name) const {
            return std::find(reserved_.begin(), reserved_.end(), EnvSecretProvider::variable_for("", name)) !=
                   reserved_.end();
        }

        [[nodiscard]] std::string describe() const override { return inner_->describe(); }

    private:
        std::shared_ptr<const ISecretProvider> inner_;
        std::vector<std::string> reserved_;
    };

} // namespace Orcha::Core
