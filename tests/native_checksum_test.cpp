// libarchive's Windows headers, which archive_fixture.hpp includes, would otherwise define min and max macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "native_checksum.hpp"

#include "archive_fixture.hpp"
#include "archive_group.hpp"
#include "archive_group_codec.hpp"
#include "document_session.hpp"
#include "native_document.hpp"
#include "native_files.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"
#include "workspace_document.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

using motrack::Verification;
using motrack::WorkspaceDocument;
using motrack::WorkspaceStorage;
using motrack::detail::ChecksumResult;
using motrack::detail::parseNativeStorage;
using motrack::detail::sealNativeJson;
using motrack::model::Associations;

QString native(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/native/" + name;
}

QByteArray readBytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

WorkspaceDocument open(const QByteArray& json)
{
    const auto contents = parseNativeStorage({.json = json, .archive = {}});
    return motrack::detail::decodeWorkspaceDocument(contents.object, {}, contents.checksum);
}

/// The refusal of a file's JSON, or an empty string when it opens.
std::string refusal(const QByteArray& json)
{
    try
    {
        static_cast<void>(open(json));
    }
    catch (const motrack::ProjectError& error)
    {
        return error.what();
    }
    return {};
}

/// The same values in a file whose checksum does not match: only a line break is added.
QByteArray mismatched(QByteArray json)
{
    json.append('\n');
    return json;
}

TEST(NativeChecksum, HasTheValuesThatPythonCalculated)
{
    // Calculated with Python's hashlib, not with this code:
    // sha256(b"MoTrack native checksum 1\n" + archive + b"\n" + json), where `archive` is b"none" or the hexadecimal
    // SHA-256 of tracker/source.trz.
    const QByteArray large = R"({"a":")" + QByteArray(qsizetype{3} * 1024 * 1024, 'x') + R"(","format":"MoTrack","version":7})";
    for (const auto& [json, digest] : std::vector<std::pair<QByteArray, QByteArray>>{
             {R"({"format":"MoTrack","version":7})", "0642d5d6d454dc3d29ade6e5e1da8328de5cf0f259f08b991bc20b8bc5191646"},
             {"{\"format\":\"MoTrack\",\"name\":\"r\xC3\xA9sultats \xE6\xB8\xAC\xE5\xAE\x9A \xF0\x9F\x8F\x80\",\"version\":7}",
              "60823723020a9f2bfaf9bd8ee1550c27e561e3da7fe80700b8b430e79d8cc842"},
             {"{\"format\":\"MoTrack\",\"name\":\"\\"
              "ufeffA\\n\",\"value\":-0.1,\"version\":7}",
              "710f17dea027dd43cf201e6883b4183757995a1578fc711916108263229170db"},
             {large, "68557ae748b3b7c0ad20fdcb5fb7527830447627a8527e2b6f2c9552f85796f6"}})
    {
        const auto sealed = sealNativeJson(json, nullptr);
        EXPECT_TRUE(sealed == "{\"checksum\":\"" + digest + "\"," + json.sliced(1)) << sealed.left(100).toStdString();
        EXPECT_EQ(sealed.size(), json.size() + motrack::detail::NATIVE_CHECKSUM_BYTES);
        const auto contents = parseNativeStorage({.json = sealed, .archive = {}});
        EXPECT_EQ(contents.checksum, ChecksumResult::Matches);
        EXPECT_FALSE(contents.object.contains("checksum"));
        EXPECT_EQ(contents.object, motrack::parseWorkspaceJson(json));
    }
    // With an archive, and for a group. Python checked these files too.
    for (const auto& [name, digest] : std::vector<std::pair<QString, QByteArray>>{
             {"v7-plain.motrack", "40df9a4e0664c1348f7034e57bf948cafbaefab3a9a2eb48c9387d0250ec812c"},
             {"v7-archive.motrack", "3a96e6b6edcef3ba6a0934603d866da62ba6576f1e9d34178533ea9234752979"},
             {"v7-group.motrack", "5c3b2eac417c1b215e30ccaf7299082d2057af9e0adbc0aaf7a880e53ee15b2c"}})
    {
        SCOPED_TRACE(name.toStdString());
        const auto storage = motrack::readWorkspaceStorage(native(name), nullptr);
        EXPECT_TRUE(storage.json.startsWith("{\"checksum\":\"" + digest + "\","));
        EXPECT_EQ(parseNativeStorage(storage).checksum, ChecksumResult::Matches);
        EXPECT_EQ(sealNativeJson("{" + storage.json.sliced(79), storage.archive.get()), storage.json);
    }
}

TEST(NativeChecksum, FindsEveryChangedOrRemovedByte)
{
    std::size_t refused = 0;
    std::size_t mismatches = 0;
    const auto check = [&](const QByteArray& json, qsizetype at)
    {
        try
        {
            EXPECT_EQ(open(json).verification, Verification::FoundUnverified) << "byte " << at;
            ++mismatches;
        }
        catch (const motrack::ProjectError&)
        {
            ++refused;
        }
    };
    const auto json = readBytes(native("v7-none.motrack"));
    ASSERT_GT(json.size(), 3000);
    ASSERT_EQ(open(json).verification, Verification::Verified);
    for (qsizetype at = 0; at < json.size(); ++at)
    {
        for (const char bit : {'\x01', '\x20'})
        {
            auto changed = json;
            changed[at] = static_cast<char>(changed.at(at) ^ bit);
            check(changed, at);
        }
        auto removed = json;
        removed.remove(at, 1);
        check(removed, at);
    }
    EXPECT_EQ(refused + mismatches, static_cast<std::size_t>(json.size()) * 3);
    EXPECT_GT(mismatches, 500u);
    std::cout << "changed or removed bytes: " << refused << " refused, " << mismatches << " mismatches\n";
    check(json + "\n", json.size());
    check(" " + json, 0);

    // The envelope of a group and its members. Its decoder would also refuse many of these.
    const auto group = motrack::readWorkspaceStorage(native("v7-group.motrack"), nullptr);
    ASSERT_EQ(parseNativeStorage(group).checksum, ChecksumResult::Matches);
    std::size_t unparsed = 0;
    for (qsizetype at = 0; at < group.json.size(); ++at)
    {
        for (const bool remove : {false, true})
        {
            WorkspaceStorage changed = group;
            if (remove)
            {
                changed.json.remove(at, 1);
            }
            else
            {
                changed.json[at] = static_cast<char>(changed.json.at(at) ^ '\x01');
            }
            try
            {
                const auto contents = parseNativeStorage(changed);
                // Text that is not JSON, or not a version-7 file any more, is refused by every decoder.
                const bool version7 = contents.object.value("version").toInt() == 7;
                unparsed += version7 ? 0U : 1U;
                if (version7)
                {
                    EXPECT_EQ(contents.checksum, ChecksumResult::DoesNotMatch) << "byte " << at;
                }
                else
                {
                    EXPECT_THROW(static_cast<void>(
                                     motrack::detail::decodeArchiveGroup(contents.object, changed.archive, contents.checksum, nullptr)),
                                 motrack::ProjectError)
                        << "byte " << at;
                }
            }
            catch (const motrack::ProjectError&)
            {
                ++unparsed;
            }
        }
    }
    EXPECT_LT(unparsed, static_cast<std::size_t>(group.json.size()) * 2);
    std::cout << "group: " << unparsed << " of " << group.json.size() * 2 << " refused, and the rest are mismatches\n";
}

TEST(NativeChecksum, NeedsExactlyTheFormThatTheWriterUses)
{
    const auto json = readBytes(native("v7-none.motrack"));
    const auto digest = json.sliced(13, 64);
    const auto body = "{" + json.sliced(79);
    const auto mismatch = [](const QByteArray& changed)
    {
        EXPECT_EQ(open(changed).verification, Verification::FoundUnverified);
    };
    mismatch(body); // As a development build wrote it.
    mismatch(R"({"checksum":")" + digest.toUpper() + "\"," + body.sliced(1));
    mismatch(R"({"checksum":")" + digest.left(63) + "\"," + body.sliced(1));
    mismatch(R"({"checksum":")" + digest + "0\"," + body.sliced(1));
    mismatch(R"({"checksum": ")" + digest + "\"," + body.sliced(1));
    mismatch(R"({"checksum":")" + digest + "\", " + body.sliced(1));
    mismatch(R"({"checksum":"",)" + body.sliced(1));
    mismatch("{\"checksum\":5," + body.sliced(1));
    // An escape in the 64 characters makes another value of them, which is not a second checksum.
    mismatch("{\"checksum\":\"\\"
             "u0061" +
             digest.sliced(6) + "\"," + body.sliced(1));
    mismatch("{\"checksum\":null," + body.sliced(1));
    mismatch(body.chopped(1) + R"(,"checksum":")" + digest + "\"}");
    // Only formatted differently, with the same values.
    mismatch(QJsonDocument::fromJson(json).toJson(QJsonDocument::Indented));

    // A second checksum contradicts the first, whichever of them Qt keeps, also when the digest covers it.
    const auto twice = body.chopped(1) + R"(,"checksum":")" + QByteArray(64, '0') + "\"}";
    EXPECT_NE(refusal(sealNativeJson(twice, nullptr)).find("two checksums"), std::string::npos);

    // It belongs to the file, and not to a group's members or an older version.
    const auto group = motrack::readWorkspaceStorage(native("v7-group.motrack"), nullptr);
    auto envelope = parseNativeStorage(group).object;
    auto members = envelope.value("members").toArray();
    auto member = members.at(0).toObject();
    auto document = member.value("document").toObject();
    document.insert("checksum", QString::fromLatin1(digest));
    member.insert("document", document);
    members.replace(0, member);
    envelope.insert("members", members);
    EXPECT_THROW(static_cast<void>(motrack::detail::decodeArchiveGroup(envelope, group.archive, ChecksumResult::Matches, nullptr)),
                 motrack::ProjectError);
    const auto older = motrack::readWorkspaceStorage(native("v6-group.motrack"), nullptr);
    envelope = parseNativeStorage(older).object;
    static_cast<void>(motrack::detail::decodeArchiveGroup(envelope, older.archive, ChecksumResult::Matches, nullptr));
    members = envelope.value("members").toArray();
    member = members.at(0).toObject();
    document = member.value("document").toObject();
    document.insert("checksum", QString::fromLatin1(digest));
    member.insert("document", document);
    members.replace(0, member);
    envelope.insert("members", members);
    EXPECT_THROW(static_cast<void>(motrack::detail::decodeArchiveGroup(envelope, older.archive, ChecksumResult::Matches, nullptr)),
                 motrack::ProjectError);
}

TEST(NativeChecksum, OlderVersionsAreNeverCheckedAndHaveNone)
{
    std::size_t files = 0;
    for (const auto& name : QDir(native({})).entryList({"v*.motrack"}, QDir::Files))
    {
        if (name.startsWith("v7-"))
        {
            continue;
        }
        SCOPED_TRACE(name.toStdString());
        const auto storage = motrack::readWorkspaceStorage(native(name), nullptr);
        EXPECT_EQ(parseNativeStorage(storage).checksum, ChecksumResult::Matches);
        if (name == "v4-refused-baseline.motrack")
        {
            // Its Tracker source cannot be read, with or without a checksum.
            EXPECT_THROW(static_cast<void>(motrack::readWorkspaceDocument(native(name))), motrack::ProjectError);
        }
        else if (motrack::parseWorkspaceJson(storage.json).value("kind") == "archive-group")
        {
            for (const auto& member : motrack::readArchiveGroup(native(name)).members)
            {
                EXPECT_EQ(member.document.verification, Verification::Verified);
            }
        }
        else
        {
            EXPECT_EQ(motrack::readWorkspaceDocument(native(name)).verification, Verification::Verified);
        }
        // Not even one that would be right.
        auto changed = storage;
        const auto compact = QJsonDocument::fromJson(storage.json).toJson(QJsonDocument::Compact);
        changed.json = sealNativeJson(compact, storage.archive.get());
        EXPECT_THROW(static_cast<void>(parseNativeStorage(changed)), motrack::ProjectError);
        ++files;
    }
    EXPECT_GT(files, 10u);

    // Damage to the version must not turn a version-7 file into an older one, which is read without a check.
    const auto json = readBytes(native("v7-plain.motrack"));
    for (const char* version : {"6", "5", "1", "0", "-7", "\"7\"", "null", "7.5"})
    {
        auto changed = json;
        ASSERT_EQ(changed.count("\"version\":7}"), 1) << version;
        changed.replace("\"version\":7}", QByteArray("\"version\":") + version + "}");
        EXPECT_NE(refusal(changed).find("only version 7 has a checksum"), std::string::npos) << version;
    }
    auto newer = json;
    newer.replace("\"version\":7}", "\"version\":8}");
    EXPECT_NE(refusal(newer).find("newer MoTrack"), std::string::npos);
    auto group = motrack::readWorkspaceStorage(native("v7-group.motrack"), nullptr);
    ASSERT_EQ(group.json.count("\"version\":7}"), 3); // The envelope and its two members. Only the envelope's is last.
    group.json.replace(group.json.lastIndexOf("\"version\":7}"), 12, "\"version\":8}");
    const auto contents = parseNativeStorage(group);
    try
    {
        static_cast<void>(motrack::detail::decodeArchiveGroup(contents.object, group.archive, contents.checksum, nullptr));
        ADD_FAILURE() << "A newer group was opened.";
    }
    catch (const motrack::ProjectError& error)
    {
        EXPECT_NE(std::string(error.what()).find("newer MoTrack"), std::string::npos) << error.what();
    }
}

TEST(NativeChecksum, AMismatchOpensNativeOnlyAndIsKept)
{
    struct Case
    {
        QString name;
        Associations associations;
    };
    for (const auto& [name, associations] : {Case{.name = "v7-plain.motrack", .associations = Associations::Stale},
                                             Case{.name = "v7-none.motrack", .associations = Associations::None},
                                             Case{.name = "v7-unindexed.motrack", .associations = Associations::Unknown},
                                             Case{.name = "v7-stale-ordinals.motrack", .associations = Associations::Stale},
                                             Case{.name = "v7-kept-ordinals.motrack", .associations = Associations::Stale}})
    {
        SCOPED_TRACE(name.toStdString());
        const auto json = readBytes(native(name));
        const auto whole = open(json);
        EXPECT_EQ(whole.verification, Verification::Verified);
        EXPECT_FALSE(motrack::hasDamage(whole));
        EXPECT_FALSE(motrack::parseWorkspaceJson(json).contains("unverified"));

        const auto found = open(mismatched(json));
        EXPECT_EQ(found.verification, Verification::FoundUnverified);
        EXPECT_TRUE(motrack::hasDamage(found));
        EXPECT_TRUE(motrack::detail::foundDamage(found));
        EXPECT_TRUE(found.missingData.empty());
        EXPECT_EQ(found.project.associations(), associations);
        EXPECT_FALSE(found.trackerBindingsKept);
        for (const auto& object : found.project.objects())
        {
            EXPECT_FALSE(object.binding);
            const auto* unknown = std::get_if<motrack::model::UnknownState>(object.value.get());
            EXPECT_FALSE(unknown != nullptr && unknown->withheld);
        }
        // The values are used as they are.
        EXPECT_EQ(found.project.media(), whole.project.media());
        EXPECT_THROW(motrack::requireUndamaged(found), motrack::DamagedProjectExportError);

        // A saved copy has a right checksum and a record, also after it is saved again. It is not a new finding.
        const auto saved = motrack::detail::encodeWorkspaceFile(found);
        EXPECT_EQ(motrack::parseWorkspaceJson(saved).value("unverified"), QJsonValue(true));
        const auto listed = open(saved);
        EXPECT_EQ(listed.verification, Verification::ListedUnverified);
        EXPECT_TRUE(motrack::hasDamage(listed));
        EXPECT_FALSE(motrack::detail::foundDamage(listed));
        EXPECT_TRUE(motrack::detail::sameNativeDocument(listed, found));
        EXPECT_FALSE(motrack::detail::sameNativeDocument(listed, whole));
        EXPECT_EQ(motrack::detail::encodeWorkspaceFile(listed), saved);
        // Another mismatch in that copy is a new finding, with the same record.
        const auto again = open(mismatched(saved));
        EXPECT_EQ(again.verification, Verification::FoundUnverified);
        EXPECT_EQ(motrack::detail::encodeWorkspaceFile(again), saved);
        // Without the record, the checksum does not match either.
        auto unlisted = saved;
        ASSERT_EQ(unlisted.count("\"unverified\":true,"), 1);
        unlisted.replace("\"unverified\":true,", "");
        EXPECT_EQ(open(unlisted).verification, Verification::FoundUnverified);

        // Edits, undo, redo and Revert change nothing.
        motrack::DocumentSession session;
        session.replace(found, "damaged.motrack");
        auto& project = session.document.project;
        if (session.history.createPointMass(project, "new"))
        {
            ASSERT_TRUE(session.history.undo(project));
            ASSERT_TRUE(session.history.redo(project));
        }
        ASSERT_TRUE(session.restoreSavedProject());
        EXPECT_EQ(session.document.verification, Verification::FoundUnverified);
        EXPECT_EQ(motrack::detail::encodeWorkspaceFile(session.document).contains("\"unverified\":true"), true);
        EXPECT_TRUE(motrack::saveLimits(session.document).damaged);
    }

    // Only `true` is a record, and never with known associations.
    const auto body = motrack::test::nativeBody(readBytes(native("v7-none.motrack")));
    for (const auto& value : {QJsonValue(false), QJsonValue(1), QJsonValue("true"), QJsonValue(QJsonValue::Null)})
    {
        auto changed = body;
        changed.insert("unverified", value);
        EXPECT_NE(refusal(motrack::test::sealedFile(changed)).find("the record of an earlier mismatch is invalid"), std::string::npos);
    }
    auto known = motrack::test::nativeBody(readBytes(native("v7-plain.motrack")));
    ASSERT_EQ(known.value("associations"), "known");
    known.insert("unverified", true);
    EXPECT_NE(refusal(motrack::test::sealedFile(known)).find("an earlier mismatch is listed with known associations"), std::string::npos);
    auto document = open(readBytes(native("v7-plain.motrack")));
    document.verification = Verification::ListedUnverified;
    EXPECT_THROW(static_cast<void>(motrack::detail::encodeNativeDocument(document)), motrack::ProjectError);
}

TEST(NativeChecksum, AMismatchAndLostDataAreBothListed)
{
    auto body = motrack::test::nativeBody(readBytes(native("v7-plain.motrack")));
    auto state = body.value("state").toObject();
    int changed = 0;
    for (const auto& key : state.keys())
    {
        auto object = state.value(key).toObject();
        if (object.value("family") == "panel")
        {
            auto fields = object.value("fields").toObject();
            fields.remove("description");
            object.insert("fields", fields);
            state.insert(key, object);
            ++changed;
        }
    }
    ASSERT_EQ(changed, 1);
    body.insert("state", state);
    const auto found = open(mismatched(motrack::test::sealedFile(body)));
    EXPECT_EQ(found.verification, Verification::FoundUnverified);
    EXPECT_EQ(found.missingData.size(), 1u);
    const auto listed = open(motrack::detail::encodeWorkspaceFile(found));
    EXPECT_EQ(listed.verification, Verification::ListedUnverified);
    EXPECT_EQ(listed.missingData.size(), 1u);
    EXPECT_FALSE(motrack::detail::foundDamage(listed));
    EXPECT_TRUE(motrack::detail::sameNativeDocument(listed, found));
    // Lost data that refuses a file still refuses it, also when the checksum does not match.
    for (const auto& key : state.keys())
    {
        if (state.value(key).toObject().value("family") == "clip")
        {
            state.remove(key);
        }
    }
    body.insert("state", state);
    EXPECT_THROW(static_cast<void>(open(mismatched(motrack::test::sealedFile(body)))), motrack::MissingDataError);
}

TEST(NativeChecksum, AMismatchedFileIsProtectedAndCannotBeExported)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("damaged.motrack");
    const auto bytes = mismatched(readBytes(native("v7-plain.motrack")));
    ASSERT_TRUE(writeBytes(path, bytes));
    {
        const auto opened = motrack::readWorkspaceDocument(path);
        EXPECT_EQ(opened.verification, Verification::FoundUnverified);
        ASSERT_TRUE(opened.protectedOriginal);
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Protected);
        EXPECT_THROW(motrack::writeWorkspaceDocument(path, opened), motrack::ProtectedDestinationError);
        EXPECT_EQ(readBytes(path), bytes);
        const auto copy = temporary.filePath("copy.motrack");
        motrack::writeWorkspaceDocument(copy, opened);
        const auto listed = motrack::readWorkspaceDocument(copy);
        EXPECT_EQ(listed.verification, Verification::ListedUnverified);
        EXPECT_FALSE(listed.protectedOriginal);
        motrack::writeWorkspaceDocument(copy, listed);
        for (const auto& document : {opened, listed})
        {
            const auto out = [&](const char* name)
            {
                return temporary.filePath(QString::fromLatin1(name));
            };
            EXPECT_THROW(motrack::writeTrackerDocument(out("a.trk"), document, path), motrack::DamagedProjectExportError);
            EXPECT_THROW(motrack::writeTrackerArchiveDocument(out("a.trz"), document), motrack::DamagedProjectExportError);
            EXPECT_THROW(motrack::writeTrackerImagePackage(out("b.trz"), document, path), motrack::DamagedProjectExportError);
            EXPECT_THROW(motrack::writeTrackerMoviePackage(out("c.trz"), document, path), motrack::DamagedProjectExportError);
            const auto pair = motrack::writePairedDocuments(out("pair.trk"), document, path);
            EXPECT_EQ(pair.status, motrack::PairedSaveStatus::Failed);
            EXPECT_TRUE(pair.damaged);
        }
        EXPECT_EQ(QDir(temporary.path()).entryList(QDir::Files), (QStringList{"copy.motrack", "damaged.motrack"}));
    }
    EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different);
}

TEST(NativeChecksum, AGroupCoversItsMembersTheirOrderAndTheArchive)
{
    QTemporaryDir temporary;
    const auto original = native("v7-group.motrack");
    const auto storage = motrack::readWorkspaceStorage(original, nullptr);
    const auto archive = readBytes(storage.archive->sourcePath());
    const auto path = temporary.filePath("group.motrack");
    const auto write = [&](const QByteArray& json, const QByteArray& source)
    {
        return motrack::test::writeArchive(path,
                                           {{.name = "project.json", .bytes = json}, {.name = "tracker/source.trz", .bytes = source}});
    };
    // Another ZIP with the same two members: its own data, such as times, is not covered.
    ASSERT_TRUE(write(storage.json, archive));
    ASSERT_NE(readBytes(path), readBytes(original));
    for (const auto& member : motrack::readArchiveGroup(path).members)
    {
        EXPECT_EQ(member.document.verification, Verification::Verified);
        EXPECT_FALSE(member.document.protectedOriginal);
    }

    const auto start = storage.json.first(79);
    const auto envelope = parseNativeStorage(storage).object;
    const auto members = envelope.value("members").toArray();
    ASSERT_GE(members.size(), 2);
    const auto withMembers = [&](const QJsonArray& changed)
    {
        auto result = envelope;
        result.insert("members", changed);
        return start + motrack::detail::nativeJson(result).sliced(1);
    };
    ASSERT_EQ(withMembers(members), storage.json); // So only the members differ below.
    QJsonArray exchanged = members;
    exchanged.replace(0, members.at(1));
    exchanged.replace(1, members.at(0));
    QJsonArray without = members;
    without.removeFirst();
    for (const auto& json : {withMembers(exchanged), withMembers(without)})
    {
        ASSERT_TRUE(write(json, archive));
        {
            const auto group = motrack::readArchiveGroup(path);
            for (const auto& member : group.members)
            {
                EXPECT_EQ(member.document.verification, Verification::FoundUnverified);
                EXPECT_TRUE(member.document.protectedOriginal);
            }
            EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Protected);
            const auto refused = motrack::writePairedArchiveGroup(temporary.filePath("pair.trz"), group);
            EXPECT_TRUE(refused.damaged);
            const auto copy = temporary.filePath("copy.motrack");
            motrack::writeArchiveGroup(copy, group);
            for (const auto& member : motrack::readArchiveGroup(copy).members)
            {
                EXPECT_EQ(member.document.verification, Verification::ListedUnverified);
                EXPECT_FALSE(member.document.protectedOriginal);
            }
            // A member keeps the record when it leaves its group.
            auto alone = group.members.front().document;
            const auto single = temporary.filePath("single.motrack");
            motrack::writeWorkspaceDocument(single, alone);
            EXPECT_EQ(motrack::readWorkspaceDocument(single).verification, Verification::ListedUnverified);
        }
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different);
    }

    // Another archive, or none, gives another checksum.
    const auto other = temporary.filePath("other.trz");
    ASSERT_TRUE(motrack::test::writeArchive(other, {{.name = "a.trk", .bytes = readBytes(native("baseline.trk"))}}));
    const auto otherArchive = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(other));
    EXPECT_EQ(parseNativeStorage({.json = storage.json, .archive = otherArchive}).checksum, ChecksumResult::DoesNotMatch);
    EXPECT_EQ(parseNativeStorage({.json = storage.json, .archive = {}}).checksum, ChecksumResult::DoesNotMatch);
    const auto plain = readBytes(native("v7-plain.motrack"));
    EXPECT_EQ(parseNativeStorage({.json = plain, .archive = otherArchive}).checksum, ChecksumResult::DoesNotMatch);
}

TEST(NativeChecksum, FindsChangesToTheFilesInsideABundle)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("bundle.motrack");
    const auto original = readBytes(native("v7-archive.motrack"));
    const auto storage = motrack::readWorkspaceStorage(native("v7-archive.motrack"), nullptr);
    const auto archive = readBytes(storage.archive->sourcePath());
    ASSERT_EQ(motrack::readWorkspaceDocument(native("v7-archive.motrack")).verification, Verification::Verified);
    std::size_t refused = 0;
    std::size_t mismatches = 0;
    const auto check = [&](qsizetype at)
    {
        try
        {
            EXPECT_EQ(motrack::readWorkspaceDocument(path).verification, Verification::FoundUnverified) << "byte " << at;
            ++mismatches;
        }
        catch (const motrack::ProjectError&)
        {
            ++refused;
        }
    };
    // In the ZIP itself, as a disk or a download could damage it. Its own checks can refuse it first. Both files are
    // stored uncompressed.
    for (const auto& [member, step] : {std::pair{storage.json, qsizetype{5}}, std::pair{archive, qsizetype{23}}})
    {
        const auto start = original.indexOf(member);
        ASSERT_GE(start, 0);
        for (qsizetype at = 0; at < member.size(); at += step)
        {
            auto changed = original;
            changed[start + at] = static_cast<char>(changed.at(start + at) ^ '\x01');
            ASSERT_TRUE(writeBytes(path, changed));
            check(start + at);
        }
    }
    std::cout << "bundle, bytes of the ZIP: " << refused << " refused, " << mismatches << " mismatches\n";
    refused = 0;
    mismatches = 0;
    // In a new ZIP, whose own checks are right. Only the checksum can find a change that is still a valid project.
    for (const bool inArchive : {false, true})
    {
        const auto& member = inArchive ? archive : storage.json;
        for (qsizetype at = 0; at < member.size(); at += inArchive ? 23 : 5)
        {
            auto changed = member;
            changed[at] = static_cast<char>(changed.at(at) ^ '\x01');
            ASSERT_TRUE(motrack::test::writeArchive(path,
                                                    {{.name = "project.json", .bytes = inArchive ? storage.json : changed},
                                                     {.name = "tracker/source.trz", .bytes = inArchive ? changed : archive}}));
            check(at);
        }
    }
    EXPECT_GT(mismatches, 0u);
    std::cout << "bundle, a new ZIP: " << refused << " refused, " << mismatches << " mismatches\n";
}

TEST(NativeChecksum, TheLimitAppliesToTheFinalBytesAndChecksCanBeCancelled)
{
    const auto limit = motrack::MAX_WORKSPACE_JSON_BYTES;
    const auto ofSize = [](qint64 size)
    {
        const QByteArray start = R"({"a":")";
        const QByteArray end = R"(","format":"MoTrack","version":7})";
        return start + QByteArray(size - start.size() - end.size(), 'x') + end;
    };
    {
        QTemporaryDir temporary;
        const auto path = temporary.filePath("limit.motrack");
        const auto sealed = sealNativeJson(ofSize(limit - motrack::detail::NATIVE_CHECKSUM_BYTES), nullptr);
        ASSERT_EQ(sealed.size(), limit);
        motrack::writeWorkspaceStorage(path, sealed, {}, nullptr);
        EXPECT_EQ(parseNativeStorage(motrack::readWorkspaceStorage(path, nullptr)).checksum, ChecksumResult::Matches);
        // One byte more is refused by the writer, and by the reader for a file from somewhere else.
        EXPECT_THROW(motrack::writeWorkspaceStorage(path, sealed + '\n', {}, nullptr), motrack::ProjectError);
        ASSERT_TRUE(writeBytes(path, sealed + '\n'));
        EXPECT_THROW(static_cast<void>(motrack::readWorkspaceStorage(path, nullptr)), motrack::ProjectError);
    }
    EXPECT_THROW(static_cast<void>(sealNativeJson(ofSize(limit - motrack::detail::NATIVE_CHECKSUM_BYTES + 1), nullptr)),
                 motrack::ProjectError);
    // Only an object with a member can be sealed.
    for (const char* json : {"", "{", "{}", "[]", "{ }", " {\"a\":1}"})
    {
        EXPECT_THROW(static_cast<void>(sealNativeJson(json, nullptr)), motrack::ProjectError) << json;
    }

    // A cancelled check has no result.
    const std::atomic_bool cancelled = true;
    const auto json = readBytes(native("v7-plain.motrack"));
    EXPECT_THROW(static_cast<void>(parseNativeStorage({.json = json, .archive = {}}, &cancelled)), motrack::ProjectError);
    EXPECT_THROW(static_cast<void>(sealNativeJson("{" + json.sliced(79), nullptr, &cancelled)), motrack::ProjectError);
}

} // namespace
