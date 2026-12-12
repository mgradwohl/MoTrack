#include "library_service/cache_store.hpp"

#include "filesystem_path.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace motrack::library_service
{

namespace
{

constexpr int INDEX_VERSION = 1;
/// A larger file is neither read nor written. `enforceLimits` keeps the index far below it, also when every character of
/// the URLs is escaped in JSON.
constexpr qint64 MAX_INDEX_BYTES = 64 * static_cast<qint64>(library::limits::MIB);
/// What an entry adds to the index besides its URLs, host and content type, rounded up.
constexpr std::uint64_t ENTRY_OVERHEAD_BYTES = 320;
/// Larger than any body; it keeps sums of lengths from a damaged index within 64 bits.
constexpr std::int64_t MAX_BODY_BYTES = std::int64_t{1} << 40;
constexpr std::size_t MAX_CONTENT_TYPE_BYTES = 256;
/// Operations take seconds at most. An older lock is abandoned, also when its file does not say by whom (it was cut
/// short by a crash, or names another computer that shares the folder). Taking it wrongly costs cache entries only.
constexpr std::chrono::minutes STALE_LOCK{5};
/// A last use that lies further in the future was recorded with a wrong clock. Less is a clock that was corrected, or
/// another computer's.
constexpr std::chrono::hours CLOCK_TOLERANCE{24};
constexpr qsizetype HASH_DIGITS = 64;
/// The last use is recorded to this precision, so that reading the cache does not rewrite the index each time.
constexpr std::chrono::minutes USE_PRECISION{1};
/// JSON numbers are doubles: integers are exact up to here.
constexpr double MAX_EXACT_INTEGER = 9007199254740992.0;

struct KindName
{
    CacheKind kind;
    QLatin1StringView name;
};

constexpr std::array<KindName, 5> KINDS{{
    {.kind = CacheKind::Document, .name = QLatin1StringView("document")},
    {.kind = CacheKind::ComPadre, .name = QLatin1StringView("compadre")},
    {.kind = CacheKind::Page, .name = QLatin1StringView("page")},
    {.kind = CacheKind::Image, .name = QLatin1StringView("image")},
    {.kind = CacheKind::SearchDocument, .name = QLatin1StringView("search")},
}};

QString kindName(CacheKind kind)
{
    for (const auto& entry : KINDS)
    {
        if (entry.kind == kind)
        {
            return entry.name;
        }
    }
    return {};
}

std::optional<CacheKind> kindFromName(const QString& name)
{
    for (const auto& entry : KINDS)
    {
        if (name == entry.name)
        {
            return entry.kind;
        }
    }
    return std::nullopt;
}

bool isHash(QStringView text)
{
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](QChar c) { return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f'); });
}

std::string hashOf(const QByteArray& body)
{
    return QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex().toStdString();
}

std::optional<std::int64_t> wholeNumber(const QJsonValue& value)
{
    const auto number = value.toDouble(-1.0);
    if (number < 0.0 || number > MAX_EXACT_INTEGER || std::floor(number) != number)
    {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(number);
}

QJsonObject toJson(const CacheEntry& entry)
{
    return {{"url", QString::fromStdString(entry.url)},
            {"finalUrl", QString::fromStdString(entry.finalUrl)},
            {"host", QString::fromStdString(entry.host)},
            {"private", entry.fetchedFrom == library::AddressClass::Private},
            {"kind", kindName(entry.kind)},
            {"contentType", QString::fromStdString(entry.contentType)},
            {"fetched", static_cast<qint64>(entry.fetched.time_since_epoch().count())},
            {"lastUsed", static_cast<qint64>(entry.lastUsed.time_since_epoch().count())},
            {"length", static_cast<qint64>(entry.length)},
            {"sha256", QString::fromStdString(entry.sha256)}};
}

std::optional<CacheEntry> fromJson(const QJsonObject& object)
{
    const auto url = object["url"].toString();
    const auto finalUrl = object["finalUrl"].toString();
    const auto host = object["host"].toString();
    const auto kind = kindFromName(object["kind"].toString());
    const auto fetched = wholeNumber(object["fetched"]);
    const auto lastUsed = wholeNumber(object["lastUsed"]);
    const auto length = wholeNumber(object["length"]);
    const auto sha256 = object["sha256"].toString();
    // The hash becomes a file name, so it is checked here, once.
    if (url.isEmpty() || finalUrl.isEmpty() || host.isEmpty() || !object["private"].isBool() || !kind ||
        !object["contentType"].isString() || !fetched || !lastUsed || !length || *length > MAX_BODY_BYTES || !isHash(sha256))
    {
        return std::nullopt;
    }
    return CacheEntry{.url = url.toStdString(),
                      .finalUrl = finalUrl.toStdString(),
                      .host = host.toStdString(),
                      .fetchedFrom = object["private"].toBool() ? library::AddressClass::Private : library::AddressClass::Public,
                      .kind = *kind,
                      .contentType = object["contentType"].toString().toStdString(),
                      .fetched = CacheTime(std::chrono::milliseconds(*fetched)),
                      .lastUsed = CacheTime(std::chrono::milliseconds(*lastUsed)),
                      .length = static_cast<std::uint64_t>(*length),
                      .sha256 = sha256.toStdString()};
}

/// The path of an existing folder for std::filesystem; empty when it cannot be resolved. On Windows it has the prefix that
/// reaches names beyond MAX_PATH, as Qt adds it: without it, a long path looks like a missing one.
std::filesystem::path listablePath(const QString& folder)
{
    const auto canonical = QFileInfo(folder).canonicalFilePath();
#ifdef Q_OS_WIN
    // Canonicalization comes first, because the prefix turns off the normalization of the rest.
    auto native = QDir::toNativeSeparators(canonical);
    if (!native.isEmpty() && !native.startsWith(R"(\\?\)"))
    {
        native = native.startsWith(R"(\\)") ? R"(\\?\UNC\)" + native.mid(2) : R"(\\?\)" + native;
    }
    return toFilesystemPath(native);
#else
    return toFilesystemPath(canonical);
#endif
}

/// Calls `work` with the path and name of each entry of `type` in `folder`, never through a link. False when the folder
/// exists and could not be listed in full, which `QDir` would not tell from an empty one.
bool forEachOfType(const std::filesystem::path& folder,
                   std::filesystem::file_type type,
                   const std::function<void(const std::filesystem::path&, const QString&)>& work)
{
    std::error_code error;
    std::filesystem::directory_iterator entry(folder, error);
    if (error == std::errc::no_such_file_or_directory)
    {
        return true;
    }
    bool complete = !error;
    // Collected first, because `work` deletes entries.
    std::vector<std::filesystem::path> paths;
    while (!error && entry != std::filesystem::directory_iterator())
    {
        std::error_code unknown;
        const auto status = entry->symlink_status(unknown);
        if (unknown)
        {
            complete = false;
        }
        else if (status.type() == type)
        {
            paths.push_back(entry->path());
        }
        entry.increment(error);
        complete = !error && complete;
    }
    for (const auto& path : paths)
    {
        work(path, fromFilesystemPath(path.filename()));
    }
    return complete;
}

bool writeWhole(const QString& path, const QByteArray& bytes)
{
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

/// The size of the bodies, each counted once.
std::uint64_t bodyBytes(const std::vector<CacheEntry>& entries)
{
    std::unordered_set<std::string_view> seen;
    std::uint64_t total = 0;
    for (const auto& entry : entries)
    {
        if (seen.insert(entry.sha256).second)
        {
            total += entry.length;
        }
    }
    return total;
}

/// The entries of an index, none when anything in it is not as `writeIndex` writes it.
std::vector<CacheEntry> parseIndex(const QByteArray& text)
{
    const auto root = QJsonDocument::fromJson(text).object();
    if (root["version"].toInt() != INDEX_VERSION || !root["entries"].isArray())
    {
        return {};
    }
    std::vector<CacheEntry> entries;
    std::unordered_set<std::string> urls;
    std::unordered_map<std::string, std::uint64_t> lengths;
    for (const auto& value : root["entries"].toArray())
    {
        auto entry = fromJson(value.toObject());
        if (!entry || !urls.insert(entry->url).second || lengths.try_emplace(entry->sha256, entry->length).first->second != entry->length)
        {
            return {};
        }
        entries.push_back(*std::move(entry));
    }
    return entries;
}

std::uint64_t indexTextBytes(const CacheEntry& entry)
{
    return ENTRY_OVERHEAD_BYTES + entry.url.size() + entry.finalUrl.size() + entry.host.size() + entry.contentType.size();
}

/// A `Content-Type` as the index keeps it: short printable ASCII, otherwise nothing.
std::string keptContentType(const std::string& text)
{
    const bool plain = std::ranges::all_of(text, [](char c) { return c >= ' ' && c <= '~'; });
    return plain && text.size() <= MAX_CONTENT_TYPE_BYTES ? text : std::string();
}

/// Removes the least recently used entries, never the one for `kept`, until the bodies fit the budget and the entries
/// fit the index.
void enforceLimits(std::vector<CacheEntry>& entries, std::uint64_t budget, const std::string& kept, CacheTime time)
{
    auto total = bodyBytes(entries);
    std::uint64_t text = 0;
    for (const auto& entry : entries)
    {
        text += indexTextBytes(entry);
    }
    const auto fits = [&]
    {
        return total <= budget && entries.size() <= library::limits::MAX_CACHE_ENTRIES &&
               text <= library::limits::MAX_CACHE_INDEX_TEXT_BYTES;
    };
    if (fits())
    {
        return;
    }
    std::unordered_map<std::string, std::size_t> uses;
    for (const auto& entry : entries)
    {
        ++uses[entry.sha256];
    }
    // The kept entry comes first. One used while the clock was far ahead goes first, since nothing is known about its age:
    // otherwise it would stay until that time comes.
    const auto rank = [&kept, time](const CacheEntry& entry)
    {
        const auto used = entry.lastUsed > time + CLOCK_TOLERANCE ? CacheTime{} : entry.lastUsed;
        return std::pair(entry.url == kept, used);
    };
    std::ranges::stable_sort(entries, std::ranges::greater{}, rank);
    while (!fits() && entries.size() > 1)
    {
        const auto& last = entries.back();
        text -= indexTextBytes(last);
        if (--uses[last.sha256] == 0)
        {
            total -= last.length;
        }
        entries.pop_back();
    }
}

} // namespace

CacheStore::CacheStore(QString directory, CacheStoreOptions options) : m_Directory(std::move(directory)), m_Options(std::move(options))
{}

CacheTime CacheStore::now() const
{
    return m_Options.now ? m_Options.now() : std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

QString CacheStore::indexPath() const
{
    return m_Directory + QStringLiteral("/index.json");
}

QString CacheStore::objectPath(const std::string& sha256) const
{
    const auto name = QString::fromStdString(sha256);
    return m_Directory + QStringLiteral("/objects/") + name.left(2) + u'/' + name;
}

CacheWrite CacheStore::store(const library::CheckedTarget& target, CacheKind kind, const ResponseHead& head, const QByteArray& body)
{
    const auto& answered = head.finalTarget ? *head.finalTarget : target;
    if (target.kind() != library::TargetKind::Web || answered.kind() != library::TargetKind::Web)
    {
        return CacheWrite::NotWeb;
    }
    const auto length = static_cast<std::uint64_t>(body.size());
    if (length > m_Options.budgetBytes)
    {
        return CacheWrite::TooLarge;
    }
    CacheEntry entry{.url = target.location(),
                     .finalUrl = answered.location(),
                     .host = target.host(),
                     .fetchedFrom = head.peerClass,
                     .kind = kind,
                     .contentType = keptContentType(head.contentType),
                     .length = length,
                     .sha256 = hashOf(body)};
    bool written = false;
    const auto result = withIndex(
        [&](Entries& entries)
        {
            // The body first: an index never names a body that was not written. An existing file is written again,
            // since it may be damaged.
            const auto path = objectPath(entry.sha256);
            written = QDir().mkpath(QFileInfo(path).absolutePath()) && writeWhole(path, body);
            if (!written)
            {
                return false;
            }
            std::erase_if(entries, [&entry](const CacheEntry& other) { return other.url == entry.url; });
            // The time while holding the lock: an entry that another process stored meanwhile is older.
            entry.fetched = entry.lastUsed = now();
            entries.push_back(entry);
            enforceLimits(entries, m_Options.budgetBytes, entry.url, entry.lastUsed);
            return true;
        });
    return result == CacheWrite::Done && !written ? CacheWrite::Failed : result;
}

std::optional<CachedBody> CacheStore::load(const library::CheckedTarget& target)
{
    if (target.kind() != library::TargetKind::Web || !QFileInfo::exists(m_Directory))
    {
        return std::nullopt;
    }
    std::optional<CachedBody> result;
    // A last use that could not be recorded does not matter to the caller.
    static_cast<void>(withIndex(
        [&](Entries& entries)
        {
            const auto found = std::ranges::find(entries, target.location(), &CacheEntry::url);
            if (found == entries.end())
            {
                return false;
            }
            QFile file(objectPath(found->sha256));
            const bool opened = file.open(QIODevice::ReadOnly);
            if (!opened && file.exists())
            {
                return false; // Unreadable for now, not damaged.
            }
            // A file of another length is damaged, and may be too large to read.
            const bool whole = opened && std::cmp_equal(file.size(), found->length);
            const auto bytes = whole ? file.readAll() : QByteArray();
            if (opened && file.error() != QFileDevice::NoError)
            {
                return false; // The same.
            }
            file.close();
            if (!whole || std::cmp_not_equal(bytes.size(), found->length) || hashOf(bytes) != found->sha256)
            {
                // Every URL with this body is damaged.
                const auto damaged = found->sha256;
                std::erase_if(entries, [&damaged](const CacheEntry& entry) { return entry.sha256 == damaged; });
                return true;
            }
            const auto time = now();
            // A clock that was set back must not leave an entry the most recently used for ever.
            const bool recordUse = time < found->lastUsed || time - found->lastUsed >= USE_PRECISION;
            if (recordUse)
            {
                found->lastUsed = time;
            }
            result = CachedBody{.entry = *found,
                                .bytes = bytes,
                                .fresh = time >= found->fetched && time - found->fetched < library::limits::CACHE_FRESHNESS};
            return recordUse;
        }));
    return result;
}

std::optional<std::vector<CacheHostUsage>> CacheStore::usage()
{
    std::vector<CacheHostUsage> result;
    if (!QFileInfo::exists(m_Directory))
    {
        return result;
    }
    const auto outcome = withIndex(
        [&result](Entries& entries)
        {
            std::map<std::string, Entries> hosts;
            for (const auto& entry : entries)
            {
                hosts[entry.host].push_back(entry);
            }
            for (const auto& [host, own] : hosts)
            {
                result.push_back({.host = host, .entries = own.size(), .bytes = bodyBytes(own)});
            }
            return false;
        },
        Caller::User);
    return outcome == CacheWrite::Done ? std::optional(std::move(result)) : std::nullopt;
}

std::optional<std::uint64_t> CacheStore::totalBytes()
{
    std::uint64_t result = 0;
    if (!QFileInfo::exists(m_Directory))
    {
        return result;
    }
    const auto outcome = withIndex(
        [&result](Entries& entries)
        {
            result = bodyBytes(entries);
            return false;
        },
        Caller::User);
    return outcome == CacheWrite::Done ? std::optional(result) : std::nullopt;
}

CacheWrite CacheStore::clearHost(std::string_view host)
{
    if (!QFileInfo::exists(m_Directory))
    {
        return CacheWrite::Done;
    }
    return cleared(withIndex([host](Entries& entries)
                             { return std::erase_if(entries, [host](const CacheEntry& entry) { return entry.host == host; }) > 0; },
                             Caller::User));
}

CacheWrite CacheStore::clear()
{
    if (!QFileInfo::exists(m_Directory))
    {
        return CacheWrite::Done;
    }
    return cleared(withIndex(
        [](Entries& entries)
        {
            entries.clear();
            return true;
        },
        Caller::User));
}

CacheWrite CacheStore::cleared(CacheWrite result) const
{
    return result == CacheWrite::Done && !m_Swept ? CacheWrite::Failed : result;
}

CacheWrite CacheStore::withIndex(const std::function<bool(Entries&)>& work, Caller caller)
{
    if (!QDir().mkpath(m_Directory))
    {
        return CacheWrite::Failed;
    }
    QLockFile lock(m_Directory + QStringLiteral("/index.lock"));
    lock.setStaleLockTime(STALE_LOCK);
    if (!lock.tryLock(m_Busy && caller == Caller::Browser ? std::chrono::milliseconds(0) : m_Options.lockTime))
    {
        m_Busy = lock.error() == QLockFile::LockFailedError;
        return m_Busy ? CacheWrite::Busy : CacheWrite::Failed;
    }
    m_Busy = false;
    if (!readIndex())
    {
        return CacheWrite::Failed;
    }
    // Until the work is done and written, the entries may not be those of the file: after a failure or an exception,
    // the next operation reads the file again.
    auto text = std::exchange(m_IndexText, std::nullopt);
    const bool changed = work(m_Entries);
    if (!changed)
    {
        m_IndexText = std::move(text);
    }
    else if (!writeIndex())
    {
        // The old index still holds, so the bodies it names stay. A new body is swept later.
        return CacheWrite::Failed;
    }
    // A file that another program has open stays for now. Only changes and the user's own operations try it again.
    if (changed || m_SweepDue || (caller == Caller::User && !m_Swept))
    {
        m_Swept = sweep();
        m_SweepDue = false;
    }
    return CacheWrite::Done;
}

bool CacheStore::readIndex()
{
    QFile file(indexPath());
    QByteArray text;
    if (file.open(QIODevice::ReadOnly))
    {
        if (file.size() <= MAX_INDEX_BYTES)
        {
            text = file.readAll();
        }
        if (file.error() != QFileDevice::NoError)
        {
            return false;
        }
    }
    else if (QFileInfo::exists(indexPath()))
    {
        return false; // It exists and cannot be opened, which is not corrupt: leave the cache alone.
    }
    if (m_IndexText == text)
    {
        return true;
    }
    // Another process changed the index, or this is the first use: files may be left that no entry uses.
    m_SweepDue = true;
    m_Entries = parseIndex(text);
    m_IndexText = text;
    return true;
}

bool CacheStore::writeIndex()
{
    QJsonArray array;
    for (const auto& entry : m_Entries)
    {
        array.append(toJson(entry));
    }
    const QJsonObject root{{"version", INDEX_VERSION}, {"entries", array}};
    auto text = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (text.size() > MAX_INDEX_BYTES || !writeWhole(indexPath(), text))
    {
        return false;
    }
    m_IndexText = std::move(text);
    return true;
}

bool CacheStore::sweep() const
{
    std::unordered_set<std::string> used;
    for (const auto& entry : m_Entries)
    {
        used.insert(entry.sha256);
    }
    bool complete = true;
    const auto remove = [&complete](const std::filesystem::path& path)
    {
        std::error_code error;
        std::filesystem::remove(path, error);
        complete = !error && complete;
    };
    const auto folder = listablePath(m_Directory);
    if (folder.empty())
    {
        return false;
    }
    // QSaveFile names its temporary files "<name>.<random>".
    complete = forEachOfType(folder,
                             std::filesystem::file_type::regular,
                             [&remove](const std::filesystem::path& path, const QString& name)
                             {
                                 if (name.startsWith(QStringLiteral("index.json.")))
                                 {
                                     remove(path);
                                 }
                             }) &&
               complete;
    const auto removeUnused = [&used, &remove](const std::filesystem::path& path, const QString& name)
    {
        const bool ours = isHash(QStringView(name).left(HASH_DIGITS)) && (name.size() == HASH_DIGITS || name.at(HASH_DIGITS) == u'.');
        if (ours && !used.contains(name.toStdString()))
        {
            remove(path);
        }
    };
    complete = forEachOfType(folder / "objects",
                             std::filesystem::file_type::directory,
                             [&removeUnused, &complete](const std::filesystem::path& path, const QString& name)
                             {
                                 if (name.size() == 2)
                                 {
                                     complete = forEachOfType(path, std::filesystem::file_type::regular, removeUnused) && complete;
                                 }
                             }) &&
               complete;
    return complete;
}

} // namespace motrack::library_service
