#include "library_service/cache_store.hpp"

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
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace motrack::library_service
{

namespace
{

constexpr int INDEX_VERSION = 1;
/// Larger than any index the budget's documents give; a larger file is not read.
constexpr qint64 MAX_INDEX_BYTES = 64 * static_cast<qint64>(library::limits::MIB);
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
    if (url.isEmpty() || finalUrl.isEmpty() || host.isEmpty() || !object["private"].isBool() || !kind || !fetched || !lastUsed || !length ||
        !isHash(sha256))
    {
        return std::nullopt;
    }
    return CacheEntry{.url = url.toStdString(),
                      .finalUrl = finalUrl.toStdString(),
                      .host = host.toStdString(),
                      .fetchedFrom = object["private"].toBool() ? library::AddressClass::Private : library::AddressClass::Public,
                      .kind = *kind,
                      .fetched = CacheTime(std::chrono::milliseconds(*fetched)),
                      .lastUsed = CacheTime(std::chrono::milliseconds(*lastUsed)),
                      .length = static_cast<std::uint64_t>(*length),
                      .sha256 = sha256.toStdString()};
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

/// Removes the least recently used entries, never the one for `kept`, until the bodies fit.
void enforceBudget(std::vector<CacheEntry>& entries, std::uint64_t budget, const std::string& kept)
{
    auto total = bodyBytes(entries);
    if (total <= budget)
    {
        return;
    }
    std::unordered_map<std::string, std::size_t> uses;
    for (const auto& entry : entries)
    {
        ++uses[entry.sha256];
    }
    // The kept entry comes first, whatever the clock said when the others were used.
    std::ranges::stable_sort(entries,
                             [&kept](const CacheEntry& left, const CacheEntry& right)
                             {
                                 const bool leftKept = left.url == kept;
                                 const bool rightKept = right.url == kept;
                                 return leftKept != rightKept ? leftKept : left.lastUsed > right.lastUsed;
                             });
    while (total > budget && entries.size() > 1)
    {
        if (--uses[entries.back().sha256] == 0)
        {
            total -= entries.back().length;
        }
        entries.pop_back();
    }
}

/// The bytes of the object file at `path` when they are what `entry` describes.
std::optional<QByteArray> readBody(QFile& file, const CacheEntry& entry)
{
    if (std::cmp_not_equal(file.size(), entry.length))
    {
        return std::nullopt;
    }
    auto bytes = file.readAll();
    if (std::cmp_not_equal(bytes.size(), entry.length) || hashOf(bytes) != entry.sha256)
    {
        return std::nullopt;
    }
    return bytes;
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

CacheWrite CacheStore::store(const library::CheckedTarget& target,
                             const library::CheckedTarget& finalTarget,
                             library::AddressClass fetchedFrom,
                             CacheKind kind,
                             const QByteArray& body)
{
    if (target.kind() != library::TargetKind::Web || finalTarget.kind() != library::TargetKind::Web)
    {
        return CacheWrite::NotWeb;
    }
    const auto length = static_cast<std::uint64_t>(body.size());
    if (length > m_Options.budgetBytes)
    {
        return CacheWrite::TooLarge;
    }
    const auto time = now();
    const CacheEntry entry{.url = target.location(),
                           .finalUrl = finalTarget.location(),
                           .host = target.host(),
                           .fetchedFrom = fetchedFrom,
                           .kind = kind,
                           .fetched = time,
                           .lastUsed = time,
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
            entries.push_back(entry);
            enforceBudget(entries, m_Options.budgetBytes, entry.url);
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
            auto bytes = opened ? readBody(file, *found) : std::nullopt;
            file.close();
            if (!bytes)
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
                                .bytes = *std::move(bytes),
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
        });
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
        });
    return outcome == CacheWrite::Done ? std::optional(result) : std::nullopt;
}

CacheWrite CacheStore::clearHost(std::string_view host)
{
    if (!QFileInfo::exists(m_Directory))
    {
        return CacheWrite::Done;
    }
    return withIndex([host](Entries& entries)
                     { return std::erase_if(entries, [host](const CacheEntry& entry) { return entry.host == host; }) > 0; });
}

CacheWrite CacheStore::clear()
{
    if (!QFileInfo::exists(m_Directory))
    {
        return CacheWrite::Done;
    }
    return withIndex(
        [](Entries& entries)
        {
            entries.clear();
            return true;
        });
}

CacheWrite CacheStore::withIndex(const std::function<bool(Entries&)>& work)
{
    if (!QDir().mkpath(m_Directory))
    {
        return CacheWrite::Failed;
    }
    QLockFile lock(m_Directory + QStringLiteral("/index.lock"));
    // A lock is stale only when its process is gone, never by its age: a slow disk can hold it for long.
    lock.setStaleLockTime(std::chrono::milliseconds(0));
    if (!lock.tryLock(m_Options.lockTime))
    {
        return lock.error() == QLockFile::LockFailedError ? CacheWrite::Busy : CacheWrite::Failed;
    }
    auto index = readIndex();
    if (!index)
    {
        return CacheWrite::Failed;
    }
    auto& entries = *index;
    const bool changed = work(entries);
    if (changed && !writeIndex(entries))
    {
        // The old index still holds, so the bodies it names stay. A new body is swept later.
        m_Swept = false;
        return CacheWrite::Failed;
    }
    if (changed || !m_Swept)
    {
        sweep(entries);
        m_Swept = true;
    }
    return CacheWrite::Done;
}

std::optional<CacheStore::Entries> CacheStore::readIndex() const
{
    QFile file(indexPath());
    if (!file.open(QIODevice::ReadOnly))
    {
        // An index that exists and cannot be opened is not corrupt: leave the cache alone.
        return QFileInfo::exists(indexPath()) ? std::nullopt : std::optional(Entries{});
    }
    if (file.size() > MAX_INDEX_BYTES)
    {
        return Entries{};
    }
    const auto text = file.readAll();
    if (file.error() != QFileDevice::NoError)
    {
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(text).object();
    if (root["version"].toInt() != INDEX_VERSION || !root["entries"].isArray())
    {
        return Entries{};
    }
    Entries entries;
    std::unordered_set<std::string> urls;
    for (const auto& value : root["entries"].toArray())
    {
        auto entry = fromJson(value.toObject());
        if (!entry || !urls.insert(entry->url).second)
        {
            return Entries{};
        }
        entries.push_back(*std::move(entry));
    }
    return entries;
}

bool CacheStore::writeIndex(const Entries& entries) const
{
    QJsonArray array;
    for (const auto& entry : entries)
    {
        array.append(toJson(entry));
    }
    const QJsonObject root{{"version", INDEX_VERSION}, {"entries", array}};
    return writeWhole(indexPath(), QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void CacheStore::sweep(const Entries& entries) const
{
    std::unordered_set<std::string> used;
    for (const auto& entry : entries)
    {
        used.insert(entry.sha256);
    }
    // QSaveFile names its temporary files "<name>.<random>".
    const auto leftovers = QDir(m_Directory).entryList({QStringLiteral("index.json.*")}, QDir::Files | QDir::NoSymLinks);
    for (const auto& name : leftovers)
    {
        QFile::remove(m_Directory + u'/' + name);
    }
    const auto folders = QDir(m_Directory + QStringLiteral("/objects")).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const auto& folder : folders)
    {
        if (folder.fileName().size() != 2)
        {
            continue;
        }
        const auto files = QDir(folder.filePath()).entryInfoList(QDir::Files | QDir::NoSymLinks);
        for (const auto& file : files)
        {
            const auto name = file.fileName();
            const bool ours = isHash(QStringView(name).left(HASH_DIGITS)) && (name.size() == HASH_DIGITS || name.at(HASH_DIGITS) == u'.');
            if (ours && !used.contains(name.toStdString()))
            {
                QFile::remove(file.filePath());
            }
        }
    }
}

} // namespace motrack::library_service
