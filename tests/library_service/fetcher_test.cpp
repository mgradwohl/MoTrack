// Fetcher over the scripted transport: redirects decided by the access policy, the status, the size bound, the
// length and coding checks, cancellation and stale events (slice I6.5a of docs/library-browser.md).

#include "fake_transport.hpp"
#include "library/limits.hpp"
#include "library_service/test_support.hpp"
#include "library_service/transport.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

using motrack::library::AddressClass;
using motrack::library::RefusalReason;
using motrack::library_service::BodyUse;
using motrack::library_service::ErrorCode;
using motrack::library_service::Fetcher;
using motrack::library_service::LibraryError;
using motrack::library_service::ResponseHead;
using motrack::library_service::TransportRequest;
using motrack::library_service::testing::allowedTarget;
using motrack::library_service::testing::describe;
using motrack::library_service::testing::FakeResponse;
using motrack::library_service::testing::FakeTransport;
using motrack::library_service::testing::Recorder;

constexpr std::uint64_t MAX_BYTES = 1000;

FakeResponse ok(std::string body, std::optional<std::uint64_t> length = std::nullopt)
{
    FakeResponse response{.head = ResponseHead{.status = 200, .contentLength = length}};
    response.chunks.push_back(std::move(body));
    return response;
}

FakeResponse redirect(int status, std::string location)
{
    return FakeResponse{.head = ResponseHead{.status = status, .location = std::move(location)}, .chunks = {"moved"}};
}

struct Run
{
    std::shared_ptr<Recorder> recorder = std::make_shared<Recorder>();
    motrack::library_service::TransferId id = 0;
};

Run start(Fetcher& fetcher, const std::string& url, BodyUse use = BodyUse::Document, std::uint64_t maxBytes = MAX_BYTES)
{
    Run run;
    run.id = fetcher.start(TransportRequest{.target = allowedTarget(url), .use = use, .maxBytes = maxBytes}, run.recorder);
    return run;
}

TEST(LibraryFetcher, DeliversTheResponseAndItsTarget)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    const auto target = allowedTarget("https://example.org/a.xml");
    auto response = ok("abc", 6);
    response.chunks.emplace_back("def");
    transport.respond(target.location(), response);
    const auto run = start(fetcher, "https://example.org/a.xml");
    EXPECT_FALSE(run.recorder->done()) << "nothing is delivered inside start";
    transport.run();
    ASSERT_TRUE(run.recorder->done());
    EXPECT_EQ(run.recorder->result(), std::nullopt) << describe(run.recorder->result());
    ASSERT_TRUE(run.recorder->head());
    EXPECT_EQ(run.recorder->headValue().status, 200);
    EXPECT_EQ(run.recorder->headValue().finalTarget, target);
    EXPECT_EQ(run.recorder->body(), "abcdef");
    EXPECT_EQ(run.recorder->finishes(), 1);
}

TEST(LibraryFetcher, FollowsAllowedRedirectsAndReportsTheLastTarget)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    for (const int status : {301, 302, 303, 307, 308})
    {
        const auto first = allowedTarget("https://example.org/first");
        const auto second = allowedTarget("https://example.org/second");
        const auto third = allowedTarget("https://other.example.net/third");
        transport.respond(first.location(), redirect(status, "https://example.org/second"));
        transport.respond(second.location(), redirect(status, "https://other.example.net/third"));
        transport.respond(third.location(), ok("done"));
        const auto run = start(fetcher, "https://example.org/first");
        transport.run();
        ASSERT_TRUE(run.recorder->done()) << status;
        EXPECT_EQ(run.recorder->result(), std::nullopt) << status << ": " << describe(run.recorder->result());
        EXPECT_EQ(run.recorder->heads(), 1) << "only the last response is delivered";
        ASSERT_TRUE(run.recorder->head());
        const auto final = run.recorder->headValue().finalTarget;
        if (!final)
        {
            ADD_FAILURE() << "no final target";
            continue;
        }
        EXPECT_EQ(final->text(), third.text());
        EXPECT_EQ(final->redirectsFollowed(), 2U);
        EXPECT_EQ(run.recorder->body(), "done") << "no body of a redirect is delivered";
    }
    EXPECT_EQ(transport.running(), 0U);
}

TEST(LibraryFetcher, RefusesRedirectsThePolicyRefuses)
{
    struct Case
    {
        std::string from;
        std::string location;
        RefusalReason reason;
        /// A scheme the policy knows nothing of is refused for that before it is judged as a redirect.
        RefusalReason orReason = reason;
    };
    const std::vector<Case> cases = {
        {.from = "https://example.org/a", .location = "file:///C:/Windows/win.ini", .reason = RefusalReason::RedirectNotWeb},
        {.from = "https://example.org/a",
         .location = "data:text/html,x",
         .reason = RefusalReason::RedirectNotWeb,
         .orReason = RefusalReason::UnsupportedScheme},
        {.from = "https://example.org/a",
         .location = "qrc:/x",
         .reason = RefusalReason::RedirectNotWeb,
         .orReason = RefusalReason::UnsupportedScheme},
        {.from = "https://example.org/a", .location = "//server/share/x.trk", .reason = RefusalReason::RedirectNotWeb},
        {.from = "https://example.org/a", .location = "https://10.0.0.1/a", .reason = RefusalReason::PrivateHost},
        {.from = "https://example.org/a", .location = "https://localhost/a", .reason = RefusalReason::PrivateHost},
        {.from = "https://example.org/a", .location = "http://example.org/a", .reason = RefusalReason::InsecureDowngrade},
        {.from = "http://192.168.1.2/a", .location = "http://192.168.1.3/a", .reason = RefusalReason::PrivateHost},
    };
    for (const auto& item : cases)
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        transport.respond(allowedTarget(item.from).location(), redirect(302, item.location));
        const auto run = start(fetcher, item.from);
        transport.run();
        ASSERT_TRUE(run.recorder->done()) << item.location;
        const auto result = run.recorder->result();
        ASSERT_TRUE(result) << item.location;
        const auto error = run.recorder->error();
        EXPECT_EQ(error.code, ErrorCode::Refused) << item.location << ": " << describe(result);
        EXPECT_TRUE(error.refusal == item.reason || error.refusal == item.orReason) << item.location << ": " << describe(result);
        EXPECT_EQ(run.recorder->heads(), 0);
        EXPECT_EQ(transport.requests().size(), 1U) << item.location;
    }
}

TEST(LibraryFetcher, FollowsAtMostFiveRedirects)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    for (unsigned hop = 0; hop <= motrack::library::limits::MAX_REDIRECTS; ++hop)
    {
        transport.respond(allowedTarget("https://example.org/" + std::to_string(hop)).location(),
                          redirect(302, "https://example.org/" + std::to_string(hop + 1)));
    }
    const auto run = start(fetcher, "https://example.org/0");
    transport.run();
    ASSERT_TRUE(run.recorder->result());
    EXPECT_EQ(run.recorder->error().refusal, RefusalReason::TooManyRedirects) << describe(run.recorder->result());
    EXPECT_EQ(transport.requests().size(), motrack::library::limits::MAX_REDIRECTS + 1);
}

TEST(LibraryFetcher, ARedirectFromAPrivateAddressMayStayOnItsHost)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    const auto first = allowedTarget("http://192.168.1.2/a");
    FakeResponse moved = redirect(302, "http://192.168.1.2/b");
    moved.head.peerClass = AddressClass::Private;
    transport.respond(first.location(), moved);
    transport.respond(allowedTarget("http://192.168.1.2/b").location(), ok("b"));
    const auto run = start(fetcher, "http://192.168.1.2/a");
    transport.run();
    EXPECT_EQ(run.recorder->result(), std::nullopt) << describe(run.recorder->result());
    EXPECT_EQ(run.recorder->body(), "b");
}

TEST(LibraryFetcher, StatusesThatAreNotSuccessEndTheTransfer)
{
    const std::vector<std::pair<int, ErrorCode>> cases = {
        {404, ErrorCode::HttpStatus},
        {500, ErrorCode::HttpStatus},
        {304, ErrorCode::HttpStatus},
        {302, ErrorCode::HttpStatus}, // A redirect without a Location.
        {401, ErrorCode::Authentication},
        {407, ErrorCode::Proxy},
    };
    for (const auto& [status, code] : cases)
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        transport.respond(allowedTarget("https://example.org/a").location(),
                          FakeResponse{.head = ResponseHead{.status = status}, .chunks = {"error page"}});
        const auto run = start(fetcher, "https://example.org/a");
        transport.run();
        ASSERT_TRUE(run.recorder->result()) << status;
        EXPECT_EQ(run.recorder->error().code, code) << status;
        EXPECT_EQ(run.recorder->error().httpStatus, status);
        EXPECT_EQ(run.recorder->error().host, "example.org");
        EXPECT_EQ(run.recorder->heads(), 0);
        EXPECT_EQ(run.recorder->body(), "");
    }
}

TEST(LibraryFetcher, BoundsTheBody)
{
    // A declared length above the bound ends the transfer before any byte.
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        transport.respond(allowedTarget("https://example.org/a").location(), ok(std::string(10, 'x'), MAX_BYTES + 1));
        const auto run = start(fetcher, "https://example.org/a");
        transport.run();
        EXPECT_EQ(run.recorder->code(), ErrorCode::TooLarge);
        EXPECT_EQ(run.recorder->heads(), 0);
    }
    // Exactly the bound is accepted; one byte more is not, and is not delivered.
    for (const std::uint64_t size : {MAX_BYTES, MAX_BYTES + 1})
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        FakeResponse response{.head = ResponseHead{.status = 200}};
        response.chunks = {std::string(MAX_BYTES - 1, 'x'), std::string(size - (MAX_BYTES - 1), 'y')};
        transport.respond(allowedTarget("https://example.org/a").location(), response);
        const auto run = start(fetcher, "https://example.org/a");
        transport.run();
        EXPECT_LE(run.recorder->body().size(), MAX_BYTES);
        if (size == MAX_BYTES)
        {
            EXPECT_EQ(run.recorder->result(), std::nullopt) << describe(run.recorder->result());
            EXPECT_EQ(run.recorder->body().size(), MAX_BYTES);
        }
        else
        {
            EXPECT_EQ(run.recorder->code(), ErrorCode::TooLarge);
            EXPECT_EQ(run.recorder->body().size(), MAX_BYTES - 1);
        }
    }
}

TEST(LibraryFetcher, ChecksTheLengthAndTheCoding)
{
    struct Case
    {
        BodyUse use;
        std::string encoding;
        std::optional<std::uint64_t> length;
        std::optional<ErrorCode> code;
    };
    const std::vector<Case> cases = {
        {.use = BodyUse::Download, .encoding = "", .length = 3, .code = std::nullopt},
        {.use = BodyUse::Download, .encoding = "", .length = 4, .code = ErrorCode::UnexpectedContent},
        {.use = BodyUse::Download, .encoding = "", .length = 2, .code = ErrorCode::UnexpectedContent},
        {.use = BodyUse::Download, .encoding = "gzip", .length = 3, .code = ErrorCode::UnexpectedContent},
        {.use = BodyUse::Download, .encoding = "", .length = std::nullopt, .code = std::nullopt},
        {.use = BodyUse::Document, .encoding = "", .length = 4, .code = ErrorCode::UnexpectedContent},
        // A coded length is the coded body's: it is not compared with the decoded bytes.
        {.use = BodyUse::Document, .encoding = "gzip", .length = 2, .code = std::nullopt},
        {.use = BodyUse::Document, .encoding = "deflate", .length = MAX_BYTES + 5, .code = std::nullopt},
    };
    for (const auto& item : cases)
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        auto response = ok("abc", item.length);
        response.head.contentEncoding = item.encoding;
        transport.respond(allowedTarget("https://example.org/a").location(), response);
        const auto run = start(fetcher, "https://example.org/a", item.use);
        transport.run();
        EXPECT_EQ(run.recorder->code(), item.code)
            << item.encoding << " " << item.length.value_or(0) << ": " << describe(run.recorder->result());
    }
}

TEST(LibraryFetcher, PassesOnTheTransportsErrorWithItsHost)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    transport.respond(allowedTarget("https://example.org/a").location(),
                      FakeResponse{.error = LibraryError{.code = ErrorCode::Tls, .detail = "certificate"}, .noHead = true});
    const auto run = start(fetcher, "https://example.org/a");
    transport.run();
    ASSERT_TRUE(run.recorder->result());
    EXPECT_EQ(run.recorder->error().code, ErrorCode::Tls);
    EXPECT_EQ(run.recorder->error().host, "example.org");
    EXPECT_EQ(run.recorder->error().detail, "certificate");
}

TEST(LibraryFetcher, ASuccessWithoutAResponseIsAProtocolError)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    transport.respond(allowedTarget("https://example.org/a").location(), FakeResponse{.noHead = true});
    const auto run = start(fetcher, "https://example.org/a");
    transport.run();
    EXPECT_EQ(run.recorder->code(), ErrorCode::Protocol);
}

TEST(LibraryFetcher, CancelsAtEveryStage)
{
    // While the response stalls.
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        auto response = ok("part");
        response.stall = true;
        transport.respond(allowedTarget("https://example.org/a").location(), response);
        const auto run = start(fetcher, "https://example.org/a");
        transport.run();
        EXPECT_FALSE(run.recorder->done());
        EXPECT_EQ(run.recorder->body(), "part");
        fetcher.abort(run.id);
        transport.run();
        EXPECT_EQ(run.recorder->code(), ErrorCode::Cancelled);
        EXPECT_EQ(run.recorder->finishes(), 1);
        fetcher.abort(run.id);
        transport.run();
        EXPECT_EQ(run.recorder->finishes(), 1) << "aborting a finished transfer does nothing";
    }
    // Before the first event.
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        const auto run = start(fetcher, "https://example.org/a");
        fetcher.abort(run.id);
        transport.run();
        EXPECT_EQ(run.recorder->code(), ErrorCode::Cancelled);
        EXPECT_EQ(run.recorder->heads(), 0);
    }
    // Between two hops of a redirect: the next hop is not fetched.
    {
        FakeTransport transport;
        Fetcher fetcher(transport);
        transport.respond(allowedTarget("https://example.org/a").location(), redirect(302, "https://example.org/b"));
        transport.respond(allowedTarget("https://example.org/b").location(), ok("b"));
        const auto run = start(fetcher, "https://example.org/a");
        transport.step(); // The redirect: its hop ends and the next one starts.
        ASSERT_EQ(transport.requests().size(), 2U);
        fetcher.abort(run.id);
        transport.run();
        EXPECT_EQ(run.recorder->code(), ErrorCode::Cancelled);
        EXPECT_EQ(run.recorder->heads(), 0);
        EXPECT_EQ(run.recorder->body(), "");
        EXPECT_EQ(transport.running(), 0U);
    }
}

TEST(LibraryFetcher, AReceiverMayCancelItsOwnTransfer)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    auto response = ok("first");
    response.chunks.emplace_back("second");
    transport.respond(allowedTarget("https://example.org/a").location(), response);
    class CancelAfterFirstChunk final : public motrack::library_service::TransferReceiver
    {
      public:
        explicit CancelAfterFirstChunk(Fetcher& fetcher) : m_Fetcher(fetcher)
        {}
        void head(const ResponseHead&) override
        {}
        void body(std::string_view bytes) override
        {
            received += bytes;
            m_Fetcher.abort(id);
        }
        void finished(const std::optional<LibraryError>& error) override
        {
            result = error;
            ++finishes;
        }
        motrack::library_service::TransferId id = 0;
        std::string received;
        std::optional<LibraryError> result;
        int finishes = 0;

      private:
        Fetcher& m_Fetcher;
    };
    const auto receiver = std::make_shared<CancelAfterFirstChunk>(fetcher);
    receiver->id = fetcher.start(TransportRequest{.target = allowedTarget("https://example.org/a"), .maxBytes = MAX_BYTES}, receiver);
    transport.run();
    EXPECT_EQ(receiver->received, "first");
    ASSERT_TRUE(receiver->result);
    EXPECT_EQ(receiver->result.value_or(LibraryError{}).code, ErrorCode::Cancelled);
    EXPECT_EQ(receiver->finishes, 1);
}

TEST(LibraryFetcher, OfflineEndsEveryTransfer)
{
    FakeTransport transport;
    Fetcher fetcher(transport);
    auto response = ok("part");
    response.stall = true;
    transport.respond(allowedTarget("https://example.org/a").location(), response);
    const auto running = start(fetcher, "https://example.org/a");
    transport.run();
    fetcher.setOffline(true);
    const auto later = start(fetcher, "https://example.org/a");
    transport.run();
    EXPECT_EQ(running.recorder->code(), ErrorCode::Offline);
    EXPECT_EQ(later.recorder->code(), ErrorCode::Offline);
    fetcher.setOffline(false);
    const auto online = start(fetcher, "https://example.org/a");
    transport.run();
    EXPECT_FALSE(online.recorder->done()) << "back online, the request is made again";
    EXPECT_EQ(online.recorder->body(), "part");
}

TEST(LibraryFetcher, DestroyingTheFetcherCancelsItsTransfers)
{
    FakeTransport transport;
    auto response = ok("part");
    response.stall = true;
    transport.respond(allowedTarget("https://example.org/a").location(), response);
    auto recorder = std::make_shared<Recorder>();
    {
        Fetcher fetcher(transport);
        fetcher.start(TransportRequest{.target = allowedTarget("https://example.org/a"), .maxBytes = MAX_BYTES}, recorder);
        transport.run();
    }
    transport.run();
    EXPECT_EQ(recorder->code(), ErrorCode::Cancelled);
    EXPECT_EQ(transport.running(), 0U);
}

} // namespace

namespace
{

/// A transport whose worker answers before `start` has returned: it delivers the head from inside `start`, as another
/// thread could, and then keeps the transfer open until it is aborted.
class EagerTransport final : public motrack::library_service::Transport
{
  public:
    explicit EagerTransport(ResponseHead head) : m_Head(std::move(head))
    {}

    motrack::library_service::TransferId start(TransportRequest,
                                               std::shared_ptr<motrack::library_service::TransferReceiver> receiver) override
    {
        const auto id = ++m_Started;
        m_Receivers.emplace(id, receiver);
        receiver->head(m_Head);
        return id;
    }

    void abort(motrack::library_service::TransferId id) override
    {
        m_Aborted.push_back(id);
        if (const auto found = m_Receivers.find(id); found != m_Receivers.end())
        {
            const auto receiver = found->second;
            m_Receivers.erase(found);
            receiver->finished(LibraryError{.code = ErrorCode::Cancelled});
        }
    }

    void setOffline(bool) override
    {}

    [[nodiscard]] const std::vector<motrack::library_service::TransferId>& aborted() const noexcept
    {
        return m_Aborted;
    }

  private:
    ResponseHead m_Head;
    motrack::library_service::TransferId m_Started = 0;
    std::map<motrack::library_service::TransferId, std::shared_ptr<motrack::library_service::TransferReceiver>> m_Receivers;
    std::vector<motrack::library_service::TransferId> m_Aborted;
};

TEST(LibraryFetcher, EndsAHopThatAnsweredBeforeItWasRegistered)
{
    // A failure decided from the head: the hop must be aborted, or a server that keeps sending would hold the result.
    EagerTransport failing(ResponseHead{.status = 500});
    {
        Fetcher fetcher(failing);
        const auto recorder = std::make_shared<Recorder>();
        fetcher.start(TransportRequest{.target = allowedTarget("https://example.org/a"), .maxBytes = 1'000}, recorder);
        EXPECT_EQ(failing.aborted().size(), 1U);
        ASSERT_TRUE(recorder->done());
        EXPECT_EQ(recorder->code(), ErrorCode::HttpStatus) << describe(recorder->result());
    }
    // A redirect decided from the head: the hop is aborted so that the next one starts.
    EagerTransport redirecting(ResponseHead{.status = 302, .location = "https://example.org/b"});
    {
        Fetcher fetcher(redirecting);
        const auto recorder = std::make_shared<Recorder>();
        fetcher.start(TransportRequest{.target = allowedTarget("https://example.org/a"), .maxBytes = 1'000}, recorder);
        EXPECT_GE(redirecting.aborted().size(), 1U) << "the first hop ends";
    }
}

} // namespace
