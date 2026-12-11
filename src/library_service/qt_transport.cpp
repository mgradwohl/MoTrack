#include "library_service/qt_transport.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QHostInfo>
#include <QMetaEnum>
#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QSslError>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <future>
#include <map>
#include <utility>
#include <variant>
#include <vector>

#ifndef MOTRACK_VERSION
#error "MOTRACK_VERSION must name MoTrack's version."
#endif

namespace motrack::library_service
{
namespace
{

using library::AddressClass;
using library::CheckedTarget;
using library::RefusalReason;

/// A jar that keeps nothing: no cookie is stored, and none is sent.
class NoCookies final : public QNetworkCookieJar
{
  public:
    using QNetworkCookieJar::QNetworkCookieJar;
    [[nodiscard]] QList<QNetworkCookie> cookiesForUrl(const QUrl& /*url*/) const override
    {
        return {};
    }
    bool setCookiesFromUrl(const QList<QNetworkCookie>& /*cookieList*/, const QUrl& /*url*/) override
    {
        return false;
    }
    bool insertCookie(const QNetworkCookie& /*cookie*/) override
    {
        return false;
    }
};

/// The platform's proxy configuration, asked for each request, without changing Qt's process-wide setting.
/// A proxy that cannot sign in as the user. Qt's tunnel for https: through an HTTP proxy answers an NTLM or Negotiate
/// challenge itself, before any authentication signal, with the signed-in session's identity when the proxy has no user
/// (measured on Windows: tokens with the computer's and domain's names). With a user name, Qt signs in as that name
/// with an empty password instead, so the proxy learns nothing about the user.
QNetworkProxy withoutSignIn(QNetworkProxy proxy)
{
    if (proxy.type() != QNetworkProxy::NoProxy && proxy.type() != QNetworkProxy::DefaultProxy)
    {
        proxy.setUser(QStringLiteral("motrack"));
        proxy.setPassword({});
    }
    return proxy;
}

class SystemProxies final : public QNetworkProxyFactory
{
  public:
    QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery& query) override
    {
        auto proxies = systemProxyForQuery(query);
        for (auto& proxy : proxies)
        {
            proxy = withoutSignIn(proxy);
        }
        return proxies;
    }
};

bool isUnreserved(char c) noexcept
{
    // ASCII only: `std::isalnum` follows the C locale, and in macOS's UTF-8 locale it takes byte 0xE9 for a letter.
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '_' || c == '~';
}

int hexValue(char c) noexcept
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

/// `text` with QUrl's two known changes: an escaped unreserved character decoded, the digits of every other escape
/// in upper case.
std::string withQtEscapes(std::string_view text)
{
    constexpr std::string_view DIGITS = "0123456789ABCDEF";
    std::string result;
    result.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index)
    {
        if (text[index] == '%' && index + 2 < text.size())
        {
            const int high = hexValue(text[index + 1]);
            const int low = hexValue(text[index + 2]);
            if (high >= 0 && low >= 0)
            {
                const auto decoded = static_cast<char>((high * 16) + low);
                if (isUnreserved(decoded))
                {
                    result += decoded;
                }
                else
                {
                    result += '%';
                    result += DIGITS[static_cast<std::size_t>(high)];
                    result += DIGITS[static_cast<std::size_t>(low)];
                }
                index += 2;
                continue;
            }
        }
        result += text[index];
    }
    return result;
}

struct UrlParts
{
    std::string_view path{};
    std::optional<std::string_view> query{};
};

/// The path and query of an absolute http(s) URL as text, without its fragment.
UrlParts urlParts(std::string_view url)
{
    const auto schemeEnd = url.find("://");
    if (schemeEnd == std::string_view::npos)
    {
        return {};
    }
    auto rest = url.substr(schemeEnd + 3);
    rest = rest.substr(0, rest.find('#'));
    const auto authorityEnd = rest.find_first_of("/?");
    if (authorityEnd == std::string_view::npos)
    {
        return {};
    }
    rest.remove_prefix(authorityEnd);
    const auto queryStart = rest.find('?');
    if (queryStart == std::string_view::npos)
    {
        return UrlParts{.path = rest};
    }
    return UrlParts{.path = rest.substr(0, queryStart), .query = rest.substr(queryStart + 1)};
}

bool sameHost(const std::string& checked, const QUrl& url)
{
    if (checked.starts_with('[') && checked.ends_with(']'))
    {
        // IPv6: QUrl writes some addresses differently (::7f00:1 as ::127.0.0.1), so compare the addresses.
        QString address = QString::fromStdString(checked.substr(1, checked.size() - 2));
        address.replace(QStringLiteral("%25"), QStringLiteral("%"));
        const QHostAddress expected(address);
        const QHostAddress actual(url.host());
        return !expected.isNull() && expected == actual && expected.scopeId() == actual.scopeId();
    }
    return url.host(QUrl::FullyEncoded).toStdString() == checked;
}

std::string lowerTrimmed(const QByteArray& value)
{
    return value.trimmed().toLower().toStdString();
}

std::optional<std::uint64_t> declaredLength(const QByteArray& value)
{
    const auto text = value.trimmed();
    if (text.isEmpty() || text.size() > 19)
    {
        return std::nullopt;
    }
    std::uint64_t length = 0;
    for (const char c : text)
    {
        if (c < '0' || c > '9')
        {
            return std::nullopt;
        }
        length = (length * 10) + static_cast<std::uint64_t>(c - '0');
    }
    return length;
}

bool isRedirectStatus(int status) noexcept
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::string networkErrorName(QNetworkReply::NetworkError error)
{
    const auto name = QMetaEnum::fromType<QNetworkReply::NetworkError>().valueToKey(error);
    return name != nullptr ? std::string(name) : std::to_string(static_cast<int>(error));
}

} // namespace

std::string defaultUserAgent()
{
    return std::string("MoTrack/") + MOTRACK_VERSION;
}

std::optional<QUrl> requestUrl(const CheckedTarget& target)
{
    const auto scheme = target.scheme();
    const auto port = target.port();
    if (target.kind() != library::TargetKind::Web || !scheme || !port)
    {
        return std::nullopt;
    }
    const auto& location = target.location();
    QUrl url(QString::fromUtf8(location.data(), static_cast<qsizetype>(location.size())), QUrl::StrictMode);
    const bool https = *scheme == library::WebScheme::Https;
    if (!url.isValid() || url.scheme() != (https ? QStringLiteral("https") : QStringLiteral("http")) || !url.userInfo().isEmpty() ||
        url.hasFragment() || !sameHost(target.host(), url) || url.port(https ? 443 : 80) != *port)
    {
        return std::nullopt;
    }
    const auto parts = urlParts(location);
    if (url.path(QUrl::FullyEncoded).toStdString() != withQtEscapes(parts.path) || url.hasQuery() != parts.query.has_value() ||
        (parts.query && url.query(QUrl::FullyEncoded).toStdString() != withQtEscapes(*parts.query)))
    {
        return std::nullopt;
    }
    return url;
}

class QtTransport::Worker final : public QObject
{
    Q_OBJECT

  public:
    explicit Worker(QtTransportOptions options) : m_Options(std::move(options)), m_UserAgent(QByteArray::fromStdString(m_Options.userAgent))
    {
        if (m_UserAgent.isEmpty())
        {
            m_UserAgent = QByteArray::fromStdString(defaultUserAgent());
        }
        m_Manager.setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
        m_Manager.setCookieJar(new NoCookies(&m_Manager));
        m_Manager.setAutoDeleteReplies(false);
        m_Manager.setStrictTransportSecurityEnabled(false);
        if (m_Options.proxy)
        {
            m_Manager.setProxy(withoutSignIn(*m_Options.proxy));
        }
        else
        {
            m_Manager.setProxyFactory(new SystemProxies);
        }
        // An authentication challenge is never answered: leaving the authenticator empty fails the request, and
        // `AuthenticationReuseAttribute` keeps Qt from offering any credentials of its own (see the adapter tests).
        connect(&m_Manager, &QNetworkAccessManager::authenticationRequired, this, [](QNetworkReply*, QAuthenticator*) {});
        connect(&m_Manager, &QNetworkAccessManager::proxyAuthenticationRequired, this, [](const QNetworkProxy&, QAuthenticator*) {});
    }

    ~Worker() override
    {
        shutdown();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    Worker(Worker&&) = delete;
    Worker& operator=(Worker&&) = delete;

    void begin(TransferId id, const TransportRequest& request, const std::shared_ptr<TransferReceiver>& receiver)
    {
        const auto& target = request.target;
        if (m_Closing)
        {
            receiver->finished(LibraryError{.code = ErrorCode::Cancelled, .host = target.host()});
            return;
        }
        if (m_Offline)
        {
            receiver->finished(LibraryError{.code = ErrorCode::Offline, .host = target.host()});
            return;
        }
        const auto url = requestUrl(target);
        if (!url)
        {
            const auto reason = target.kind() == library::TargetKind::Web ? RefusalReason::MalformedUrl : RefusalReason::UnsupportedScheme;
            receiver->finished(LibraryError{.code = ErrorCode::Refused, .refusal = reason, .host = target.host()});
            return;
        }
        auto& active = m_Active[id];
        active.request = request;
        active.receiver = receiver;
        active.url = *url;
        active.host = target.host();
        active.peerClass = target.literalHostClass().value_or(AddressClass::Public);
        // One connect deadline covers the name lookup and every address tried; the idle timeout follows it.
        active.deadline = QDeadlineTimer(m_Options.connectTimeout);
        active.timer = new QTimer(this);
        active.timer->setSingleShot(true);
        connect(active.timer, &QTimer::timeout, this, [this, id] { timeOut(id); });
        active.timer->start(m_Options.connectTimeout);
        // A name is resolved by MoTrack and the connection pinned to a checked address (I6.5b), unless the host is an
        // address already or a proxy will resolve it.
        if (!QHostAddress(url->host()).isNull() || usesProxy(*url))
        {
            startRequest(id);
            return;
        }
        const auto name = url->host();
        if (m_Options.resolve)
        {
            auto addresses = m_Options.resolve(name);
            QTimer::singleShot(0, this, [this, id, addresses = std::move(addresses)] { resolved(id, addresses); });
            return;
        }
        // The string form: Qt's templated overloads make the static analyzer report a leak inside Qt's header.
        active.lookup = QHostInfo::lookupHost(name, this, SLOT(hostFound(QHostInfo)));
        m_Lookups.emplace(active.lookup, id);
    }

    void cancel(TransferId id)
    {
        if (const auto found = m_Active.find(id); found != m_Active.end())
        {
            found->second.cancelled = true;
            stop(id);
        }
    }

    void setOffline(bool offline)
    {
        m_Offline = offline;
        if (!offline)
        {
            return;
        }
        for (const auto id : runningIds())
        {
            if (const auto found = m_Active.find(id); found != m_Active.end())
            {
                found->second.offline = true;
                stop(id);
            }
        }
    }

    /// Ends every transfer with `Cancelled`.
    void shutdown()
    {
        for (const auto id : runningIds())
        {
            cancel(id);
        }
        // A reply that did not finish when aborted still gets its result.
        while (!m_Active.empty())
        {
            auto active = std::move(m_Active.begin()->second);
            m_Active.erase(m_Active.begin());
            release(active);
            active.receiver->finished(LibraryError{.code = ErrorCode::Cancelled, .host = active.host});
        }
    }

    /// Ends the worker when its thread's event loop has returned: every running transfer, then every call still
    /// queued to the worker, ends with `Cancelled`, so each receiver gets its one `finished` before the transport is
    /// gone.
    void close()
    {
        m_Closing = true;
        shutdown();
        QCoreApplication::sendPostedEvents(this);
        shutdown();
    }

  private:
    struct Active
    {
        std::optional<TransportRequest> request{};
        QNetworkReply* reply = nullptr;
        QTimer* timer = nullptr;
        std::shared_ptr<TransferReceiver> receiver{};
        /// The URL as checked, with the name: redirects are resolved against it.
        QUrl url{};
        std::string host{};
        AddressClass peerClass = AddressClass::Public;
        /// The checked addresses of a resolved name, in the order to try, and the one in use.
        QList<QHostAddress> addresses{};
        qsizetype address = 0;
        /// The system resolver's lookup in progress, or -1.
        int lookup = -1;
        /// Ends the connect phase: the lookup and every address tried.
        QDeadlineTimer deadline{};
        /// Times the connection to the address in use.
        QElapsedTimer attempt{};
        /// How each address before the one in use ended, for the error's detail: "[::1]: ConnectionRefusedError (2 ms)".
        std::string attempts{};
        bool requestSent = false;
        bool headSent = false;
        bool cancelled = false;
        bool offline = false;
        bool timedOut = false;
        std::optional<LibraryError> failure{};
        std::vector<std::string> tlsErrors{};
    };

    [[nodiscard]] bool usesProxy(const QUrl& url) const
    {
        // Only a proxy that resolves the name itself counts; `DefaultProxy` (the application's, by default none) does
        // not, so the name is resolved and pinned then.
        const auto resolvesTheName = [](const QNetworkProxy& proxy)
        {
            return proxy.type() == QNetworkProxy::HttpProxy || proxy.type() == QNetworkProxy::Socks5Proxy;
        };
        if (m_Options.proxy)
        {
            return resolvesTheName(*m_Options.proxy);
        }
        const auto proxies = QNetworkProxyFactory::systemProxyForQuery(QNetworkProxyQuery(url));
        return !proxies.isEmpty() && resolvesTheName(proxies.front());
    }

    /// Ends a transfer early: aborts its reply, or finishes it when no request exists yet.
    void stop(TransferId id)
    {
        const auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        if (found->second.reply != nullptr)
        {
            found->second.reply->abort(); // May finish the transfer at once.
            return;
        }
        auto active = std::move(found->second);
        m_Active.erase(found);
        const auto error = result(active);
        release(active);
        active.receiver->finished(error);
    }

    /// Frees what a finished transfer holds: its timer, its reply and its lookup.
    void release(Active& active)
    {
        if (active.timer != nullptr)
        {
            active.timer->stop();
            active.timer->deleteLater();
            active.timer = nullptr;
        }
        if (active.reply != nullptr)
        {
            active.reply->disconnect(this);
            active.reply->deleteLater();
            active.reply = nullptr;
        }
        if (active.lookup != -1)
        {
            QHostInfo::abortHostLookup(active.lookup);
            m_Lookups.erase(active.lookup);
            active.lookup = -1;
        }
    }

    /// The transfer's timer ran out: the connect deadline before the request is sent, the idle timeout after it.
    void timeOut(TransferId id)
    {
        const auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        found->second.timedOut = true;
        if (found->second.reply != nullptr)
        {
            found->second.reply->abort(); // May finish the transfer at once.
            return;
        }
        stop(id);
    }

  private slots:
    /// The system resolver's answer to a lookup of `begin`.
    void hostFound(const QHostInfo& info)
    {
        const auto found = m_Lookups.find(info.lookupId());
        if (found == m_Lookups.end())
        {
            return;
        }
        const auto id = found->second;
        m_Lookups.erase(found);
        if (const auto active = m_Active.find(id); active != m_Active.end())
        {
            active->second.lookup = -1;
        }
        resolved(id, info.addresses());
    }

  private:
    /// Judges every address a name resolved to, then connects to the first.
    void resolved(TransferId id, const QList<QHostAddress>& addresses)
    {
        const auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        auto& active = found->second;
        if (!active.request)
        {
            return;
        }
        if (addresses.isEmpty())
        {
            active.failure = LibraryError{.code = ErrorCode::Dns, .host = active.host, .detail = "no address"};
            stop(id);
            return;
        }
        const auto& request = *active.request;
        const auto origin = request.origin.value_or(library::Origin::unrecordedRemoteDocument());
        for (const auto& address : addresses)
        {
            // An address the policy cannot read is taken for a private one.
            const auto addressClass = library::addressClass(address.toString().toStdString()).value_or(AddressClass::Private);
            const auto decision = library::decideResolvedAddress(origin, request.target, addressClass, request.consents);
            if (std::holds_alternative<library::Allowed>(decision))
            {
                continue;
            }
            LibraryError refused{.code = ErrorCode::Refused,
                                 .refusal = RefusalReason::PrivateHost,
                                 .host = active.host,
                                 .detail = "the name resolves to a private address"};
            if (const auto* consent = std::get_if<library::ConsentNeeded>(&decision))
            {
                refused.consent = consent->kind;
            }
            else if (const auto* refusal = std::get_if<library::Refused>(&decision))
            {
                refused.refusal = refusal->reason;
            }
            active.failure = std::move(refused);
            stop(id);
            return;
        }
        active.addresses = addresses;
        startRequest(id);
    }

    /// Starts the request: to `url` as it is, or pinned to the current checked address with the name kept for `Host`
    /// and for certificate verification. HTTP/2 is not used for a pinned request: its `:authority` would name the
    /// address, and that was not measured (§12).
    void startRequest(TransferId id)
    {
        auto& active = m_Active.at(id);
        if (!active.request)
        {
            return;
        }
        const auto& request = *active.request;
        auto url = active.url;
        const bool pinned = !active.addresses.isEmpty();
        if (pinned)
        {
            const auto& address = active.addresses[active.address];
            active.peerClass = library::addressClass(address.toString().toStdString()).value_or(AddressClass::Private);
            url.setHost(address.toString());
        }
        QNetworkRequest networkRequest(url);
        if (pinned)
        {
            const auto name = QUrl::toAce(active.url.host());
            auto host = name;
            if (active.url.port() != -1)
            {
                host += ':' + QByteArray::number(active.url.port());
            }
            networkRequest.setRawHeader("Host", host);
            // The ACE form, as in `Host`: `QUrl` gives some international names in Unicode.
            networkRequest.setPeerVerifyName(QString::fromLatin1(name));
            networkRequest.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        }
        networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        networkRequest.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        networkRequest.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        networkRequest.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
        // The manager has no cache, so nothing is stored or revalidated. Forcing a network load would add
        // `Cache-Control` and `Pragma` to the request.
        networkRequest.setRawHeader("User-Agent", m_UserAgent);
        networkRequest.setRawHeader("Accept-Language", "*");
        if (request.use == BodyUse::Download)
        {
            networkRequest.setRawHeader("Accept-Encoding", "identity");
        }
        auto tls = QSslConfiguration::defaultConfiguration();
        tls.setProtocol(QSsl::TlsV1_2OrLater);
        tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
        if (!m_Options.extraCertificates.isEmpty())
        {
            tls.addCaCertificates(m_Options.extraCertificates);
        }
        networkRequest.setSslConfiguration(tls);

        auto* reply = m_Manager.get(networkRequest);
        active.attempt.start();
        active.reply = reply;
        active.requestSent = false;
        active.timedOut = false;
        active.tlsErrors.clear();
        connect(reply,
                &QNetworkReply::requestSent,
                this,
                [this, id]
                {
                    if (const auto found = m_Active.find(id); found != m_Active.end())
                    {
                        found->second.requestSent = true;
                    }
                    restartTimer(id, m_Options.idleTimeout);
                });
        connect(reply,
                &QNetworkReply::metaDataChanged,
                this,
                [this, id]
                {
                    restartTimer(id, m_Options.idleTimeout);
                    sendHead(id);
                });
        connect(reply, &QNetworkReply::readyRead, this, [this, id] { readBody(id); });
        connect(reply,
                &QNetworkReply::sslErrors,
                this,
                [this, id](const QList<QSslError>& errors)
                {
                    if (const auto found = m_Active.find(id); found != m_Active.end())
                    {
                        for (const auto& error : errors)
                        {
                            found->second.tlsErrors.push_back(error.errorString().toStdString());
                        }
                    }
                });
        connect(reply, &QNetworkReply::finished, this, [this, id] { complete(id); });
        // Each address left gets an equal share of the connect time left.
        const auto left = active.addresses.isEmpty() ? qsizetype{1} : active.addresses.size() - active.address;
        const auto remaining = std::max<qint64>(active.deadline.remainingTime(), 1);
        active.timer->start(std::chrono::milliseconds(std::max<qint64>(remaining / left, 1)));
    }

    /// Whether a pinned request that failed to connect should try the name's next address.
    [[nodiscard]] static bool triesNextAddress(const Active& active)
    {
        if (active.addresses.size() <= active.address + 1 || active.headSent || active.requestSent || active.failure || active.cancelled ||
            active.offline)
        {
            return false;
        }
        if (active.timedOut)
        {
            return !active.deadline.hasExpired();
        }
        switch (active.reply->error())
        {
        case QNetworkReply::ConnectionRefusedError:
        case QNetworkReply::RemoteHostClosedError:
        case QNetworkReply::HostNotFoundError:
        case QNetworkReply::TemporaryNetworkFailureError:
        case QNetworkReply::NetworkSessionFailedError:
        case QNetworkReply::UnknownNetworkError:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] std::vector<TransferId> runningIds() const
    {
        std::vector<TransferId> ids;
        ids.reserve(m_Active.size());
        for (const auto& [id, active] : m_Active)
        {
            ids.push_back(id);
        }
        return ids;
    }

    void restartTimer(TransferId id, std::chrono::milliseconds timeout)
    {
        if (const auto found = m_Active.find(id); found != m_Active.end())
        {
            found->second.timer->start(timeout);
        }
    }

    /// Delivers the head once the status is known. A `Location` that is not an http(s) URL ends the transfer here.
    void sendHead(TransferId id)
    {
        const auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        auto& active = found->second;
        const auto status = active.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (active.headSent || active.failure || !status.isValid())
        {
            return;
        }
        ResponseHead head;
        head.status = status.toInt();
        head.contentLength = declaredLength(active.reply->rawHeader("Content-Length"));
        head.contentEncoding = lowerTrimmed(active.reply->rawHeader("Content-Encoding"));
        if (head.contentEncoding == "identity")
        {
            head.contentEncoding.clear();
        }
        head.contentType = active.reply->rawHeader("Content-Type").toStdString();
        head.contentDisposition = active.reply->rawHeader("Content-Disposition").toStdString();
        head.peerClass = active.peerClass;
        if (isRedirectStatus(head.status) && active.reply->hasRawHeader("Location"))
        {
            const auto location = QUrl::fromEncoded(active.reply->rawHeader("Location").trimmed(), QUrl::StrictMode);
            const auto resolved = active.url.resolved(location);
            const auto scheme = resolved.scheme().toLower();
            if (!location.isValid() || !resolved.isValid())
            {
                active.failure = LibraryError{.code = ErrorCode::Protocol, .host = active.host, .detail = "unreadable Location"};
            }
            else if (scheme != QStringLiteral("http") && scheme != QStringLiteral("https"))
            {
                active.failure = LibraryError{.code = ErrorCode::Refused, .refusal = RefusalReason::RedirectNotWeb, .host = active.host};
            }
            if (active.failure)
            {
                active.reply->abort(); // May finish the transfer at once: `active` is not used after this.
                return;
            }
            head.location = resolved.toString(QUrl::FullyEncoded).toStdString();
        }
        active.headSent = true;
        const auto receiver = active.receiver;
        receiver->head(head);
    }

    void readBody(TransferId id)
    {
        auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        found->second.timer->start(m_Options.idleTimeout);
        if (!found->second.headSent)
        {
            sendHead(id);
            found = m_Active.find(id);
            if (found == m_Active.end() || !found->second.headSent)
            {
                return;
            }
        }
        const auto bytes = found->second.reply->readAll();
        if (!bytes.isEmpty())
        {
            const auto receiver = found->second.receiver;
            receiver->body(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
        }
    }

    void complete(TransferId id)
    {
        auto found = m_Active.find(id);
        if (found == m_Active.end())
        {
            return;
        }
        if (!found->second.headSent && !found->second.failure && !found->second.cancelled && !found->second.offline &&
            !found->second.timedOut)
        {
            sendHead(id);
            found = m_Active.find(id);
            if (found == m_Active.end())
            {
                return;
            }
        }
        if (found->second.headSent && found->second.reply->bytesAvailable() > 0)
        {
            readBody(id);
            found = m_Active.find(id);
            if (found == m_Active.end())
            {
                return;
            }
        }
        if (triesNextAddress(found->second))
        {
            auto& active = found->second;
            noteAttempt(active);
            active.timer->stop();
            active.reply->disconnect(this);
            active.reply->deleteLater();
            active.reply = nullptr;
            active.timedOut = false;
            ++active.address;
            startRequest(id);
            return;
        }
        auto active = std::move(found->second);
        m_Active.erase(found);
        if (!active.attempts.empty())
        {
            noteAttempt(active);
        }
        const auto error = result(active);
        release(active);
        active.receiver->finished(error);
    }

    /// Records how the connection to the address in use ended, once more than one address is tried.
    static void noteAttempt(Active& active)
    {
        if (active.address >= active.addresses.size())
        {
            return;
        }
        const auto& address = active.addresses.at(active.address);
        const auto text = address.toString().toStdString();
        const auto shown = address.protocol() == QAbstractSocket::IPv6Protocol ? "[" + text + "]" : text;
        std::string how = "ended";
        if (active.timedOut)
        {
            how = "timed out";
        }
        else if (active.reply != nullptr)
        {
            how = networkErrorName(active.reply->error());
        }
        active.attempts += (active.attempts.empty() ? "" : "; ") + shown + ": " + how + " (" +
                           std::to_string(active.attempt.isValid() ? active.attempt.elapsed() : 0) + " ms" +
                           (active.requestSent ? ", request sent" : "") + ")";
    }

    [[nodiscard]] static std::optional<LibraryError> result(const Active& active)
    {
        // A failure after more than one address says how each ended.
        const auto error = [&active](ErrorCode code, std::string detail = {})
        {
            if (!active.attempts.empty())
            {
                detail += (detail.empty() ? "" : "; ") + std::string("addresses tried: ") + active.attempts;
            }
            return LibraryError{.code = code, .host = active.host, .detail = std::move(detail)};
        };
        if (active.offline)
        {
            return error(ErrorCode::Offline);
        }
        if (active.cancelled)
        {
            return error(ErrorCode::Cancelled);
        }
        if (active.timedOut)
        {
            return error(ErrorCode::Timeout);
        }
        if (active.failure)
        {
            return active.failure;
        }
        if (active.reply == nullptr)
        {
            return error(ErrorCode::Cancelled);
        }
        const auto code = active.reply->error();
        if (code == QNetworkReply::NoError)
        {
            return std::nullopt;
        }
        const auto name = networkErrorName(code);
        const auto status = active.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        switch (code)
        {
        case QNetworkReply::HostNotFoundError:
            return error(ErrorCode::Dns, name);
        case QNetworkReply::TimeoutError:
            return error(ErrorCode::Timeout, name);
        case QNetworkReply::OperationCanceledError:
            return error(ErrorCode::Cancelled, name);
        case QNetworkReply::SslHandshakeFailedError:
        {
            std::string detail;
            for (const auto& tlsError : active.tlsErrors)
            {
                detail += (detail.empty() ? "" : "; ") + tlsError;
            }
            return error(ErrorCode::Tls, detail.empty() ? name : detail);
        }
        case QNetworkReply::AuthenticationRequiredError:
        {
            auto authentication = error(ErrorCode::Authentication, name);
            authentication.httpStatus = status;
            return authentication;
        }
        default:
            break;
        }
        const auto value = static_cast<int>(code);
        if (value >= QNetworkReply::ProxyConnectionRefusedError && value <= QNetworkReply::UnknownProxyError)
        {
            return error(ErrorCode::Proxy, name);
        }
        const bool httpClass = (value >= QNetworkReply::ContentAccessDenied && value <= QNetworkReply::UnknownContentError) ||
                               (value >= QNetworkReply::InternalServerError && value <= QNetworkReply::UnknownServerError);
        if (httpClass && status != 0 && (status < 200 || status > 299))
        {
            // The status is the answer: a head carried it, and `Fetcher` reports it.
            if (active.headSent)
            {
                return std::nullopt;
            }
            auto httpStatus = error(ErrorCode::HttpStatus, name);
            httpStatus.httpStatus = status;
            return httpStatus;
        }
        if (value >= QNetworkReply::ProtocolUnknownError && value <= QNetworkReply::ProtocolFailure)
        {
            return error(ErrorCode::Protocol, name);
        }
        // A body that could not be decoded, or one that grew past Qt's decompression check.
        if (httpClass)
        {
            return error(ErrorCode::Protocol, name);
        }
        return error(ErrorCode::Connection, name);
    }

    QtTransportOptions m_Options;
    QByteArray m_UserAgent;
    QNetworkAccessManager m_Manager;
    bool m_Offline = false;
    bool m_Closing = false;
    std::map<TransferId, Active> m_Active;
    /// The system resolver's lookups in progress, by lookup id.
    std::map<int, TransferId> m_Lookups;
};

/// The I/O thread: the worker lives and dies on it.
struct QtTransport::Thread final : public QThread
{
    explicit Thread(QtTransportOptions options) : options(std::move(options))
    {}
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    Thread(Thread&&) = delete;
    Thread& operator=(Thread&&) = delete;
    ~Thread() override
    {
        quit();
        wait();
    }

    void run() override
    {
        Worker local(options);
        ready.set_value(&local);
        exec();
        local.close();
    }

    QtTransportOptions options;
    std::promise<Worker*> ready;
    Worker* worker = nullptr;
    std::atomic<TransferId> next{1};
};

QtTransport::QtTransport(QtTransportOptions options) : m_Thread(std::make_unique<Thread>(std::move(options)))
{
    m_Thread->setObjectName(QStringLiteral("MoTrack library I/O"));
    auto ready = m_Thread->ready.get_future();
    m_Thread->start();
    m_Thread->worker = ready.get();
}

QtTransport::~QtTransport() = default;

// Each call is queued to the worker's thread: a zero-time single shot with a context object is posted there, from
// any thread. (QMetaObject::invokeMethod does the same; the static analyzer reports a leak inside its template.)

TransferId QtTransport::start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver)
{
    const auto id = m_Thread->next.fetch_add(1);
    auto* worker = m_Thread->worker;
    QTimer::singleShot(
        0, worker, [worker, id, request = std::move(request), receiver = std::move(receiver)] { worker->begin(id, request, receiver); });
    return id;
}

void QtTransport::abort(TransferId id)
{
    auto* worker = m_Thread->worker;
    QTimer::singleShot(0, worker, [worker, id] { worker->cancel(id); });
}

void QtTransport::setOffline(bool offline)
{
    auto* worker = m_Thread->worker;
    QTimer::singleShot(0, worker, [worker, offline] { worker->setOffline(offline); });
}

} // namespace motrack::library_service

#include "qt_transport.moc"
