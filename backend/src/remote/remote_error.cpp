#include "remote/remote_error.hpp"
namespace lollypop {
const char* remote_error_code_name(RemoteErrorCode c) {
    switch (c) {
        case RemoteErrorCode::None: return "none";
        case RemoteErrorCode::Offline: return "offline";
        case RemoteErrorCode::AuthRequired: return "auth_required";
        case RemoteErrorCode::AuthExpired: return "auth_expired";
        case RemoteErrorCode::Forbidden: return "forbidden";
        case RemoteErrorCode::NotFound: return "not_found";
        case RemoteErrorCode::RateLimited: return "rate_limited";
        case RemoteErrorCode::RangeUnsupported: return "range_unsupported";
        case RemoteErrorCode::InvalidResponse: return "invalid_response";
        case RemoteErrorCode::CorruptMedia: return "corrupt_media";
        case RemoteErrorCode::UrlExpired: return "url_expired";
        case RemoteErrorCode::Cancelled: return "cancelled";
        case RemoteErrorCode::RepositoryUnavailable: return "repository_unavailable";
        case RemoteErrorCode::InvalidCatalogue: return "invalid_catalogue";
        case RemoteErrorCode::DiskFull: return "disk_full";
        case RemoteErrorCode::Internal: return "internal";
    }
    return "unknown";
}
}  // namespace lollypop
