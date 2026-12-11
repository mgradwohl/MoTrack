// The Qt Network adapter against servers on the loopback interface (slice I6.5a of docs/library-browser.md, §9):
// the exact header set, no cookies, no credentials for any challenge, no redirect away from http(s), TLS refusal,
// timeouts, Work offline, cancellation, and the path and query on the wire. No test uses the Internet.

#include "library_service/qt_transport.hpp"

#include "library/access_policy.hpp"
#include "library_service/loopback_server.hpp"
#include "library_service/test_support.hpp"
#include "library_service/transport.hpp"

#include <QElapsedTimer>
#include <QFile>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace
{

using motrack::library::ConsentKind;
using motrack::library::Consents;
using motrack::library::RefusalReason;
using motrack::library_service::BodyUse;
using motrack::library_service::ErrorCode;
using motrack::library_service::Fetcher;
using motrack::library_service::QtTransport;
using motrack::library_service::QtTransportOptions;
using motrack::library_service::TransportRequest;
using motrack::library_service::testing::allowedTarget;
using motrack::library_service::testing::describe;
using motrack::library_service::testing::LoopbackServer;
using motrack::library_service::testing::RecordedRequest;
using motrack::library_service::testing::Recorder;
using motrack::library_service::testing::ScriptedResponse;
using namespace std::chrono_literals;

constexpr int WAIT_MS = 20'000;
constexpr std::uint64_t MAX_BYTES = 1 << 20;

QByteArray fixture(const char* name)
{
    QFile file(QStringLiteral(MOTRACK_LIBRARY_SERVICE_FIXTURES "/") + QLatin1StringView(name));
    EXPECT_TRUE(file.open(QIODevice::ReadOnly)) << name;
    return file.readAll();
}

/// The committed throwaway test CA that issued the server certificates. Its key was discarded.
QSslCertificate testCa()
{
    return QSslCertificate(fixture("ca-cert.pem"), QSsl::Pem);
}

/// The server certificate for `name` ("localhost" or "pinned" for pinned.test). Both are issued by the test CA as
/// ordinary server certificates, dated from 2019-06-01: macOS refuses a self-signed server certificate, and one
/// issued after 2019-07-01 that is valid for more than 825 days.
QSslCertificate localhostCertificate(const std::string& name = "localhost")
{
    return QSslCertificate(fixture((name + "-cert.pem").c_str()), QSsl::Pem);
}

/// A server configuration with the committed throwaway certificate for `name` ("localhost" or "pinned").
QSslConfiguration serverTls(const std::string& name = "localhost")
{
    auto configuration = QSslConfiguration::defaultConfiguration();
    configuration.setLocalCertificate(localhostCertificate(name));
    configuration.setPrivateKey(QSslKey(fixture((name + "-key.pem").c_str()), QSsl::Rsa, QSsl::Pem));
    configuration.setPeerVerifyMode(QSslSocket::VerifyNone);
    return configuration;
}

ScriptedResponse plain(const QByteArray& body, const QByteArray& headers = {})
{
    return ScriptedResponse{.bytes = LoopbackServer::response(200, "OK", headers, body)};
}

std::string local(const LoopbackServer& server, const std::string& path, const char* scheme = "http", const char* host = "127.0.0.1")
{
    return std::string(scheme) + "://" + host + ":" + std::to_string(server.port()) + path;
}

std::shared_ptr<Recorder> fetch(motrack::library_service::Transport& transport,
                                const std::string& url,
                                BodyUse use = BodyUse::Document,
                                std::uint64_t maxBytes = MAX_BYTES,
                                const Consents& consents = {},
                                const motrack::library::Origin& origin = motrack::library::Origin::user())
{
    auto recorder = std::make_shared<Recorder>();
    transport.start(TransportRequest{.target = allowedTarget(url, origin, motrack::library::Purpose::Browse, consents),
                                     .use = use,
                                     .maxBytes = maxBytes,
                                     .consents = consents,
                                     .origin = origin},
                    recorder);
    return recorder;
}

bool waitFor(const std::shared_ptr<Recorder>& recorder)
{
    return QTest::qWaitFor([&recorder] { return recorder->done(); }, WAIT_MS);
}

/// RFC 3986 §5.2.4 on a path that starts with '/'.
std::string withoutDotSegments(const std::string& path)
{
    std::vector<std::string> segments;
    std::size_t start = 1;
    while (true)
    {
        const auto end = path.find('/', start);
        const auto segment = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const bool last = end == std::string::npos;
        if (segment == "..")
        {
            if (!segments.empty())
            {
                segments.pop_back();
            }
            if (last)
            {
                segments.emplace_back();
            }
        }
        else if (segment == ".")
        {
            if (last)
            {
                segments.emplace_back();
            }
        }
        else
        {
            segments.push_back(segment);
        }
        if (last)
        {
            break;
        }
        start = end + 1;
    }
    std::string result;
    for (const auto& segment : segments)
    {
        result += "/" + segment;
    }
    return result.empty() ? "/" : result;
}

std::set<std::string> headerNames(const RecordedRequest& request)
{
    std::set<std::string> names;
    for (const auto& [name, value] : request.headers)
    {
        names.insert(name);
    }
    return names;
}

TEST(LibraryQtTransport, SendsExactlyTheHeadersOfTheDesign)
{
    LoopbackServer server([](const RecordedRequest&) { return plain("body"); });
    ASSERT_TRUE(server.listening());
    QtTransport transport;
    for (const auto use : {BodyUse::Document, BodyUse::Download})
    {
        const auto recorder = fetch(transport, local(server, "/a.xml"), use);
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->result(), std::nullopt) << describe(recorder->result());
        EXPECT_EQ(recorder->body(), "body");
    }
    ASSERT_EQ(server.requests().size(), 2U);
    const std::set<std::string> expected = {"host", "connection", "accept-encoding", "accept-language", "user-agent"};
    for (const auto& request : server.requests())
    {
        EXPECT_EQ(request.method, "GET");
        EXPECT_EQ(request.target, "/a.xml");
        EXPECT_EQ(headerNames(request), expected);
        EXPECT_EQ(request.header("user-agent"), motrack::library_service::defaultUserAgent());
        EXPECT_EQ(request.header("accept-language"), "*");
        EXPECT_EQ(request.header("host"), "127.0.0.1:" + std::to_string(server.port()));
    }
    EXPECT_NE(server.requests()[0].header("accept-encoding"), "identity") << "a document accepts Qt's codings";
    EXPECT_EQ(server.requests()[1].header("accept-encoding"), "identity") << "a download asks for the file itself";
}

TEST(LibraryQtTransport, StoresAndSendsNoCookie)
{
    LoopbackServer server([](const RecordedRequest&)
                          { return plain("x", "Set-Cookie: id=secret; Path=/\r\nSet-Cookie: other=1; Max-Age=3600\r\n"); });
    QtTransport transport;
    for (int round = 0; round < 2; ++round)
    {
        const auto recorder = fetch(transport, local(server, "/c"));
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->result(), std::nullopt) << describe(recorder->result());
    }
    ASSERT_EQ(server.requests().size(), 2U);
    EXPECT_FALSE(server.requests()[1].header("cookie"));
}

TEST(LibraryQtTransport, GivesNoCredentialsToAServer)
{
    for (const QByteArray challenge : {"NTLM", "Negotiate", "Basic realm=\"library\"", R"(Digest realm="x", nonce="1", qop="auth")"})
    {
        LoopbackServer server(
            [&challenge](const RecordedRequest&)
            {
                return ScriptedResponse{.bytes =
                                            LoopbackServer::response(401, "Unauthorized", "WWW-Authenticate: " + challenge + "\r\n", "no")};
            });
        QtTransport transport;
        Fetcher fetcher(transport);
        const auto recorder = fetch(fetcher, local(server, "/secret"));
        ASSERT_TRUE(waitFor(recorder)) << challenge.toStdString();
        EXPECT_EQ(recorder->code(), ErrorCode::Authentication) << challenge.toStdString() << ": " << describe(recorder->result());
        ASSERT_EQ(server.requests().size(), 1U) << challenge.toStdString() << ": the challenge was answered";
        EXPECT_FALSE(server.requests()[0].header("authorization"));
    }
}

TEST(LibraryQtTransport, GivesNoCredentialsToAProxy)
{
    for (const QByteArray challenge : {"NTLM", "Negotiate", "Basic realm=\"proxy\""})
    {
        LoopbackServer proxy(
            [&challenge](const RecordedRequest&)
            {
                return ScriptedResponse{.bytes = LoopbackServer::response(
                                            407, "Proxy Authentication Required", "Proxy-Authenticate: " + challenge + "\r\n", "no")};
            });
        QtTransportOptions options;
        options.proxy = QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.port());
        QtTransport transport(options);
        Fetcher fetcher(transport);
        Consents consents;
        consents.grant(ConsentKind::PlainHttp, "example.test");
        const auto recorder = fetch(fetcher, "http://example.test/page.html", BodyUse::Document, MAX_BYTES, consents);
        ASSERT_TRUE(waitFor(recorder)) << challenge.toStdString();
        EXPECT_EQ(recorder->code(), ErrorCode::Proxy) << challenge.toStdString() << ": " << describe(recorder->result());
        ASSERT_EQ(proxy.requests().size(), 1U) << challenge.toStdString() << ": the challenge was answered";
        EXPECT_FALSE(proxy.requests()[0].header("proxy-authorization"));
        EXPECT_FALSE(proxy.requests()[0].header("authorization"));
    }
}

/// An NTLM challenge (type 2) that Windows' SSPI accepts: NTLMv2 with target information.
QByteArray ntlmChallenge()
{
    const auto utf16 = [](const char* text)
    {
        QByteArray bytes;
        for (const char* c = text; *c != 0; ++c)
        {
            bytes.append(*c).append('\0');
        }
        return bytes;
    };
    const auto u16 = [](QByteArray& bytes, unsigned value)
    {
        bytes.append(static_cast<char>(value & 0xFFU)).append(static_cast<char>((value >> 8U) & 0xFFU));
    };
    const auto u32 = [&u16](QByteArray& bytes, unsigned value)
    {
        u16(bytes, value & 0xFFFFU);
        u16(bytes, value >> 16U);
    };
    const auto target = utf16("TEST");
    QByteArray info;
    for (const auto& [kind, value] : {std::pair{2U, utf16("TEST")}, std::pair{1U, utf16("PROXY")}})
    {
        u16(info, kind);
        u16(info, static_cast<unsigned>(value.size()));
        info.append(value);
    }
    u32(info, 0); // MsvAvEOL
    QByteArray message("NTLMSSP", 8);
    u32(message, 2);
    u16(message, static_cast<unsigned>(target.size()));
    u16(message, static_cast<unsigned>(target.size()));
    u32(message, 56);
    u32(message, 0xA2898205U); // Unicode, request target, NTLM, always sign, domain, extended security, target info, version, 128, 56
    message.append("\x01\x23\x45\x67\x89\xAB\xCD\xEF", 8);
    message.append(QByteArray(8, '\0'));
    u16(message, static_cast<unsigned>(info.size()));
    u16(message, static_cast<unsigned>(info.size()));
    u32(message, static_cast<unsigned>(56 + target.size()));
    message.append("\x06\x01\xB1\x1D\x00\x00\x00\x0F", 8);
    message.append(target).append(info);
    return message;
}

/// Whether `header` (an `Authorization` value) carries `text` in ASCII or UTF-16LE, case-insensitively.
bool carries(const std::optional<std::string>& header, const QString& text)
{
    if (!header || text.isEmpty())
    {
        return false;
    }
    const auto value = QByteArray::fromStdString(*header);
    const auto space = value.indexOf(' ');
    const auto decoded = QByteArray::fromBase64(space < 0 ? value : value.mid(space + 1)).toLower();
    const auto lower = text.toLower();
    const auto utf16 = QByteArray(reinterpret_cast<const char*>(lower.utf16()), lower.size() * 2);
    return decoded.contains(lower.toUtf8()) || decoded.contains(utf16) || value.toLower().contains(lower.toUtf8());
}

TEST(LibraryQtTransport, GivesNoSignInToAProxyTunnel)
{
    // Qt's tunnel for https: through an HTTP proxy answers NTLM and Negotiate itself, without asking (§4).
    const QString user = qEnvironmentVariable("USERNAME", qEnvironmentVariable("USER"));
    const QString machine = QSysInfo::machineHostName();
    const QString domain = qEnvironmentVariable("USERDOMAIN");
    for (const QByteArray challenge : {"NTLM", "Negotiate", "Basic realm=\"proxy\""})
    {
        LoopbackServer proxy(
            [&challenge](const RecordedRequest& request)
            {
                QByteArray offer = challenge;
                const auto answer = request.header("proxy-authorization");
                if (challenge == "NTLM" && answer && answer->starts_with("NTLM "))
                {
                    offer = "NTLM " + ntlmChallenge().toBase64();
                }
                return ScriptedResponse{
                    .bytes = LoopbackServer::response(407, "Proxy Authentication Required", "Proxy-Authenticate: " + offer + "\r\n", "no")};
            });
        QtTransportOptions options;
        options.proxy = QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.port());
        options.connectTimeout = 5s;
        QtTransport transport(options);
        const auto recorder = fetch(transport, "https://example.test/page.html");
        ASSERT_TRUE(waitFor(recorder)) << challenge.toStdString();
        EXPECT_TRUE(recorder->result().has_value()) << challenge.toStdString();
        ASSERT_FALSE(proxy.requests().empty()) << challenge.toStdString();
        for (const auto& request : proxy.requests())
        {
            EXPECT_EQ(request.method, "CONNECT");
            const auto answer = request.header("proxy-authorization");
            EXPECT_FALSE(carries(answer, user))
                << challenge.toStdString() << ": the user's name went to the proxy: " << answer.value_or("");
            EXPECT_FALSE(carries(answer, machine))
                << challenge.toStdString() << ": the computer's name went to the proxy: " << answer.value_or("");
            EXPECT_FALSE(carries(answer, domain))
                << challenge.toStdString() << ": the domain's name went to the proxy: " << answer.value_or("");
        }
        // NTLM and Basic end after the placeholder is refused; Negotiate starts over on each new connection to a proxy
        // that closes it, until the connect deadline (§4).
        if (challenge != "Negotiate")
        {
            EXPECT_LE(proxy.requests().size(), 3U) << challenge.toStdString();
            EXPECT_EQ(recorder->code(), ErrorCode::Proxy) << challenge.toStdString() << ": " << describe(recorder->result());
        }
    }
}

TEST(LibraryQtTransport, RefusesEveryTargetThatIsNotWebBeforeARequest)
{
    QtTransport transport;
    for (const char* target : {"C:/Users/student/a.trk", "/home/student/a.trk", "file:///C:/a.trk", "//server/share/a.trk"})
    {
        const auto decision = motrack::library::decideAccess(
            motrack::library::Origin::user(), motrack::library::TargetReference::userString(target), motrack::library::Purpose::Open, {});
        const auto* allowed = std::get_if<motrack::library::Allowed>(&decision);
        if (allowed == nullptr)
        {
            continue; // Not a target on this platform's rules either way.
        }
        EXPECT_EQ(motrack::library_service::requestUrl(allowed->target), std::nullopt) << target;
        const auto recorder = std::make_shared<Recorder>();
        transport.start(TransportRequest{.target = allowed->target, .maxBytes = MAX_BYTES}, recorder);
        ASSERT_TRUE(waitFor(recorder)) << target;
        ASSERT_TRUE(recorder->result()) << target;
        EXPECT_EQ(recorder->error().code, ErrorCode::Refused) << target;
        EXPECT_EQ(recorder->error().refusal, RefusalReason::UnsupportedScheme) << target;
    }
}

TEST(LibraryQtTransport, FollowsNoRedirectAwayFromTheWebOrToAnotherPrivateHost)
{
    const std::vector<std::pair<QByteArray, std::vector<RefusalReason>>> cases = {
        {"file:///C:/Windows/win.ini", {RefusalReason::RedirectNotWeb}},
        {"file:///etc/passwd", {RefusalReason::RedirectNotWeb}},
        {"file://server/share/x.trk", {RefusalReason::RedirectNotWeb}},
        {"data:text/html,hello", {RefusalReason::RedirectNotWeb}},
        {"qrc:/x", {RefusalReason::RedirectNotWeb}},
        {"ftp://example.org/x", {RefusalReason::RedirectNotWeb}},
        {"http://10.1.2.3/x", {RefusalReason::PrivateHost}},
        {"http://localhost/x", {RefusalReason::PrivateHost}},
    };
    for (const auto& [location, reasons] : cases)
    {
        LoopbackServer server(
            [&location](const RecordedRequest&)
            { return ScriptedResponse{.bytes = LoopbackServer::response(302, "Found", "Location: " + location + "\r\n", "")}; });
        QtTransport transport;
        Fetcher fetcher(transport);
        const auto recorder = fetch(fetcher, local(server, "/start"));
        ASSERT_TRUE(waitFor(recorder)) << location.toStdString();
        ASSERT_TRUE(recorder->result()) << location.toStdString();
        EXPECT_EQ(recorder->error().code, ErrorCode::Refused) << location.toStdString() << ": " << describe(recorder->result());
        const auto refusal = recorder->error().refusal;
        EXPECT_TRUE(refusal.has_value() && std::ranges::find(reasons, refusal.value_or(RefusalReason::EmptyTarget)) != reasons.end())
            << location.toStdString() << ": " << describe(recorder->result());
        EXPECT_EQ(server.requests().size(), 1U) << location.toStdString();
    }
    // A Location that is not a URL at all, such as a UNC path, is not followed either.
    LoopbackServer server(
        [](const RecordedRequest&)
        { return ScriptedResponse{.bytes = LoopbackServer::response(302, "Found", "Location: \\\\server\\share\\x.trk\r\n", "")}; });
    QtTransport transport;
    Fetcher fetcher(transport);
    const auto recorder = fetch(fetcher, local(server, "/start"));
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_TRUE(recorder->code() == ErrorCode::Protocol || recorder->code() == ErrorCode::Refused) << describe(recorder->result());
    EXPECT_EQ(server.requests().size(), 1U);
}

TEST(LibraryQtTransport, FollowsARedirectOnTheSameHostItself)
{
    LoopbackServer server(
        [](const RecordedRequest& request)
        {
            if (request.target == "/start")
            {
                return ScriptedResponse{.bytes = LoopbackServer::response(302, "Found", "Location: next/../final?x=1#part\r\n", "")};
            }
            return plain(QByteArray::fromStdString("at " + request.target));
        });
    QtTransport transport;
    Fetcher fetcher(transport);
    const auto recorder = fetch(fetcher, local(server, "/start"));
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_EQ(recorder->result(), std::nullopt) << describe(recorder->result());
    ASSERT_EQ(server.requests().size(), 2U);
    EXPECT_EQ(server.requests()[1].target, "/final?x=1") << "the Location is resolved by RFC 3986";
    EXPECT_EQ(recorder->body(), "at /final?x=1");
    ASSERT_TRUE(recorder->head() && recorder->headValue().finalTarget);
    EXPECT_EQ(recorder->headValue().finalTarget.value_or(allowedTarget("https://invalid.example/")).text(), local(server, "/final?x=1"));
}

TEST(LibraryQtTransport, RefusesACertificateItCannotVerify)
{
    LoopbackServer server([](const RecordedRequest&) { return plain("secret"); }, serverTls());
    ASSERT_TRUE(server.listening());
    // Untrusted: the platform's store does not hold the test's self-signed certificate.
    {
        QtTransport transport;
        const auto recorder = fetch(transport, local(server, "/a", "https", "localhost"));
        ASSERT_TRUE(waitFor(recorder));
        ASSERT_TRUE(recorder->result());
        EXPECT_EQ(recorder->error().code, ErrorCode::Tls) << describe(recorder->result());
        EXPECT_EQ(recorder->error().host, "localhost");
        EXPECT_FALSE(recorder->error().detail.empty());
        EXPECT_EQ(recorder->body(), "");
    }
    QtTransportOptions trusting;
    trusting.extraCertificates = {testCa()};
    // Trusted, and for this name: the server works, so the refusals above and below are the certificate's.
    {
        QtTransport transport(trusting);
        const auto recorder = fetch(transport, local(server, "/a", "https", "localhost"));
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->result(), std::nullopt) << describe(recorder->result());
        EXPECT_EQ(recorder->body(), "secret");
    }
    // Trusted, but for another name.
    {
        QtTransport transport(trusting);
        const auto recorder = fetch(transport, local(server, "/a", "https"));
        ASSERT_TRUE(waitFor(recorder));
        ASSERT_TRUE(recorder->result());
        EXPECT_EQ(recorder->error().code, ErrorCode::Tls) << describe(recorder->result());
    }
}

TEST(LibraryQtTransport, TimesOutWithoutAConnectionOrABody)
{
    QtTransportOptions options;
    options.connectTimeout = 300ms;
    options.idleTimeout = 300ms;
    // The server reads the request and never answers.
    {
        LoopbackServer server([](const RecordedRequest&) { return ScriptedResponse{}; });
        QtTransport transport(options);
        const auto recorder = fetch(transport, local(server, "/a"));
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->code(), ErrorCode::Timeout) << describe(recorder->result());
        EXPECT_EQ(server.requests().size(), 1U);
    }
    // The server sends part of the body and stops.
    {
        LoopbackServer server([](const RecordedRequest&)
                              { return ScriptedResponse{.bytes = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\npart", .close = false}; });
        QtTransport transport(options);
        Fetcher fetcher(transport);
        const auto recorder = fetch(fetcher, local(server, "/a"));
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->code(), ErrorCode::Timeout) << describe(recorder->result());
        EXPECT_EQ(recorder->body(), "part");
    }
    // The server accepts the connection and never takes part in the TLS handshake: the connect time applies.
    {
        options.idleTimeout = 60s;
        LoopbackServer server([](const RecordedRequest&) { return ScriptedResponse{}; }, std::nullopt, true);
        QtTransport transport(options);
        // 127.0.0.1, not localhost: a name may be tried over IPv6 first, and the server listens on IPv4.
        const auto recorder = fetch(transport, local(server, "/a", "https"));
        ASSERT_TRUE(waitFor(recorder));
        EXPECT_EQ(recorder->code(), ErrorCode::Timeout) << describe(recorder->result());
        EXPECT_GE(server.connections(), 1);
    }
}

TEST(LibraryQtTransport, WorksOfflineAndCancels)
{
    LoopbackServer server([](const RecordedRequest&) { return ScriptedResponse{}; });
    QtTransport transport;
    const auto stalled = fetch(transport, local(server, "/stall"));
    ASSERT_TRUE(QTest::qWaitFor([&server] { return server.requests().size() == 1; }, WAIT_MS));
    transport.setOffline(true);
    ASSERT_TRUE(waitFor(stalled));
    EXPECT_EQ(stalled->code(), ErrorCode::Offline);
    const auto offline = fetch(transport, local(server, "/never"));
    ASSERT_TRUE(waitFor(offline));
    EXPECT_EQ(offline->code(), ErrorCode::Offline);
    EXPECT_EQ(server.requests().size(), 1U) << "no request leaves the process while offline";

    transport.setOffline(false);
    const auto recorder = std::make_shared<Recorder>();
    const auto id = transport.start(TransportRequest{.target = allowedTarget(local(server, "/again")), .maxBytes = MAX_BYTES}, recorder);
    ASSERT_TRUE(QTest::qWaitFor([&server] { return server.requests().size() == 2; }, WAIT_MS));
    transport.abort(id);
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_EQ(recorder->code(), ErrorCode::Cancelled);
    EXPECT_EQ(recorder->finishes(), 1);
}

TEST(LibraryQtTransport, DestroyingTheTransportCancelsItsTransfers)
{
    LoopbackServer server([](const RecordedRequest&) { return ScriptedResponse{}; });
    std::shared_ptr<Recorder> recorder;
    {
        QtTransport transport;
        recorder = fetch(transport, local(server, "/stall"));
        ASSERT_TRUE(QTest::qWaitFor([&server] { return server.requests().size() == 1; }, WAIT_MS));
    }
    EXPECT_TRUE(recorder->done());
    EXPECT_EQ(recorder->code(), ErrorCode::Cancelled);
    EXPECT_EQ(recorder->finishes(), 1);
}

TEST(LibraryQtTransport, BoundsDecodedBodiesAndRefusesCodedDownloads)
{
    // 64 MiB of zeros in about 64 KiB: a document is cut off at its bound, counted in decoded bytes.
    const QByteArray zeros(64 << 20, '\0');
    const QByteArray deflated = qCompress(zeros, 9).mid(4); // A zlib stream, which HTTP calls "deflate".
    LoopbackServer server(
        [&deflated](const RecordedRequest& request)
        {
            if (request.target == "/small")
            {
                return plain(qCompress(QByteArray("decoded text"), 9).mid(4), "Content-Encoding: deflate\r\n");
            }
            return plain(deflated, "Content-Encoding: deflate\r\n");
        });
    QtTransport transport;
    Fetcher fetcher(transport);
    const auto bomb = fetch(fetcher, local(server, "/bomb"), BodyUse::Document, MAX_BYTES);
    ASSERT_TRUE(waitFor(bomb));
    EXPECT_TRUE(bomb->code() == ErrorCode::TooLarge || bomb->code() == ErrorCode::Protocol) << describe(bomb->result());
    EXPECT_LE(bomb->body().size(), MAX_BYTES);

    const auto small = fetch(fetcher, local(server, "/small"));
    ASSERT_TRUE(waitFor(small));
    EXPECT_EQ(small->result(), std::nullopt) << describe(small->result());
    EXPECT_EQ(small->body(), "decoded text");

    const auto download = fetch(fetcher, local(server, "/small"), BodyUse::Download);
    ASSERT_TRUE(waitFor(download));
    EXPECT_EQ(download->code(), ErrorCode::UnexpectedContent) << describe(download->result());
    EXPECT_EQ(download->body(), "");
}

TEST(LibraryQtTransport, SendsThePathAndQueryAsTheyWereChecked)
{
    LoopbackServer server([](const RecordedRequest&) { return plain("x"); });
    // Escapes of unreserved and reserved characters in either case, non-ASCII, empty, '.' and '..' segments.
    const std::vector<std::string> paths = {
        "/plain/a.trk",
        "/a%41%7e%2D%5f%2e/b",
        "/%2f%2F%3a%3F%23%25%20%e9%C3%A9",
        "/a//b/./c/../d",
        "/a/%2e%2E/b/%2e/c",
        "/x?q=%41%2f&r=a/b?c&s=%e9#fragment",
        "/x?",
        "/?only=query",
    };
    QtTransport transport;
    for (const auto& path : paths)
    {
        const auto target = allowedTarget(local(server, path));
        const auto url = motrack::library_service::requestUrl(target);
        ASSERT_TRUE(url) << path << " as " << target.location();
        const auto before = server.requests().size();
        const auto recorder = fetch(transport, local(server, path));
        ASSERT_TRUE(waitFor(recorder)) << path;
        EXPECT_EQ(recorder->result(), std::nullopt) << path << ": " << describe(recorder->result());
        ASSERT_EQ(server.requests().size(), before + 1) << path;
        // What reaches the server is the checked path and query after QUrl's two known changes, and with the `.` and
        // `..` segments removed by Qt's HTTP layer (RFC 3986 §5.2.4); empty segments stay. The host is the checked one.
        auto expected = withoutDotSegments(url->path(QUrl::FullyEncoded).toStdString());
        if (url->hasQuery())
        {
            expected += "?" + url->query(QUrl::FullyEncoded).toStdString();
        }
        EXPECT_EQ(server.requests().back().target, expected) << path << " checked as " << target.location();
    }
}

/// A resolver for the names of the pinning tests, counting its lookups.
struct Names
{
    std::map<QString, QList<QHostAddress>> addresses;
    std::shared_ptr<std::atomic<int>> lookups = std::make_shared<std::atomic<int>>(0);

    [[nodiscard]] std::function<QList<QHostAddress>(const QString&)> resolver() const
    {
        return [addresses = addresses, lookups = lookups](const QString& name)
        {
            ++*lookups;
            const auto found = addresses.find(name);
            return found != addresses.end() ? found->second : QList<QHostAddress>{};
        };
    }
};

TEST(LibraryQtTransport, PinsAResolvedNameAndKeepsTheNameForHostAndTheCertificate)
{
    LoopbackServer server([](const RecordedRequest& request)
                          { return plain(QByteArray::fromStdString(request.header("host").value_or(""))); },
                          serverTls("pinned"));
    ASSERT_TRUE(server.listening());
    Names names;
    names.addresses = {{"pinned.test", {QHostAddress::LocalHost}}, {"wrong.test", {QHostAddress::LocalHost}}};
    QtTransportOptions options;
    options.resolve = names.resolver();
    options.extraCertificates = {testCa()};
    QtTransport transport(options);
    const auto pinned = fetch(transport, local(server, "/a", "https", "pinned.test"));
    ASSERT_TRUE(waitFor(pinned));
    EXPECT_EQ(pinned->result(), std::nullopt) << describe(pinned->result());
    const auto host = "pinned.test:" + std::to_string(server.port());
    EXPECT_EQ(pinned->body(), host) << "the request names the host, not the address";
    ASSERT_TRUE(pinned->head());
    EXPECT_EQ(pinned->headValue().peerClass, motrack::library::AddressClass::Private) << "the class of the address connected to";
    // The certificate is checked for the name: one for pinned.test does not serve wrong.test at the same address.
    const auto wrong = fetch(transport, local(server, "/a", "https", "wrong.test"));
    ASSERT_TRUE(waitFor(wrong));
    EXPECT_EQ(wrong->code(), ErrorCode::Tls) << describe(wrong->result());
    EXPECT_EQ(*names.lookups, 2);
}

TEST(LibraryQtTransport, ConnectsToAPrivateAddressOfANameOnlyAsThePolicyAllows)
{
    LoopbackServer server([](const RecordedRequest& request)
                          { return plain(QByteArray::fromStdString(request.header("host").value_or(""))); });
    Names names;
    names.addresses = {{"intranet.test", {QHostAddress(QStringLiteral("93.184.216.34")), QHostAddress::LocalHost}}};
    QtTransportOptions options;
    options.resolve = names.resolver();
    QtTransport transport(options);
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "intranet.test");
    consents.grant(ConsentKind::PlainHttp, "other.test");
    const auto url = local(server, "/a", "http", "intranet.test");
    // A remote document from a public address, and a local document without the user's consent: refused before any
    // connection, because one of the addresses is private.
    const auto remote = motrack::library::Origin::remoteDocument(
        allowedTarget("http://other.test/c.xml", motrack::library::Origin::user(), motrack::library::Purpose::Browse, consents),
        motrack::library::AddressClass::Public);
    const auto fromTheWeb = fetch(transport, url, BodyUse::Document, MAX_BYTES, consents, remote);
    ASSERT_TRUE(waitFor(fromTheWeb));
    ASSERT_TRUE(fromTheWeb->result());
    EXPECT_EQ(fromTheWeb->error().code, ErrorCode::Refused) << describe(fromTheWeb->result());
    EXPECT_EQ(fromTheWeb->error().refusal, RefusalReason::PrivateHost);
    const auto fromAFile = fetch(transport, url, BodyUse::Document, MAX_BYTES, consents, motrack::library::Origin::localDocument());
    ASSERT_TRUE(waitFor(fromAFile));
    ASSERT_TRUE(fromAFile->result());
    EXPECT_EQ(fromAFile->error().code, ErrorCode::Refused) << describe(fromAFile->result());
    EXPECT_EQ(fromAFile->error().consent, ConsentKind::PrivateHost);
    EXPECT_EQ(server.connections(), 0);
    // An origin without a record is the strictest.
    auto noOrigin = std::make_shared<Recorder>();
    transport.start(
        TransportRequest{.target = allowedTarget(url, motrack::library::Origin::user(), motrack::library::Purpose::Browse, consents),
                         .maxBytes = MAX_BYTES,
                         .consents = consents},
        noOrigin);
    ASSERT_TRUE(waitFor(noOrigin));
    EXPECT_EQ(noOrigin->code(), ErrorCode::Refused) << describe(noOrigin->result());
    EXPECT_EQ(server.connections(), 0);
}

TEST(LibraryQtTransport, TriesTheNextAddressOfANameWhenAConnectionFails)
{
    LoopbackServer server([](const RecordedRequest&) { return plain("reached"); });
    Names names;
    // The server listens on 127.0.0.1 only, so ::1 refuses the connection, has no route or drops it: the first two
    // end the attempt at once, the last at its share of the connect time.
    names.addresses = {{"pinned.test", {QHostAddress::LocalHostIPv6, QHostAddress::LocalHost}},
                       {"nowhere.test", {QHostAddress::LocalHostIPv6}}};
    QtTransportOptions options;
    options.resolve = names.resolver();
    options.connectTimeout = 3s;
    options.idleTimeout = 5s;
    // The system's proxy may exempt 127.0.0.1 and not ::1 (it did on CI's macOS runner), which sends the pinned ::1
    // request to the proxy (§4, Pinning); this test is about addresses alone.
    options.proxy = QNetworkProxy(QNetworkProxy::NoProxy);
    // Nothing else may answer at ::1 on the server's port.
    {
        QTcpServer probe;
        const bool free = probe.listen(QHostAddress::LocalHostIPv6, server.port());
        EXPECT_TRUE(free || probe.serverError() != QAbstractSocket::AddressInUseError) << "[::1]:" << server.port() << " is in use";
    }
    // What a plain socket meets at ::1 on the server's port, for the failure message.
    std::string atIpv6;
    {
        QTcpSocket socket;
        QElapsedTimer probing;
        probing.start();
        socket.connectToHost(QHostAddress::LocalHostIPv6, server.port());
        const bool connected = socket.waitForConnected(2000);
        atIpv6 = std::string(connected ? "connected to " + socket.peerAddress().toString().toStdString() : "not connected") + " (" +
                 socket.errorString().toStdString() + ", state " + std::to_string(static_cast<int>(socket.state())) + ", " +
                 std::to_string(probing.elapsed()) + " ms)";
        if (connected)
        {
            socket.write("GET / HTTP/1.0\r\n\r\n");
            socket.waitForReadyRead(1000);
            atIpv6 += " answered " + std::to_string(socket.bytesAvailable()) + " bytes";
        }
    }
    QtTransport transport(options);
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "pinned.test");
    consents.grant(ConsentKind::PlainHttp, "nowhere.test");
    QElapsedTimer clock;
    clock.start();
    const auto second = fetch(transport, local(server, "/a", "http", "pinned.test"), BodyUse::Document, MAX_BYTES, consents);
    ASSERT_TRUE(waitFor(second));
    const auto secondMs = clock.restart();
    EXPECT_EQ(second->result(), std::nullopt) << describe(second->result()) << "; the server had " << server.connections()
                                              << " connections and " << server.requests().size() << " requests in " << secondMs
                                              << " ms; a socket to [::1] was " << atIpv6;
    EXPECT_EQ(second->body(), "reached");
    const auto none = fetch(transport, local(server, "/a", "http", "nowhere.test"), BodyUse::Document, MAX_BYTES, consents);
    ASSERT_TRUE(waitFor(none));
    EXPECT_TRUE(none->code() == ErrorCode::Connection || none->code() == ErrorCode::Timeout)
        << describe(none->result()) << " in " << clock.elapsed() << " ms";
    EXPECT_EQ(server.requests().size(), 1U);
}

TEST(LibraryQtTransport, OneConnectDeadlineCoversEveryAddress)
{
    // A server that accepts and never answers, so the TLS handshake hangs, reached through both addresses of a name.
    LoopbackServer server([](const RecordedRequest&) { return plain("never"); }, std::nullopt, true);
    ASSERT_TRUE(server.listening());
    Names names;
    names.addresses = {{"localhost", {QHostAddress::LocalHost, QHostAddress::LocalHost}}};
    QtTransportOptions options;
    options.resolve = names.resolver();
    options.connectTimeout = 2s;
    QtTransport transport(options);
    QElapsedTimer elapsed;
    elapsed.start();
    const auto recorder = fetch(transport, local(server, "/a", "https", "localhost"));
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_EQ(recorder->code(), ErrorCode::Timeout) << describe(recorder->result());
    EXPECT_EQ(server.connections(), 2) << "each address gets a share";
    EXPECT_LT(elapsed.elapsed(), 3500) << "not a full connect timeout per address";
    // The error says how each address ended.
    const auto detail = recorder->result() ? recorder->result()->detail : std::string();
    EXPECT_NE(detail.find("addresses tried: 127.0.0.1: timed out ("), std::string::npos) << detail;
    EXPECT_NE(detail.find("; 127.0.0.1: timed out ("), std::string::npos) << detail;
}

TEST(LibraryQtTransport, ATransferStillQueuedWhenTheTransportIsDestroyedIsCancelled)
{
    // Whatever the thread reaches before the transport is destroyed hangs on a server that never answers.
    LoopbackServer server([](const RecordedRequest&) { return plain("never"); }, std::nullopt, true);
    ASSERT_TRUE(server.listening());
    Names names;
    names.addresses = {{"localhost", {QHostAddress::LocalHost}}};
    QtTransportOptions options;
    options.resolve = names.resolver();
    std::vector<std::shared_ptr<Recorder>> recorders;
    {
        QtTransport transport(options);
        for (int index = 0; index < 20; ++index)
        {
            recorders.push_back(fetch(transport, local(server, "/" + std::to_string(index), "https", "localhost")));
        }
    }
    for (const auto& recorder : recorders)
    {
        ASSERT_TRUE(recorder->done()) << "every receiver hears before the transport is gone";
        EXPECT_EQ(recorder->code(), ErrorCode::Cancelled) << describe(recorder->result());
    }
}

TEST(LibraryQtTransport, ANameWithoutAddressesIsADnsError)
{
    Names names;
    QtTransportOptions options;
    options.resolve = names.resolver();
    QtTransport transport(options);
    const auto recorder = fetch(transport, "https://unknown.test/a");
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_EQ(recorder->code(), ErrorCode::Dns) << describe(recorder->result());
}

TEST(LibraryQtTransport, LeavesTheNameToAProxy)
{
    LoopbackServer proxy([](const RecordedRequest&) { return plain("through the proxy"); });
    Names names;
    names.addresses = {{"example.test", {QHostAddress::LocalHost}}};
    QtTransportOptions options;
    options.proxy = QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.port());
    options.resolve = names.resolver();
    QtTransport transport(options);
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "example.test");
    const auto recorder = fetch(transport, "http://example.test/page.html", BodyUse::Document, MAX_BYTES, consents);
    ASSERT_TRUE(waitFor(recorder));
    EXPECT_EQ(recorder->result(), std::nullopt) << describe(recorder->result());
    ASSERT_EQ(proxy.requests().size(), 1U);
    EXPECT_EQ(proxy.requests()[0].target, "http://example.test/page.html") << "the proxy gets the name";
    EXPECT_EQ(*names.lookups, 0);
    ASSERT_TRUE(recorder->head());
    EXPECT_EQ(recorder->headValue().peerClass, motrack::library::AddressClass::Public) << "the class of the spelling";
}

TEST(LibraryQtTransport, ReadsTheTargetAsThePolicyDid)
{
    for (const char* text : {"https://example.org/a.trk",
                             "https://EXAMPLE.org:443/a",
                             "http://192.168.1.2:8080/x?y",
                             "https://[::1]/a",
                             "https://[::7f00:1]:8443/a",
                             "https://[fe80::1%25eth0]/a",
                             "https://xn--bcher-kva.example/a",
                             "https://example.org/a.trz!/b.html"})
    {
        const auto target = allowedTarget(text);
        const auto url = motrack::library_service::requestUrl(target);
        if (!url)
        {
            ADD_FAILURE() << text << " as " << target.location();
            continue;
        }
        EXPECT_EQ(url->port(url->scheme() == QStringLiteral("https") ? 443 : 80), target.port().value_or(0)) << text;
    }
    // The archive member is never part of the request: the archive is fetched.
    const auto member = allowedTarget("https://example.org/a.trz!/b.html");
    EXPECT_EQ(motrack::library_service::requestUrl(member).value_or(QUrl()).toString().toStdString(), "https://example.org/a.trz");
}

} // namespace
