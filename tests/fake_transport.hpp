#pragma once

#include "library_service/transport.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// A scripted `Transport` for tests of the library services (docs/library-browser.md §9): responses come from a
/// table keyed by `CheckedTarget::location()`, and nothing reaches a network. Events are delivered by `run`, on the
/// calling thread and never inside `start`, so a test decides when they happen.
namespace motrack::library_service::testing
{

struct FakeResponse
{
    /// `finalTarget` is set by `Fetcher`; the fake leaves it empty.
    ResponseHead head{};
    std::vector<std::string> chunks{};
    /// Delivered as the result after the body; none for success.
    std::optional<LibraryError> error{};
    /// No head: the transfer ends with `error` at once.
    bool noHead = false;
    /// The transfer never ends unless it is aborted or the transport goes offline.
    bool stall = false;
};

class FakeTransport final : public Transport
{
  public:
    /// The answer to every request for `location`. A location without one gets 404.
    void respond(const std::string& location, FakeResponse response)
    {
        m_Responses[location] = std::move(response);
    }

    TransferId start(TransportRequest request, std::shared_ptr<TransferReceiver> receiver) override
    {
        const auto id = m_Next++;
        m_Requests.push_back(request);
        m_Transfers.emplace(id, Transfer{.request = std::move(request), .receiver = std::move(receiver)});
        m_Pending.push_back(id);
        return id;
    }

    void abort(TransferId id) override
    {
        if (const auto found = m_Transfers.find(id); found != m_Transfers.end())
        {
            found->second.aborted = true;
            m_Pending.push_back(id);
        }
    }

    void setOffline(bool offline) override
    {
        m_Offline = offline;
        if (offline)
        {
            for (auto& [id, transfer] : m_Transfers)
            {
                transfer.offlined = true;
                m_Pending.push_back(id);
            }
        }
    }

    /// Delivers every event that is due, including those of transfers started meanwhile. Stalled transfers wait.
    void run()
    {
        while (!m_Pending.empty())
        {
            const auto id = m_Pending.front();
            m_Pending.pop_front();
            if (m_Transfers.contains(id))
            {
                deliver(id);
            }
        }
    }

    /// Delivers the events of the oldest transfer that has any.
    void step()
    {
        while (!m_Pending.empty())
        {
            const auto id = m_Pending.front();
            m_Pending.pop_front();
            if (m_Transfers.contains(id))
            {
                deliver(id);
                return;
            }
        }
    }

    /// Every request started, in order.
    [[nodiscard]] const std::vector<TransportRequest>& requests() const noexcept
    {
        return m_Requests;
    }
    /// Transfers started and not finished.
    [[nodiscard]] std::size_t running() const noexcept
    {
        return m_Transfers.size();
    }

  private:
    struct Transfer
    {
        TransportRequest request;
        std::shared_ptr<TransferReceiver> receiver{};
        bool aborted = false;
        bool offlined = false;
        bool headSent = false;
        std::size_t nextChunk = 0;
    };

    void finish(TransferId id, const std::optional<LibraryError>& error)
    {
        const auto receiver = m_Transfers.at(id).receiver;
        m_Transfers.erase(id);
        receiver->finished(error);
    }

    void deliver(TransferId id)
    {
        auto* transfer = &m_Transfers.at(id);
        const auto host = transfer->request.target.host();
        if (transfer->offlined || (m_Offline && !transfer->headSent))
        {
            finish(id, LibraryError{.code = ErrorCode::Offline, .host = host});
            return;
        }
        if (transfer->aborted)
        {
            finish(id, LibraryError{.code = ErrorCode::Cancelled, .host = host});
            return;
        }
        const auto found = m_Responses.find(transfer->request.target.location());
        const auto response = found != m_Responses.end() ? found->second : FakeResponse{.head = ResponseHead{.status = 404}};
        if (response.noHead)
        {
            finish(id, response.error);
            return;
        }
        if (!transfer->headSent)
        {
            transfer->headSent = true;
            const auto receiver = transfer->receiver;
            receiver->head(response.head);
            transfer = refind(id);
            if (transfer == nullptr || transfer->aborted)
            {
                if (transfer != nullptr)
                {
                    finish(id, LibraryError{.code = ErrorCode::Cancelled, .host = host});
                }
                return;
            }
        }
        while (transfer->nextChunk < response.chunks.size())
        {
            const auto& chunk = response.chunks[transfer->nextChunk++];
            const auto receiver = transfer->receiver;
            receiver->body(chunk);
            transfer = refind(id);
            if (transfer == nullptr || transfer->aborted)
            {
                if (transfer != nullptr)
                {
                    finish(id, LibraryError{.code = ErrorCode::Cancelled, .host = host});
                }
                return;
            }
        }
        if (!response.stall)
        {
            finish(id, response.error);
        }
    }

    Transfer* refind(TransferId id)
    {
        const auto found = m_Transfers.find(id);
        return found != m_Transfers.end() ? &found->second : nullptr;
    }

    TransferId m_Next = 1;
    bool m_Offline = false;
    std::map<std::string, FakeResponse> m_Responses;
    std::map<TransferId, Transfer> m_Transfers;
    std::deque<TransferId> m_Pending;
    std::vector<TransportRequest> m_Requests;
};

} // namespace motrack::library_service::testing
