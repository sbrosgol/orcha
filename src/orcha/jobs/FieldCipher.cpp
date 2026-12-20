//
// FieldCipher.cpp - see FieldCipher.hpp.
//

#include "FieldCipher.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <openssl/crypto.h>
#include <stdexcept>
#include <vector>

namespace Orcha::Jobs {

    namespace {
        constexpr int kNonceBytes = 12;
        constexpr int kTagBytes = 16;
        constexpr std::string_view kKeyLabel = "orcha run fields v1";
        constexpr std::string_view kCheckLabel = "orcha run fields key check v1";
        /// Larger values would overflow OpenSSL's int lengths.
        constexpr std::size_t kMaxBytes = static_cast<std::size_t>(std::numeric_limits<int>::max() / 2);

        using CipherCtx = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

        std::string base64(const unsigned char* data, std::size_t size) {
            std::string out(4 * ((size + 2) / 3), '\0');
            const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(size));
            out.resize(static_cast<std::size_t>(n));
            return out;
        }

        std::optional<std::vector<unsigned char>> unbase64(std::string_view text) {
            if (text.empty() || text.size() % 4 != 0) return std::nullopt;
            std::vector<unsigned char> out(3 * text.size() / 4);
            const int n = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(text.data()),
                                          static_cast<int>(text.size()));
            if (n < 0) return std::nullopt;
            std::size_t size = static_cast<std::size_t>(n);
            // EVP_DecodeBlock counts padding as zero bytes.
            const std::size_t pad = text.ends_with("==") ? 2 : text.ends_with('=') ? 1 : 0;
            if (size < pad) return std::nullopt;
            size -= pad;
            out.resize(size);
            return out;
        }
    } // namespace

    FieldCipher::FieldCipher(std::string_view secret) {
        unsigned int len = 0;
        if (!HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
                  reinterpret_cast<const unsigned char*>(kKeyLabel.data()), kKeyLabel.size(),
                  key_.data(), &len) || len != key_.size()) {
            throw std::runtime_error("FieldCipher: key derivation failed");
        }
    }

    FieldCipher::~FieldCipher() { OPENSSL_cleanse(key_.data(), key_.size()); }

    std::string FieldCipher::key_check() const {
        std::array<unsigned char, 32> mac{};
        unsigned int len = 0;
        if (!HMAC(EVP_sha256(), key_.data(), static_cast<int>(key_.size()),
                  reinterpret_cast<const unsigned char*>(kCheckLabel.data()), kCheckLabel.size(), mac.data(), &len)) {
            throw std::runtime_error("FieldCipher: key check failed");
        }
        return base64(mac.data(), len);
    }

    std::string FieldCipher::seal(std::string_view plaintext, std::string_view context) const {
        if (plaintext.size() > kMaxBytes || context.size() > kMaxBytes) {
            throw std::runtime_error("FieldCipher: value too large");
        }
        std::vector<unsigned char> buf(kNonceBytes + plaintext.size() + kTagBytes);
        if (RAND_bytes(buf.data(), kNonceBytes) != 1) {
            throw std::runtime_error("FieldCipher: no random nonce");
        }
        CipherCtx ctx(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
        int len = 0;
        if (!ctx ||
            EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kNonceBytes, nullptr) != 1 ||
            EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key_.data(), buf.data()) != 1 ||
            EVP_EncryptUpdate(ctx.get(), nullptr, &len, reinterpret_cast<const unsigned char*>(context.data()),
                              static_cast<int>(context.size())) != 1 ||
            EVP_EncryptUpdate(ctx.get(), buf.data() + kNonceBytes, &len,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1 ||
            EVP_EncryptFinal_ex(ctx.get(), buf.data() + kNonceBytes + len, &len) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kTagBytes,
                                buf.data() + kNonceBytes + plaintext.size()) != 1) {
            throw std::runtime_error("FieldCipher: encryption failed");
        }
        return std::string(kPrefix) + base64(buf.data(), buf.size());
    }

    std::optional<std::string> FieldCipher::open(std::string_view sealed, std::string_view context) const {
        if (!sealed.starts_with(kPrefix) || sealed.size() > kMaxBytes || context.size() > kMaxBytes) return std::nullopt;
        const auto raw = unbase64(sealed.substr(kPrefix.size()));
        if (!raw || raw->size() < static_cast<std::size_t>(kNonceBytes + kTagBytes)) return std::nullopt;
        const std::size_t text_size = raw->size() - kNonceBytes - kTagBytes;
        std::string out(text_size, '\0');
        std::array<unsigned char, kTagBytes> tag{};
        std::copy(raw->end() - kTagBytes, raw->end(), tag.begin());
        CipherCtx ctx(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
        int len = 0;
        if (!ctx ||
            EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kNonceBytes, nullptr) != 1 ||
            EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key_.data(), raw->data()) != 1 ||
            EVP_DecryptUpdate(ctx.get(), nullptr, &len, reinterpret_cast<const unsigned char*>(context.data()),
                              static_cast<int>(context.size())) != 1 ||
            EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(out.data()), &len,
                              raw->data() + kNonceBytes, static_cast<int>(text_size)) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1) {
            return std::nullopt;
        }
        int final_len = 0;
        if (EVP_DecryptFinal_ex(ctx.get(), reinterpret_cast<unsigned char*>(out.data()) + len, &final_len) != 1) {
            return std::nullopt;   // wrong key, wrong run, or altered
        }
        return out;
    }

} // namespace Orcha::Jobs
