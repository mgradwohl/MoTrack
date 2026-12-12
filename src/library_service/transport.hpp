#pragma once

#include "library/access_policy.hpp"
#include "library_service/library_error.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

/// How the Library Browser makes requests (slice I6.5a of docs/library-browser.md, §3 "Networking through Qt
/// Network" and §4). `Transport` is the interface: one request for one checked http(s) target, answered with a head,
/// body bytes and one result. `QtTransport` implements it with Qt Network; `Fetcher` wraps any transport and adds what
/// does not depend on Qt: redirects decided by the access policy, the status, the size bound and the length check.
/// Tests use a scripted transport (tests/fake_transport.hpp), so nothing but the adapter's own tests needs a network.
namespace motrack::library_service
{

/// A transfer's number, unique among those of one transport.
using TransferId = std::uint64_t;

/// What a request is for, which decides its `Accept-Encoding` and how its length is checked.
enum class BodyUse : std::uint8_t
{
    /// A collection, library, ComPADRE response, page or image: Qt's content codings are accepted and decoded, and
    /// the bound applies to the decoded bytes.
    Document,
    /// A file to keep: `Accept-Encoding: identity`, so `Content-Length` is the file's length. A coded answer is an error.
    Download,
};

struct TransportRequest
{
    /// A web target the policy allowed. `location()` is fetched, never `text()`.
    library::CheckedTarget target;
    BodyUse use = BodyUse::Document;
    /// The most body bytes accepted (decoded for a document). More, or a `Content-Length` above it, is `TooLarge`.
    std::uint64_t maxBytes = 0;
    /// The consents in effect when the request started; `Fetcher` decides its redirects with them, and the transport
    /// the addresses a name resolves to.
    library::Consents consents{};
    /// The origin of the content that named the target, which judges the addresses its name resolves to (I6.5b).
    /// None is the strictest origin, `Origin::unrecordedRemoteDocument()`. `Fetcher` sets it for each redirect.
    std::optional<library::Origin> origin{};
};

/// The status line and the headers MoTrack reads.
struct ResponseHead
{
    int status = 0;
    /// The declared length, if any. For a document with a content coding it is the coded length and not checked.
    std::optional<std::uint64_t> contentLength{};
    /// `Content-Encoding`, lower case, when it names a coding other than `identity`; otherwise empty.
    std::string contentEncoding{};
    std::string contentType{};
    std::string contentDisposition{};
    /// A redirect's `Location` resolved against the request's URL (RFC 3986). The adapter delivers it only for an
    /// http(s) URL; anything else ends the transfer with `RedirectNotWeb`.
    std::string location{};
    /// The class of the address the response came from: of the address MoTrack connected to when it resolved the
    /// name itself, otherwise (an address, or a request through a proxy) of the host's spelling.
    library::AddressClass peerClass = library::AddressClass::Public;
    /// The target that answered: after `Fetcher` followed redirects, the last one.
    std::optional<library::CheckedTarget> finalTarget{};
};

/// Receives one transfer's events, on the transport's thread and never inside `start`: at most one `head`, then body
/// bytes, then exactly one `finished`.
class TransferReceiver
{
  public:
    TransferReceiver() = default;
    TransferReceiver(const TransferReceiver&) = delete;
    TransferReceiver& operator=(const TransferReceiver&) = delete;
    TransferReceiver(TransferReceiver&&) = delete;
    TransferReceiver& operator=(TransferReceiver&&) = delete;
    virtual ~TransferReceiver() = default;

    virtual void head(const ResponseHead& head) = 0;
    virtual void body(std::string_view bytes) = 0;
    /// The end: no error on success.
    virtual void finished(const std::optional<LibraryError>& error) = 0;
};

class Transport
{
  public:
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;
    virtual ~Transport() = default;

    /// Starts a transfer. Callable from any thread, also from a receiver's callback.
    virtual TransferId start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver) = 0;
    /// Ends a transfer with `Cancelled`, unless it has already finished. Callable from any thread.
    virtual void abort(TransferId id) = 0;
    /// Work offline: while on, a new transfer finishes with `Offline`, and turning it on ends every running transfer
    /// with `Offline`.
    virtual void setOffline(bool offline) = 0;
};

/// Wraps a transport with what does not depend on it:
///
/// - **Redirects.** A 301, 302, 303, 307 or 308 with a `Location` is decided by `library::decideAccess` as content of
///   the redirecting URL, with the request's purpose and consents, and followed when allowed, at most
///   `library::limits::MAX_REDIRECTS` times; the receiver sees only the last response. A refused redirect ends the
///   transfer with `Refused` and the rule.
/// - **Status.** Any other status that is not 2xx ends it: 401 with `Authentication`, 407 with `Proxy`, the others
///   with `HttpStatus`.
/// - **Size.** A declared length or a body above `maxBytes` ends it with `TooLarge`; no more than `maxBytes` bytes
///   are delivered.
/// - **Length and coding.** A download with a content coding is `UnexpectedContent`, and so is a body whose length
///   differs from an uncoded `Content-Length`.
class Fetcher final : public Transport
{
  public:
    /// `inner` must outlive the fetcher.
    explicit Fetcher(Transport& inner);
    ~Fetcher() override;
    Fetcher(const Fetcher&) = delete;
    Fetcher& operator=(const Fetcher&) = delete;
    Fetcher(Fetcher&&) = delete;
    Fetcher& operator=(Fetcher&&) = delete;

    TransferId start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver) override;
    void abort(TransferId id) override;
    void setOffline(bool offline) override;

  private:
    struct Core;

    /// Shared with the receivers of the inner transfers, which may outlive the fetcher.
    std::shared_ptr<Core> m_Core;
};

} // namespace motrack::library_service
