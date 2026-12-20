#pragma once
#include <chrono>
#include <optional>
#include <string>
#include <utility>
namespace lollypop {
// [NEW] Remote subsystem error model (spec Section 4.2).
enum class RemoteErrorCode {
    None, Offline, AuthRequired, AuthExpired, Forbidden, NotFound,
    RateLimited, RangeUnsupported, InvalidResponse, CorruptMedia,
    UrlExpired, Cancelled, RepositoryUnavailable, InvalidCatalogue,
    DiskFull, Internal
};
const char* remote_error_code_name(RemoteErrorCode c);
struct RemoteError {
    RemoteErrorCode code = RemoteErrorCode::None;
    std::string message;
    int http_status = 0;
    std::chrono::seconds retry_after{0};
    static RemoteError make(RemoteErrorCode c, std::string msg, int http = 0,
                            std::chrono::seconds retry = std::chrono::seconds{0}) {
        return RemoteError{c, std::move(msg), http, retry};
    }
};
template <class T>
struct Result {
    std::optional<T> value;
    RemoteError error;
    explicit operator bool() const { return value.has_value(); }
    static Result ok(T v) { Result r; r.value = std::move(v); return r; }
    static Result fail(RemoteError e) { Result r; r.error = std::move(e); return r; }
    static Result fail(RemoteErrorCode c, std::string msg, int http = 0) {
        return fail(RemoteError::make(c, std::move(msg), http));
    }
};
}  // namespace lollypop
