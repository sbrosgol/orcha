//
// FieldCipher.hpp - Encryption at rest for run fields that may hold secrets
// (a run's arguments and outputs).
//
// AES-256-GCM with a fresh 96-bit nonce per value; the key is derived from the
// server's secret (`<jobs.db_path>.key`, shared with step idempotency keys)
// with its own label, and a context (the run id and the field) is
// authenticated with each value, so a sealed value cannot be moved to another
// run's row or field. Losing the secret makes
// stored values unreadable (they then read as null), nothing else.
//
// Sealed text: "enc:v1:" + base64(nonce || ciphertext || tag).
//

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace Orcha::Jobs {

    class FieldCipher {
    public:
        /// Derives the key from @p secret (any length; empty is allowed but
        /// then every store with an empty secret shares a key).
        explicit FieldCipher(std::string_view secret);
        ~FieldCipher();
        FieldCipher(const FieldCipher&) = default;
        FieldCipher& operator=(const FieldCipher&) = default;

        /// HMAC of a fixed label under the key: stored once, it tells whether
        /// the secret in use is the one stored values were sealed with.
        [[nodiscard]] std::string key_check() const;

        /// @p plaintext sealed for the row @p context (the run id).
        /// @throws std::runtime_error if encryption fails (never silently stores plain text).
        [[nodiscard]] std::string seal(std::string_view plaintext, std::string_view context) const;

        /// The plaintext, or nullopt if @p sealed is not sealed text, was
        /// sealed under another key or for another context, or was altered.
        [[nodiscard]] std::optional<std::string> open(std::string_view sealed, std::string_view context) const;

        static constexpr std::string_view kPrefix = "enc:v1:";

    private:
        std::array<unsigned char, 32> key_{};
    };

} // namespace Orcha::Jobs
