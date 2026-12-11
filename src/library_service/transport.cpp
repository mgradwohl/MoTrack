#include "library_service/transport.hpp"

#include <map>
#include <mutex>
#include <utility>
#include <variant>
#include <vector>

namespace motrack::library_service
{
namespace
{

bool isRedirect(int status) noexcept
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool isSuccess(int status) noexcept
{
    return status >= 200 && status <= 299;
}

LibraryError statusError(int status)
{
    constexpr int UNAUTHORIZED = 401;
    constexpr int PROXY_AUTHENTICATION = 407;
    if (status == UNAUTHORIZED)
    {
        return LibraryError{.code = ErrorCode::Authentication, .httpStatus = status};
    }
    if (status == PROXY_AUTHENTICATION)
    {
        return LibraryError{.code = ErrorCode::Proxy, .httpStatus = status};
    }
    return LibraryError{.code = ErrorCode::HttpStatus, .httpStatus = status};
}

library::RefusalReason refusalOf(const library::Decision& decision)
{
    if (const auto* refused = std::get_if<library::Refused>(&decision))
    {
        return refused->reason;
    }
    // A redirect is never asked about: a consent or a confirmation would be a refusal anyway.
    return std::holds_alternative<library::ConsentNeeded>(decision) ? library::RefusalReason::RedirectWithoutConsent
                                                                    : library::RefusalReason::RedirectNotWeb;
}

} // namespace

struct Fetcher::Core
{
    struct Transfer
    {
        Transfer(TransportRequest request, std::shared_ptr<TransferReceiver> receiver)
            : request(std::move(request)), receiver(std::move(receiver))
        {}

        TransportRequest request; ///< Its target is the current hop's.
        std::shared_ptr<TransferReceiver> receiver;
        unsigned hop = 0;
        TransferId innerId = 0;
        bool innerStarted = false;
        bool cancelled = false;
        bool headDelivered = false;
        std::uint64_t delivered = 0;
        std::optional<std::uint64_t> expectedLength;
        /// Set when a response ended the hop: the redirect to follow, or the error to report.
        std::optional<library::CheckedTarget> next;
        library::AddressClass redirectFrom = library::AddressClass::Public;
        std::optional<LibraryError> failure;
    };

    class Hop final : public TransferReceiver
    {
      public:
        Hop(std::shared_ptr<Core> core, TransferId id, unsigned hop) : m_Core(std::move(core)), m_Id(id), m_Hop(hop)
        {}
        void head(const ResponseHead& head) override
        {
            m_Core->head(m_Id, m_Hop, head);
        }
        void body(std::string_view bytes) override
        {
            m_Core->body(m_Id, m_Hop, bytes);
        }
        void finished(const std::optional<LibraryError>& error) override
        {
            m_Core->finished(m_Id, m_Hop, error);
        }

      private:
        std::shared_ptr<Core> m_Core;
        TransferId m_Id;
        unsigned m_Hop;
    };

    explicit Core(Transport& inner) : inner(inner)
    {}

    Transport& inner;
    std::mutex mutex;
    TransferId nextId = 1;
    bool closed = false;
    std::map<TransferId, std::shared_ptr<Transfer>> transfers;
    std::weak_ptr<Core> self;

    /// The transfer of `id` while `hop` is its current hop; null for a stale event. Call with the lock held.
    std::shared_ptr<Transfer> current(TransferId id, unsigned hop)
    {
        const auto found = transfers.find(id);
        if (found == transfers.end() || found->second->hop != hop)
        {
            return nullptr;
        }
        return found->second;
    }

    /// Ends the current hop early with `failure`; its own `finished` then reports it.
    void fail(Transfer& transfer, LibraryError failure, std::unique_lock<std::mutex>& lock)
    {
        failure.host = transfer.request.target.host();
        transfer.failure = std::move(failure);
        abortInner(transfer, lock);
    }

    void abortInner(const Transfer& transfer, std::unique_lock<std::mutex>& lock)
    {
        const auto innerId = transfer.innerId;
        const bool started = transfer.innerStarted;
        lock.unlock();
        if (started)
        {
            inner.abort(innerId);
        }
        lock.lock();
    }

    void startHop(TransferId id)
    {
        std::unique_lock lock(mutex);
        const auto found = transfers.find(id);
        if (found == transfers.end())
        {
            return;
        }
        const auto transfer = found->second;
        auto request = transfer->request;
        const auto hop = transfer->hop;
        lock.unlock();
        const auto innerId = inner.start(std::move(request), std::make_shared<Hop>(self.lock(), id, hop));
        lock.lock();
        if (transfer->hop != hop)
        {
            return;
        }
        transfer->innerId = innerId;
        transfer->innerStarted = true;
        // The inner transport may have answered on its own thread before `start` returned: a failure or a redirect
        // decided then could not abort it yet.
        if (transfer->cancelled || closed || transfer->failure || transfer->next)
        {
            abortInner(*transfer, lock);
        }
    }

    void head(TransferId id, unsigned hop, const ResponseHead& head)
    {
        std::unique_lock lock(mutex);
        const auto transfer = current(id, hop);
        if (!transfer || transfer->cancelled || transfer->failure || transfer->next || transfer->headDelivered)
        {
            return;
        }
        const auto& target = transfer->request.target;
        if (isRedirect(head.status) && !head.location.empty())
        {
            const auto decision = library::decideAccess(library::Origin::redirect(target, head.peerClass),
                                                        library::TargetReference::redirectLocation(head.location),
                                                        target.purpose(),
                                                        transfer->request.consents);
            if (const auto* allowed = std::get_if<library::Allowed>(&decision))
            {
                transfer->next = allowed->target;
                transfer->redirectFrom = head.peerClass;
                abortInner(*transfer, lock);
            }
            else
            {
                fail(*transfer, LibraryError{.code = ErrorCode::Refused, .refusal = refusalOf(decision)}, lock);
            }
            return;
        }
        if (!isSuccess(head.status))
        {
            fail(*transfer, statusError(head.status), lock);
            return;
        }
        const bool coded = !head.contentEncoding.empty();
        if (coded && transfer->request.use == BodyUse::Download)
        {
            fail(*transfer, LibraryError{.code = ErrorCode::UnexpectedContent, .detail = "content coding on a download"}, lock);
            return;
        }
        if (!coded && head.contentLength && *head.contentLength > transfer->request.maxBytes)
        {
            fail(*transfer, LibraryError{.code = ErrorCode::TooLarge}, lock);
            return;
        }
        transfer->expectedLength = coded ? std::nullopt : head.contentLength;
        transfer->headDelivered = true;
        auto delivered = head;
        delivered.finalTarget = target;
        const auto receiver = transfer->receiver;
        lock.unlock();
        receiver->head(delivered);
    }

    void body(TransferId id, unsigned hop, std::string_view bytes)
    {
        std::unique_lock lock(mutex);
        const auto transfer = current(id, hop);
        if (!transfer || transfer->cancelled || transfer->failure || transfer->next || !transfer->headDelivered || bytes.empty())
        {
            return;
        }
        if (bytes.size() > transfer->request.maxBytes - transfer->delivered)
        {
            fail(*transfer, LibraryError{.code = ErrorCode::TooLarge}, lock);
            return;
        }
        transfer->delivered += bytes.size();
        const auto receiver = transfer->receiver;
        lock.unlock();
        receiver->body(bytes);
    }

    void finished(TransferId id, unsigned hop, const std::optional<LibraryError>& error)
    {
        std::unique_lock lock(mutex);
        const auto transfer = current(id, hop);
        if (!transfer)
        {
            return;
        }
        std::optional<LibraryError> result;
        const auto host = transfer->request.target.host();
        if (transfer->cancelled || closed)
        {
            result = LibraryError{.code = ErrorCode::Cancelled, .host = host};
        }
        else if (transfer->failure)
        {
            result = transfer->failure;
        }
        else if (transfer->next)
        {
            transfer->request.origin = library::Origin::redirect(transfer->request.target, transfer->redirectFrom);
            transfer->request.target = *std::move(transfer->next);
            transfer->next.reset();
            transfer->innerStarted = false;
            ++transfer->hop;
            lock.unlock();
            startHop(id);
            return;
        }
        else if (error)
        {
            result = error;
            if (result->host.empty())
            {
                result->host = host;
            }
        }
        else if (!transfer->headDelivered)
        {
            result = LibraryError{.code = ErrorCode::Protocol, .host = host, .detail = "no response"};
        }
        else if (transfer->expectedLength && *transfer->expectedLength != transfer->delivered)
        {
            result = LibraryError{.code = ErrorCode::UnexpectedContent, .host = host, .detail = "body length differs from Content-Length"};
        }
        const auto receiver = transfer->receiver;
        transfers.erase(id);
        lock.unlock();
        receiver->finished(result);
    }
};

Fetcher::Fetcher(Transport& inner) : m_Core(std::make_shared<Core>(inner))
{
    m_Core->self = m_Core;
}

Fetcher::~Fetcher()
{
    std::vector<TransferId> running;
    {
        const std::scoped_lock lock(m_Core->mutex);
        m_Core->closed = true;
        for (const auto& [id, transfer] : m_Core->transfers)
        {
            if (transfer->innerStarted)
            {
                running.push_back(transfer->innerId);
            }
        }
    }
    for (const auto innerId : running)
    {
        m_Core->inner.abort(innerId);
    }
}

TransferId Fetcher::start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver)
{
    TransferId id = 0;
    {
        const std::scoped_lock lock(m_Core->mutex);
        id = m_Core->nextId++;
        m_Core->transfers.emplace(id, std::make_shared<Core::Transfer>(std::move(request), std::move(receiver)));
    }
    m_Core->startHop(id);
    return id;
}

void Fetcher::abort(TransferId id)
{
    std::unique_lock lock(m_Core->mutex);
    const auto found = m_Core->transfers.find(id);
    if (found == m_Core->transfers.end() || found->second->cancelled)
    {
        return;
    }
    found->second->cancelled = true;
    const auto transfer = found->second;
    m_Core->abortInner(*transfer, lock);
}

void Fetcher::setOffline(bool offline)
{
    m_Core->inner.setOffline(offline);
}

} // namespace motrack::library_service
