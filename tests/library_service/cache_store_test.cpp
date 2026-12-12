#include "library_service/cache_store.hpp"

#include "filesystem_path.hpp"
#include "test_support.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcess>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

/// The browse cache (docs/library-browser.md §5, slice I6.6), on temporary folders.
namespace
{

using namespace motrack::library_service;
using namespace std::chrono_literals;
using motrack::library::AddressClass;
using motrack::library_service::testing::allowedTarget;

QString hashText(const QByteArray& body)
{
    return QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex());
}

/// A cache folder with its own clock.
struct Cache
{
    QTemporaryDir folder{};
    CacheTime time{std::chrono::hours{480'000}};

    [[nodiscard]] QString path() const
    {
        return folder.filePath("library");
    }
    [[nodiscard]] CacheStore open(std::uint64_t budget = 1000)
    {
        return CacheStore(path(), {.budgetBytes = budget, .lockTime = 50ms, .now = [this] { return time; }});
    }
    [[nodiscard]] QString object(const QByteArray& body) const
    {
        const auto hash = hashText(body);
        return path() + "/objects/" + hash.left(2) + "/" + hash;
    }
    [[nodiscard]] int objects() const
    {
        int count = 0;
        QDirIterator files(path() + "/objects", QDir::Files, QDirIterator::Subdirectories);
        while (files.hasNext())
        {
            files.next();
            ++count;
        }
        return count;
    }
};

CacheWrite put(CacheStore& store, const std::string& url, const QByteArray& body)
{
    const auto target = allowedTarget(url);
    return store.store(target, CacheKind::Document, {.status = 200}, body);
}

/// The stored bytes, or "(none)".
std::string get(CacheStore& store, const std::string& url)
{
    const auto found = store.load(allowedTarget(url));
    return found ? found->bytes.toStdString() : "(none)";
}

constexpr int WRITERS = 4;
constexpr int WRITES = 12;

std::string writtenUrl(int writer, int number)
{
    return "https://example.org/" + std::to_string(writer) + "/" + std::to_string(number);
}

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(bytes), bytes.size());
}

QByteArray read(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// The index with one value of its first entry replaced.
QByteArray changed(const QByteArray& index, const QString& key, const QJsonValue& value)
{
    auto root = QJsonDocument::fromJson(index).object();
    auto entries = root["entries"].toArray();
    auto entry = entries[0].toObject();
    entry[key] = value;
    entries[0] = entry;
    root["entries"] = entries;
    return QJsonDocument(root).toJson();
}

TEST(LibraryCacheStore, ReturnsWhatWasStoredWithItsRecord)
{
    Cache cache;
    auto store = cache.open();
    const auto asked = allowedTarget("https://example.org/a.xml");
    const auto answered = allowedTarget("https://cdn.example.net/b.xml?v=2");
    const QByteArray body("a\0b", 3);
    const ResponseHead head{
        .status = 200, .contentType = "text/html; charset=windows-1252", .peerClass = AddressClass::Private, .finalTarget = answered};
    ASSERT_EQ(store.store(asked, CacheKind::Page, head, body), CacheWrite::Done);
    // Another store on the folder, as after a restart.
    auto reopened = cache.open();
    const auto found = reopened.load(asked).value_or(CachedBody{});
    EXPECT_EQ(found.bytes, body);
    EXPECT_TRUE(found.fresh);
    EXPECT_EQ(found.entry.url, "https://example.org/a.xml");
    EXPECT_EQ(found.entry.finalUrl, "https://cdn.example.net/b.xml?v=2");
    EXPECT_EQ(found.entry.host, "example.org");
    EXPECT_EQ(found.entry.fetchedFrom, AddressClass::Private);
    EXPECT_EQ(found.entry.kind, CacheKind::Page);
    EXPECT_EQ(found.entry.contentType, "text/html; charset=windows-1252");
    EXPECT_EQ(found.entry.fetched, cache.time);
    // Content from the cache is still remote content of the URL that answered.
    EXPECT_EQ(found.entry.origin(), motrack::library::Origin::remoteDocument(answered, AddressClass::Private));
    EXPECT_FALSE(reopened.load(answered)) << "only the URL that was asked for is a key";
}

/// Tracker's cache drops the query, so two ComPADRE records with one file name share a file (#419).
TEST(LibraryCacheStore, UrlsThatDifferOnlyInTheQueryNeverShareAnEntry)
{
    Cache cache;
    auto store = cache.open();
    const std::string first = "https://www.compadre.org/osp/document/ServeFile.cfm?ID=90001&DocID=1&TrackerSet=1";
    const std::string second = "https://www.compadre.org/osp/document/ServeFile.cfm?ID=90002&DocID=7&TrackerSet=1";
    ASSERT_EQ(put(store, first, "record A"), CacheWrite::Done);
    EXPECT_EQ(get(store, second), "(none)");
    ASSERT_EQ(put(store, second, "record B"), CacheWrite::Done);
    EXPECT_EQ(get(store, first), "record A");
    EXPECT_EQ(get(store, second), "record B");
    EXPECT_EQ(get(store, "https://www.compadre.org/osp/document/ServeFile.cfm"), "(none)");
}

TEST(LibraryCacheStore, SpellingsOfOneUrlShareAnEntry)
{
    Cache cache;
    auto store = cache.open();
    ASSERT_EQ(put(store, "https://EXAMPLE.org:443/a#part", "x"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/a"), "x");
    EXPECT_EQ(get(store, "https://example.org:444/a"), "(none)");
}

TEST(LibraryCacheStore, StoresOneBodyOnceAndReplacesAnEarlierOne)
{
    Cache cache;
    auto store = cache.open();
    ASSERT_EQ(put(store, "https://a.example/1", "same"), CacheWrite::Done);
    ASSERT_EQ(put(store, "https://b.example/2", "same"), CacheWrite::Done);
    EXPECT_EQ(cache.objects(), 1);
    EXPECT_EQ(store.totalBytes(), 4U);
    ASSERT_EQ(put(store, "https://a.example/1", "other"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://b.example/2"), "same") << "the shared body stays for the other URL";
    ASSERT_EQ(put(store, "https://b.example/2", "other"), CacheWrite::Done);
    EXPECT_EQ(cache.objects(), 1) << "a body nothing uses is deleted";
}

TEST(LibraryCacheStore, ADocumentIsFreshForLessThanADay)
{
    Cache cache;
    auto store = cache.open();
    const auto start = cache.time;
    ASSERT_EQ(put(store, "https://example.org/a", "x"), CacheWrite::Done);
    const auto freshAt = [&](CacheTime time)
    {
        cache.time = time;
        const auto found = store.load(allowedTarget("https://example.org/a"));
        EXPECT_TRUE(found) << "an old copy is still there, for offline use";
        return found && found->fresh;
    };
    EXPECT_TRUE(freshAt(start + 24h - 1ms));
    EXPECT_FALSE(freshAt(start + 24h));
    EXPECT_FALSE(freshAt(start - 1ms)) << "fetched in the future: the clock was set back";
}

TEST(LibraryCacheStore, RemovesTheLeastRecentlyUsedBeyondTheBudget)
{
    Cache cache;
    auto store = cache.open(10);
    ASSERT_EQ(put(store, "https://example.org/1", "1111"), CacheWrite::Done);
    cache.time += 1h;
    ASSERT_EQ(put(store, "https://example.org/2", "2222"), CacheWrite::Done);
    cache.time += 1h;
    EXPECT_EQ(get(store, "https://example.org/1"), "1111"); // Now used later than 2.
    cache.time += 1h;
    ASSERT_EQ(put(store, "https://example.org/3", "33"), CacheWrite::Done);
    EXPECT_EQ(store.totalBytes(), 10U) << "exactly the budget fits";
    cache.time += 1h;
    ASSERT_EQ(put(store, "https://example.org/4", "4"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/2"), "(none)");
    EXPECT_EQ(get(store, "https://example.org/1"), "1111");
    EXPECT_EQ(get(store, "https://example.org/3"), "33");
    EXPECT_EQ(cache.objects(), 3);
    EXPECT_EQ(put(store, "https://example.org/5", "more than ten"), CacheWrite::TooLarge);
    EXPECT_EQ(get(store, "https://example.org/1"), "1111") << "a body that can't fit removes nothing";
    // With the clock set back, the new entry is the oldest by time and still stays.
    cache.time -= 100h;
    ASSERT_EQ(put(store, "https://example.org/6", "6666666666"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/6"), "6666666666");
    EXPECT_EQ(cache.objects(), 1);
}

TEST(LibraryCacheStore, DropsABodyThatDoesNotMatchItsHash)
{
    Cache cache;
    auto store = cache.open();
    for (const auto& damage : {QByteArray("bodY"), QByteArray("bo"), QByteArray()})
    {
        ASSERT_EQ(put(store, "https://a.example/1", "body"), CacheWrite::Done);
        ASSERT_EQ(put(store, "https://b.example/1", "body"), CacheWrite::Done);
        ASSERT_EQ(put(store, "https://b.example/2", "fine"), CacheWrite::Done);
        write(cache.object("body"), damage);
        EXPECT_EQ(get(store, "https://a.example/1"), "(none)");
        EXPECT_EQ(get(store, "https://b.example/1"), "(none)");
        EXPECT_FALSE(QFile::exists(cache.object("body")));
        EXPECT_EQ(get(store, "https://b.example/2"), "fine");
    }
    ASSERT_TRUE(QFile::remove(cache.object("fine")));
    EXPECT_EQ(get(store, "https://b.example/2"), "(none)");
    EXPECT_EQ(store.usage(), std::vector<CacheHostUsage>{});
    // Storing again repairs a damaged body that is still there.
    ASSERT_EQ(put(store, "https://a.example/1", "body"), CacheWrite::Done);
    write(cache.object("body"), "bodY");
    ASSERT_EQ(put(store, "https://a.example/1", "body"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://a.example/1"), "body");
}

TEST(LibraryCacheStore, AMissingOrCorruptIndexEmptiesTheCache)
{
    using Damage = std::function<QByteArray(QByteArray)>;
    const auto with = [](const char* key, const QJsonValue& value) -> Damage
    {
        return [key, value](const QByteArray& index)
        {
            return changed(index, key, value);
        };
    };
    const std::vector<std::pair<const char*, Damage>> cases{
        {"missing", {}},
        {"empty", [](const QByteArray&) { return QByteArray(); }},
        {"cut short", [](const QByteArray& index) { return index.left(index.size() / 2); }},
        {"another version", [](QByteArray index) { return index.replace("\"version\":1", "\"version\":2"); }},
        {"a path as hash", with("sha256", "../../../outside")},
        {"upper-case hash", with("sha256", QString(64, u'A'))},
        {"negative length", with("length", -1)},
        {"huge length", with("length", 2e15)},
        {"one hash with two lengths", with("sha256", hashText("two!"))},
        {"no content type", with("contentType", QJsonValue())},
        {"fractional time", with("fetched", 1.5)},
        {"huge time", with("lastUsed", 1e300)},
        {"unknown kind", with("kind", "other")},
        {"no address class", with("private", QJsonValue())},
        {"a URL twice", with("url", "https://example.org/2")},
    };
    for (const auto& [name, damage] : cases)
    {
        SCOPED_TRACE(name);
        Cache cache;
        auto store = cache.open();
        ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
        ASSERT_EQ(put(store, "https://example.org/2", "two!"), CacheWrite::Done);
        const auto index = cache.path() + "/index.json";
        if (damage)
        {
            const auto before = read(index);
            const auto after = damage(before);
            ASSERT_NE(before, after);
            write(index, after);
        }
        else
        {
            ASSERT_TRUE(QFile::remove(index));
        }
        auto reopened = cache.open();
        EXPECT_EQ(get(reopened, "https://example.org/1"), "(none)");
        EXPECT_EQ(get(reopened, "https://example.org/2"), "(none)");
        EXPECT_EQ(cache.objects(), 0);
        ASSERT_EQ(put(reopened, "https://example.org/1", "new"), CacheWrite::Done);
        EXPECT_EQ(get(reopened, "https://example.org/1"), "new");
    }
}

TEST(LibraryCacheStore, RemovesWhatAnInterruptedWriteLeftAndNothingElse)
{
    Cache cache;
    {
        auto store = cache.open();
        ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    }
    const auto orphan = cache.object("never indexed");
    ASSERT_TRUE(QDir().mkpath(QFileInfo(orphan).absolutePath()));
    write(orphan, "never indexed");
    write(cache.object("one") + ".AbCdEf", "part");
    write(cache.path() + "/index.json.AbCdEf", "part");
    const auto foreign = QFileInfo(orphan).absolutePath() + "/notes.txt";
    write(foreign, "not the cache's");
    auto store = cache.open();
    EXPECT_EQ(get(store, "https://example.org/1"), "one");
    EXPECT_FALSE(QFile::exists(orphan));
    EXPECT_FALSE(QFile::exists(cache.object("one") + ".AbCdEf"));
    EXPECT_FALSE(QFile::exists(cache.path() + "/index.json.AbCdEf"));
    EXPECT_TRUE(QFile::exists(foreign));
}

TEST(LibraryCacheStore, ReportsAndClearsByHost)
{
    Cache cache;
    auto store = cache.open();
    EXPECT_EQ(store.usage(), std::vector<CacheHostUsage>{});
    EXPECT_EQ(store.clear(), CacheWrite::Done);
    EXPECT_FALSE(QFileInfo::exists(cache.path())) << "asking creates nothing";
    ASSERT_EQ(put(store, "https://b.example/1", "shared"), CacheWrite::Done);
    ASSERT_EQ(put(store, "https://a.example/1", "shared"), CacheWrite::Done);
    ASSERT_EQ(put(store, "https://a.example/2", "own"), CacheWrite::Done);
    const std::vector<CacheHostUsage> expected{{.host = "a.example", .entries = 2, .bytes = 9},
                                               {.host = "b.example", .entries = 1, .bytes = 6}};
    EXPECT_EQ(store.usage(), expected);
    EXPECT_EQ(store.totalBytes(), 9U);
    ASSERT_EQ(store.clearHost("a.example"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://a.example/1"), "(none)");
    EXPECT_EQ(get(store, "https://b.example/1"), "shared");
    EXPECT_EQ(cache.objects(), 1);
    ASSERT_EQ(store.clear(), CacheWrite::Done);
    EXPECT_EQ(cache.objects(), 0);
    EXPECT_EQ(get(store, "https://b.example/1"), "(none)");
}

TEST(LibraryCacheStore, StoresOnOneFolderSeeEachOther)
{
    Cache cache;
    auto first = cache.open();
    auto second = cache.open();
    ASSERT_EQ(put(first, "https://example.org/1", "one"), CacheWrite::Done);
    ASSERT_EQ(put(second, "https://example.org/2", "two"), CacheWrite::Done);
    EXPECT_EQ(get(first, "https://example.org/2"), "two");
    EXPECT_EQ(get(second, "https://example.org/1"), "one");
    ASSERT_EQ(first.clear(), CacheWrite::Done);
    EXPECT_EQ(get(second, "https://example.org/2"), "(none)");
}

TEST(LibraryCacheStore, ProcessesThatShareAFolderLoseNoEntry)
{
    Cache cache;
    std::vector<std::unique_ptr<QProcess>> writers;
    for (int writer = 0; writer < WRITERS; ++writer)
    {
        writers.push_back(std::make_unique<QProcess>());
        writers.back()->start(QCoreApplication::applicationFilePath(), {"--cache-writer", cache.path(), QString::number(writer)});
    }
    for (const auto& writer : writers)
    {
        ASSERT_TRUE(writer->waitForFinished(60'000));
        EXPECT_EQ(writer->exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(writer->exitCode(), 0) << writer->readAllStandardError().toStdString();
    }
    auto store = cache.open(100'000);
    for (int writer = 0; writer < WRITERS; ++writer)
    {
        for (int number = 0; number < WRITES; ++number)
        {
            EXPECT_EQ(get(store, writtenUrl(writer, number)), writtenUrl(writer, number));
        }
    }
}

/// Sets the time of the last change of a file.
void age(const QString& path, std::chrono::seconds by)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.setFileTime(QDateTime::currentDateTimeUtc().addDuration(-by), QFileDevice::FileModificationTime));
}

TEST(LibraryCacheStore, AnAbandonedLockDoesNotDisableTheCache)
{
    Cache cache;
    auto store = cache.open();
    const auto lock = cache.path() + "/index.lock";
    // A process that ended while it held the lock.
    ASSERT_EQ(QProcess::execute(QCoreApplication::applicationFilePath(), {"--cache-crash", cache.path()}), 0);
    ASSERT_TRUE(QFile::exists(lock));
    EXPECT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    // One cut short by a crash, and one of another computer: only their age tells.
    for (const auto& content : {QByteArray(), QByteArray("1234\nmotrack\nanother-computer\n")})
    {
        write(lock, content);
        EXPECT_EQ(put(store, "https://example.org/1", "two"), CacheWrite::Busy);
        age(lock, 4min);
        EXPECT_EQ(put(store, "https://example.org/1", "two"), CacheWrite::Busy);
        age(lock, 6min);
        EXPECT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    }
}

TEST(LibraryCacheStore, WaitsForABusyCacheOnlyOnce)
{
    Cache cache;
    CacheStore store(cache.path(), {.lockTime = 1s});
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    const auto elapsed = [&store](const CacheWrite expected)
    {
        QElapsedTimer timer;
        timer.start();
        EXPECT_EQ(put(store, "https://example.org/2", "two"), expected);
        return timer.elapsed();
    };
    {
        QLockFile other(cache.path() + "/index.lock");
        ASSERT_TRUE(other.tryLock());
        EXPECT_GE(elapsed(CacheWrite::Busy), 900);
        EXPECT_LT(elapsed(CacheWrite::Busy), 900);
        QElapsedTimer timer;
        timer.start();
        EXPECT_EQ(store.clear(), CacheWrite::Busy);
        EXPECT_GE(timer.elapsed(), 900) << "the user asked, so it waits";
    }
    elapsed(CacheWrite::Done);
    QLockFile again(cache.path() + "/index.lock");
    ASSERT_TRUE(again.tryLock());
    EXPECT_GE(elapsed(CacheWrite::Busy), 900) << "it waits again once the cache was free";
}

/// Writes an index with `count` entries, all with the body "x", the first used longest ago.
void writeLargeIndex(Cache& cache, std::size_t count, qsizetype queryBytes)
{
    {
        auto store = cache.open();
        ASSERT_EQ(put(store, "https://example.org/", "x"), CacheWrite::Done);
    }
    const auto path = cache.path() + "/index.json";
    auto root = QJsonDocument::fromJson(read(path)).object();
    auto entry = root["entries"].toArray()[0].toObject();
    QJsonArray entries;
    const auto used = entry["lastUsed"].toInteger();
    const auto query = QString(queryBytes, u'q');
    for (std::size_t number = 0; number < count; ++number)
    {
        entry["url"] = QStringLiteral("https://example.org/%1?%2").arg(number).arg(query);
        entry["finalUrl"] = entry["url"];
        entry["lastUsed"] = used - static_cast<qint64>(count - number) * 1000;
        entries.append(entry);
    }
    root["entries"] = entries;
    write(path, QJsonDocument(root).toJson(QJsonDocument::Compact));
}

/// An index that outgrows what is read must never be written: it would empty the cache.
TEST(LibraryCacheStore, KeepsTheIndexWithinItsLimits)
{
    for (const auto& [count, queryBytes] :
         {std::pair<std::size_t, qsizetype>{motrack::library::limits::MAX_CACHE_ENTRIES, 0}, {1200, 7000}})
    {
        SCOPED_TRACE(count);
        Cache cache;
        ASSERT_NO_FATAL_FAILURE(writeLargeIndex(cache, count, queryBytes));
        auto store = cache.open();
        const auto query = "?" + std::string(static_cast<std::size_t>(queryBytes), 'q');
        ASSERT_EQ(put(store, "https://example.org/new", "new"), CacheWrite::Done);
        auto reopened = cache.open();
        const auto usage = reopened.usage().value_or(std::vector<CacheHostUsage>{});
        ASSERT_EQ(usage.size(), 1U);
        EXPECT_LE(usage.front().entries, motrack::library::limits::MAX_CACHE_ENTRIES);
        EXPECT_GT(usage.front().entries, 1000U);
        EXPECT_LE(usage.front().entries, count);
        EXPECT_EQ(get(reopened, "https://example.org/0" + query), "(none)") << "the least recently used goes";
        EXPECT_EQ(get(reopened, "https://example.org/" + std::to_string(count - 1) + query), "x");
        EXPECT_EQ(get(reopened, "https://example.org/new"), "new");
    }
}

TEST(LibraryCacheStore, AnEntryUsedWhileTheClockWasAheadGoesFirst)
{
    Cache cache;
    auto store = cache.open(10);
    cache.time += 24h * 365 * 50;
    ASSERT_EQ(put(store, "https://example.org/future", "ffff"), CacheWrite::Done);
    cache.time -= 24h * 365 * 50;
    ASSERT_EQ(put(store, "https://example.org/1", "1111"), CacheWrite::Done);
    cache.time += 1h;
    ASSERT_EQ(put(store, "https://example.org/2", "2222"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/future"), "(none)");
    EXPECT_EQ(get(store, "https://example.org/1"), "1111");
}

/// Two processes that store at once, or two computers: the newest entry must not be taken for one of a wrong clock.
TEST(LibraryCacheStore, ASmallClockDifferenceKeepsTheOrderOfUse)
{
    Cache cache;
    auto store = cache.open(10);
    ASSERT_EQ(put(store, "https://example.org/old", "oooo"), CacheWrite::Done);
    cache.time += 1h;
    ASSERT_EQ(put(store, "https://example.org/new", "nnnn"), CacheWrite::Done);
    cache.time -= 2s;
    ASSERT_EQ(put(store, "https://example.org/third", "tttt"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/old"), "(none)");
    EXPECT_EQ(get(store, "https://example.org/new"), "nnnn");
}

TEST(LibraryCacheStore, TakesTheTimeWhileItHoldsTheLock)
{
    const Cache cache;
    int asked = 0;
    CacheStore store(cache.path(),
                     {.now = [&]
                      {
                          ++asked;
                          EXPECT_TRUE(QFile::exists(cache.path() + "/index.lock"));
                          return cache.time;
                      }});
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    EXPECT_EQ(get(store, "https://example.org/1"), "one");
    EXPECT_GE(asked, 2);
}

/// The clock fails once, after the index was read: the store must not go on with half-changed entries.
TEST(LibraryCacheStore, AnExceptionLeavesTheEntriesOfTheFile)
{
    Cache cache;
    bool fail = false;
    CacheStore store(cache.path(),
                     {.now = [&]
                      {
                          if (fail)
                          {
                              throw std::bad_alloc();
                          }
                          return cache.time;
                      }});
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    fail = true;
    EXPECT_THROW(static_cast<void>(put(store, "https://example.org/1", "two")), std::bad_alloc);
    fail = false;
    EXPECT_EQ(get(store, "https://example.org/1"), "one");
    ASSERT_EQ(store.clear(), CacheWrite::Done);
    EXPECT_EQ(cache.objects(), 0);
}

TEST(LibraryCacheStore, ClearingSaysWhenAFileStays)
{
    Cache cache;
    auto store = cache.open();
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
#ifdef _WIN32
    QFile open(cache.object("one"));
    ASSERT_TRUE(open.open(QIODevice::ReadOnly));
    const auto release = [&open]
    {
        open.close();
    };
#else
    if (geteuid() == 0)
    {
        GTEST_SKIP() << "root deletes files in a folder without write permission";
    }
    const auto folder = QFileInfo(cache.object("one")).absolutePath();
    const auto before = QFile::permissions(folder);
    ASSERT_TRUE(QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto release = [&]
    {
        QFile::setPermissions(folder, before);
    };
#endif
    EXPECT_EQ(store.clear(), CacheWrite::Failed);
    EXPECT_EQ(get(store, "https://example.org/1"), "(none)");
    release();
    // Nothing is left to change in the index, and the file still goes.
    EXPECT_EQ(store.clearHost("example.org"), CacheWrite::Done);
    EXPECT_EQ(cache.objects(), 0);
}

/// Allows or forbids listing a folder; its files can still be opened and deleted by name.
bool allowListing(const QString& folder, bool allowed)
{
#ifdef _WIN32
    // The rights of Windows folders are not those of QFile::setPermissions. S-1-1-0 is everyone.
    const QStringList change = allowed ? QStringList{"/remove:d", "*S-1-1-0"} : QStringList{"/deny", "*S-1-1-0:(RD)"};
    return QProcess::execute("icacls", QStringList{QDir::toNativeSeparators(folder)} + change + QStringList{"/q"}) == 0;
#else
    const auto writeAndEnter = QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    return QFile::setPermissions(folder, allowed ? writeAndEnter | QFileDevice::ReadOwner : writeAndEnter);
#endif
}

bool canList(const QString& folder)
{
    std::error_code error;
    const std::filesystem::directory_iterator entry(motrack::toFilesystemPath(folder), error);
    return !error;
}

/// A folder that cannot be listed is not an empty one.
TEST(LibraryCacheStore, ClearingSaysWhenAFolderCannotBeListed)
{
    Cache cache;
    auto store = cache.open();
    for (const auto& folder : {QFileInfo(cache.object("one")).absolutePath(), cache.path() + "/objects", cache.path()})
    {
        SCOPED_TRACE(folder.toStdString());
        ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
        ASSERT_TRUE(allowListing(folder, false));
        if (canList(folder))
        {
            // Root, and administrators on CI's Windows runner: then there is nothing to report.
            ASSERT_TRUE(allowListing(folder, true));
            GTEST_SKIP() << "this user lists every folder";
        }
        EXPECT_EQ(store.clear(), CacheWrite::Failed);
        ASSERT_TRUE(allowListing(folder, true));
        EXPECT_EQ(store.clearHost("example.org"), CacheWrite::Done);
        EXPECT_EQ(cache.objects(), 0);
    }
}

TEST(LibraryCacheStore, ClearsACacheInALongPath)
{
    const Cache cache;
    // Windows needs a prefix for more than 260 characters: first for the bodies only, then also for the folder.
    for (const int length : {200, 300})
    {
        SCOPED_TRACE(length);
        auto path = cache.path();
        while (path.size() < length)
        {
            path += "/" + QString(40, u'a');
        }
        CacheStore store(path);
        ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
        const auto hash = hashText("one");
        const auto object = path + "/objects/" + hash.left(2) + "/" + hash;
        ASSERT_TRUE(QFile::exists(object));
        EXPECT_EQ(store.clear(), CacheWrite::Done);
        EXPECT_FALSE(QFile::exists(object));
    }
}

TEST(LibraryCacheStore, KeepsOnlyAPlainContentType)
{
    Cache cache;
    auto store = cache.open();
    const auto target = allowedTarget("https://example.org/1");
    for (const auto& [sent, kept] : std::vector<std::pair<std::string, std::string>>{{"text/html", "text/html"},
                                                                                     {"text/\xFFhtml", ""},
                                                                                     {"a\nb", ""},
                                                                                     {std::string(256, 'a'), std::string(256, 'a')},
                                                                                     {std::string(257, 'a'), ""}})
    {
        ASSERT_EQ(store.store(target, CacheKind::Page, {.status = 200, .contentType = sent}, "x"), CacheWrite::Done);
        EXPECT_EQ(store.load(target).value_or(CachedBody{}).entry.contentType, kept);
    }
}

TEST(LibraryCacheStore, ABusyOrUnusableFolderIsReportedAndLeftAlone)
{
    Cache cache;
    auto store = cache.open();
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    {
        QLockFile other(cache.path() + "/index.lock");
        ASSERT_TRUE(other.tryLock());
        EXPECT_EQ(put(store, "https://example.org/2", "two"), CacheWrite::Busy);
        EXPECT_EQ(store.clear(), CacheWrite::Busy);
        EXPECT_FALSE(store.usage()) << "unknown, not empty";
        EXPECT_FALSE(store.totalBytes());
        EXPECT_EQ(get(store, "https://example.org/1"), "(none)");
    }
    EXPECT_EQ(get(store, "https://example.org/1"), "one");
    // A folder where the index should be: it exists and can't be read.
    ASSERT_TRUE(QFile::remove(cache.path() + "/index.json"));
    ASSERT_TRUE(QDir().mkpath(cache.path() + "/index.json"));
    EXPECT_EQ(put(store, "https://example.org/2", "two"), CacheWrite::Failed);
    EXPECT_TRUE(QFile::exists(cache.object("one")));
    // A folder where a body should be: unreadable, so the entry stays.
    ASSERT_TRUE(QDir().rmdir(cache.path() + "/index.json"));
    ASSERT_EQ(put(store, "https://example.org/1", "one"), CacheWrite::Done);
    ASSERT_TRUE(QFile::remove(cache.object("one")));
    ASSERT_TRUE(QDir().mkpath(cache.object("one")));
    EXPECT_EQ(get(store, "https://example.org/1"), "(none)");
    EXPECT_EQ(store.totalBytes(), 3U);
    // A file where the folder should be.
    const auto file = cache.folder.filePath("file");
    write(file, "x");
    CacheStore blocked(file);
    EXPECT_EQ(put(blocked, "https://example.org/1", "one"), CacheWrite::Failed);
    EXPECT_EQ(read(file), "x");
}

TEST(LibraryCacheStore, CachesWebTargetsOnly)
{
    Cache cache;
    auto store = cache.open();
#ifdef _WIN32
    const auto local = allowedTarget("C:/data/a.xml");
#else
    const auto local = allowedTarget("/data/a.xml");
#endif
    EXPECT_EQ(store.store(local, CacheKind::Document, {.status = 200}, "x"), CacheWrite::NotWeb);
    EXPECT_FALSE(store.load(local));
    EXPECT_FALSE(QFileInfo::exists(cache.path()));
}

} // namespace

int motrack::library_service::testing::runCacheProcess(const QStringList& arguments)
{
    if (arguments.at(1) == "--cache-crash")
    {
        QDir().mkpath(arguments.at(2));
        QLockFile lock(arguments.at(2) + "/index.lock");
        std::_Exit(lock.tryLock() ? 0 : 1);
    }
    CacheStore store(arguments.at(2), {.budgetBytes = 100'000, .lockTime = 60s});
    const auto writer = arguments.at(3).toInt();
    for (int number = 0; number < WRITES; ++number)
    {
        const auto url = writtenUrl(writer, number);
        if (put(store, url, QByteArray::fromStdString(url)) != CacheWrite::Done)
        {
            return 1;
        }
    }
    return 0;
}
