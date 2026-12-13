#pragma once

#include "library/access_policy.hpp"
#include "library_service/transport.hpp"

#include <QStringList>
#include <gtest/gtest.h>

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace motrack::library_service::testing
{

/// The cache tests run this program again as another process that shares a cache folder: `--cache-writer <folder>
/// <number>` stores entries and `--cache-crash <folder>` ends while it holds the lock. Returns the exit code.
int runCacheProcess(const QStringList& arguments);

/// The target the policy allows for `text` named by `origin`; fails the test when it does not.
inline library::CheckedTarget allowedTarget(const std::string& text,
                                            const library::Origin& origin = library::Origin::user(),
                                            library::Purpose purpose = library::Purpose::Browse,
                                            const library::Consents& consents = {})
{
    const auto decision = library::decideAccess(origin, library::TargetReference::userString(text), purpose, consents);
    const auto* allowed = std::get_if<library::Allowed>(&decision);
    if (allowed == nullptr)
    {
        ADD_FAILURE() << "The policy does not allow " << text;
        // A web target the test can still use; the failure is already recorded.
        return std::get<library::Allowed>(
                   library::decideAccess(
                       library::Origin::user(), library::TargetReference::userString("https://invalid.example/"), purpose, consents))
            .target;
    }
    return allowed->target;
}

/// Records one transfer's events; safe to read from another thread than the transport's.
class Recorder final : public TransferReceiver
{
  public:
    void head(const ResponseHead& head) override
    {
        const std::scoped_lock lock(m_Mutex);
        ++m_Heads;
        m_Head = head;
    }
    void body(std::string_view bytes) override
    {
        const std::scoped_lock lock(m_Mutex);
        m_Body.append(bytes);
    }
    void finished(const std::optional<LibraryError>& error) override
    {
        const std::scoped_lock lock(m_Mutex);
        ++m_Finishes;
        m_Result = error;
    }

    [[nodiscard]] bool done() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Finishes > 0;
    }
    [[nodiscard]] int heads() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Heads;
    }
    [[nodiscard]] int finishes() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Finishes;
    }
    [[nodiscard]] std::optional<ResponseHead> head() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Head;
    }
    [[nodiscard]] std::string body() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Body;
    }
    /// The result: none on success.
    [[nodiscard]] std::optional<LibraryError> result() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Result;
    }
    /// The head, or an empty one: for use after checking `head()`.
    [[nodiscard]] ResponseHead headValue() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Head.value_or(ResponseHead{});
    }
    /// The error, or an empty one: for use after checking `result()`.
    [[nodiscard]] LibraryError error() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Result.value_or(LibraryError{});
    }
    [[nodiscard]] std::optional<ErrorCode> code() const
    {
        const std::scoped_lock lock(m_Mutex);
        return m_Result ? std::optional(m_Result->code) : std::nullopt;
    }

  private:
    mutable std::mutex m_Mutex;
    int m_Heads = 0;
    int m_Finishes = 0;
    std::optional<ResponseHead> m_Head;
    std::string m_Body;
    std::optional<LibraryError> m_Result;
};

inline std::string describe(const std::optional<LibraryError>& error)
{
    if (!error)
    {
        return "success";
    }
    std::string text(errorCodeName(error->code));
    if (error->refusal)
    {
        text += " (refusal " + std::to_string(static_cast<int>(*error->refusal)) + ")";
    }
    if (error->httpStatus != 0)
    {
        text += " " + std::to_string(error->httpStatus);
    }
    if (!error->detail.empty())
    {
        text += ": " + error->detail;
    }
    return text;
}

} // namespace motrack::library_service::testing
