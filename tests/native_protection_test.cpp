#include "container_fixture.hpp"
#include "envelope_fixture.hpp"
#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "native_container.hpp"
#include "native_contents.hpp"
#include "protected_originals.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

// The protection of version-8 files, which does not read their media. It needs only the container, so the JSON, the
// archives and the media are any bytes here.

namespace
{

using namespace motrack::test;
using motrack::checkDestination;
using motrack::DestinationCheck;
using motrack::NativeContents;
using motrack::NativeContentsFailure;
using motrack::NativeMatch;
using motrack::NativeReading;
using motrack::protectNativeFile;
using motrack::detail::NativeComparison;
using Change = std::function<void(Zip&)>;

constexpr std::size_t FIRST_ARCHIVE = 1;
constexpr std::size_t LAST_ARCHIVE = 2;
constexpr std::size_t MEDIA = 3;
constexpr std::size_t PROJECT = 4;

/// `before` changes the parts before their headers are made right, and `after` any byte later.
std::unique_ptr<SparseDevice> container(const Change& after = {}, const Change& before = {}, quint64 zeros = 0)
{
    Zip zip{.members = {member("save", numbered(0).toByteArray(QUuid::WithoutBraces)),
                        member("tracker/0.trz", "first archive"),
                        member("tracker/1.trz", "last archive", Descriptor::ShortSigned),
                        member("media/0", "video with many bytes", Descriptor::LongSigned, zeros),
                        member("project.json", R"({"project":1})")}};
    if (before)
    {
        before(zip);
    }
    zip = seal(std::move(zip));
    if (after)
    {
        after(zip);
    }
    return write(zip);
}

/// One wrong bit, with the same size and the old checksums.
Change flip(std::size_t index)
{
    return [index](Zip& zip)
    {
        zip.members.at(index).content[2] ^= 1;
    };
}

/// Other content with right checksums. The size is the same.
Change replaced(std::size_t index)
{
    return [index](Zip& zip)
    {
        auto& item = zip.members.at(index);
        auto content = item.content;
        content[2] = static_cast<char>(content[2] ^ 1);
        item = member(item.central.name,
                      content,
                      item.descriptor.isEmpty() ? Descriptor::None
                      : index == MEDIA          ? Descriptor::LongSigned
                                                : Descriptor::ShortSigned);
    };
}

void damageHeader(Zip& zip, std::size_t index)
{
    zip.members.at(index).local.signature ^= 1U;
}

Change headerOf(std::size_t index)
{
    return [index](Zip& zip)
    {
        damageHeader(zip, index);
    };
}

void otherSave(Zip& zip)
{
    zip.members.at(0) = member("save", numbered(7).toByteArray(QUuid::WithoutBraces));
}

NativeContents contentsOf(const Change& after = {}, const Change& before = {})
{
    return motrack::readNativeContents(*container(after, before));
}

class NativeProtection : public testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
        write("lab.motrack", container());
    }

  public:
    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }
    void write(const QString& name, const QByteArray& bytes) const
    {
        QFile file(path(name));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }
    void write(const QString& name, const std::unique_ptr<SparseDevice>& device) const
    {
        write(name, device->readAll());
    }
    [[nodiscard]] DestinationCheck check(const QString& name) const
    {
        return checkDestination(path(name));
    }
    /// What protecting the file says, or "protected". After a refusal, nothing is protected.
    [[nodiscard]] std::string protect(const QString& name, const NativeContents& opened) const
    {
        try
        {
            std::ignore = protectNativeFile(path(name), opened);
        }
        catch (const motrack::ContainerReadError& error)
        {
            EXPECT_EQ(check(name), DestinationCheck::Different);
            return error.what();
        }
        return "protected";
    }

  private:
    QTemporaryDir m_Directory;
};

constexpr auto CHANGED = "This project file changed after it was opened. Open it again.";

TEST_F(NativeProtection, NeverReadsTheContentOfMedia)
{
    constexpr quint64 ZEROS = quint64{5} * 1024 * 1024 * 1024;
    for (const bool damaged : {false, true})
    {
        const auto device = container(damaged ? headerOf(MEDIA) : Change(), {}, ZEROS);
        ASSERT_GT(device->size(), static_cast<qint64>(ZEROS));
        const auto contents = motrack::readNativeContents(*device);
        EXPECT_EQ(contents.size, device->size());
        EXPECT_EQ(contents.archiveDigests, (std::vector{sha256("first archive"), sha256("last archive")}));
        EXPECT_GT(device->reads, 0);
        EXPECT_LT(device->bytesRead, 3000); // The end and some headers twice.
    }
}

TEST_F(NativeProtection, OnlyDamagedMediaDoesNotCount)
{
    const auto right = contentsOf();
    EXPECT_EQ(right.saveId, numbered(0));
    EXPECT_EQ(right.projectDigest, sha256(R"({"project":1})"));
    EXPECT_EQ(contentsOf(flip(MEDIA)), right);
    EXPECT_EQ(contentsOf(headerOf(MEDIA)), right);
    // A read error in its header neither.
    const auto whole = container();
    EXPECT_EQ(motrack::readNativeContents(*whole), right);
    int same = 0;
    for (int failing = 1; failing <= whole->reads; ++failing)
    {
        const auto device = container();
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        const auto reading = motrack::detail::nativeReading(*device);
        same += reading ? 1 : 0;
        EXPECT_TRUE(reading ? *reading == right : reading.error() == NativeContentsFailure::NoAnswer) << failing;
    }
    EXPECT_EQ(same, 2); // Its header and its descriptor.

    for (const auto index : {FIRST_ARCHIVE, LAST_ARCHIVE, PROJECT})
    {
        EXPECT_NE(contentsOf(flip(index)), right) << index;
        EXPECT_NE(contentsOf({}, replaced(index)), right) << index;
    }
    EXPECT_NE(contentsOf({}, replaced(MEDIA)), right); // Its CRC-32 is another one.
    EXPECT_NE(contentsOf({}, otherSave), right);
    EXPECT_NE(contentsOf({}, [](Zip& zip) { zip.members.push_back(member("media/1", {})); }), right);
    EXPECT_NE(contentsOf(headerOf(FIRST_ARCHIVE)),
              contentsOf(headerOf(FIRST_ARCHIVE), [](Zip& zip) { zip.members[FIRST_ARCHIVE].central.crc ^= 1U; }));
    // Nobody knows where an archive with a wrong header starts.
    EXPECT_EQ(contentsOf(headerOf(FIRST_ARCHIVE)).archiveDigests, (std::vector{QByteArray(), sha256("last archive")}));
}

TEST_F(NativeProtection, EachPartCounts)
{
    const auto known = contentsOf();
    EXPECT_EQ(motrack::matchNativeContents(known, known), NativeMatch::Same);
    const std::vector<std::function<void(NativeContents&)>> changes{
        [](NativeContents& now) { ++now.size; },
        [](NativeContents& now) { now.saveId = numbered(7); },
        [](NativeContents& now) { now.directoryDigest.clear(); },
        [](NativeContents& now) { now.projectDigest.clear(); },
        [](NativeContents& now) { now.archiveDigests[1].clear(); },
        [](NativeContents& now) { now.archiveDigests.pop_back(); },
    };
    for (const auto& change : changes)
    {
        auto now = known;
        change(now);
        EXPECT_EQ(motrack::matchNativeContents(known, now), NativeMatch::Different);
        // Also if one archive was not read. Alone, that is no proof of a change, but also none that there was none.
        auto partly = known;
        partly.archiveDigests[0].clear();
        EXPECT_EQ(motrack::matchNativeContents(partly, now), NativeMatch::Different);
        EXPECT_EQ(motrack::matchNativeContents(partly, known), NativeMatch::Unknown);
    }
    auto unread = known;
    unread.archiveDigests[1].clear();
    EXPECT_EQ(motrack::matchNativeContents(unread, contentsOf(flip(LAST_ARCHIVE))), NativeMatch::Unknown);
}

TEST_F(NativeProtection, AFileThatCannotBeReadCouldBeTheProtectedOne)
{
    const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    ASSERT_TRUE(QDir().mkdir(path("folder.motrack")));
    EXPECT_EQ(check("folder.motrack"), DestinationCheck::Unknown);
    write("locked.motrack", container(flip(PROJECT)));
    EXPECT_EQ(check("locked.motrack"), DestinationCheck::Different);
    const auto restore =
        qScopeGuard([this] { QFile::setPermissions(path("locked.motrack"), QFileDevice::ReadOwner | QFileDevice::WriteOwner); });
    QFile::setPermissions(path("locked.motrack"), QFileDevice::Permissions());
    if (QFile file(path("locked.motrack")); file.open(QIODevice::ReadOnly))
    {
        GTEST_SKIP() << "This user can read every file.";
    }
    EXPECT_EQ(check("locked.motrack"), DestinationCheck::Unknown);
}

TEST_F(NativeProtection, FindsTheFileUnderEveryName)
{
    auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    EXPECT_TRUE(original->native);
    EXPECT_FALSE(original->contents);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Protected);
    write("copy.motrack", container());
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
    // A full comparison would say Different for these two.
    write("copy.motrack", container(flip(MEDIA)));
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
    write("copy.motrack", container(headerOf(MEDIA)));
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
    std::error_code error;
    std::filesystem::create_hard_link(
        motrack::toFilesystemPath(path("lab.motrack")), motrack::toFilesystemPath(path("hard.motrack")), error);
    if (!error)
    {
        EXPECT_EQ(check("hard.motrack"), DestinationCheck::Protected);
    }
    // It loses a bit of its media and is then moved, and another file takes its place.
    write("lab.motrack", container(flip(MEDIA)));
    ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("moved.motrack")));
    EXPECT_GE(check("moved.motrack"), DestinationCheck::SameContents);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Protected);
    write("lab.motrack", "another file");
    EXPECT_GE(check("moved.motrack"), DestinationCheck::SameContents);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Protected);

    // The writers refuse it as any other file.
    const auto reasonOf = [](const std::function<void()>& work)
    {
        try
        {
            work();
        }
        catch (const motrack::ProtectedDestinationError& refused)
        {
            return refused.reason();
        }
        return DestinationCheck::Different;
    };
    EXPECT_EQ(reasonOf([&] { const motrack::ReplacementPermit permit(path("copy.motrack")); }), DestinationCheck::SameContents);
    EXPECT_EQ(reasonOf([&] { motrack::requireUnprotectedDestination(path("lab.motrack")); }), DestinationCheck::Protected);
    original.reset();
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::Different);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Different);
}

/// On a drive that gives no identities, only the contents can tell files apart.
class NativeProtectionWithoutIdentities : public NativeProtection
{
  protected:
    void SetUp() override
    {
        NativeProtection::SetUp();
        motrack::detail::hideFileIdentities(true);
        ASSERT_FALSE(motrack::localFileIdentity(path("lab.motrack")));
        ASSERT_FALSE(motrack::equivalentLocalFiles(path("lab.motrack"), path("lab.motrack")));
    }
    void TearDown() override
    {
        motrack::detail::hideFileIdentities(false);
    }

  public:
    /// False if the drive has no hard links.
    [[nodiscard]] bool link(const QString& from, const QString& to) const
    {
        std::error_code error;
        std::filesystem::create_hard_link(motrack::toFilesystemPath(path(from)), motrack::toFilesystemPath(path(to)), error);
        return !error;
    }
};

TEST_F(NativeProtectionWithoutIdentities, FindsTheFileUnderEveryName)
{
    const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    EXPECT_FALSE(original->identity);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Protected);
    const bool linked = link("lab.motrack", "hard.motrack");
    for (const auto& change : {Change(), flip(MEDIA), headerOf(MEDIA)})
    {
        // Damage to the media that came later, and a copy with other damage.
        write("lab.motrack", container(flip(MEDIA)));
        write("copy.motrack", container(change));
        EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
        EXPECT_TRUE(!linked || check("hard.motrack") == DestinationCheck::SameContents);
    }
    for (const auto index : {FIRST_ARCHIVE, MEDIA, PROJECT})
    {
        write("other.motrack", container({}, replaced(index)));
        EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    }
    ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("moved.motrack")));
    EXPECT_EQ(check("moved.motrack"), DestinationCheck::SameContents);
    EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Protected);
}

TEST_F(NativeProtectionWithoutIdentities, FindsTheFileThatIsInThePlaceNow)
{
    const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    const auto size = container()->size();
    ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("moved.motrack")));
    const auto noContainer = [size](char letter)
    {
        return QByteArray(size, letter);
    };
    // Another version-8 file, and then a file of another kind. Only a copy or a link of it can be the file in the place.
    for (const bool native : {true, false})
    {
        SCOPED_TRACE(native);
        QFile::remove(path("lab.motrack"));
        QFile::remove(path("hard.motrack"));
        const auto inPlace = native ? container(flip(PROJECT))->readAll() : noContainer('x');
        write("lab.motrack", inPlace);
        write("copy.motrack", inPlace);
        EXPECT_EQ(check("copy.motrack"), DestinationCheck::Unknown);
        if (link("lab.motrack", "hard.motrack"))
        {
            EXPECT_EQ(check("hard.motrack"), DestinationCheck::Unknown);
        }
        EXPECT_EQ(check("moved.motrack"), DestinationCheck::SameContents);
        write("other.motrack", noContainer('y'));
        EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
        for (const auto& change : {flip(LAST_ARCHIVE), headerOf(FIRST_ARCHIVE)})
        {
            write("other.motrack", container(change));
            EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
        }
    }
}

TEST_F(NativeProtectionWithoutIdentities, DoesNotReadMediaWhileTheFileIsStillRead)
{
    static const NativeProtection* test = nullptr;
    static int listed = 0;
    test = this;
    listed = 0;
    const auto restore = qScopeGuard([] { motrack::detail::setProtectionObserver(nullptr); });
    write("copy.motrack", container(flip(MEDIA)));
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString&)
        {
            if (step == motrack::detail::ProtectionStep::Listed)
            {
                ++listed;
                // With the media, the answer would be Reading, because the files are different.
                EXPECT_EQ(test->check("copy.motrack"), DestinationCheck::Unknown);
            }
        });
    const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    EXPECT_EQ(listed, 1);
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
}

TEST_F(NativeProtection, OtherFilesCanBeReplaced)
{
    const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
    const auto size = container()->size();
    const std::vector<std::unique_ptr<SparseDevice>> others = [&]
    {
        std::vector<std::unique_ptr<SparseDevice>> result;
        for (const auto index : {FIRST_ARCHIVE, LAST_ARCHIVE, MEDIA, PROJECT})
        {
            result.push_back(container({}, replaced(index)));
        }
        result.push_back(container(flip(FIRST_ARCHIVE)));
        result.push_back(container(headerOf(FIRST_ARCHIVE)));
        result.push_back(container({}, otherSave));
        // It can no longer be read as a version-8 file, so its bytes are other ones.
        result.push_back(container([](Zip& zip) { zip.endSignature ^= 1U; }));
        return result;
    }();
    for (const auto& other : others)
    {
        ASSERT_EQ(other->size(), size);
        write("other.motrack", other);
        EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    }
    write("other.motrack", QByteArray(size, 'x'));
    EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    write("other.motrack", "short");
    EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    EXPECT_EQ(check("new.motrack"), DestinationCheck::Different);
    std::atomic_bool cancelled = true;
    write("other.motrack", QByteArray(size, 'x'));
    EXPECT_EQ(checkDestination(path("other.motrack"), &cancelled), DestinationCheck::Unknown);
}

TEST_F(NativeProtection, ProtectsOnlyTheFileThatWasOpened)
{
    const auto opened = contentsOf();
    EXPECT_EQ(protect("lab.motrack", opened), "protected");
    // Damage to the media that came later is still damage of this file.
    write("lab.motrack", container(flip(MEDIA)));
    EXPECT_EQ(protect("lab.motrack", opened), "protected");
    write("lab.motrack", container(headerOf(MEDIA)));
    EXPECT_EQ(protect("lab.motrack", opened), "protected");
    for (const auto index : {FIRST_ARCHIVE, LAST_ARCHIVE, PROJECT})
    {
        write("lab.motrack", container(flip(index)));
        EXPECT_EQ(protect("lab.motrack", opened), CHANGED) << index;
    }
    write("lab.motrack", container({}, replaced(MEDIA)));
    EXPECT_EQ(protect("lab.motrack", opened), CHANGED);
    write("lab.motrack", container({}, otherSave));
    EXPECT_EQ(protect("lab.motrack", opened), CHANGED);
    write("lab.motrack", container(headerOf(FIRST_ARCHIVE)));
    EXPECT_EQ(protect("lab.motrack", opened), CHANGED);
    write("lab.motrack", "another file");
    EXPECT_EQ(protect("lab.motrack", opened), CHANGED);

    // An archive that the opening did not read says nothing. The protection then knows its real digest.
    auto unread = opened;
    unread.archiveDigests[1].clear();
    write("lab.motrack", container(flip(LAST_ARCHIVE)));
    const auto original = protectNativeFile(path("lab.motrack"), unread);
    EXPECT_EQ(original->native, contentsOf(flip(LAST_ARCHIVE)));
    write("other.motrack", container());
    EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
}

TEST_F(NativeProtection, IsListedBeforeItIsRead)
{
    static const NativeProtection* test = nullptr;
    static int listed = 0;
    test = this;
    listed = 0;
    const auto restore = qScopeGuard([] { motrack::detail::setProtectionObserver(nullptr); });
    write("other.motrack", "other");
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString&)
        {
            if (step == motrack::detail::ProtectionStep::Listed)
            {
                ++listed;
                EXPECT_EQ(test->check("lab.motrack"), DestinationCheck::Protected);
                EXPECT_EQ(test->check("other.motrack"), DestinationCheck::Reading);
                EXPECT_EQ(test->check("new.motrack"), DestinationCheck::Different);
                // Another program changes the file now.
                if (listed == 2)
                {
                    test->write("lab.motrack", container(flip(PROJECT)));
                }
            }
        });
    {
        const auto original = protectNativeFile(path("lab.motrack"), contentsOf());
        EXPECT_EQ(check("other.motrack"), DestinationCheck::Different);
    }
    EXPECT_EQ(protect("lab.motrack", contentsOf()), CHANGED);
    EXPECT_EQ(listed, 2);
}

TEST_F(NativeProtection, WhatCannotBeReadIsNotProtected)
{
    const auto opened = contentsOf();
    EXPECT_THROW(std::ignore = protectNativeFile(path("missing.motrack"), opened), motrack::ProjectError);
    EXPECT_THROW(std::ignore = protectNativeFile(path("."), opened), motrack::ProjectError);
    std::atomic_bool cancelled = true;
    EXPECT_THROW(std::ignore = protectNativeFile(path("lab.motrack"), opened, &cancelled), motrack::DestinationCheckCancelled);
    EXPECT_EQ(check("lab.motrack"), DestinationCheck::Different);
    const auto reading = motrack::readNativeContents(path("lab.motrack"), &cancelled);
    ASSERT_FALSE(reading);
    EXPECT_EQ(reading.error(), NativeContentsFailure::NoAnswer);
    const auto missing = motrack::readNativeContents(path("missing.motrack"));
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error(), NativeContentsFailure::NoAnswer);
    write("other.motrack", "another file");
    const auto other = motrack::readNativeContents(path("other.motrack"));
    ASSERT_FALSE(other);
    EXPECT_EQ(other.error(), NativeContentsFailure::NoContainer);

    // Cancelled during each read.
    const auto whole = container();
    std::ignore = motrack::readNativeContents(*whole);
    for (int at = 1; at <= whole->reads; ++at)
    {
        std::atomic_bool stop = false;
        const auto device = container();
        device->onRead = [&](int read)
        {
            stop = read >= at;
            return true;
        };
        EXPECT_THROW(std::ignore = motrack::readNativeContents(*device, &stop), motrack::ProjectError);
        EXPECT_EQ(device->reads, at);
    }
}

/// A file whose time changes at one read.
class TouchedFile final : public QFile
{
  public:
    using QFile::QFile;
    int touchAt = 0;
    int reads = 0;

  protected:
    qint64 readData(char* data, qint64 maximum) override
    {
        if (++reads == touchAt)
        {
            // Through another handle, as another program does it. This object can still have the old time.
            QFile other(fileName());
            EXPECT_TRUE(other.open(QIODevice::ReadWrite) &&
                        other.setFileTime(QDateTime::fromSecsSinceEpoch(1'700'000'000), QFileDevice::FileModificationTime));
        }
        return QFile::readData(data, maximum);
    }
};

TEST_F(NativeProtection, AChangeWhileReadingGivesNoAnswer)
{
    // Also if the changed file would be refused.
    for (const auto& [refused, hidden] : {std::pair(false, false), std::pair(true, false), std::pair(false, true)})
    {
        const auto restore = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
        motrack::detail::hideFileIdentities(hidden);
        write("lab.motrack", container([refused = refused](Zip& zip) { zip.members[PROJECT].local.signature ^= refused ? 1U : 0U; }));
        TouchedFile file(path("lab.motrack"));
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        file.touchAt = 3;
        EXPECT_THROW(std::ignore = motrack::readNativeContents(file), motrack::ContainerReadError);
        EXPECT_GE(file.reads, 3);
    }
    const auto device = container();
    device->onRead = [raw = device.get()](int read)
    {
        raw->length += read == 5 ? 1 : 0;
        return true;
    };
    EXPECT_THROW(std::ignore = motrack::readNativeContents(*device), motrack::ContainerReadError);
}

TEST_F(NativeProtection, ComparesWhatCouldBeRead)
{
    using motrack::detail::compareNative;
    const NativeReading right = contentsOf();
    const NativeReading media = contentsOf(flip(MEDIA));
    const NativeReading other = contentsOf(flip(PROJECT));
    const NativeReading none = std::unexpected(NativeContentsFailure::NoContainer);
    const NativeReading unknown = std::unexpected(NativeContentsFailure::NoAnswer);
    EXPECT_EQ(compareNative(right, media), NativeComparison::Same);
    EXPECT_EQ(compareNative(right, other), NativeComparison::Different);
    EXPECT_EQ(compareNative(right, none), NativeComparison::Different);
    EXPECT_EQ(compareNative(none, right), NativeComparison::Different);
    EXPECT_EQ(compareNative(none, none), NativeComparison::NoContainer);
    // Nobody knows the content of this archive, but its header alone makes the files different.
    EXPECT_EQ(compareNative(contentsOf(headerOf(FIRST_ARCHIVE)), right), NativeComparison::Different);
    EXPECT_EQ(compareNative(contentsOf(headerOf(FIRST_ARCHIVE)), contentsOf(headerOf(FIRST_ARCHIVE))), NativeComparison::Same);
    for (const auto& reading : {right, none, unknown})
    {
        EXPECT_EQ(compareNative(unknown, reading), NativeComparison::NoAnswer);
        EXPECT_EQ(compareNative(reading, unknown), NativeComparison::NoAnswer);
    }
}

TEST_F(NativeProtection, AFileThatWasProtectedAsAWholeIsComparedAsAWhole)
{
    // Also if it looks like a version-8 file, or is one.
    const auto original = motrack::protectOriginal(path("lab.motrack"));
    EXPECT_TRUE(original->contents);
    EXPECT_FALSE(original->native);
    write("copy.motrack", container());
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
    write("copy.motrack", container(flip(MEDIA)));
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::Different);
    // A container without a readable directory is only protected in this way.
    write("broken.motrack", container([](Zip& zip) { zip.endSignature ^= 1U; }));
    EXPECT_EQ(protect("broken.motrack", contentsOf()), CHANGED);
    const auto broken = motrack::protectOriginal(path("broken.motrack"));
    write("copy.motrack", container([](Zip& zip) { zip.endSignature ^= 1U; }));
    EXPECT_EQ(check("copy.motrack"), DestinationCheck::SameContents);
}

} // namespace
