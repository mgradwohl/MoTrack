#pragma once

#include "library/access_policy.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

/// The errors of the Library Browser's services (§6 "Errors" of docs/library-browser.md): values with a code and
/// its parameters, which the interface translates. Nothing here is shown to the user as it is.
namespace motrack::library_service
{

enum class ErrorCode : std::uint8_t
{
    Offline,    ///< Work offline is on: no request leaves the process.
    Refused,    ///< The access policy refused the target or a redirect; `refusal` says which rule.
    Dns,        ///< The host name could not be resolved.
    Connection, ///< The connection failed, was refused or was closed early.
    Tls,        ///< The TLS handshake or certificate check failed; `host` and `detail` name it.
    HttpStatus, ///< The server answered with a status that is not success; `httpStatus` holds it.
    Proxy,      ///< The proxy failed, refused, or asked for credentials, which MoTrack never gives.
    /// The server asked for credentials (401, NTLM, Negotiate, Basic), which MoTrack never gives.
    Authentication,
    Timeout,  ///< No connection within the connect time, or no byte within the idle time.
    TooLarge, ///< The response is, or says it is, larger than the request's bound.
    NotEnoughSpace,
    /// The response is not what was asked for: a content coding on a download, or a body shorter or longer than its
    /// `Content-Length`.
    UnexpectedContent,
    MalformedDocument,
    Cancelled,
    /// The server's answer could not be read as HTTP, or a redirect had no usable `Location`.
    Protocol,
};

struct LibraryError
{
    ErrorCode code = ErrorCode::Connection;
    /// `Refused` only: the rule that refused.
    std::optional<library::RefusalReason> refusal{};
    /// `Refused` only: the user's consent for `host` that would allow the request (a local document's name that
    /// resolved to a private address).
    std::optional<library::ConsentKind> consent{};
    /// `HttpStatus` only.
    int httpStatus = 0;
    /// The ASCII host the request was for, when there is one. Never with user information.
    std::string host{};
    /// A diagnostic for the log, in English and not translated: for example the TLS errors Qt reported. It holds no
    /// query string, local path or user information.
    std::string detail{};

    friend bool operator==(const LibraryError&, const LibraryError&) = default;
};

/// The code's name, for logs and test messages.
[[nodiscard]] std::string_view errorCodeName(ErrorCode code) noexcept;

} // namespace motrack::library_service
