#pragma once

#include "library/access_policy.hpp"
#include "library_service/transport.hpp"

#include <QHostAddress>
#include <QList>
#include <QNetworkProxy>
#include <QSslCertificate>
#include <QUrl>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

/// The Qt Network implementation of `Transport` (slices I6.5a and I6.5b of docs/library-browser.md, §4). It resolves a
/// host name itself, judges every address with `library::decideResolvedAddress`, and connects to a checked address
/// with the name kept for `Host` and certificate verification, unless a proxy resolves the name. It refuses by itself
/// every URL and every `Location` that is not http(s), before a request exists, so a mistake in a policy call cannot
/// become a file read; it sets every header that would say something about the user; it stores and sends no cookie,
/// answers no authentication challenge, continues past no certificate error, and follows no redirect itself.
namespace motrack::library_service
{

struct QtTransportOptions
{
    /// The longest wait until the request is sent: the name lookup, the TLS handshake and every address tried.
    std::chrono::milliseconds connectTimeout{15'000};
    /// The longest wait for the next byte once the request is sent.
    std::chrono::milliseconds idleTimeout{30'000};
    /// `User-Agent`: "MoTrack/<version>" when empty.
    std::string userAgent;
    /// Tests only: this proxy (`QNetworkProxy::NoProxy` for none) instead of the system's configuration.
    std::optional<QNetworkProxy> proxy;
    /// Tests only: certificates trusted in addition to the platform's store.
    QList<QSslCertificate> extraCertificates;
    /// Tests only: answers a name lookup instead of the system's resolver, with the addresses in the order to try.
    std::function<QList<QHostAddress>(const QString& name)> resolve;
};

/// The URL to request for `target`, or none when MoTrack must not request it. It is `target.location()` read by
/// `QUrl` in strict mode, and it is given only when that is an http(s) URL without user information whose scheme,
/// host and port are the target's, and whose path and query are the target's after `QUrl`'s two known changes: the
/// escape of an unreserved character decoded, and the digits of every other escape in upper case (§4, "Paths and
/// queries in I6.5a").
[[nodiscard]] std::optional<QUrl> requestUrl(const library::CheckedTarget& target);

/// The user agent MoTrack sends: "MoTrack/<version>".
[[nodiscard]] std::string defaultUserAgent();

class QtTransport final : public Transport
{
  public:
    /// Starts the transport's I/O thread. Every request and every receiver call runs on it.
    explicit QtTransport(QtTransportOptions options = {});
    /// Ends every running transfer with `Cancelled`, waits for its receiver call, and stops the thread. Do not
    /// destroy a transport from one of its own receiver calls.
    ~QtTransport() override;
    QtTransport(const QtTransport&) = delete;
    QtTransport& operator=(const QtTransport&) = delete;
    QtTransport(QtTransport&&) = delete;
    QtTransport& operator=(QtTransport&&) = delete;

    TransferId start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver) override;
    void abort(TransferId id) override;
    void setOffline(bool offline) override;

  private:
    class Worker;
    struct Thread;

    std::unique_ptr<Thread> m_Thread;
};

} // namespace motrack::library_service
