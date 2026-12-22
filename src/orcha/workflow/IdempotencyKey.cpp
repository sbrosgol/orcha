//
// IdempotencyKey.cpp - see IdempotencyKey.hpp.
//

#include "IdempotencyKey.hpp"
#include "../utils/ILogger.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace Orcha::Workflow {

    namespace {
        std::string to_hex(const unsigned char* data, std::size_t size) {
            static constexpr char kDigits[] = "0123456789abcdef";
            std::string out;
            out.reserve(size * 2);
            for (std::size_t i = 0; i < size; ++i) {
                out += kDigits[data[i] >> 4];
                out += kDigits[data[i] & 0xF];
            }
            return out;
        }

        bool plausible_secret(const std::string& s) {
            if (s.size() < 32) return false;
            for (const char c : s) {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            }
            return true;
        }
    } // namespace

    std::string random_idempotency_secret() {
        std::array<unsigned char, 32> bytes{};
        if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
            std::random_device rd;   // OpenSSL's generator failed: still unpredictable enough
            for (auto& b : bytes) b = static_cast<unsigned char>(rd());
        }
        return to_hex(bytes.data(), bytes.size());
    }

    std::optional<std::string> read_idempotency_secret(const std::filesystem::path& path) {
        std::ifstream in(path);
        if (!in) return std::nullopt;
        std::string s;
        std::getline(in, s);
        if (!plausible_secret(s)) return std::nullopt;
        return s;
    }

    std::string load_or_create_idempotency_secret(const std::filesystem::path& path,
                                                  const std::shared_ptr<Utils::ILogger>& logger) {
        const auto fallback = [&](const std::string& why) {
            if (logger) {
                logger->error("Server secret " + path.string() + ": " + why +
                              "; using one for this process only: idempotency keys change on restart, and "
                              "run inputs/outputs stored now cannot be read after a restart (nor those "
                              "stored under the previous secret)");
            }
            return random_idempotency_secret();
        };
        const auto read_existing = [&]() -> std::string {
            std::error_code ec;
            const auto perms = std::filesystem::status(path, ec).permissions();
            if (!ec && logger && (perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) !=
                                     std::filesystem::perms::none) {
                logger->warn("Idempotency key secret " + path.string() + " is readable by others; chmod 600 it");
            }
            std::ifstream in(path);
            std::string s;
            std::getline(in, s);
            return plausible_secret(s) ? s : fallback("not a valid secret (64 hex digits expected)");
        };
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) return read_existing();

        // Written in full to a temporary file, then link()ed into place: the
        // file appears complete or not at all, and of two processes starting
        // together exactly one creates it (the other reads it).
        const std::string secret = random_idempotency_secret();
        const auto tmp = path.string() + ".tmp." + std::to_string(::getpid());
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) {
            const int err = errno;
            return fallback(std::string("cannot create it (") + std::strerror(err) + ")");
        }
        const std::string line = secret + "\n";
        bool ok = true;
        for (std::size_t done = 0; ok && done < line.size();) {
            const ssize_t n = ::write(fd, line.data() + done, line.size() - done);
            if (n > 0) done += static_cast<std::size_t>(n);
            else if (n < 0 && errno == EINTR) continue;
            else ok = false;
        }
        ok = ok && ::fsync(fd) == 0;
        ::close(fd);
        if (!ok) {
            ::unlink(tmp.c_str());
            return fallback("cannot write it");
        }
        const int linked = ::link(tmp.c_str(), path.c_str());
        const int err = errno;
        ::unlink(tmp.c_str());
        if (linked != 0) {
            if (err == EEXIST) return read_existing();
            return fallback(std::string("cannot create it (") + std::strerror(err) + ")");
        }
        if (const int dir = ::open(path.parent_path().empty() ? "." : path.parent_path().c_str(),
                                   O_RDONLY | O_CLOEXEC); dir >= 0) {
            (void)::fsync(dir);
            ::close(dir);
        }
        if (logger) logger->info("Created idempotency key secret " + path.string() + " (keep it with the database)");
        return secret;
    }

    std::string idempotency_key(std::string_view secret, std::string_view run_id,
                                std::string_view step_path, std::string_view command,
                                std::string_view purpose) {
        // Length-prefixed fields: no two inputs encode alike.
        std::string message;
        for (const auto field : {run_id, step_path, command, purpose}) {
            message += std::to_string(field.size());
            message += ':';
            message.append(field.data(), field.size());
        }
        unsigned char mac[EVP_MAX_MD_SIZE];
        unsigned int mac_len = 0;
        if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
                  reinterpret_cast<const unsigned char*>(message.data()), message.size(), mac, &mac_len) ||
            mac_len < 20) {
            throw std::runtime_error("cannot compute the step's idempotency key (HMAC failed)");
        }
        // First 160 bits as 32 base32 characters (RFC 4648 alphabet, lower case).
        static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
        std::string key = "orcha-";
        for (int bit = 0; bit < 160; bit += 5) {
            const int byte = bit / 8, offset = bit % 8;
            unsigned value = static_cast<unsigned>(mac[byte]) << 8 | (byte + 1 < 20 ? mac[byte + 1] : 0u);
            key += kAlphabet[(value >> (11 - offset)) & 0x1F];
        }
        return key;
    }

} // namespace Orcha::Workflow
