#pragma once
#include <optional>
#include <string>
#include "remote/remote_error.hpp"
namespace lollypop {
// [NEW] Credential storage (spec 9.1). The application holds a read-only
// token only. Keyring is preferred; the 0600 file fallback requires explicit
// user consent and is never adopted silently.
enum class CredentialBackend { None, Keyring, FileFallback };
const char* credential_backend_name(CredentialBackend b);
class RemoteAuthenticationManager {
public:
    bool initialize(const std::string& config_dir);
    void shutdown();
    CredentialBackend backend() const { return backend_; }
    void set_backend(CredentialBackend b) { backend_ = b; }
    bool keyring_available() const;
    // consent is required when backend == FileFallback.
    Result<bool> set_token(const std::string& token, bool user_consent);
    std::optional<std::string> get_token() const;
    // In-memory only credential (environment / aws credentials file).
    // Never persisted; checked before keyring/file storage.
    void set_memory_token(std::string token) { memory_token_ = std::move(token); }
    bool has_token() const;
    bool clear_token();
    // Copy a file-stored token into the keyring, then unlink the file.
    bool migrate_file_to_keyring();
    // S3 keypair credentials (HF Buckets). Stored in the same backend as
    // the token above, payload "<access_key_id>\n<secret_access_key>".
    // Backend kinds are mutually exclusive: dataset clients use get_token,
    // bucket clients use these accessors.
    Result<bool> set_keypair(const std::string& access_key_id,
                             const std::string& secret_access_key, bool user_consent);
    std::optional<std::string> get_access_key_id() const;
    std::optional<std::string> get_secret_access_key() const;
    bool has_keypair() const;
    bool file_fallback_in_use() const { return backend_ == CredentialBackend::FileFallback; }
    std::string token_file_path() const { return token_file_; }
private:
    std::string config_dir_;
    std::string token_file_;
    CredentialBackend backend_ = CredentialBackend::None;
    std::string memory_token_;
    bool keyring_store(const std::string& token);
    std::optional<std::string> keyring_load() const;
    bool keyring_clear();
    bool file_store(const std::string& token);
    std::optional<std::string> file_load() const;
    bool file_clear();
};
}  // namespace lollypop
