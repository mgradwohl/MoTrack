#include "native_envelope.hpp"

#include "container_fixture.hpp"
#include "envelope_fixture.hpp"
#include "legacy_project.hpp"
#include "native_document.hpp"
#include "tracker_archive.hpp"
#include "workspace_storage.hpp"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1StringView>
#include <QStringList>
#include <QThread>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using namespace motrack::test;
using motrack::ContainerDirectory;
using motrack::ContainerEntry;
using motrack::ContainerEntryKind;
using motrack::EnvelopeContents;
using motrack::EnvelopeExperiment;
using motrack::EnvelopeSource;
using motrack::MediaDamage;
using motrack::MediaRecord;
using motrack::NativeEnvelope;
using motrack::SourceProblem;
using motrack::detail::ChecksumResult;

constexpr auto SAVE_ID = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr auto DOCUMENT_ID = "11111111-1111-4111-8111-111111111111";
constexpr auto GROUP_ID = "22222222-2222-4222-8222-222222222222";
constexpr auto FIRST_MEMBER_ID = "33333333-3333-4333-8333-333333333333";
constexpr auto SECOND_MEMBER_ID = "44444444-4444-4444-8444-444444444444";

QUuid uuid(const char* text)
{
    return QUuid::fromString(QLatin1StringView(text));
}

/// The record of media that was left out.
MediaRecord leftOut(const QByteArray& bytes)
{
    auto record = recordOf(bytes);
    record.blocks.clear();
    record.missing = true;
    return record;
}

QJsonObject body(const QString& name = "body")
{
    return {{"media", QJsonObject{{"movie", true}}}, {"name", name}, {"readerRevision", 3}};
}

EnvelopeExperiment experiment(const QUuid& id, std::optional<std::vector<int>> stored = {}, const QString& member = {})
{
    return {.id = id, .member = member, .body = body(id.toString()), .stored = std::move(stored)};
}

EnvelopeSource standalone(const QUuid& id, std::optional<std::vector<int>> stored = {}, std::optional<int> archive = {})
{
    return {.groupId = {}, .archive = archive, .experiments = {experiment(id, std::move(stored))}, .problem = {}};
}

/// One document with stored media and media that was left out, and one archive group with a hidden member.
NativeEnvelope sample()
{
    return {
        .saveId = uuid(SAVE_ID),
        .archives = {{.size = 1000, .sha256 = QByteArray(32, '\xab')}},
        .media = {recordOf(mediaBytes(300'000)), leftOut("video")},
        .sources = {{.groupId = {},
                     .archive = {},
                     .experiments = {{.id = uuid(DOCUMENT_ID),
                                      .member = {},
                                      .body = {{"media", QJsonObject{{"movie", true}}}, {"readerRevision", 3}},
                                      .stored = std::vector{0, 1}}},
                     .problem = {}},
                    {.groupId = uuid(GROUP_ID),
                     .archive = 0,
                     .experiments =
                         {{.id = uuid(FIRST_MEMBER_ID), .member = "a.trk", .body = {{"mass", 0.1}, {"media", QJsonObject{}}}, .stored = {}},
                          {.id = uuid(SECOND_MEMBER_ID),
                           .member = QChar(0xfeff) + QString::fromUtf8("\xC3\x9C/b.trk"),
                           .body = {{"media", QJsonObject{}}},
                           .stored = {}}},
                     .problem = {}}},
        .view = {.shown = {uuid(DOCUMENT_ID), uuid(FIRST_MEMBER_ID)}, .selected = uuid(FIRST_MEMBER_ID)}};
}

/// The directory of a file that has this envelope and no damage.
ContainerDirectory directoryOf(const NativeEnvelope& envelope)
{
    ContainerDirectory result;
    result.saveId = envelope.saveId;
    for (const auto& record : envelope.archives)
    {
        const auto index = static_cast<int>(result.archives.size());
        result.archives.push_back(
            {.name = {}, .kind = ContainerEntryKind::Archive, .index = index, .size = record.size, .crc32 = 0, .dataPosition = 100});
    }
    for (int index = 0; const auto& record : envelope.media)
    {
        if (!record.missing)
        {
            result.media.push_back(
                {.name = {}, .kind = ContainerEntryKind::Media, .index = index, .size = record.size, .crc32 = 0, .dataPosition = 100});
        }
        ++index;
    }
    return result;
}

std::string refusalOf(const std::function<void()>& work)
{
    try
    {
        work();
    }
    catch (const motrack::ProjectError& error)
    {
        return error.what();
    }
    return {};
}

std::string readRefusal(const QByteArray& json, const ContainerDirectory& directory)
{
    return refusalOf([&] { static_cast<void>(motrack::readNativeEnvelope(json, directory)); });
}

std::string writeRefusal(const NativeEnvelope& envelope)
{
    return refusalOf([&] { static_cast<void>(motrack::writeNativeEnvelope(envelope)); });
}

void expectContains(const std::string& text, std::string_view part)
{
    EXPECT_NE(text.find(part), std::string::npos) << "\"" << text << "\" instead of \"" << part << "\"";
}

/// `root` with another value at a path such as "sources.0.id". An undefined value removes the key or the item.
QJsonValue changed(const QJsonValue& root, const QStringList& path, const QJsonValue& value)
{
    if (path.isEmpty())
    {
        return value;
    }
    const auto& key = path.front();
    if (root.isArray())
    {
        auto array = root.toArray();
        const auto index = key.toLongLong();
        if (index == array.size())
        {
            array.append(value);
            return array;
        }
        const auto item = changed(array.at(index), path.sliced(1), value);
        if (item.isUndefined())
        {
            array.removeAt(index);
        }
        else
        {
            array.replace(index, item);
        }
        return array;
    }
    auto object = root.toObject();
    object.insert(key, changed(object.value(key), path.sliced(1), value)); // An undefined value removes the key.
    return object;
}

/// A path in the JSON and its new value.
using Change = std::pair<const char*, QJsonValue>;

QJsonObject objectOf(const QByteArray& json)
{
    auto object = motrack::parseWorkspaceJson(json);
    object.remove("checksum");
    return object;
}

/// The bytes of the sample with these changes and a right checksum.
QByteArray sampleWith(const std::vector<Change>& changes)
{
    QJsonValue root = objectOf(motrack::writeNativeEnvelope(sample()));
    for (const auto& [path, value] : changes)
    {
        root = changed(root, QString::fromLatin1(path).split('.'), value);
    }
    return motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(root.toObject()));
}

EnvelopeContents readSample(const QByteArray& json)
{
    return motrack::readNativeEnvelope(json, directoryOf(sample()));
}

void expectRoundTrip(const NativeEnvelope& envelope)
{
    const auto json = motrack::writeNativeEnvelope(envelope);
    const auto contents = motrack::readNativeEnvelope(json, directoryOf(envelope));
    EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
    EXPECT_TRUE(contents.envelope == envelope);
    EXPECT_EQ(motrack::writeNativeEnvelope(contents.envelope), json);
}

/// Runs `work` with the smallest stack that a worker thread has (macOS).
void onSmallStack(const std::function<void()>& work)
{
    std::exception_ptr failure;
    const std::unique_ptr<QThread> thread(QThread::create(
        [&]
        {
            try
            {
                work();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }));
    thread->setStackSize(512U * 1024U);
    thread->start();
    thread->wait();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

TEST(NativeEnvelope, HasTheBytesThatPythonCalculated)
{
    // `table`, the digests and the checksum come from Python's hashlib, not from this code:
    //   media = bytes(i % 251 for i in range(300000))
    //   table = b"".join(sha256(media[i:i + 262144]).digest() for i in range(0, len(media), 262144))
    //   sha256(b"MoTrack media 1\n300000\n" + table).hexdigest()
    //   sha256(b"MoTrack media 1\n5\n" + sha256(b"video").digest()).hexdigest()
    //   sha256(b"MoTrack native checksum 2\n" + json).hexdigest(), where `json` is the text below without its checksum
    const QByteArray golden =
        R"({"checksum":"ca592c3c4336b6927c5417a8da05aa41fd2e0b09eebbceaff6512928df26ec20",)"
        R"("archives":[{"sha256":"abababababababababababababababababababababababababababababababab","size":"1000"}],"format":"MoTrack",)"
        R"("media":[{"blockSize":262144,"blocks":"31a1f9dea0169551092d05e8bf4a446228c8c3eb4c9b713c66adcb7fd53c89be)"
        R"(371e561a4a03aa7599de805ab6695e156809fcdbd2a6a404b65e0b65180239d5",)"
        R"("digest":"a21f1cbcbd1c8effad19f5537c65d28e5abdb180141d84cc21ff95aca5bd8e12","size":"300000"},)"
        R"({"blockSize":262144,"digest":"29cbc9fc736fed3ff4153cb24850f63243b2a3e5e7087f69eb37074666557af5","missing":true,"size":"5"}],)"
        R"("requires":[],"saveId":"0f8fad5b-d9cb-469f-a165-70867728950e",)"
        R"("sources":[{"archive":null,"document":{"media":{"movie":true,"stored":[0,1]},"readerRevision":3},)"
        R"("id":"11111111-1111-4111-8111-111111111111","kind":"document"},)"
        R"({"archive":0,"id":"22222222-2222-4222-8222-222222222222","kind":"archive-group",)"
        R"("members":[{"document":{"mass":0.1,"media":{"stored":null}},"id":"33333333-3333-4333-8333-333333333333","member":"a.trk"},)"
        R"({"document":{"media":{"stored":null}},"id":"44444444-4444-4444-8444-444444444444","member":")"
        "\\"
        "ufeff\xC3\x9C/"
        R"(b.trk"}]}],"version":8,)"
        R"("view":{"selected":"33333333-3333-4333-8333-333333333333",)"
        R"("shown":["11111111-1111-4111-8111-111111111111","33333333-3333-4333-8333-333333333333"]}})";
    EXPECT_EQ(motrack::writeNativeEnvelope(sample()).toStdString(), golden.toStdString());
    const auto contents = readSample(golden);
    EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
    EXPECT_TRUE(contents.envelope == sample());
}

TEST(NativeEnvelope, ReadsWhatItWrote)
{
    expectRoundTrip(sample());

    // One linked document, also without a tab.
    NativeEnvelope linked{.saveId = uuid(SAVE_ID), .archives = {}, .media = {}, .sources = {standalone(numbered(0))}, .view = {}};
    expectRoundTrip(linked);
    linked.view = {.shown = {numbered(0)}, .selected = {}};
    expectRoundTrip(linked);

    // A document in an archive, a portable one, a linked one, and one without any reference.
    const auto media = recordOf("picture");
    NativeEnvelope mixed{.saveId = uuid(SAVE_ID),
                         .archives = {{.size = 5, .sha256 = sha256("first")}, {.size = 6, .sha256 = sha256("second")}},
                         .media = {media, recordOf("other picture")},
                         .sources = {standalone(numbered(3), {}, 1),
                                     standalone(numbered(2), std::vector{1, 0, 1}),
                                     standalone(numbered(1), {}, 0),
                                     standalone(numbered(0), std::vector{0}),
                                     standalone(numbered(4), std::vector<int>{})},
                         .view = {.shown = {numbered(3), numbered(2)}, .selected = numbered(2)}};
    expectRoundTrip(mixed);

    // The first shown member decides the place of a group, and not its first member.
    auto group = sample();
    std::swap(group.sources[0], group.sources[1]);
    group.view = {.shown = {uuid(SECOND_MEMBER_ID), uuid(DOCUMENT_ID), uuid(FIRST_MEMBER_ID)}, .selected = uuid(SECOND_MEMBER_ID)};
    expectRoundTrip(group);
}

TEST(NativeEnvelope, AWrongEnvelopeRefusesTheFile)
{
    const auto undefined = QJsonValue(QJsonValue::Undefined);
    const auto null = QJsonValue(QJsonValue::Null);
    const QJsonArray noList;
    const QString nil = QUuid().toString(QUuid::WithoutBraces);
    const auto upper = QString("ABCDEFAB-1111-4111-8111-111111111111");
    const QJsonObject otherDocument{
        {"kind", "document"}, {"id", numbered(0).toString(QUuid::WithoutBraces)}, {"archive", 0}, {"document", QJsonObject{}}};
    auto unusedArchive = otherDocument;
    unusedArchive.insert("archive", null);
    const auto archive = QJsonObject{{"size", "1"}, {"sha256", QString(64, 'a')}};
    using Case = std::pair<std::vector<Change>, const char*>;
    const std::vector<Case> cases{
        {{{"format", "Other"}}, "not a MoTrack document"},
        {{{"format", undefined}}, "not a MoTrack document"},
        {{{"version", 9}}, "newer MoTrack (format version 9)"},
        {{{"version", 7}}, "must have version 8"},
        {{{"version", 8.5}}, "must have version 8"},
        {{{"version", "8"}}, "must have version 8"},
        {{{"other", 1}}, "the file holds the unknown key \"other\""},
        {{{"unverified", true}}, "the file holds the unknown key \"unverified\""},
        {{{"requires", undefined}}, "the required features are not a list"},
        {{{"requires", QJsonArray{1}}}, "a required feature is not a string"},
        {{{"requires", QJsonArray{"tiles"}}}, "requires the feature \"tiles\""},
        {{{"saveId", undefined}}, "its save ID is not valid"},
        {{{"saveId", nil}}, "its save ID is not valid"},
        {{{"saveId", upper}}, "its save ID is not valid"},
        {{{"saveId", DOCUMENT_ID}}, "two different save IDs"},

        {{{"archives", undefined}}, "the Tracker files are not a list"},
        {{{"archives.0", 5}}, "a Tracker file's record is not an object"},
        {{{"archives.0.name", "a"}}, "a Tracker file's record holds the unknown key \"name\""},
        {{{"archives.0.size", 1000}}, "the size of a Tracker file is not valid"},
        {{{"archives.0.size", "0"}}, "the size of a Tracker file is not valid"},
        {{{"archives.0.size", "-1"}}, "the size of a Tracker file is not valid"},
        {{{"archives.0.size", "01000"}}, "the size of a Tracker file is not valid"},
        {{{"archives.0.size", "1000 "}}, "the size of a Tracker file is not valid"},
        {{{"archives.0.size", "1001"}}, "its list of Tracker files does not match"},
        {{{"archives.0.sha256", undefined}}, "the digest of a Tracker file is not a string"},
        {{{"archives.1", archive}}, "a Tracker file belongs to no source"},
        {{{"archives.1", archive}, {"sources.0.archive", 1}}, "its list of Tracker files does not match"},

        {{{"media", undefined}}, "the media files are not a list"},
        {{{"media.0", 5}}, "a media record is not an object"},
        {{{"media.0.name", "a"}}, "a media record holds the unknown key \"name\""},
        {{{"media.0.size", 300000}}, "the size of a media file is not valid"},
        {{{"media.0.size", "0"}}, "the size of a media file is not valid"},
        {{{"media.0.size", "+300000"}}, "the size of a media file is not valid"},
        {{{"media.0.size", "9223372036854775808"}}, "the size of a media file is not valid"},
        // The table also has a wrong length then. The size in the directory still refuses the file.
        {{{"media.0.size", "9223372036854775807"}}, "its list of media files does not match"},
        {{{"media.0.size", "300001"}}, "its list of media files does not match"},
        {{{"media.0.blockSize", 262143}}, "the block size"},
        {{{"media.0.blockSize", "262144"}}, "the block size"},
        {{{"media.0.blockSize", undefined}}, "the block size"},
        {{{"media.0.digest", undefined}}, "the digest of a media file is not a string"},
        {{{"media.0.blocks", undefined}}, "the block table of a media file is not a string"},
        {{{"media.0.blocks", noList}}, "the block table of a media file is not a string"},
        {{{"media.0.missing", true}}, "left out has a block table"},
        {{{"media.1.missing", false}}, "the mark of a media file that was left out"},
        {{{"media.1.missing", null}}, "the mark of a media file that was left out"},
        {{{"media.1.missing", 1}}, "the mark of a media file that was left out"},
        {{{"media.0.missing", true}, {"media.0.blocks", undefined}}, "its list of media files does not match"},
        {{{"media.1.missing", undefined}, {"media.1.blocks", QString::fromLatin1(sha256("video").toHex())}},
         "its list of media files does not match"},

        {{{"sources", undefined}}, "the sources are not a list"},
        {{{"sources", noList}}, "it has no experiments"},
        {{{"sources.0", 5}}, "a source is not an object"},
        {{{"sources.0.kind", undefined}}, "a source has an unknown kind"},
        {{{"sources.0.kind", "tabset"}}, "a source has an unknown kind"},
        {{{"sources.0.id", undefined}}, "the ID of a source is not valid"},
        {{{"sources.0.id", nil}}, "the ID of a source is not valid"},
        {{{"sources.0.id", upper}}, "the ID of a source is not valid"},
        {{{"sources.1.id", nil}}, "the ID of a source is not valid"},
        {{{"sources.0.id", GROUP_ID}}, "an ID is used twice"},
        {{{"sources.1.id", FIRST_MEMBER_ID}}, "an ID is used twice"},
        {{{"sources.1.members.1.id", FIRST_MEMBER_ID}}, "an ID is used twice"},
        {{{"sources.1.members.1.id", DOCUMENT_ID}}, "an ID is used twice"},
        {{{"sources.0.archive", undefined}}, "names a Tracker file that does not exist"},
        {{{"sources.0.archive", "0"}}, "names a Tracker file that does not exist"},
        {{{"sources.0.archive", 1}}, "names a Tracker file that does not exist"},
        {{{"sources.0.archive", -1}}, "names a Tracker file that does not exist"},
        {{{"sources.1.archive", 0.5}}, "names a Tracker file that does not exist"},
        {{{"sources.1.archive", null}}, "names a Tracker file that does not exist"},
        {{{"sources.0.archive", 0}}, "two sources have the same Tracker file"},
        {{{"sources.1.members", undefined}}, "the members of an archive group are not a list"},
        {{{"sources.1.members", noList}}, "an archive group has no members"},
        {{{"sources.1.members.0", 5}}, "a member of an archive group is not an object"},
        {{{"sources.1.members.0.id", undefined}}, "the ID of a member of an archive group is not valid"},
        {{{"sources.1.members.1.id", nil}}, "the ID of a member of an archive group is not valid"},
        {{{"sources.2", otherDocument}}, "two sources have the same Tracker file"},

        {{{"view", undefined}}, "the view is not an object"},
        {{{"view.zoom", 2}}, "the view holds the unknown key \"zoom\""},
        {{{"view.shown", undefined}}, "the shown experiments are not a list"},
        {{{"view.shown.0", 5}}, "the ID of a shown experiment is not valid"},
        {{{"view.shown.0", nil}}, "the ID of a shown experiment is not valid"},
        {{{"view.shown.0", SAVE_ID}}, "the view shows an experiment that does not exist"},
        {{{"view.shown.1", GROUP_ID}}, "the view shows an experiment that does not exist"},
        {{{"view.shown.2", FIRST_MEMBER_ID}}, "the view shows an experiment twice"},
        {{{"view.selected", undefined}}, "the ID of the selected experiment is not valid"},
        {{{"view.selected", nil}}, "the ID of the selected experiment is not valid"},
        {{{"view.selected", SECOND_MEMBER_ID}}, "the selected experiment is not shown"},
        {{{"view.shown", QJsonArray{FIRST_MEMBER_ID, DOCUMENT_ID}}}, "not in the order in which they are shown"},
        {{{"view.shown", QJsonArray{FIRST_MEMBER_ID}}}, "not in the order in which they are shown"},
    };
    ASSERT_TRUE(readRefusal(sampleWith({}), directoryOf(sample())).empty());
    for (const auto& [changes, reason] : cases)
    {
        SCOPED_TRACE(changes.front().first);
        expectContains(readRefusal(sampleWith(changes), directoryOf(sample())), reason);
    }

    // Two records for one media file, if nothing shows that one of them is wrong.
    const auto first = objectOf(motrack::writeNativeEnvelope(sample())).value("media").toArray().at(0).toObject();
    expectContains(readRefusal(sampleWith({{"media.2", first}}), directoryOf(sample())), "two media records are for the same file");

    // Text that is no JSON object, or has another checksum too.
    for (const QByteArray& json : {QByteArray(), QByteArray("[]"), QByteArray("{"), sampleWith({}).chopped(1)})
    {
        expectContains(readRefusal(json, directoryOf(sample())), "Invalid MoTrack project: it is not a MoTrack document");
    }
    const auto json = sampleWith({});
    const auto twice = "{" + json.sliced(motrack::detail::NATIVE_CHECKSUM_BYTES + 1).chopped(1) + R"(,"checksum":"0"})";
    expectContains(readRefusal(motrack::detail::sealEnvelopeJson(twice), directoryOf(sample())), "two checksums");
}

TEST(NativeEnvelope, AMessageHasOnlyTheStartOfALongKey)
{
    auto root = objectOf(motrack::writeNativeEnvelope(sample()));
    root.insert(QString(100'000, 'k'), 1);
    std::string message;
    try
    {
        const auto json = motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(root));
        static_cast<void>(motrack::readNativeEnvelope(json, directoryOf(sample())));
    }
    catch (const motrack::ProjectError& error)
    {
        message = error.what();
    }
    expectContains(message, "unknown key \"kkk");
    EXPECT_LT(message.size(), 200U);
}

TEST(NativeEnvelope, AWrongDocumentStopsOnlyItsSource)
{
    const auto undefined = QJsonValue(QJsonValue::Undefined);
    const auto surrogate = QString(QChar(0xd800));
    using Case = std::tuple<std::size_t, Change, const char*>; // The source that stops, the change and the reason.
    const std::vector<Case> cases{
        {0, {"sources.0.name", "a"}, "a source holds the unknown key \"name\""},
        {0, {"sources.0.members", QJsonArray{}}, "a source holds the unknown key \"members\""},
        {0, {"sources.0.document", undefined}, "a document is not an object"},
        {0, {"sources.0.document", 5}, "a document is not an object"},
        {0, {"sources.0.document.format", "MoTrack"}, "a document holds the unknown key \"format\""},
        {0, {"sources.0.document.version", 7}, "a document holds the unknown key \"version\""},
        {0, {"sources.0.document.checksum", "0"}, "a document holds the unknown key \"checksum\""},
        {0, {"sources.0.document.media", undefined}, "the media fields are not an object"},
        {0, {"sources.0.document.media.stored", undefined}, "neither null nor a list"},
        {0, {"sources.0.document.media.stored", 0}, "neither null nor a list"},
        {0, {"sources.0.document.media.stored.1", 2}, "a media file that does not exist"},
        {0, {"sources.0.document.media.stored.0", -1}, "a media file that does not exist"},
        {0, {"sources.0.document.media.stored.0", 0.5}, "a media file that does not exist"},
        {0, {"sources.0.document.media.stored.0", "0"}, "a media file that does not exist"},
        {1, {"sources.1.document", QJsonObject{}}, "a source holds the unknown key \"document\""},
        {1, {"sources.1.members.1.name", "a"}, "a member of an archive group holds the unknown key \"name\""},
        {1, {"sources.1.members.0.member", undefined}, "the name of a member of an archive group is not valid"},
        {1, {"sources.1.members.0.member", ""}, "the name of a member of an archive group is not valid"},
        {1, {"sources.1.members.0.member", surrogate}, "the name of a member of an archive group is not valid"},
        {1, {"sources.1.members.1.member", "a.trk"}, "an archive group has the same member twice"},
        {1, {"sources.1.members.0.document", undefined}, "a document is not an object"},
        {1, {"sources.1.members.1.document.version", 7}, "a document holds the unknown key \"version\""},
        {1, {"sources.1.members.1.document.media.stored", QJsonArray{2}}, "a media file that does not exist"},
    };
    for (const auto& [index, change, reason] : cases)
    {
        SCOPED_TRACE(change.first);
        const auto contents = readSample(sampleWith({change}));
        EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
        const auto& sources = contents.envelope.sources;
        ASSERT_EQ(sources.size(), 2u);
        expectContains(sources[index].problem.value_or(SourceProblem{}).reason, reason);
        EXPECT_TRUE(sources[1 - index] == sample().sources[1 - index]);
        // The IDs are right, and the rest of the file is too.
        for (std::size_t i = 0; i < sources[index].experiments.size(); ++i)
        {
            EXPECT_EQ(sources[index].experiments[i].id, sample().sources[index].experiments[i].id);
        }
        EXPECT_EQ(sources[index].groupId, sample().sources[index].groupId);
        EXPECT_TRUE(contents.envelope.media == sample().media && contents.envelope.view == sample().view);
        expectContains(writeRefusal(contents.envelope), "an experiment is damaged");
    }

    // The names of members are compared in one Unicode form, and kept as they are.
    const auto composed = QString(QChar(0xdc)) + ".trk";
    const auto decomposed = "U" + QString(QChar(0x308)) + ".trk";
    const auto names = readSample(sampleWith({{"sources.1.members.0.member", composed}, {"sources.1.members.1.member", decomposed}}));
    expectContains(names.envelope.sources[1].problem.value_or(SourceProblem{}).reason, "the same member twice");
    EXPECT_EQ(names.envelope.sources[1].experiments[1].member, decomposed);

    // The first problem is the one that is kept.
    const auto two = readSample(sampleWith({{"sources.1.members.0.member", ""}, {"sources.1.members.1.document", 5}}));
    expectContains(two.envelope.sources[1].problem.value_or(SourceProblem{}).reason, "the name of a member");
}

TEST(NativeEnvelope, ADamagedArchiveStopsOnlyItsSource)
{
    auto directory = directoryOf(sample());
    directory.archives[0].dataPosition.reset();
    const auto contents = motrack::readNativeEnvelope(sampleWith({}), directory);
    EXPECT_FALSE(contents.envelope.sources[0].problem);
    EXPECT_EQ(contents.envelope.sources[1].problem,
              (SourceProblem{.kind = SourceProblem::Kind::Refused, .reason = "its Tracker file is damaged."}));
    EXPECT_EQ(contents.checksum, ChecksumResult::Matches);

    // A digest that is none can only differ from the archive's. The caller finds that when it compares them.
    for (const auto& digest : {QString(), QString(64, 'A'), QString(64, 'g'), QString(63, 'a'), QString(66, 'a')})
    {
        const auto wrong = readSample(sampleWith({{"archives.0.sha256", digest}}));
        EXPECT_TRUE(wrong.envelope.archives[0].sha256.isEmpty()) << digest.toStdString();
        EXPECT_EQ(wrong.envelope.archives[0].size, 1000);
        EXPECT_TRUE(wrong.envelope.sources == sample().sources);
        expectContains(writeRefusal(wrong.envelope), "the digest of a Tracker file is not valid");
    }
}

TEST(NativeEnvelope, WrongMediaDamagesOnlyItself)
{
    const auto table = QString::fromLatin1(sample().media[0].blocks.toHex());
    auto otherTable = table;
    otherTable[127] = table[127] == '0' ? '1' : '0';
    const auto digest = QString::fromLatin1(sample().media[0].digest.toHex());
    auto otherDigest = digest;
    otherDigest[0] = digest[0] == '0' ? '1' : '0';
    const auto check = [](const Change& change, std::size_t index)
    {
        SCOPED_TRACE(std::string(change.first) + " " + change.second.toString().left(80).toStdString());
        const auto contents = readSample(sampleWith({change}));
        const auto& media = contents.envelope.media;
        EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
        EXPECT_EQ(media[index].damage, MediaDamage::Record);
        EXPECT_EQ(media[index].size, sample().media[index].size);
        EXPECT_EQ(media[index].missing, sample().media[index].missing);
        EXPECT_FALSE(motrack::matchesMediaBlock(media[index], 0, mediaBytes(300'000).first(motrack::MEDIA_BLOCK_BYTES)));
        EXPECT_TRUE(media[1 - index] == sample().media[1 - index]);
        EXPECT_TRUE(contents.envelope.sources == sample().sources);
        expectContains(writeRefusal(contents.envelope), "a media file is damaged");
    };
    check({"media.0.digest", otherDigest}, 0);
    check({"media.0.digest", digest.toUpper()}, 0);
    check({"media.0.digest", digest.left(63)}, 0);
    check({"media.0.digest", digest + "00"}, 0);
    check({"media.0.digest", ""}, 0);
    check({"media.0.blocks", otherTable}, 0);
    check({"media.0.blocks", table.toUpper()}, 0);
    check({"media.0.blocks", table.left(64)}, 0);
    check({"media.0.blocks", table.left(127)}, 0);
    check({"media.0.blocks", table + "00"}, 0);
    check({"media.0.blocks", table + table.left(64)}, 0);
    check({"media.0.blocks", ""}, 0);
    check({"media.0.digest", digest + "0"}, 0);
    check({"media.0.blocks", table + "0"}, 0);
    // These characters are as far below "a" as a digit is below 10.
    const auto almostDigits = [](QString text)
    {
        for (auto& character : text)
        {
            character = character.isDigit() ? QChar(character.unicode() - u'0' + u'W') : character;
        }
        return text;
    };
    check({"media.0.digest", almostDigits(digest)}, 0);
    check({"media.0.blocks", almostDigits(table)}, 0);

    // A digest that looks like the one of another file with the same size.
    auto envelope = sample();
    envelope.media = {recordOf("one"), recordOf("two")};
    QJsonValue root = objectOf(motrack::writeNativeEnvelope(envelope));
    root = changed(root, {"media", "1", "digest"}, QString::fromLatin1(envelope.media[0].digest.toHex()));
    const auto same =
        motrack::readNativeEnvelope(motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(root.toObject())), directoryOf(envelope));
    EXPECT_EQ(same.envelope.media[0].damage, MediaDamage::None);
    EXPECT_EQ(same.envelope.media[1].damage, MediaDamage::Record);

    // A digest that is right for a table without any block.
    const auto ofNothing = QString::fromLatin1(motrack::mediaDigest(300'000, {}).toHex());
    const auto empty = readSample(sampleWith({{"media.0.digest", ofNothing}, {"media.0.blocks", ""}}));
    EXPECT_EQ(empty.envelope.media[0].damage, MediaDamage::Record);

    // A wrong local header. The record is still right.
    auto directory = directoryOf(sample());
    directory.media[0].dataPosition.reset();
    const auto contents = motrack::readNativeEnvelope(sampleWith({}), directory);
    EXPECT_EQ(contents.envelope.media[0].damage, MediaDamage::Entry);
    EXPECT_EQ(contents.envelope.media[0].blocks, sample().media[0].blocks);
    expectContains(writeRefusal(contents.envelope), "a media file is damaged");
    // With both, the record's damage is the one that matters, because no block can be checked.
    const auto both = motrack::readNativeEnvelope(sampleWith({{"media.0.digest", otherDigest}}), directory);
    EXPECT_EQ(both.envelope.media[0].damage, MediaDamage::Record);
}

/// One read fails while the directory is read, each time another one.
TEST(NativeEnvelope, AFailedReadIsNotDamage)
{
    const QByteArray movie = mediaBytes(1000);
    const QByteArray archive(700, 'a');
    auto envelope = sample();
    envelope.archives = {{.size = archive.size(), .sha256 = sha256(archive)}};
    envelope.media[0] = recordOf(movie);
    const auto json = motrack::writeNativeEnvelope(envelope);
    const auto device = write(seal({.members = {member("save", SAVE_ID),
                                                member("tracker/0.trz", archive, Descriptor::ShortSigned),
                                                member("media/0", movie, Descriptor::ShortSigned),
                                                member("project.json", json)}}));
    const auto whole = motrack::readContainerDirectory(*device);
    EXPECT_TRUE(motrack::readNativeEnvelope(json, whole).envelope == envelope);
    const auto reads = device->reads;
    int unreadableMedia = 0;
    int unreadableArchives = 0;
    for (int failing = 1; failing <= reads; ++failing)
    {
        SCOPED_TRACE(failing);
        device->reads = 0;
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        ContainerDirectory directory;
        try
        {
            directory = motrack::readContainerDirectory(*device);
        }
        catch (const motrack::ContainerReadError&)
        {
            continue;
        }
        auto contents = motrack::readNativeEnvelope(json, directory);
        EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
        auto& media = contents.envelope.media[0];
        auto& source = contents.envelope.sources[1];
        ASSERT_NE(media.damage == MediaDamage::None, !source.problem.has_value());
        if (source.problem)
        {
            ++unreadableArchives;
            EXPECT_EQ(source.problem,
                      (SourceProblem{.kind = SourceProblem::Kind::Unreadable, .reason = "its Tracker file could not be read."}));
            expectContains(writeRefusal(contents.envelope), "a Tracker file could not be read");
            source.problem.reset();
        }
        else
        {
            ++unreadableMedia;
            EXPECT_EQ(media.damage, MediaDamage::Unreadable);
            EXPECT_TRUE(motrack::matchesMediaBlock(media, 0, movie));
            expectContains(writeRefusal(contents.envelope), "a media file could not be read");
            // It cannot be left out because of a passing error.
            media = motrack::mediaLeftOut(media);
            EXPECT_FALSE(media.missing);
            expectContains(writeRefusal(contents.envelope), "a media file could not be read");
            media.damage = MediaDamage::None;
        }
        EXPECT_TRUE(contents.envelope == envelope); // Nothing else differs.
    }
    EXPECT_EQ(unreadableMedia, 2); // The header and the descriptor.
    EXPECT_EQ(unreadableArchives, 2);

    // Damage that the file itself shows stays damage.
    auto directory = whole;
    directory.archives[0].dataPosition.reset();
    directory.archives[0].unreadable = true;
    directory.media[0].dataPosition.reset();
    directory.media[0].unreadable = true;
    QJsonValue root = objectOf(json);
    root = changed(root, {"media", "0", "digest"}, QString(64, '0'));
    root = changed(root, {"sources", "1", "members", "0", "member"}, "");
    const auto both =
        motrack::readNativeEnvelope(motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(root.toObject())), directory);
    EXPECT_EQ(both.envelope.media[0].damage, MediaDamage::Record);
    EXPECT_EQ(both.envelope.sources[1].problem.value_or(SourceProblem{.kind = SourceProblem::Kind::Unreadable, .reason = {}}).kind,
              SourceProblem::Kind::Refused);
}

TEST(NativeEnvelope, MediaThatWasLeftOutCanHaveAnUnknownDigest)
{
    // The damage was in the digest. New work can still be saved, with this record.
    for (const QJsonValue& digest : {QJsonValue(QJsonValue::Null), QJsonValue(""), QJsonValue(QString(64, 'g'))})
    {
        auto expected = sample();
        expected.media[1].digest.clear();
        const auto contents = readSample(sampleWith({{"media.1.digest", digest}}));
        EXPECT_TRUE(contents.envelope == expected) << digest.toString().toStdString();
        EXPECT_TRUE(motrack::writeNativeEnvelope(contents.envelope).contains(R"("digest":null,"missing":true)"));
        expectRoundTrip(contents.envelope);
    }
    // Two of them can be different media.
    auto two = sample();
    two.media[1].digest.clear();
    two.media.push_back(two.media[1]);
    two.sources.front().experiments.front().stored = std::vector{0, 1, 2};
    expectRoundTrip(two);
}

TEST(NativeEnvelope, NewWorkCanBeSavedWithoutDamagedMedia)
{
    // One wrong digit in the digest, the digest of the other media, a wrong table, and a wrong local header.
    auto envelope = sample();
    envelope.media = {recordOf("one"), recordOf("two")};
    const auto right = QString::fromLatin1(envelope.media[0].digest.toHex());
    auto wrong = right;
    wrong[5] = right[5] == '0' ? '1' : '0';
    const auto other = QString::fromLatin1(envelope.media[1].digest.toHex());
    const auto otherTable = QString::fromLatin1(envelope.media[1].blocks.toHex());
    const QJsonValue root = objectOf(motrack::writeNativeEnvelope(envelope));
    for (const auto& [key, value] : {std::pair{"digest", wrong}, {"digest", other}, {"blocks", otherTable}, {"blocks", QString()}})
    {
        const auto json =
            motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(changed(root, {"media", "0", key}, value).toObject()));
        auto contents = motrack::readNativeEnvelope(json, directoryOf(envelope)).envelope;
        ASSERT_EQ(contents.media[0].damage, MediaDamage::Record);
        EXPECT_FALSE(motrack::matchesMediaBlock(contents.media[0], 0, "one"));
        contents.media[0] = motrack::mediaLeftOut(contents.media[0]);
        EXPECT_TRUE(contents.media[0].missing);
        EXPECT_TRUE(contents.media[0].digest.isEmpty()); // It could be the wrong part.
        expectRoundTrip(contents);
    }
    auto directory = directoryOf(envelope);
    directory.media[0].dataPosition.reset();
    auto contents = motrack::readNativeEnvelope(motrack::writeNativeEnvelope(envelope), directory).envelope;
    contents.media[0] = motrack::mediaLeftOut(contents.media[0]);
    EXPECT_EQ(contents.media[0].digest, envelope.media[0].digest); // The record is right.
    expectRoundTrip(contents);
}

TEST(NativeEnvelope, TheDirectoryMustHaveTheSameContent)
{
    const auto json = sampleWith({});
    const auto check = [&json](const std::function<void(ContainerDirectory&)>& change, std::string_view reason)
    {
        auto directory = directoryOf(sample());
        change(directory);
        expectContains(readRefusal(json, directory), reason);
    };
    constexpr std::string_view ARCHIVES = "its list of Tracker files does not match";
    constexpr std::string_view MEDIA = "its list of media files does not match";
    check([](auto& directory) { directory.saveId = numbered(0); }, "two different save IDs");
    check([](auto& directory) { directory.archives.clear(); }, ARCHIVES);
    check([](auto& directory) { directory.archives.push_back(directory.archives[0]); }, ARCHIVES);
    check([](auto& directory) { --directory.archives[0].size; }, ARCHIVES);
    check([](auto& directory) { directory.media.clear(); }, MEDIA);
    check([](auto& directory) { ++directory.media[0].size; }, MEDIA);
    check([](auto& directory) { directory.media[0].index = 1; }, MEDIA);
    const auto add = [](int index)
    {
        return [index](ContainerDirectory& directory)
        {
            auto entry = directory.media[0];
            entry.index = index;
            directory.media.push_back(entry);
        };
    };
    check(add(1), MEDIA); // An entry for media that was left out.
    check(add(2), MEDIA); // An entry that the JSON does not list.
}

TEST(NativeEnvelope, AWrongChecksumIsAResult)
{
    const auto json = sampleWith({});
    for (const auto& other : {json + "\n", "{" + json.sliced(motrack::detail::NATIVE_CHECKSUM_BYTES + 1), " " + json})
    {
        const auto contents = readSample(other);
        EXPECT_EQ(contents.checksum, ChecksumResult::DoesNotMatch);
        EXPECT_TRUE(contents.envelope == sample());
    }
    // Version 7 has another start of the input.
    const auto version7 = motrack::detail::sealNativeJson("{" + json.sliced(motrack::detail::NATIVE_CHECKSUM_BYTES + 1), nullptr);
    EXPECT_EQ(readSample(version7).checksum, ChecksumResult::DoesNotMatch);
    // A cancelled check has no result, also without a checksum.
    const std::atomic_bool cancelled = true;
    auto object = QJsonObject{{"format", "MoTrack"}};
    EXPECT_THROW(static_cast<void>(motrack::detail::takeEnvelopeChecksum("{}", object, &cancelled)), motrack::ProjectError);
    // A newer file is refused first, whatever its checksum is.
    auto newer = json;
    newer.replace("\"version\":8", "\"version\":9");
    expectContains(readRefusal(newer, directoryOf(sample())), "newer MoTrack");
}

TEST(NativeEnvelope, FindsEveryChangedByte)
{
    const auto json = motrack::writeNativeEnvelope(sample());
    const auto directory = directoryOf(sample());
    std::size_t refused = 0;
    std::size_t mismatches = 0;
    for (qsizetype at = 0; at < json.size(); ++at)
    {
        for (int bit = 0; bit < 8; ++bit)
        {
            auto changed = json;
            changed[at] = static_cast<char>(changed.at(at) ^ (1 << bit));
            try
            {
                EXPECT_EQ(motrack::readNativeEnvelope(changed, directory).checksum, ChecksumResult::DoesNotMatch) << at;
                ++mismatches;
            }
            catch (const motrack::ProjectError&)
            {
                ++refused;
            }
        }
        auto shorter = json;
        shorter.remove(at, 1);
        try
        {
            EXPECT_EQ(motrack::readNativeEnvelope(shorter, directory).checksum, ChecksumResult::DoesNotMatch) << at;
            ++mismatches;
        }
        catch (const motrack::ProjectError&)
        {
            ++refused;
        }
    }
    EXPECT_EQ(refused + mismatches, static_cast<std::size_t>(json.size()) * 9);
    EXPECT_GT(mismatches, 1000u);
    std::cout << "changed or removed bytes: " << refused << " refused, " << mismatches << " mismatches\n";
}

TEST(NativeEnvelope, TheWriterRefusesWhatBreaksARule)
{
    const auto check = [](const std::function<void(NativeEnvelope&)>& change, std::string_view reason)
    {
        auto envelope = sample();
        change(envelope);
        const auto refusal = writeRefusal(envelope);
        expectContains(refusal, "This project cannot be saved: ");
        expectContains(refusal, reason);
    };
    constexpr std::string_view NOT_EQUAL = "would not reopen with the same content";
    // The rules of the reader.
    check([](auto& envelope) { envelope.saveId = QUuid(); }, "its save ID is not valid");
    check(
        [](auto& envelope)
        {
            envelope.sources.clear();
            envelope.media.clear();
        },
        "it has no experiments");
    check([](auto& envelope) { envelope.archives[0].size = 0; }, "the size of a Tracker file is not valid");
    check([](auto& envelope) { envelope.media[0].size = -1; }, "the size of a media file is not valid");
    check([](auto& envelope) { envelope.sources[1].archive.reset(); }, "names a Tracker file that does not exist");
    check([](auto& envelope) { envelope.sources[1].experiments.clear(); }, "an archive group has no members");
    check([](auto& envelope) { std::swap(envelope.sources[0], envelope.sources[1]); }, "not in the order");
    check([](auto& envelope) { envelope.media[1] = leftOut(mediaBytes(300'000)); }, "two media records are for the same file");
    // Rules that only the writer can check, because the JSON does not show them or the reader does not decide them.
    check([](auto& envelope) { envelope.archives[0].sha256.chop(1); }, "the digest of a Tracker file is not valid");
    check([](auto& envelope) { envelope.sources[0].problem = SourceProblem{.kind = SourceProblem::Kind::Refused, .reason = "a reason"}; },
          "an experiment is damaged");
    check([](auto& envelope) { envelope.media[0].damage = MediaDamage::Entry; }, "a media file is damaged");
    check([](auto& envelope) { envelope.sources[0].experiments[0].stored = std::vector{0}; }, "no experiment uses one of the media files");
    check(
        [](auto& envelope)
        {
            envelope.sources[0].experiments.clear();
            envelope.media.clear();
        },
        "must have one experiment");
    check([](auto& envelope) { envelope.sources[0].experiments.push_back(experiment(numbered(0))); }, "must have one experiment");
    // What would be read back as something else.
    check([](auto& envelope) { envelope.media[0].digest = sha256("other"); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.media[0].blocks.chop(32); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.media[0].digest.clear(); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.media[1].digest.chop(1); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.media[1].blocks = sha256("video"); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].member = "a.trk"; }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].stored = std::vector{0, 1, 2}; }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[1].experiments[0].member.clear(); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].body.insert("version", 7); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].body.remove("media"); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].body.insert("media", QJsonObject{{"stored", 5}}); }, NOT_EQUAL);
    check([](auto& envelope) { envelope.sources[0].experiments[0].body.insert("x", std::numeric_limits<double>::quiet_NaN()); }, NOT_EQUAL);
}

TEST(NativeEnvelope, LimitsTheSourcesAndExperiments)
{
    const auto documents = [](int count)
    {
        NativeEnvelope envelope{.saveId = uuid(SAVE_ID), .archives = {}, .media = {}, .sources = {}, .view = {}};
        for (int i = 0; i < count; ++i)
        {
            envelope.sources.push_back(standalone(numbered(i)));
        }
        return envelope;
    };
    expectRoundTrip(documents(256));
    expectContains(writeRefusal(documents(257)), "it has too many sources");

    // In one group, and in several sources together.
    const auto group = [](int number, int archive, int count)
    {
        EnvelopeSource source{.groupId = numbered(number), .archive = archive, .experiments = {}, .problem = {}};
        for (int i = 1; i <= count; ++i)
        {
            source.experiments.push_back(experiment(numbered(number + i), {}, QString::number(i) + ".trk"));
        }
        return source;
    };
    const auto groups = [&](int first, int second)
    {
        NativeEnvelope envelope{.saveId = uuid(SAVE_ID),
                                .archives = {{.size = 1, .sha256 = sha256("a")}},
                                .media = {},
                                .sources = {group(0, 0, first)},
                                .view = {}};
        if (second > 0)
        {
            envelope.archives.push_back({.size = 1, .sha256 = sha256("b")});
            envelope.sources.push_back(group(10'000, 1, second));
        }
        return envelope;
    };
    expectRoundTrip(groups(4096, 0));
    expectContains(writeRefusal(groups(4097, 0)), "it has too many experiments");
    expectRoundTrip(groups(2048, 2048));
    expectContains(writeRefusal(groups(2048, 2049)), "it has too many experiments");
}

TEST(NativeEnvelope, LimitsTheArchives)
{
    const auto withArchives = [](const std::vector<qint64>& sizes)
    {
        NativeEnvelope envelope{.saveId = uuid(SAVE_ID), .archives = {}, .media = {}, .sources = {}, .view = {}};
        for (int i = 0; std::cmp_less(i, sizes.size()); ++i)
        {
            envelope.archives.push_back({.size = sizes[static_cast<std::size_t>(i)], .sha256 = sha256(QByteArray::number(i))});
            envelope.sources.push_back(standalone(numbered(i), {}, i));
        }
        return envelope;
    };
    constexpr qint64 EACH = qint64{544} * 1024 * 1024;
    constexpr qint64 ALL = qint64{2} * 1024 * 1024 * 1024;
    expectRoundTrip(withArchives({EACH}));
    expectContains(writeRefusal(withArchives({EACH + 1})), "its Tracker files are too large");
    expectRoundTrip(withArchives({EACH, EACH, EACH, ALL - (3 * EACH)}));
    expectContains(writeRefusal(withArchives({EACH, EACH, EACH, ALL - (3 * EACH) + 1})), "its Tracker files are too large");
    expectRoundTrip(withArchives(std::vector<qint64>(256, 1)));
    expectContains(writeRefusal(withArchives(std::vector<qint64>(257, 1))), "it has too many Tracker files");
}

TEST(NativeEnvelope, LimitsTheMediaFiles)
{
    const auto withMedia = [](int count)
    {
        NativeEnvelope envelope{.saveId = uuid(SAVE_ID), .archives = {}, .media = {}, .sources = {}, .view = {}};
        std::vector<int> stored;
        for (int i = 0; i < count; ++i)
        {
            envelope.media.push_back(i % 3 == 0 ? leftOut(QByteArray::number(i)) : recordOf(QByteArray::number(i)));
            stored.push_back(i);
        }
        envelope.sources.push_back(standalone(numbered(0), std::move(stored)));
        return envelope;
    };
    expectRoundTrip(withMedia(20'000));
    expectContains(writeRefusal(withMedia(20'001)), "it has too many media files");
}

TEST(NativeEnvelope, LimitsTheSizeOfTheProject)
{
    NativeEnvelope envelope{.saveId = uuid(SAVE_ID), .archives = {}, .media = {}, .sources = {standalone(numbered(0))}, .view = {}};
    auto& text = envelope.sources[0].experiments[0].body;
    text.insert("text", "");
    const auto rest = motrack::MAX_WORKSPACE_JSON_BYTES - motrack::writeNativeEnvelope(envelope).size();
    text.insert("text", QString(rest, 'x'));
    const auto json = motrack::writeNativeEnvelope(envelope);
    EXPECT_EQ(json.size(), motrack::MAX_WORKSPACE_JSON_BYTES);
    EXPECT_EQ(motrack::readNativeEnvelope(json, directoryOf(envelope)).checksum, ChecksumResult::Matches);
    expectContains(readRefusal(json + " ", directoryOf(envelope)), "its data is too large");
    text.insert("text", QString(rest + 1, 'x'));
    expectContains(writeRefusal(envelope), "its data is too large");

    // A block table that cannot fit is refused before it becomes text. One byte of it is two digits.
    auto large = sample();
    large.media[0].blocks = QByteArray((motrack::MAX_WORKSPACE_JSON_BYTES / 2) + 1, 'x');
    expectContains(writeRefusal(large), "its data is too large");
}

TEST(NativeEnvelope, LimitsTheDepthOnTheSmallestStack)
{
    // `levels` objects and arrays around the innermost one, and it.
    const auto nested = [](int levels)
    {
        QJsonValue value = QJsonObject{};
        for (int i = 1; i < levels; ++i)
        {
            value = i % 2 == 0 ? QJsonValue(QJsonObject{{"a", value}}) : QJsonValue(QJsonArray{value});
        }
        return value;
    };
    // Around a document there are the file, the sources and the source. A group adds its members and the member.
    const auto withDepth = [&](int levels, bool group)
    {
        auto envelope = sample();
        envelope.sources[group ? 1 : 0].experiments[0].body.insert("extensions", nested(levels - (group ? 6 : 4)));
        return envelope;
    };
    onSmallStack(
        [&]
        {
            for (const bool group : {false, true})
            {
                expectRoundTrip(withDepth(128, group));
                expectContains(writeRefusal(withDepth(129, group)), "nested too deeply");
            }
            auto json = motrack::writeNativeEnvelope(withDepth(128, false));
            json.replace("[{}]", "[{\"a\":{}}]");
            expectContains(readRefusal(json, directoryOf(sample())), "nested too deeply");
        });
}

TEST(NativeEnvelope, ChecksEachBlockOfTheMedia)
{
    constexpr auto BLOCK = motrack::MEDIA_BLOCK_BYTES;
    EXPECT_EQ(motrack::mediaBlockCount(1), 1);
    EXPECT_EQ(motrack::mediaBlockCount(BLOCK), 1);
    EXPECT_EQ(motrack::mediaBlockCount(BLOCK + 1), 2);
    EXPECT_EQ(motrack::mediaBlockCount((std::numeric_limits<qint64>::max)()), qint64{1} << 45U);

    for (const auto size : {qint64{1}, BLOCK - 1, BLOCK, BLOCK + 1, 2 * BLOCK, (2 * BLOCK) + 5})
    {
        SCOPED_TRACE(size);
        const auto bytes = mediaBytes(size);
        const auto record = recordOf(bytes);
        const auto count = motrack::mediaBlockCount(size);
        for (qint64 i = 0; i < count; ++i)
        {
            auto block = bytes.sliced(i * BLOCK, qMin(BLOCK, size - (i * BLOCK)));
            EXPECT_TRUE(motrack::matchesMediaBlock(record, i, block));
            EXPECT_FALSE(motrack::matchesMediaBlock(record, i, QByteArrayView(block).chopped(1)));
            EXPECT_FALSE(motrack::matchesMediaBlock(record, i, block + '\0'));
            EXPECT_FALSE(motrack::matchesMediaBlock(record, i - 1, block));
            EXPECT_FALSE(motrack::matchesMediaBlock(record, i + 1, block));
            block.back() = static_cast<char>(block.back() ^ 1);
            EXPECT_FALSE(motrack::matchesMediaBlock(record, i, block));
        }
    }
    // A table for the hash of a shorter block does not make that block right.
    MediaRecord shorter{.size = BLOCK, .digest = {}, .blocks = sha256("short")};
    EXPECT_FALSE(motrack::matchesMediaBlock(shorter, 0, "short"));
    EXPECT_FALSE(motrack::matchesMediaBlock(leftOut("video"), 0, "video"));
}

TEST(NativeEnvelope, StopsWhenCancelled)
{
    const std::atomic_bool cancelled = true;
    const auto json = sampleWith({});
    expectContains(refusalOf([&] { static_cast<void>(motrack::readNativeEnvelope(json, directoryOf(sample()), &cancelled)); }), "canceled");
    expectContains(refusalOf([&] { static_cast<void>(motrack::writeNativeEnvelope(sample(), &cancelled)); }), "canceled");
    expectContains(refusalOf([&] { static_cast<void>(motrack::mediaDigest(1, sha256("a"), &cancelled)); }), "canceled");
    auto object = motrack::parseWorkspaceJson(json);
    expectContains(refusalOf([&] { static_cast<void>(motrack::detail::takeEnvelopeChecksum(json, object, &cancelled)); }), "canceled");
    const std::atomic_bool running = false;
    EXPECT_EQ(motrack::writeNativeEnvelope(sample(), &running), json);
    EXPECT_EQ(motrack::readNativeEnvelope(json, directoryOf(sample()), &running).checksum, ChecksumResult::Matches);
}

} // namespace
