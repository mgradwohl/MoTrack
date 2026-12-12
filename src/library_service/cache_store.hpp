#pragma once

#include "library/access_policy.hpp"
#include "library/limits.hpp"
#include "library_service/transport.hpp"

#include <QByteArray>
#include <QString>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// The Library Browser's browse cache (slice I6.6 of docs/library-browser.md, §5 "Cache and downloads"): what was
/// fetched from the web, by its whole URL, so that it opens again without a request and offline. Downloads are not
/// kept here. Tracker's own cache is neither read nor written.
namespace motrack::library_service
{

using CacheTime = std::chrono::sys_time<std::chrono::milliseconds>;

enum class CacheKind : std::uint8_t
{
    Document, ///< A collection or library file.
    ComPadre, ///< A ComPADRE response.
    Page,
    Image, ///< Also a thumbnail.
    SearchDocument,
};

/// What the index records about one URL.
struct CacheEntry
{
    /// The key: the canonical URL that was asked for, with its query and without a fragment.
    std::string url{};
    /// The canonical URL that answered, after redirects.
    std::string finalUrl{};
    /// The ASCII host of `url`.
    std::string host{};
    /// The class of the address that answered, which the content's origin needs.
    library::AddressClass fetchedFrom = library::AddressClass::Public;
    CacheKind kind = CacheKind::Document;
    /// The response's `Content-Type`, which may be the only place that names a page's charset. Empty when there was
    /// none, or one that is not short ASCII text.
    std::string contentType{};
    CacheTime fetched{};
    CacheTime lastUsed{};
    std::uint64_t length = 0;
    /// Of the body, lower-case hexadecimal.
    std::string sha256{};

    /// The origin of the content, for the access policy: it is remote, also when it is read from the cache.
    [[nodiscard]] library::Origin origin() const
    {
        return library::Origin::recordedRemoteDocument(finalUrl, fetchedFrom);
    }
};

struct CachedBody
{
    CacheEntry entry{};
    QByteArray bytes{};
    /// Younger than `library::limits::CACHE_FRESHNESS`: use it without a request.
    bool fresh = false;
};

struct CacheHostUsage
{
    std::string host{};
    std::size_t entries = 0;
    /// The bodies this host's URLs use. A body that two hosts share counts for both.
    std::uint64_t bytes = 0;

    friend bool operator==(const CacheHostUsage&, const CacheHostUsage&) = default;
};

enum class CacheWrite : std::uint8_t
{
    Done,
    NotWeb,   ///< Only web targets are cached.
    TooLarge, ///< The body alone exceeds the budget.
    Busy,     ///< Another process held the cache for longer than the lock time.
    /// The folder could not be read or written, for example because the disk is full. For `clear` and `clearHost` also:
    /// the entries are gone, but a file could not be deleted because another program has it open.
    Failed,
};

struct CacheStoreOptions
{
    std::uint64_t budgetBytes = library::limits::BROWSE_CACHE_BUDGET_BYTES;
    /// How long an operation waits for another process that holds the cache. After an operation that waited in vain,
    /// the next loads and stores do not wait, until one finds the cache free: a page with many images must not wait
    /// for each.
    std::chrono::milliseconds lockTime{5000};
    /// Tests only: the current time.
    std::function<CacheTime()> now{};
};

/// Bodies are stored once by content in `objects/<first two digits>/<SHA-256>`; `index.json` maps each URL to its
/// entry. No file name comes from the network.
///
/// Every operation takes the folder's lock file and reads the index again, so several stores, also in several
/// processes, can share a folder. Operations block on files and on the lock: call them on the library's I/O thread,
/// never on the GUI thread. One object is used by one thread at a time.
///
/// A missing or corrupt index empties the cache, and a body that does not match its entry is dropped: everything
/// here can be fetched again, so nothing is repaired.
class CacheStore
{
  public:
    /// The folder is created by the first write. It must belong to the cache alone.
    explicit CacheStore(QString directory, CacheStoreOptions options = {});

    /// Stores the body that `target` gave with the response `head`, replacing an earlier one, then removes the least
    /// recently used entries until the cache is within its budget and its index within `MAX_CACHE_ENTRIES`.
    [[nodiscard]] CacheWrite store(const library::CheckedTarget& target, CacheKind kind, const ResponseHead& head, const QByteArray& body);
    /// The body stored for `target`, checked against its hash, and marks it used. None when there is none, when it
    /// was damaged, or when the cache is busy.
    [[nodiscard]] std::optional<CachedBody> load(const library::CheckedTarget& target);

    /// The usage of each host, by name. No value when the cache is busy or cannot be read: unknown is not empty.
    [[nodiscard]] std::optional<std::vector<CacheHostUsage>> usage();
    /// The size of all bodies, each counted once. No value as for `usage`.
    [[nodiscard]] std::optional<std::uint64_t> totalBytes();
    [[nodiscard]] CacheWrite clearHost(std::string_view host);
    [[nodiscard]] CacheWrite clear();

  private:
    using Entries = std::vector<CacheEntry>;
    /// Who asked for an operation. What the user asked for waits for a busy cache each time.
    enum class Caller : std::uint8_t
    {
        Browser,
        User,
    };

    [[nodiscard]] CacheTime now() const;
    [[nodiscard]] QString indexPath() const;
    [[nodiscard]] QString objectPath(const std::string& sha256) const;
    /// Runs `work` on the index while holding the lock. `work` returns whether it changed the entries; then the index
    /// is written and the bodies no entry uses are deleted.
    [[nodiscard]] CacheWrite withIndex(const std::function<bool(Entries&)>& work, Caller caller = Caller::Browser);
    /// Brings `m_Entries` up to date with the file: none for a missing or corrupt index. False when the index exists
    /// and cannot be read.
    [[nodiscard]] bool readIndex();
    [[nodiscard]] bool writeIndex();
    /// Deletes the bodies and leftover temporary files that no entry uses. Only files named as the cache names them.
    /// False when one could not be deleted.
    [[nodiscard]] bool sweep() const;
    /// The result of clearing: `Done` only when the files are gone too.
    [[nodiscard]] CacheWrite cleared(CacheWrite result) const;

    QString m_Directory;
    CacheStoreOptions m_Options;
    /// The index as last read or written, and its entries: an unchanged file is not parsed again.
    std::optional<QByteArray> m_IndexText;
    Entries m_Entries;
    /// Whether the last sweep deleted every unused file.
    bool m_Swept = false;
    /// Whether the index is new to this store, so that unused files may be left.
    bool m_SweepDue = true;
    /// Whether the last operation waited in vain for the lock.
    bool m_Busy = false;
};

} // namespace motrack::library_service
