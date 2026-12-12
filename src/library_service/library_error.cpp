#include "library_service/library_error.hpp"

namespace motrack::library_service
{

std::string_view errorCodeName(ErrorCode code) noexcept
{
    switch (code)
    {
    case ErrorCode::Offline:
        return "offline";
    case ErrorCode::Refused:
        return "refused";
    case ErrorCode::Dns:
        return "dns";
    case ErrorCode::Connection:
        return "connection";
    case ErrorCode::Tls:
        return "tls";
    case ErrorCode::HttpStatus:
        return "http-status";
    case ErrorCode::Proxy:
        return "proxy";
    case ErrorCode::Authentication:
        return "authentication";
    case ErrorCode::Timeout:
        return "timeout";
    case ErrorCode::TooLarge:
        return "too-large";
    case ErrorCode::NotEnoughSpace:
        return "not-enough-space";
    case ErrorCode::UnexpectedContent:
        return "unexpected-content";
    case ErrorCode::MalformedDocument:
        return "malformed-document";
    case ErrorCode::Cancelled:
        return "cancelled";
    case ErrorCode::Protocol:
        return "protocol";
    }
    return "unknown";
}

} // namespace motrack::library_service
