//
// IdempotencyKey.hpp - The opaque key a step's command may pass on to other
// systems (ExecutionControl::idempotency_key()).
//
// "orcha-" + 32 base32 characters of HMAC-SHA256(secret, run id, step path,
// command, purpose). Stable for one step of one run across its attempts (and
// across restarts, with the same secret); different for its rollback; reveals
// nothing about the run to the system it is sent to.
//

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Orcha::Utils { class ILogger; }

namespace Orcha::Workflow {

    /// 32 random bytes (hex-encoded), e.g. a secret for a run that is not stored.
    [[nodiscard]] std::string random_idempotency_secret();

    /**
     * @brief The server's secret from @p path, created (0600, 32 random bytes,
     *        hex) if it does not exist. On any error a random secret for this
     *        process is returned and @p logger warned: keys then change on
     *        restart, which only matters for steps resumed later.
     */
    [[nodiscard]] std::string load_or_create_idempotency_secret(const std::filesystem::path& path,
                                                                const std::shared_ptr<Utils::ILogger>& logger);

    /// The secret in @p path if it holds a valid one; never creates the file
    /// (for the CLI, which shares the server's database).
    [[nodiscard]] std::optional<std::string> read_idempotency_secret(const std::filesystem::path& path);

    /**
     * @param step_path The step's position ("3" for the third step; nested
     *                  activities will append their path).
     * @param purpose   "execute" or "rollback".
     */
    [[nodiscard]] std::string idempotency_key(std::string_view secret, std::string_view run_id,
                                              std::string_view step_path, std::string_view command,
                                              std::string_view purpose);

} // namespace Orcha::Workflow
