#include "remote/remote_authentication.hpp"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#ifdef HAVE_LIBSECRET
#include <libsecret/secret.h>
#endif
namespace lollypop {
const char* credential_backend_name(CredentialBackend b) {
    switch (b) {
        case CredentialBackend::None: return "none";
        case CredentialBackend::Keyring: return "keyring";
        case CredentialBackend::FileFallback: return "file";
    }
    return "unknown";
}
bool RemoteAuthenticationManager::initialize(const std::string& config_dir) {
    config_dir_ = config_dir;
    token_file_ = config_dir.empty() ? std::string{}
                                      : (std::filesystem::path(config_dir) / "remote-token").string();
    backend_ = CredentialBackend::None;
    if (keyring_available()) {
        backend_ = CredentialBackend::Keyring;
    }
    return true;
}
void RemoteAuthenticationManager::shutdown() {}
bool RemoteAuthenticationManager::keyring_available() const {
#ifdef HAVE_LIBSECRET
    SecretService* svc = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, nullptr);
    return svc != nullptr;
#else
    return false;
#endif
}
Result<bool> RemoteAuthenticationManager::set_token(const std::string& token, bool user_consent) {
    if (token.empty()) return Result<bool>::fail(RemoteErrorCode::AuthRequired, "empty token");
    if (backend_ == CredentialBackend::FileFallback && !user_consent) {
        return Result<bool>::fail(RemoteErrorCode::AuthRequired,
                                  "file token storage requires explicit consent");
    }
    bool ok = false;
    if (backend_ == CredentialBackend::Keyring) ok = keyring_store(token);
    else if (backend_ == CredentialBackend::FileFallback) ok = file_store(token);
    else return Result<bool>::fail(RemoteErrorCode::Internal, "no credential backend selected");
    if (!ok) return Result<bool>::fail(RemoteErrorCode::Internal, "credential store failed");
    return Result<bool>::ok(true);
}
std::optional<std::string> RemoteAuthenticationManager::get_token() const {
    if (!memory_token_.empty()) return memory_token_;
    if (backend_ == CredentialBackend::Keyring) return const_cast<RemoteAuthenticationManager*>(this)->keyring_load();
    if (backend_ == CredentialBackend::FileFallback)
        return const_cast<RemoteAuthenticationManager*>(this)->file_load();
    return std::nullopt;
}
bool RemoteAuthenticationManager::has_token() const {
    return const_cast<RemoteAuthenticationManager*>(this)->get_token().has_value();
}
bool RemoteAuthenticationManager::clear_token() {
    bool ok = true;
    if (backend_ == CredentialBackend::Keyring) ok = keyring_clear();
    else if (backend_ == CredentialBackend::FileFallback) ok = file_clear();
    return ok;
}
Result<bool> RemoteAuthenticationManager::set_keypair(const std::string& access_key_id,
                                                      const std::string& secret_access_key,
                                                      bool user_consent) {
    if (access_key_id.empty() || secret_access_key.empty() ||
        access_key_id.find('\n') != std::string::npos)
        return Result<bool>::fail(RemoteErrorCode::AuthRequired, "incomplete keypair");
    return set_token(access_key_id + "\n" + secret_access_key, user_consent);
}
std::optional<std::string> RemoteAuthenticationManager::get_access_key_id() const {
    auto token = get_token();
    if (!token) return std::nullopt;
    auto nl = token->find('\n');
    if (nl == std::string::npos || nl == 0) return std::nullopt;
    return token->substr(0, nl);
}
std::optional<std::string> RemoteAuthenticationManager::get_secret_access_key() const {
    auto token = get_token();
    if (!token) return std::nullopt;
    auto nl = token->find('\n');
    if (nl == std::string::npos || nl + 1 >= token->size()) return std::nullopt;
    return token->substr(nl + 1);
}
bool RemoteAuthenticationManager::has_keypair() const {
    return get_access_key_id().has_value() && get_secret_access_key().has_value();
}
bool RemoteAuthenticationManager::migrate_file_to_keyring() {
    auto token = file_load();
    if (!token) return false;
    if (!keyring_available()) return false;
    if (!keyring_store(*token)) return false;
    file_clear();
    backend_ = CredentialBackend::Keyring;
    return true;
}
#ifdef HAVE_LIBSECRET
namespace {
const SecretSchema* token_schema() {
    static const SecretSchema schema = {
        "org.lollypop.RemoteToken", SECRET_SCHEMA_DONT_MATCH_NAME,
        {{"service", SECRET_SCHEMA_ATTRIBUTE_STRING},
         {"kind", SECRET_SCHEMA_ATTRIBUTE_STRING},
         {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}}};
    return &schema;
}
}
bool RemoteAuthenticationManager::keyring_store(const std::string& token) {
    GError* error = nullptr;
    gboolean ok = secret_password_store_sync(token_schema(), SECRET_COLLECTION_DEFAULT,
        "Lollypop remote library (read-only)", token.c_str(), nullptr, &error,
        "service", "lollypop-cpp", "kind", "remote-read-token", nullptr);
    if (error) g_error_free(error);
    return ok != FALSE;
}
std::optional<std::string> RemoteAuthenticationManager::keyring_load() const {
    GError* error = nullptr;
    gchar* pw = secret_password_lookup_sync(token_schema(), nullptr, &error,
        "service", "lollypop-cpp", "kind", "remote-read-token", nullptr);
    if (error) g_error_free(error);
    if (!pw) return std::nullopt;
    std::string out(pw);
    secret_password_free(pw);
    return out.empty() ? std::nullopt : std::optional<std::string>(out);
}
bool RemoteAuthenticationManager::keyring_clear() {
    GError* error = nullptr;
    gboolean ok = secret_password_clear_sync(token_schema(), nullptr, &error,
        "service", "lollypop-cpp", "kind", "remote-read-token", nullptr);
    if (error) g_error_free(error);
    return ok != FALSE;
}
#else
bool RemoteAuthenticationManager::keyring_store(const std::string&) { return false; }
std::optional<std::string> RemoteAuthenticationManager::keyring_load() const { return std::nullopt; }
bool RemoteAuthenticationManager::keyring_clear() { return false; }
#endif
bool RemoteAuthenticationManager::file_store(const std::string& token) {
    if (config_dir_.empty() || token_file_.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(config_dir_, ec);
    ::chmod(config_dir_.c_str(), 0700);
    int fd = ::open(token_file_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    ::fchmod(fd, 0600);
    const char* p = token.c_str();
    size_t left = token.size();
    while (left > 0) {
        ssize_t n = ::write(fd, p, left);
        if (n <= 0) { ::close(fd); return false; }
        p += n; left -= static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);
    return true;
}
std::optional<std::string> RemoteAuthenticationManager::file_load() const {
    if (token_file_.empty()) return std::nullopt;
    struct stat st {};
    if (::lstat(token_file_.c_str(), &st) != 0) return std::nullopt;
    if (!S_ISREG(st.st_mode)) return std::nullopt;
    if ((st.st_mode & 0077) != 0) return std::nullopt;  // refuse group/other access
    int fd = ::open(token_file_.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    std::string out;
    char buf[1024];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(n));
    ::close(fd);
    // Trim trailing newline/whitespace from manual edits.
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '\t'))
        out.pop_back();
    if (out.empty()) return std::nullopt;
    return out;
}
bool RemoteAuthenticationManager::file_clear() {
    if (token_file_.empty()) return false;
    return ::unlink(token_file_.c_str()) == 0;
}
}  // namespace lollypop
