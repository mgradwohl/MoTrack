#include "library_service/cache_store.hpp"

#include "test_support.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/// The browse cache (docs/library-browser.md §5, slice I6.6), on temporary folders.
namespace
{

using namespace motrack::library_service;
using namespace std::chrono_literals;
using motrack::library::AddressClass;
using motrack::library_service::testing::allowedTarget;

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
        const auto hash = QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex());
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
    return store.store(target, target, AddressClass::Public, CacheKind::Document, body);
}

/// The stored bytes, or "(none)".
std::string get(CacheStore& store, const std::string& url)
{
    const auto found = store.load(allowedTarget(url));
    return found ? found->bytes.toStdString() : "(none)";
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
    ASSERT_EQ(store.store(asked, answered, AddressClass::Private, CacheKind::Page, body), CacheWrite::Done);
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
        ASSERT_EQ(put(store, "https://example.org/2", "two"), CacheWrite::Done);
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

TEST(LibraryCacheStore, ConcurrentStoresLoseNoEntry)
{
    Cache cache;
    constexpr int WRITERS = 4;
    constexpr int EACH = 8;
    const auto url = [](int writer, int number)
    {
        return "https://example.org/" + std::to_string(writer) + "/" + std::to_string(number);
    };
    {
        std::vector<std::jthread> writers;
        writers.reserve(WRITERS);
        for (int writer = 0; writer < WRITERS; ++writer)
        {
            writers.emplace_back(
                [&cache, &url, writer]
                {
                    CacheStore store(cache.path(), {.budgetBytes = 100'000, .lockTime = 60s, .now = {}});
                    for (int number = 0; number < EACH; ++number)
                    {
                        const auto text = url(writer, number);
                        EXPECT_EQ(put(store, text, QByteArray::fromStdString(text)), CacheWrite::Done);
                    }
                });
        }
    }
    auto store = cache.open();
    for (int writer = 0; writer < WRITERS; ++writer)
    {
        for (int number = 0; number < EACH; ++number)
        {
            EXPECT_EQ(get(store, url(writer, number)), url(writer, number));
        }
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
    EXPECT_EQ(store.store(local, local, AddressClass::Public, CacheKind::Document, "x"), CacheWrite::NotWeb);
    EXPECT_FALSE(store.load(local));
    EXPECT_FALSE(QFileInfo::exists(cache.path()));
}

} // namespace
