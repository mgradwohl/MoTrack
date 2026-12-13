// libarchive's Windows headers, which archive_fixture.hpp includes, would otherwise define min and max macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "native_sources.hpp"

#include "archive_fixture.hpp"
#include "container_fixture.hpp"
#include "envelope_fixture.hpp"
#include "native_checksum.hpp"
#include "native_document.hpp"
#include "native_files.hpp"
#include "stored_media.hpp"
#include "tracker_import.hpp"
#include "workspace_storage.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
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
using motrack::ArchiveGroup;
using motrack::MediaDamage;
using motrack::NativeEnvelope;
using motrack::NativeSource;
using motrack::NativeSources;
using motrack::SourceProblem;
using motrack::Verification;
using motrack::WorkspaceDocument;
using motrack::detail::SourceReading;
using Kind = motrack::SourceProblem::Kind;

constexpr qint64 EXPERIMENT_BYTES = 1000;

QByteArray readBytes(const QString& path)
{
    QFile file(path);
    EXPECT_TRUE(file.open(QIODevice::ReadOnly)) << path.toStdString();
    return file.readAll();
}

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + '/' + name;
}

QByteArray multitab()
{
    return readBytes(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
}

/// A folder that is the temporary folder while this object exists, so that a test sees every file that stays.
class TemporaryFolder
{
  public:
    TemporaryFolder()
    {
        for (const auto* name : NAMES)
        {
            m_Previous.emplace_back(name, qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt);
        }
        use(m_Folder.path());
    }
    ~TemporaryFolder()
    {
        for (const auto& [name, value] : m_Previous)
        {
            value ? qputenv(name, *value) : qunsetenv(name);
        }
    }
    TemporaryFolder(const TemporaryFolder&) = delete;
    TemporaryFolder& operator=(const TemporaryFolder&) = delete;
    TemporaryFolder(TemporaryFolder&&) = delete;
    TemporaryFolder& operator=(TemporaryFolder&&) = delete;

    static void use(const QString& path)
    {
        for (const auto* name : NAMES)
        {
            qputenv(name, QDir::toNativeSeparators(path).toUtf8());
        }
    }
    [[nodiscard]] QString absent() const
    {
        return m_Folder.filePath("absent");
    }
    [[nodiscard]] qsizetype count() const
    {
        return QDir(m_Folder.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot).size();
    }

  private:
    static constexpr std::array<const char*, 3> NAMES{"TMPDIR", "TMP", "TEMP"};
    std::vector<std::pair<const char*, std::optional<QByteArray>>> m_Previous;
    QTemporaryDir m_Folder;
};

/// The body of a version-7 document as version 8 stores it.
QJsonObject bodyOf(QJsonObject document)
{
    for (const auto* key : {"format", "version", "checksum"})
    {
        document.remove(key);
    }
    return document;
}

QJsonObject with(QJsonObject object, const QString& key, const QJsonValue& value)
{
    object.insert(key, value);
    return object;
}

QJsonObject linkedBody()
{
    return bodyOf(motrack::detail::encodeNativeDocument(motrack::importTrackerDocument(fixture("native/baseline.trk"))));
}

/// The same document, but with this media.
QJsonObject bodyWithMedia(const QStringList& names)
{
    auto body = linkedBody();
    return with(body, "media", with(body.value("media").toObject(), "references", QJsonArray::fromStringList(names)));
}

/// A member of an archive, as an import gives it.
QJsonObject memberBody(const motrack::TrackerArchive& archive, const QString& member)
{
    auto document = motrack::importTrackerDocument(archive.projectPath(member));
    archive.resolveMedia(document.project, member);
    auto body = bodyOf(motrack::detail::encodeNativeDocument(document));
    auto media = body.value("media").toObject();
    media.insert("embeddedArchive", true);
    media.insert("archiveMember", member);
    body.insert("media", media);
    return with(body, "baseline", QJsonObject{{"archiveMember", member}});
}

/// The document without a field of the panel that a project cannot be opened without.
QJsonObject withoutMassUnit(QJsonObject body)
{
    auto state = body.value("state").toObject();
    bool removed = false;
    for (auto item = state.begin(); item != state.end(); ++item)
    {
        auto object = item.value().toObject();
        auto fields = object.value("fields").toObject();
        if (fields.contains("mass_unit"))
        {
            fields.remove("mass_unit");
            object.insert("fields", fields);
            item.value() = object;
            removed = true;
        }
    }
    EXPECT_TRUE(removed);
    return with(std::move(body), "state", state);
}

/// A version-8 file. IDs, tabs and records follow from what is added.
struct Project
{
    NativeEnvelope envelope{.saveId = numbered(0), .archives = {}, .media = {}, .sources = {}, .view = {}};
    std::vector<QByteArray> archives;
    std::vector<QByteArray> media;
    std::optional<QByteArray> unusedMedia;   ///< One more media file, which the writer of the envelope would refuse.
    std::function<void(QJsonObject&)> json;  ///< Changes the envelope before it gets its checksum.
    std::function<void(QByteArray&)> sealed; ///< Changes it afterwards, so that the checksum does not match.
    std::function<void(Zip&)> zip;           ///< Changes headers and contents after the positions are known.
    int nextId = 1;

    QUuid newId()
    {
        const auto id = numbered(nextId++);
        return id;
    }
    int addArchive(const QByteArray& bytes)
    {
        archives.push_back(bytes);
        envelope.archives.push_back({.size = bytes.size(), .sha256 = sha256(bytes)});
        return static_cast<int>(archives.size()) - 1;
    }
    int addMedia(const QByteArray& bytes)
    {
        media.push_back(bytes);
        envelope.media.push_back(recordOf(bytes));
        return static_cast<int>(media.size()) - 1;
    }
    QUuid add(const QJsonObject& body, std::optional<std::vector<int>> stored = {}, const QByteArray& archive = {})
    {
        const auto id = newId();
        const auto index = archive.isEmpty() ? std::nullopt : std::optional(addArchive(archive));
        envelope.sources.push_back({.groupId = {},
                                    .archive = index,
                                    .experiments = {{.id = id, .member = {}, .body = body, .stored = std::move(stored)}},
                                    .problem = {}});
        envelope.view.shown.push_back(id);
        return id;
    }
    /// The last member has no tab.
    QUuid addGroup(const QByteArray& archive, const std::vector<std::pair<QString, QJsonObject>>& members)
    {
        motrack::EnvelopeSource source{.groupId = newId(), .archive = addArchive(archive), .experiments = {}, .problem = {}};
        for (const auto& [name, body] : members)
        {
            source.experiments.push_back({.id = newId(), .member = name, .body = body, .stored = {}});
            envelope.view.shown.push_back(source.experiments.back().id);
        }
        envelope.view.shown.pop_back();
        envelope.sources.push_back(source);
        return *source.groupId;
    }
    [[nodiscard]] std::unique_ptr<SparseDevice> device() const
    {
        auto bytes = motrack::writeNativeEnvelope(envelope);
        if (json || unusedMedia)
        {
            auto object = nativeBody(bytes);
            if (unusedMedia)
            {
                const auto record = recordOf(*unusedMedia);
                auto records = object.value("media").toArray();
                records.append(QJsonObject{{"size", QString::number(record.size)},
                                           {"blockSize", motrack::MEDIA_BLOCK_BYTES},
                                           {"digest", QString::fromLatin1(record.digest.toHex())},
                                           {"blocks", QString::fromLatin1(record.blocks.toHex())}});
                object.insert("media", records);
            }
            if (json)
            {
                json(object);
            }
            bytes = motrack::detail::sealEnvelopeJson(motrack::detail::nativeJson(object));
        }
        if (sealed)
        {
            sealed(bytes);
        }
        Zip file{.members = {member("save", envelope.saveId.toByteArray(QUuid::WithoutBraces))}};
        for (std::size_t i = 0; i < archives.size(); ++i)
        {
            file.members.push_back(member("tracker/" + QByteArray::number(i) + ".trz", archives[i]));
        }
        for (std::size_t i = 0; i < media.size(); ++i)
        {
            if (!envelope.media[i].missing)
            {
                file.members.push_back(member("media/" + QByteArray::number(i), media[i], Descriptor::ShortSigned));
            }
        }
        if (unusedMedia)
        {
            file.members.push_back(member("media/" + QByteArray::number(media.size()), *unusedMedia));
        }
        file.members.push_back(member("project.json", bytes));
        file = seal(std::move(file));
        if (zip)
        {
            zip(file);
        }
        return write(file);
    }
    [[nodiscard]] NativeSources read(const SourceReading& reading = {}, const std::atomic_bool* cancelled = nullptr) const
    {
        return motrack::detail::readNativeSources(*device(), reading, cancelled);
    }
};

/// Changes one source of the envelope.
std::function<void(QJsonObject&)> changeSource(qsizetype index, const std::function<void(QJsonObject&)>& change)
{
    return [=](QJsonObject& envelope)
    {
        auto sources = envelope.value("sources").toArray();
        auto source = sources.at(index).toObject();
        change(source);
        sources.replace(index, source);
        envelope.insert("sources", sources);
    };
}

Member& entryOf(Zip& zip, const QByteArray& name)
{
    const auto found = std::ranges::find(zip.members, name, [](const Member& item) { return item.central.name; });
    EXPECT_NE(found, zip.members.end());
    return *found;
}

QByteArray archiveOf(const std::vector<ArchiveEntry>& members, const char* options = "zip:compression=store")
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("archive.trz");
    EXPECT_TRUE(writeArchive(path, members, options));
    return readBytes(path);
}

/// An archive with a project, for a document that does not say which member it is. It extracts `bytes` in total.
QByteArray archiveWith(qint64 bytes, const char* options = "zip:compression=store")
{
    const auto project = QByteArray("<a/>");
    return archiveOf({{.name = "a.trk", .bytes = project}, {.name = "data.bin", .bytes = QByteArray(bytes - project.size(), 'x')}},
                     options);
}

QJsonObject archivedBody()
{
    auto body = bodyWithMedia({"data.bin"});
    return with(body, "media", with(body.value("media").toObject(), "embeddedArchive", true));
}

/// A project with this many archives of EXPERIMENT_BYTES each, and then a linked experiment.
Project projectWithArchives(int count)
{
    Project project;
    for (int i = 0; i < count; ++i)
    {
        project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
    }
    project.add(linkedBody());
    return project;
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
    return "opened";
}

std::string refusalOf(const Project& project, const SourceReading& reading = {})
{
    return refusalOf([&] { std::ignore = project.read(reading); });
}

void expectOpen(const NativeSource& source)
{
    EXPECT_FALSE(source.problem) << (source.problem ? source.problem->reason : "");
    EXPECT_EQ(std::holds_alternative<std::monostate>(source.content), source.problem.has_value());
}

void expectProblem(const NativeSource& source, Kind kind, std::string_view part)
{
    ASSERT_TRUE(source.problem);
    EXPECT_EQ(source.problem->kind, kind);
    EXPECT_NE(source.problem->reason.find(part), std::string::npos) << source.problem->reason;
    EXPECT_TRUE(std::holds_alternative<std::monostate>(source.content));
    EXPECT_TRUE(std::ranges::none_of(source.experiments, [](const auto& experiment) { return experiment.stored.has_value(); }));
}

std::string reasonOf(const NativeSource& source)
{
    return source.problem ? source.problem->reason : std::string();
}

const WorkspaceDocument& documentOf(const NativeSource& source)
{
    return std::get<WorkspaceDocument>(source.content);
}

/// The same content, also where the documents own their archives themselves.
void expectSameDocument(WorkspaceDocument left, const WorkspaceDocument& right)
{
    ASSERT_EQ(static_cast<bool>(left.archivePayload), static_cast<bool>(right.archivePayload));
    if (left.archivePayload)
    {
        EXPECT_EQ(left.archivePayload->sourceContents(), right.archivePayload->sourceContents());
        left.archivePayload = right.archivePayload;
    }
    EXPECT_TRUE(motrack::detail::sameNativeDocument(left, right));
    EXPECT_EQ(left.missingData, right.missingData);
    EXPECT_EQ(left.verification, right.verification);
    EXPECT_EQ(left.trackerReading, right.trackerReading);
    EXPECT_EQ(left.trackerReadingOutdated, right.trackerReadingOutdated);
    EXPECT_EQ(left.trackerReadingMigrated, right.trackerReadingMigrated);
    EXPECT_EQ(left.trackerSourceRefusal, right.trackerSourceRefusal);
}

TEST(NativeSources, OpensEveryVersion7FixtureWithTheSameContent)
{
    int groups = 0;
    int archives = 0;
    const auto names = QDir(fixture("native")).entryList({"v7-*.motrack"});
    ASSERT_GE(names.size(), 13);
    for (const auto& name : names)
    {
        SCOPED_TRACE(name.toStdString());
        const auto path = fixture("native/" + name);
        const auto storage = motrack::readWorkspaceStorage(path, nullptr);
        const auto file = nativeBody(storage.json);
        const auto archive = storage.archive ? readBytes(storage.archive->sourcePath()) : QByteArray();
        archives += storage.archive ? 1 : 0;
        Project project;
        if (file.value("kind") == "archive-group")
        {
            ++groups;
            std::vector<std::pair<QString, QJsonObject>> members;
            for (const auto& entry : file.value("members").toArray())
            {
                members.emplace_back(entry.toObject().value("member").toString(), bodyOf(entry.toObject().value("document").toObject()));
            }
            const auto id = project.addGroup(archive, members);
            const auto opened = project.read();
            expectOpen(opened.sources.at(0));
            const auto expected = motrack::readArchiveGroup(path);
            const auto& group = std::get<ArchiveGroup>(opened.sources.at(0).content);
            EXPECT_EQ(group.id, id);
            ASSERT_EQ(group.members.size(), expected.members.size());
            for (std::size_t i = 0; i < group.members.size(); ++i)
            {
                EXPECT_EQ(group.members[i].id, opened.sources.at(0).experiments.at(i).id);
                EXPECT_EQ(group.members[i].member, expected.members[i].member);
                EXPECT_EQ(group.members[i].document.archivePayload, group.archive);
                expectSameDocument(group.members[i].document, expected.members[i].document);
            }
            EXPECT_FALSE(opened.mustProtect);
            continue;
        }
        project.add(bodyOf(file), {}, archive);
        const auto opened = project.read();
        expectOpen(opened.sources.at(0));
        expectSameDocument(documentOf(opened.sources.at(0)), motrack::readWorkspaceDocument(path));
        EXPECT_TRUE(opened.verified);
        EXPECT_FALSE(opened.mustProtect);
    }
    EXPECT_GE(groups, 1);
    EXPECT_GE(archives, 2);
}

TEST(NativeSources, OpensAFileWithEveryKindOfSource)
{
    const TemporaryFolder temporary;
    {
        Project project;
        const auto first = project.addMedia("first picture");
        const auto second = project.addMedia("second picture");
        const QString marked = QChar(0xfeff) + QString::fromUtf8("\xC3\x9C b.png");
        const auto stored = project.add(bodyWithMedia({"a.png", marked, "c.png"}), std::vector{first, second, first});
        const auto linked = project.add(linkedBody());
        const auto trz = multitab();
        QTemporaryDir folder;
        {
            QFile file(folder.filePath("source.trz"));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(trz) == trz.size());
        }
        const auto archive = motrack::TrackerArchive::open(folder.filePath("source.trz"));
        const auto group = project.addGroup(
            trz, {{"second.trk", memberBody(archive, "second.trk")}, {"experiment.trk", memberBody(archive, "experiment.trk")}});
        const auto alone = project.add(memberBody(archive, "second.trk"), {}, trz);
        project.envelope.sources.back().archive = 1;
        project.envelope.view.selected = linked;

        // Through a real file, as a window does it.
        const auto path = folder.filePath("project.motrack");
        const auto device = project.device();
        const auto bytes = device->readAll();
        {
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
        }
        const auto opened = motrack::readNativeSources(path);
        EXPECT_EQ(opened.saveId, numbered(0));
        EXPECT_EQ(opened.view, project.envelope.view);
        EXPECT_EQ(opened.media, project.envelope.media);
        EXPECT_EQ(opened.contents.projectDigest, sha256(motrack::writeNativeEnvelope(project.envelope)));
        EXPECT_TRUE(opened.verified);
        EXPECT_FALSE(opened.mustProtect);
        ASSERT_EQ(opened.sources.size(), 4U);
        for (const auto& source : opened.sources)
        {
            expectOpen(source);
        }

        const auto& pictures = opened.sources[0].experiments.at(0);
        EXPECT_EQ(pictures.id, stored);
        EXPECT_EQ(pictures.name, "a.png");
        EXPECT_EQ(pictures.stored,
                  (std::vector<motrack::StoredReference>{
                      {.media = 0, .name = "a.png"}, {.media = 1, .name = marked}, {.media = 0, .name = "c.png"}}));
        EXPECT_EQ(documentOf(opened.sources[0]).project.media().references.size(), 3U);
        // The references are all that the reader of the media needs.
        std::vector<motrack::ExpectedMedia> wanted;
        for (const auto& reference : pictures.stored.value_or(std::vector<motrack::StoredReference>{}))
        {
            wanted.push_back({.record = opened.media.at(static_cast<std::size_t>(reference.media)), .name = reference.name});
        }
        const auto media = motrack::openStoredMedia(path, opened.saveId, wanted);
        ASSERT_EQ(media.state, motrack::StoredMediaState::SameVersion);
        EXPECT_EQ(media.media.at(1)->readAll(), "second picture");

        EXPECT_FALSE(opened.sources[1].experiments.at(0).stored);
        EXPECT_EQ(documentOf(opened.sources[1]).project.media().references,
                  motrack::importTrackerDocument(fixture("native/baseline.trk")).project.media().references);

        EXPECT_EQ(opened.sources[2].groupId, group);
        const auto& members = std::get<ArchiveGroup>(opened.sources[2].content).members;
        ASSERT_EQ(members.size(), 2U);
        EXPECT_EQ(members[0].member, "second.trk");
        EXPECT_EQ(opened.sources[2].experiments.at(1).name, "experiment.trk");

        EXPECT_FALSE(opened.sources[3].groupId);
        EXPECT_EQ(opened.sources[3].experiments.at(0).id, alone);
        EXPECT_EQ(opened.sources[3].experiments.at(0).name, "second.trk");
        // Equal archives do not make one group.
        EXPECT_NE(documentOf(opened.sources[3]).archivePayload, std::get<ArchiveGroup>(opened.sources[2].content).archive);
    }
    EXPECT_EQ(temporary.count(), 0);
}

TEST(NativeSources, TodaysReaderStillRefusesTheFile)
{
    Project project;
    project.add(linkedBody());
    const QTemporaryDir folder;
    const auto path = folder.filePath("project.motrack");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(project.device()->readAll()) > 0);
    }
    EXPECT_EQ(refusalOf([&] { std::ignore = motrack::readWorkspaceDocument(path); }),
              "This project was saved by a newer MoTrack (format version 8). Open it with that version.");
}

TEST(NativeSources, ADocumentThatVersion7RefusesStopsOnlyItsSource)
{
    struct Case
    {
        const char* name;
        std::function<void(QJsonObject&)> change;
        std::string reason;
    };
    const std::vector<Case> cases{
        {.name = "unknown key", .change = [](QJsonObject& document) { document.insert("later", 1); }, .reason = "later"},
        {.name = "kind",
         .change = [](QJsonObject& document) { document.insert("kind", "archive-group"); },
         .reason = "not a version-7 document"},
        {.name = "newer feature",
         .change = [](QJsonObject& document) { document.insert("requires", QJsonArray{"holograms"}); },
         .reason = "requires the feature \"holograms\""},
        {.name = "no state",
         .change = [](QJsonObject& document) { document.remove("state"); },
         .reason = "the typed state is not an object"},
        {.name = "an archive that is not there",
         .change = [](QJsonObject& document)
         { document.insert("media", with(document.value("media").toObject(), "embeddedArchive", true)); },
         .reason = "the archive flag does not match"},
        {.name = "lost data", .change = [](QJsonObject& document) { document = withoutMassUnit(document); }, .reason = "\": "},
    };
    for (const auto& [name, change, reason] : cases)
    {
        SCOPED_TRACE(name);
        Project project;
        project.add(linkedBody());
        project.add(bodyWithMedia({"videos/a.mp4"}));
        project.add(linkedBody());
        project.json = changeSource(1,
                                    [&](QJsonObject& source)
                                    {
                                        auto document = source.value("document").toObject();
                                        change(document);
                                        source.insert("document", document);
                                    });
        const auto opened = project.read();
        expectOpen(opened.sources.at(0));
        expectProblem(opened.sources.at(1), Kind::Refused, reason);
        expectOpen(opened.sources.at(2));
        // The experiment is still known, and the reason names it.
        const auto& experiment = opened.sources.at(1).experiments.at(0);
        EXPECT_EQ(experiment.id, numbered(2));
        ASSERT_FALSE(experiment.name.isEmpty());
        EXPECT_TRUE(reasonOf(opened.sources.at(1)).starts_with('"' + experiment.name.toStdString() + "\": "));
        EXPECT_EQ(opened.sources.at(1).missing.empty(), std::string(name) != "lost data");
        EXPECT_TRUE(opened.verified);
        EXPECT_TRUE(opened.mustProtect);
    }
}

TEST(NativeSources, TheOnlySourceCanBeRefused)
{
    Project project;
    project.add(with(linkedBody(), "later", 1));
    const auto opened = project.read();
    ASSERT_EQ(opened.sources.size(), 1U);
    expectProblem(opened.sources[0], Kind::Refused, "later");
    EXPECT_TRUE(opened.mustProtect);
}

TEST(NativeSources, AMemberThatIsRefusedStopsItsGroup)
{
    const auto trz = multitab();
    const auto archive = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    const auto first = memberBody(archive, "experiment.trk");
    const auto second = memberBody(archive, "second.trk");
    const auto read = [&](const QString& name, const QJsonObject& body, const QJsonObject& other)
    {
        Project project;
        project.addGroup(trz, {{"experiment.trk", other}, {name, body}});
        project.add(linkedBody());
        auto opened = project.read();
        expectOpen(opened.sources.at(1));
        EXPECT_TRUE(opened.mustProtect);
        return std::move(opened.sources.at(0));
    };
    // The reason names the member.
    expectProblem(read("second.trk", with(second, "later", 1), first), Kind::Refused, "\"second.trk\": ");
    // A member that the archive does not have, and one with the document of another member.
    const auto absent = with(with(second, "media", with(second.value("media").toObject(), "archiveMember", "absent.trk")),
                             "baseline",
                             QJsonObject{{"archiveMember", "absent.trk"}});
    expectProblem(read("absent.trk", absent, first), Kind::Refused, "\"absent.trk\": ");
    expectProblem(read("second.trk", first, first), Kind::Refused, "Invalid MoTrack archive group");
    // The first one that is refused is named, and nothing is left of the members before it.
    expectProblem(read("second.trk", with(second, "later", 1), with(first, "later", 1)), Kind::Refused, "\"experiment.trk\": ");
    {
        Project project;
        project.addMedia("picture");
        const auto named = with(first, "media", with(first.value("media").toObject(), "references", QJsonArray{"a.png"}));
        project.addGroup(trz, {{"experiment.trk", named}, {"second.trk", second}});
        project.envelope.sources[0].experiments[0].stored = std::vector{0};
        const auto whole = project.read();
        expectOpen(whole.sources.at(0));
        EXPECT_EQ(whole.sources.at(0).experiments.at(0).stored, (std::vector<motrack::StoredReference>{{.media = 0, .name = "a.png"}}));
        project.envelope.sources[0].experiments[1].body = with(second, "later", 1);
        expectProblem(project.read().sources.at(0), Kind::Refused, "\"second.trk\": ");
    }
    // Everything that was lost is listed for all members together.
    const auto lost = read("second.trk", withoutMassUnit(second), withoutMassUnit(first));
    expectProblem(lost, Kind::Refused, "");
    ASSERT_EQ(lost.missing.size(), 2U);
    EXPECT_EQ(lost.missing[0].archiveMember, "experiment.trk");
    EXPECT_EQ(lost.missing[1].archiveMember, "second.trk");

    // It stays if another member stops the group, whatever the reason is.
    const auto partly = read("second.trk", with(second, "later", 1), withoutMassUnit(first));
    expectProblem(partly, Kind::Refused, "\"second.trk\": ");
    ASSERT_EQ(partly.missing.size(), 1U);
    EXPECT_EQ(partly.missing[0].archiveMember, "experiment.trk");
    {
        Project project;
        project.addGroup(trz, {{"experiment.trk", withoutMassUnit(first)}, {"second.trk", second}});
        const auto opened = project.read({.freeSpace = {},
                                          .copied = {},
                                          .extracted = [](const motrack::TrackerArchive& extracted)
                                          { ASSERT_TRUE(QFile::resize(extracted.projectPath("second.trk"), 10)); }});
        expectProblem(opened.sources.at(0), Kind::Unreadable, "temporary files");
        EXPECT_EQ(opened.sources.at(0).missing.size(), 1U);
        EXPECT_TRUE(opened.mustProtect);
    }

    // More members than the archive has projects.
    Project project;
    project.addGroup(trz, {{"experiment.trk", first}, {"second.trk", second}, {"third.trk", second}});
    expectProblem(project.read().sources.at(0), Kind::Refused, "Invalid MoTrack archive group");
}

TEST(NativeSources, DamageInADocumentThatOpensProtectsTheFile)
{
    const auto withoutName = [](QJsonObject body)
    {
        auto state = body.value("state").toObject();
        for (auto item = state.begin(); item != state.end(); ++item)
        {
            auto object = item.value().toObject();
            auto fields = object.value("fields").toObject();
            if (fields.contains("mass"))
            {
                fields.remove("mass");
                object.insert("fields", fields);
                item.value() = object;
                break;
            }
        }
        return with(std::move(body), "state", state);
    };
    Project project;
    project.add(withoutName(linkedBody()));
    const auto opened = project.read();
    expectOpen(opened.sources.at(0));
    EXPECT_TRUE(opened.verified);
    EXPECT_FALSE(documentOf(opened.sources.at(0)).missingData.empty());
    EXPECT_TRUE(opened.mustProtect);

    Project group;
    const auto archive = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    group.addGroup(
        multitab(),
        {{"experiment.trk", memberBody(archive, "experiment.trk")}, {"second.trk", withoutName(memberBody(archive, "second.trk"))}});
    const auto openedGroup = group.read();
    expectOpen(openedGroup.sources.at(0));
    EXPECT_TRUE(openedGroup.mustProtect);
}

TEST(NativeSources, AWrongChecksumMakesEveryDocumentUnverified)
{
    const auto archive = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    Project project;
    project.add(linkedBody());
    project.addGroup(multitab(),
                     {{"experiment.trk", memberBody(archive, "experiment.trk")}, {"second.trk", memberBody(archive, "second.trk")}});
    project.sealed = [](QByteArray& bytes)
    {
        bytes.chop(1);
        bytes += " }";
    };
    const auto opened = project.read();
    EXPECT_FALSE(opened.verified);
    EXPECT_TRUE(opened.mustProtect);
    expectOpen(opened.sources.at(0));
    expectOpen(opened.sources.at(1));
    EXPECT_EQ(documentOf(opened.sources.at(0)).verification, Verification::FoundUnverified);
    for (const auto& member : std::get<ArchiveGroup>(opened.sources.at(1).content).members)
    {
        EXPECT_EQ(member.document.verification, Verification::FoundUnverified);
    }
}

TEST(NativeSources, AWrongChecksumProtectsTheFileWhateverCouldBeOpened)
{
    Project project;
    project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
    project.sealed = [](QByteArray& bytes)
    {
        bytes.chop(1);
        bytes += " }";
    };
    const auto opened = project.read({.freeSpace = [] { return 0; }, .copied = {}, .extracted = {}});
    expectProblem(opened.sources.at(0), Kind::Unreadable, "free space");
    EXPECT_TRUE(opened.mustProtect);
}

TEST(NativeSources, UnusedMediaRefusesOnlyAFileWithoutOtherDamage)
{
    Project project = projectWithArchives(1);
    project.unusedMedia = "a picture that no document uses";
    EXPECT_NE(refusalOf(project).find("no experiment uses one of the media files"), std::string::npos);

    auto unverified = project;
    unverified.sealed = [](QByteArray& bytes)
    {
        bytes.chop(1);
        bytes += " }";
    };
    const auto opened = unverified.read();
    EXPECT_FALSE(opened.verified);
    expectOpen(opened.sources.at(0));
    expectOpen(opened.sources.at(1));
    EXPECT_EQ(opened.media.size(), 1U);

    // The document that could not be opened can be the one that uses it, whatever the reason is.
    auto refused = project;
    refused.json = changeSource(1, [](QJsonObject& source) { source.insert("later", 1); });
    const auto partly = refused.read();
    EXPECT_TRUE(partly.verified);
    expectProblem(partly.sources.at(1), Kind::Refused, "later");
    const auto unread = project.read({.freeSpace = [] { return 0; }, .copied = {}, .extracted = {}});
    expectProblem(unread.sources.at(0), Kind::Unreadable, "free space");
    EXPECT_FALSE(unread.mustProtect);
}

TEST(NativeSources, StoredMediaNeedsOneIndexForEachReference)
{
    for (const auto& stored : {std::vector<int>{}, std::vector{0}, std::vector{0, 1, 0}})
    {
        Project project;
        project.addMedia("first");
        project.addMedia("second");
        project.add(bodyWithMedia({"a.png", "b.png"}), std::vector{0, 1});
        project.add(bodyWithMedia({"a.png", "b.png"}), stored);
        const auto opened = project.read();
        expectOpen(opened.sources.at(0));
        expectProblem(opened.sources.at(1), Kind::Refused, "does not match its media");
        EXPECT_TRUE(opened.mustProtect);
    }
}

TEST(NativeSources, StoredMediaHasANameWithoutAFolderOnEveryPlatform)
{
    for (const auto* name : {"a.png", "a b.mp4", ".hidden", "a..b.png", "\xC3\x9C\xE2\x82\xAC.png", "\uFEFFa.png", "console.mp4"})
    {
        EXPECT_TRUE(motrack::isStoredMediaName(name)) << name;
    }
    using namespace std::string_view_literals;
    for (const auto name : {""sv,
                            "."sv,
                            ".."sv,
                            "/"sv,
                            "/a.png"sv,
                            "a/b.png"sv,
                            "../a.png"sv,
                            "a/"sv,
                            "\\a.png"sv,
                            "a\\b.png"sv,
                            "..\\a.png"sv,
                            "C:a.png"sv,
                            "C:\\a.png"sv,
                            "C:"sv,
                            "a.png:b"sv,
                            "a\0.png"sv,
                            "a\n.png"sv,
                            "a.png."sv,
                            "a.png "sv,
                            "NUL"sv,
                            "nul.png"sv,
                            "COM1.mp4"sv,
                            "a?.png"sv,
                            "a*.png"sv,
                            "a|b.png"sv,
                            "\"a\""sv,
                            "<a>"sv,
                            "\xff.png"sv,
                            "\xEF\xBB\xBF.."sv,
                            "file:///a.png"sv,
                            R"(\\server\a.png)"sv})
    {
        EXPECT_FALSE(motrack::isStoredMediaName(name)) << name;
    }
    EXPECT_TRUE(motrack::isStoredMediaName(std::string(255, 'a')));
    EXPECT_FALSE(motrack::isStoredMediaName(std::string(256, 'a')));
    // The limit is for bytes.
    const auto letters = [](qsizetype count)
    {
        return QString(count, QChar(0xdc)).toStdString();
    };
    EXPECT_TRUE(motrack::isStoredMediaName(letters(127)));
    EXPECT_FALSE(motrack::isStoredMediaName(letters(128)));
    // Control characters, also those that change the direction of text, and their neighbors.
    const auto isValidWith = [](char16_t character)
    {
        return motrack::isStoredMediaName(("a" + QString(QChar(character)) + "b.png").toStdString());
    };
    for (const auto& [first, last] : std::vector<std::pair<char16_t, char16_t>>{
             {0x01, 0x1f}, {0x7f, 0x9f}, {0x61c, 0x61c}, {0x200e, 0x200f}, {0x202a, 0x202e}, {0x2066, 0x2069}})
    {
        for (int character = first; character <= int{last}; ++character)
        {
            EXPECT_FALSE(isValidWith(static_cast<char16_t>(character))) << character;
        }
        EXPECT_TRUE(isValidWith(static_cast<char16_t>(last + 1)) || last == 0x7e) << last + 1;
        EXPECT_TRUE(first == 0x01 || isValidWith(static_cast<char16_t>(first - 1))) << first - 1;
    }

    Project project;
    project.addMedia("picture");
    project.add(bodyWithMedia({"good.png"}), std::vector{0});
    project.add(bodyWithMedia({"videos/a.png"}), std::vector{0});
    project.add(bodyWithMedia({"videos/a.png"})); // A link can have a folder.
    const auto opened = project.read();
    expectOpen(opened.sources.at(0));
    expectProblem(opened.sources.at(1), Kind::Refused, "\"a.png\": the name of a stored media file is not valid");
    expectOpen(opened.sources.at(2));
}

TEST(NativeSources, StoredMediaIsNotInAnotherArchiveToo)
{
    const auto body = bodyWithMedia({"a.png"});
    const auto external = with(body, "media", with(body.value("media").toObject(), "archive", "other.trz"));
    Project project;
    project.addMedia("picture");
    project.add(external, std::vector{0});
    project.add(body, std::vector{0});
    project.add(external); // Version 7 could link to an archive.
    const auto opened = project.read();
    expectProblem(opened.sources.at(0), Kind::Refused, "in another archive");
    expectOpen(opened.sources.at(1));
    expectOpen(opened.sources.at(2));
    EXPECT_EQ(documentOf(opened.sources.at(2)).archiveReference, "other.trz");
}

TEST(NativeSources, DamagedMediaDoesNotStopItsSource)
{
    const auto read = [](const std::function<void(Project&)>& change)
    {
        Project project;
        project.add(bodyWithMedia({"a.png"}), std::vector{project.addMedia("picture")});
        change(project);
        auto opened = project.read();
        expectOpen(opened.sources.at(0));
        EXPECT_EQ(opened.sources.at(0).experiments.at(0).stored->size(), 1U);
        return opened;
    };
    const auto entry = read(
        [](Project& project)
        {
            project.zip = [](Zip& zip)
            {
                entryOf(zip, "media/0").local.signature ^= 1U;
            };
        });
    EXPECT_EQ(entry.media.at(0).damage, MediaDamage::Entry);
    EXPECT_TRUE(entry.mustProtect);
    const auto record = read(
        [](Project& project)
        {
            project.json = [](QJsonObject& envelope)
            {
                const auto media = envelope.value("media").toArray().at(0).toObject();
                envelope.insert("media", QJsonArray{with(media, "digest", QString(64, '0'))});
            };
        });
    EXPECT_EQ(record.media.at(0).damage, MediaDamage::Record);
    EXPECT_TRUE(record.mustProtect);
    // An earlier save left it out. That is no new damage.
    const auto missing = read([](Project& project) { project.envelope.media[0] = motrack::mediaLeftOut(project.envelope.media[0]); });
    EXPECT_TRUE(missing.media.at(0).missing);
    EXPECT_FALSE(missing.mustProtect);
}

TEST(NativeSources, ADamagedArchiveStopsOnlyItsSource)
{
    for (const bool header : {false, true})
    {
        auto project = projectWithArchives(2);
        project.zip = [header](Zip& zip)
        {
            auto& entry = entryOf(zip, "tracker/0.trz");
            if (header)
            {
                entry.local.signature ^= 1U;
            }
            else
            {
                // A byte of the data, which the archive's own CRC-32 values might not cover.
                entry.content[entry.content.size() - 1] = 'x';
            }
        };
        const auto opened = project.read();
        expectProblem(opened.sources.at(0), Kind::Refused, "\"data.bin\": its Tracker file is damaged.");
        expectOpen(opened.sources.at(1));
        expectOpen(opened.sources.at(2));
        EXPECT_TRUE(opened.verified);
        EXPECT_TRUE(opened.mustProtect);
    }
    // The archive is right for its record, but version 7 does not open it.
    Project project;
    project.add(archivedBody(), {}, "this is no archive");
    project.add(archivedBody(), {}, archiveOf({{.name = "data.bin", .bytes = "no project"}}));
    project.add(archivedBody(), {}, archiveOf({{.name = "a.trk", .bytes = "a"}, {.name = "a.trk/b.trk", .bytes = "b"}}));
    project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
    const auto opened = project.read();
    expectProblem(opened.sources.at(0), Kind::Refused, "Invalid or unsupported Tracker archive");
    expectProblem(opened.sources.at(1), Kind::Refused, "contains no Tracker project");
    expectProblem(opened.sources.at(2), Kind::Refused, "Invalid or unsupported Tracker archive");
    expectOpen(opened.sources.at(3));
    EXPECT_TRUE(opened.mustProtect);
}

TEST(NativeSources, AReferenceToAnUnsafeMemberStopsTheSource)
{
    const auto unsafe = QByteArray("C:/videos/a.mp4");
    const auto archive = storedArchiveBytes({{.name = "a.trk", .bytes = "<a/>"}, {.name = unsafe.constData(), .bytes = "movie"}});
    const auto body = archivedBody();
    Project project;
    const auto bad = with(body, "media", with(body.value("media").toObject(), "references", QJsonArray{QString::fromUtf8(unsafe)}));
    project.add(bad, {}, archive);
    project.add(body, {}, archive);
    // A group needs a real Tracker file.
    const auto real = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    const auto experiment = readBytes(real.projectPath("experiment.trk"));
    const auto grouped =
        storedArchiveBytes({{.name = "experiment.trk", .bytes = experiment}, {.name = unsafe.constData(), .bytes = "movie"}});
    const auto member = memberBody(real, "experiment.trk");
    const auto badMember =
        with(member, "media", with(member.value("media").toObject(), "references", QJsonArray{QString::fromUtf8(unsafe)}));
    project.addGroup(grouped, {{"experiment.trk", badMember}});
    project.addGroup(grouped, {{"experiment.trk", member}});
    const auto opened = project.read();
    expectProblem(opened.sources.at(0), Kind::Refused, "unsafe name");
    expectOpen(opened.sources.at(1));
    expectProblem(opened.sources.at(2), Kind::Refused, "unsafe name");
    expectOpen(opened.sources.at(3));
    EXPECT_TRUE(opened.mustProtect);
}

TEST(NativeSources, MissingMediaIsNoUnsafeReference)
{
    // An import stores media that it did not find as an empty reference. Some ZIP programs add the folder `./`.
    const auto real = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    const auto experiment = readBytes(real.projectPath("experiment.trk"));
    const auto archive = storedArchiveBytes({{.name = "experiment.trk", .bytes = experiment}, {.name = "./", .bytes = {}}});
    const auto body = memberBody(real, "experiment.trk");
    const auto missing = with(body, "media", with(body.value("media").toObject(), "references", QJsonArray{""}));
    Project project;
    project.add(missing, {}, archive);
    project.addGroup(archive, {{"experiment.trk", missing}});
    const auto opened = project.read();
    expectOpen(opened.sources.at(0));
    expectOpen(opened.sources.at(1));
    EXPECT_FALSE(opened.mustProtect);
}

TEST(NativeSources, AFailedReadIsNeverDamage)
{
    const TemporaryFolder temporary;
    const auto project = projectWithArchives(2);
    const auto whole = project.device();
    std::ignore = motrack::detail::readNativeSources(*whole);
    ASSERT_GE(whole->reads, 10);
    int thrown = 0;
    int stopped = 0;
    for (int failing = 1; failing <= whole->reads; ++failing)
    {
        SCOPED_TRACE(failing);
        const auto device = project.device();
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        try
        {
            const auto opened = motrack::detail::readNativeSources(*device);
            EXPECT_EQ(std::ranges::count_if(opened.sources, [](const auto& source) { return source.problem.has_value(); }), 1);
            for (const auto& source : opened.sources)
            {
                if (source.problem)
                {
                    expectProblem(source, Kind::Unreadable, "could not be read");
                }
            }
            EXPECT_FALSE(opened.mustProtect);
            ++stopped;
        }
        catch (const motrack::ContainerReadError&)
        {
            ++thrown;
        }
        EXPECT_EQ(temporary.count(), 0);
    }
    EXPECT_GT(thrown, 0);
    // For each archive, at least the header and the content.
    EXPECT_GE(stopped, 4);
}

/// What the whole open says, or "opened".
std::string failedReadOf(QIODevice& device)
{
    try
    {
        std::ignore = motrack::detail::readNativeSources(device);
    }
    catch (const motrack::ContainerReadError& error)
    {
        return error.what();
    }
    return "opened";
}

/// Where the content of an archive starts in the file.
qint64 positionOf(const SparseDevice& device, const QByteArray& content)
{
    for (const auto& [at, bytes] : device.pieces)
    {
        if (const auto found = bytes.indexOf(content); found >= 0)
        {
            return at + found;
        }
    }
    ADD_FAILURE();
    return 0;
}

constexpr auto CHANGED = "The project file changed while it was read. Open it again.";

TEST(NativeSources, AChangeWhileOpeningIsNotDamage)
{
    const auto project = projectWithArchives(2);
    auto other = project;
    other.envelope.saveId = numbered(99);
    auto edited = project;
    edited.sealed = [](QByteArray& bytes)
    {
        bytes.replace("\"selected\":null", "\"selected\":nuLL");
    };
    auto header = project;
    header.zip = [](Zip& zip)
    {
        entryOf(zip, "tracker/1.trz").local.signature ^= 1U;
    };
    enum class Change : std::uint8_t
    {
        Shorter,
        Longer,
        SaveId,
        Json,
        Header,
        Directory,
        Nothing
    };
    for (const auto change :
         {Change::Shorter, Change::Longer, Change::SaveId, Change::Json, Change::Header, Change::Directory, Change::Nothing})
    {
        SCOPED_TRACE(static_cast<int>(change));
        const auto device = project.device();
        const auto position = positionOf(*device, project.archives[0]);
        bool done = false;
        device->onRead = [&, raw = device.get()](int)
        {
            // The content of the first archive is read in one part, after everything but the second one.
            if (done || raw->pos() != position)
            {
                return true;
            }
            done = true;
            const auto replacement = change == Change::SaveId   ? other.device()
                                     : change == Change::Json   ? edited.device()
                                     : change == Change::Header ? header.device()
                                                                : project.device();
            raw->pieces = replacement->pieces;
            EXPECT_EQ(raw->length, replacement->length);
            raw->length += change == Change::Longer ? 1 : 0;
            if (change == Change::Directory)
            {
                // The end record loses its first byte.
                auto& end = raw->pieces.rbegin()->second;
                end[end.size() - 22] = 'x';
            }
            raw->length = change == Change::Shorter ? position + 10 : raw->length;
            for (auto& [at, bytes] : raw->pieces)
            {
                if (at <= position && position < at + bytes.size())
                {
                    bytes[position - at + 5] = static_cast<char>(bytes[position - at + 5] ^ 1);
                }
            }
            return true;
        };
        if (change != Change::Nothing)
        {
            EXPECT_EQ(failedReadOf(*device), CHANGED);
            EXPECT_TRUE(done);
            continue;
        }
        // Only the content of the archive is different, and nothing says when it changed.
        const auto opened = motrack::detail::readNativeSources(*device);
        EXPECT_TRUE(done);
        expectProblem(opened.sources.at(0), Kind::Refused, "damaged");
        EXPECT_TRUE(opened.mustProtect);
    }
}

TEST(NativeSources, AFailedReadWhileLookingForAChangeShowsNone)
{
    auto project = projectWithArchives(2);
    project.zip = [](Zip& zip)
    {
        entryOf(zip, "tracker/0.trz").content[5] ^= 1;
    };
    const auto whole = project.device();
    EXPECT_TRUE(motrack::detail::readNativeSources(*whole).mustProtect);
    const auto right = projectWithArchives(2).device();
    std::ignore = motrack::detail::readNativeSources(*right);
    ASSERT_GT(whole->reads, right->reads); // The others look for a change.
    for (int failing = right->reads + 1; failing <= whole->reads; ++failing)
    {
        SCOPED_TRACE(failing);
        const auto device = project.device();
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        const auto opened = motrack::detail::readNativeSources(*device);
        expectProblem(opened.sources.at(0), Kind::Refused, "damaged");
        EXPECT_TRUE(opened.mustProtect);
    }
}

TEST(NativeSources, TheTimeOfTheFileShowsAChange)
{
    auto project = projectWithArchives(1);
    project.zip = [](Zip& zip)
    {
        entryOf(zip, "tracker/0.trz").content[5] ^= 1;
    };
    const QTemporaryDir folder;
    const auto path = folder.filePath("project.motrack");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(project.device()->readAll()) > 0);
    }
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
    const auto read = [&](bool touch)
    {
        const SourceReading reading{
            .freeSpace =
                [&]
            {
                EXPECT_TRUE(!touch || file.setFileTime(QDateTime::fromSecsSinceEpoch(1'700'000'000), QFileDevice::FileModificationTime));
                return std::nullopt;
            },
            .copied = {},
            .extracted = {}};
        return motrack::detail::readNativeSources(file, reading);
    };
    EXPECT_TRUE(read(false).mustProtect);
    EXPECT_THROW(std::ignore = read(true), motrack::ContainerReadError);
}

TEST(NativeSources, AChangeThatRefusesTheFileIsNotDamage)
{
    const auto project = projectWithArchives(1);
    const auto whole = project.device();
    // Each piece of the file is wrong for one read only.
    int changed = 0;
    std::ignore = motrack::detail::readNativeSources(*whole);
    for (int at = 1; at <= whole->reads; ++at)
    {
        SCOPED_TRACE(at);
        const auto device = project.device();
        const auto right = device->pieces;
        device->onRead = [&, raw = device.get()](int read)
        {
            raw->pieces = right;
            if (read == at)
            {
                for (auto& [position, bytes] : raw->pieces)
                {
                    bytes.fill('\x01');
                }
            }
            return true;
        };
        try
        {
            // Nothing can tell that the content of the archive was right before. It is the last read.
            const auto opened = motrack::detail::readNativeSources(*device);
            EXPECT_EQ(at, whole->reads);
            expectProblem(opened.sources.at(0), Kind::Refused, "damaged");
        }
        catch (const motrack::ContainerReadError& error)
        {
            EXPECT_STREQ(error.what(), CHANGED);
            ++changed;
        }
    }
    EXPECT_EQ(changed, whole->reads - 1);
}

TEST(NativeSources, TemporaryFilesThatCannotBeReadAreNotDamage)
{
    const auto trz = multitab();
    const auto archive = motrack::TrackerArchive::open(fixture("../corpus/fixtures/linked-images/multitab-images.trz"));
    const auto shorten = [](const QString& path)
    {
        ASSERT_TRUE(QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        ASSERT_TRUE(QFile::resize(path, 10));
    };
    for (const bool grouped : {false, true})
    {
        Project project;
        if (grouped)
        {
            project.addGroup(
                trz, {{"experiment.trk", memberBody(archive, "experiment.trk")}, {"second.trk", memberBody(archive, "second.trk")}});
        }
        else
        {
            project.add(memberBody(archive, "second.trk"), {}, trz);
        }
        project.add(linkedBody());
        const SourceReading copied{
            .freeSpace = {}, .copied = [&](const motrack::TrackerArchiveCopy& copy) { shorten(copy.path()); }, .extracted = {}};
        const SourceReading extracted{.freeSpace = {},
                                      .copied = {},
                                      .extracted = [&](const motrack::TrackerArchive& open) { shorten(open.projectPath("second.trk")); }};
        for (const auto* reading : {&copied, &extracted})
        {
            const auto opened = project.read(*reading);
            expectProblem(opened.sources.at(0), Kind::Unreadable, "temporary files could not be read");
            expectOpen(opened.sources.at(1));
            EXPECT_FALSE(opened.mustProtect);
        }
    }
}

TEST(NativeSources, WithoutATemporaryFolderOnlyArchivesAreStopped)
{
    const auto project = projectWithArchives(2);
    const auto device = project.device();
    const TemporaryFolder temporary;
    TemporaryFolder::use(temporary.absent());
    const auto opened = motrack::detail::readNativeSources(*device);
    expectProblem(opened.sources.at(0), Kind::Unreadable, "temporary folder");
    expectProblem(opened.sources.at(1), Kind::Unreadable, "temporary folder");
    expectOpen(opened.sources.at(2));
    EXPECT_FALSE(opened.mustProtect);
}

int writesUntilFault = 0;

TEST(NativeSources, AFullTemporaryDriveIsNotDamage)
{
    const TemporaryFolder temporary;
    const auto project = projectWithArchives(1);
    const auto restore = qScopeGuard([] { motrack::detail::setTemporaryFileFault(nullptr); });
    motrack::detail::setTemporaryFileFault([] { return --writesUntilFault == 0; });
    // The copy is written and ended. Then each of its two members is.
    for (int failing = 1; failing <= 6; ++failing)
    {
        SCOPED_TRACE(failing);
        writesUntilFault = failing;
        const auto opened = project.read();
        expectProblem(opened.sources.at(0), Kind::Unreadable, "could not be written to the temporary folder");
        expectOpen(opened.sources.at(1));
        EXPECT_FALSE(opened.mustProtect);
        EXPECT_EQ(temporary.count(), 0);
    }
    writesUntilFault = 7;
    const auto opened = project.read();
    expectOpen(opened.sources.at(0));
    EXPECT_EQ(writesUntilFault, 1);
}

TEST(NativeSources, ANameThatIsTooLongForThisComputerIsNotDamage)
{
    // Each letter needs three bytes of UTF-8 and one unit of UTF-16, so only some systems can have the first name.
    const auto letters = QString(100, QChar(0x20ac)) + ".bin";
    const auto longest = QString(300, 'a') + ".bin";
    const auto with = [](const QString& name)
    {
        const auto bytes = name.toUtf8();
        return storedArchiveBytes({{.name = "a.trk", .bytes = "<a/>"}, {.name = bytes.constData(), .bytes = "x"}});
    };
    Project project;
    project.add(archivedBody(), {}, with(letters));
    project.add(archivedBody(), {}, with(longest));
    project.add(archivedBody(), {}, with("folder/" + longest + "/b.bin"));
    const auto opened = project.read();
    const std::string_view reason = "name in this Tracker archive is too long for this computer";
    if (opened.sources.at(0).problem)
    {
        expectProblem(opened.sources.at(0), Kind::Unreadable, reason);
    }
    expectProblem(opened.sources.at(1), Kind::Unreadable, reason);
    expectProblem(opened.sources.at(2), Kind::Unreadable, reason);
    EXPECT_FALSE(opened.mustProtect);

    const QTemporaryDir folder;
    const auto path = folder.filePath("long.trz");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(with(longest)) > 0);
    }
    EXPECT_NE(refusalOf([&] { std::ignore = motrack::TrackerArchive::open(path); }).find(reason), std::string::npos);
}

TEST(NativeSources, MediaThatCouldNotBeReadDoesNotProtectTheFile)
{
    Project project;
    project.add(bodyWithMedia({"a.png"}), std::vector{project.addMedia("picture")});
    const auto whole = project.device();
    std::ignore = motrack::detail::readNativeSources(*whole);
    int unreadable = 0;
    int thrown = 0;
    for (int failing = 1; failing <= whole->reads; ++failing)
    {
        const auto device = project.device();
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        try
        {
            const auto opened = motrack::detail::readNativeSources(*device);
            EXPECT_EQ(opened.media.at(0).damage, MediaDamage::Unreadable);
            expectOpen(opened.sources.at(0));
            EXPECT_FALSE(opened.mustProtect);
            ++unreadable;
        }
        catch (const motrack::ContainerReadError&)
        {
            ++thrown; // It was not the media that could not be read.
        }
    }
    EXPECT_EQ(unreadable + thrown, whole->reads);
    EXPECT_GE(unreadable, 2); // Its header and its descriptor.
}

TEST(NativeSources, ChecksTheFreeSpaceBeforeEachStep)
{
    const TemporaryFolder temporary;
    const auto project = projectWithArchives(2);
    const auto stored = project.archives[0].size() + project.archives[1].size();
    const auto extracted = 2 * EXPERIMENT_BYTES;
    struct Case
    {
        std::vector<std::optional<qint64>> free;
        bool opens;
        int copies;
    };
    const std::vector<Case> cases{{.free = {stored, extracted}, .opens = true, .copies = 2},
                                  {.free = {std::nullopt, std::nullopt}, .opens = true, .copies = 2},
                                  {.free = {stored - 1}, .opens = false, .copies = 0},
                                  {.free = {stored, extracted - 1}, .opens = false, .copies = 2}};
    for (const auto& [free, opens, copies] : cases)
    {
        std::size_t asked = 0;
        int copied = 0;
        int extractions = 0;
        const SourceReading reading{.freeSpace = [&] { return free.at(asked++); },
                                    .copied = [&](const auto&) { ++copied; },
                                    .extracted = [&](const auto&) { ++extractions; }};
        const auto opened = project.read(reading);
        EXPECT_EQ(asked, free.size());
        EXPECT_EQ(copied, copies);
        EXPECT_EQ(extractions, opens ? 2 : 0);
        for (const auto index : {0U, 1U})
        {
            if (opens)
            {
                expectOpen(opened.sources.at(index));
            }
            else
            {
                expectProblem(opened.sources.at(index), Kind::Unreadable, "not enough free space");
            }
        }
        expectOpen(opened.sources.at(2));
        EXPECT_FALSE(opened.mustProtect);
    }
    EXPECT_EQ(temporary.count(), 0);
    // Without archives, nothing needs temporary space.
    Project linked;
    linked.add(linkedBody());
    expectOpen(linked.read({.freeSpace = [] { return 0; }, .copied = {}, .extracted = {}}).sources.at(0));
}

TEST(NativeSources, LimitsWhatTheArchivesExtract)
{
    const TemporaryFolder temporary;
    const auto project = projectWithArchives(3);
    int extractions = 0;
    const auto limited = [&](qint64 all, qint64 each)
    {
        extractions = 0;
        return SourceReading{.extractedBytes = all,
                             .archiveExtractedBytes = each,
                             .freeSpace = {},
                             .copied = {},
                             .extracted = [&](const auto&) { ++extractions; }};
    };
    const auto opened = project.read(limited(3 * EXPERIMENT_BYTES, EXPERIMENT_BYTES));
    EXPECT_TRUE(std::ranges::none_of(opened.sources, [](const auto& source) { return source.problem.has_value(); }));
    EXPECT_EQ(extractions, 3);
    // All together refuse the file, before anything is extracted.
    EXPECT_NE(refusalOf(project, limited((3 * EXPERIMENT_BYTES) - 1, EXPERIMENT_BYTES)).find("too large together"), std::string::npos);
    EXPECT_EQ(extractions, 0);
    // The same if only the extraction finds it. The pinned libarchive never extracts more than an archive announces.
    const SourceReading found{.freeSpace = {},
                              .copied = {},
                              .extracted = [](const auto&) { throw motrack::ExtractedTotalError(motrack::ExtractedTotal::Bytes); }};
    EXPECT_NE(refusalOf(project, found).find("too large together"), std::string::npos);
    // One that is too large stops only its source, and does not count for the others.
    auto mixed = projectWithArchives(2);
    mixed.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES + 1));
    const auto partly = mixed.read(limited(2 * EXPERIMENT_BYTES, EXPERIMENT_BYTES));
    expectOpen(partly.sources.at(0));
    expectOpen(partly.sources.at(1));
    expectProblem(partly.sources.at(3), Kind::Refused, "too large when it is extracted");
    EXPECT_EQ(extractions, 2);
    EXPECT_EQ(motrack::MAX_SOURCES_EXTRACTED_BYTES, qint64{2} * 1024 * 1024 * 1024);
}

TEST(NativeSources, CountsWhatTheArchivesReallyExtract)
{
    const TemporaryFolder temporary;
    const auto copyOf = [](const QByteArray& archive)
    {
        auto next = [archive, done = false]() mutable
        {
            return std::exchange(done, true) ? QByteArray() : archive;
        };
        return std::make_shared<const motrack::TrackerArchiveCopy>(next, archive.size());
    };
    {
        const auto copy = copyOf(archiveWith(EXPERIMENT_BYTES));
        const auto announced = copy->announced(10);
        EXPECT_EQ(announced.bytes, EXPERIMENT_BYTES);
        EXPECT_EQ(announced.paths, 2);
        motrack::ExtractionRoom room{.bytes = EXPERIMENT_BYTES + 5, .paths = 3};
        std::ignore = motrack::TrackerArchive::open(copy, room);
        EXPECT_EQ(room.bytes, 5);
        EXPECT_EQ(room.paths, 1);
        room = {.bytes = EXPERIMENT_BYTES, .paths = 2};
        std::ignore = motrack::TrackerArchive::open(copy, room);
        EXPECT_EQ(room.bytes, 0);
        EXPECT_EQ(room.paths, 0);
        room = {.bytes = EXPERIMENT_BYTES - 1, .paths = 2};
        EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(copy, room), motrack::ExtractedTotalError);
        room = {.bytes = EXPERIMENT_BYTES, .paths = 1};
        EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(copy, room), motrack::ExtractedTotalError);
    }
    EXPECT_EQ(temporary.count(), 0);

    // An archive whose headers announce less than it has is damaged. It never extracts more than it announced.
    constexpr qint64 LARGE = 600'000;
    auto archive = archiveWith(LARGE, "zip:compression=deflate");
    QByteArray real;
    QByteArray announced;
    put(real, static_cast<quint32>(LARGE - 4));
    put(announced, quint32{10});
    ASSERT_GE(archive.count(real), 2); // The directory, and the local header or the descriptor.
    archive.replace(real, announced);
    EXPECT_EQ(copyOf(archive)->announced(10).bytes, 14);
    const auto deep = copyOf(storedArchiveBytes({{.name = "a/b/c/d/e.trk", .bytes = "<a/>"}}));
    EXPECT_EQ(deep->announced(5).paths, 5);
    EXPECT_EQ(deep->announced(2).paths, 3); // Enough to know that it is too many.
    Project project;
    project.add(archivedBody(), {}, archive);
    project.add(linkedBody());
    const auto opened = project.read();
    expectProblem(opened.sources.at(0), Kind::Refused, "Invalid or unsupported Tracker archive");
    expectOpen(opened.sources.at(1));
}

TEST(NativeSources, AnArchiveThatIsRefusedBeforeItsExtractionCountsNothing)
{
    const QByteArray large(EXPERIMENT_BYTES, 'x');
    const std::vector<QByteArray> refused{
        archiveOf({{.name = "a.trk", .bytes = large}, {.name = "A.trk", .bytes = "x"}}),
        archiveOf({{.name = "a.trk", .bytes = large}, {.name = "a.trk/b.trk", .bytes = "x"}}),
        archiveOf({{.name = "a.trk", .bytes = large}, {.name = "link", .bytes = {}, .symlink = true}}),
        archiveOf({{.name = "a.bin", .bytes = large}}),
        storedArchiveBytes({{.name = "a.trk", .bytes = large}, {.name = "C:/b.trk", .bytes = "x"}}),
    };
    for (const auto& archive : refused)
    {
        Project project;
        project.add(archivedBody(), {}, archive);
        project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
        const auto opened =
            project.read({.extractedBytes = EXPERIMENT_BYTES, .extractedPaths = 2, .freeSpace = {}, .copied = {}, .extracted = {}});
        ASSERT_TRUE(opened.sources.at(0).problem);
        EXPECT_EQ(opened.sources.at(0).problem.value_or(SourceProblem{}).kind, Kind::Refused);
        expectOpen(opened.sources.at(1));
    }
    // This one is only refused by its data, so it counts.
    auto damaged = archiveWith(EXPERIMENT_BYTES);
    damaged[damaged.indexOf("xxxx")] = 'y';
    Project project;
    project.add(archivedBody(), {}, damaged);
    project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
    const auto opened = project.read({.extractedBytes = 2 * EXPERIMENT_BYTES, .freeSpace = {}, .copied = {}, .extracted = {}});
    expectProblem(opened.sources.at(0), Kind::Refused, "Invalid or unsupported Tracker archive");
    expectOpen(opened.sources.at(1));
    EXPECT_NE(refusalOf(project, {.extractedBytes = (2 * EXPERIMENT_BYTES) - 1, .freeSpace = {}, .copied = {}, .extracted = {}})
                  .find("too large together"),
              std::string::npos);
}

TEST(NativeSources, LimitsTheFilesAndFoldersOfAllArchives)
{
    const TemporaryFolder temporary;
    // a.trk, b, b/c, b/c/d.bin, b/e.bin, and b/f, which is in the archive itself.
    const auto archive = storedArchiveBytes({{.name = "a.trk", .bytes = "<a/>"},
                                             {.name = "b/c/d.bin", .bytes = "d"},
                                             {.name = "b/e.bin", .bytes = "e"},
                                             {.name = "b/f.bin/g", .bytes = "g"}});
    constexpr qint64 EACH = 7;
    Project project;
    project.add(archivedBody(), {}, archive);
    project.add(archivedBody(), {}, archive);
    int extractions = 0;
    const auto limited = [&](qint64 paths)
    {
        extractions = 0;
        return SourceReading{.extractedPaths = paths, .freeSpace = {}, .copied = {}, .extracted = [&](const auto&) { ++extractions; }};
    };
    const auto opened = project.read(limited(2 * EACH));
    expectOpen(opened.sources.at(0));
    expectOpen(opened.sources.at(1));
    for (const qint64 paths : {(2 * EACH) - 1, EACH - 1, qint64{0}})
    {
        EXPECT_NE(refusalOf(project, limited(paths)).find("too many files and folders together"), std::string::npos);
        EXPECT_EQ(extractions, 0);
    }
    EXPECT_EQ(motrack::MAX_SOURCES_EXTRACTED_PATHS, 65'536);

    // The real limit, with few members that imply many folders. Version 7 has no such limit, and nothing is extracted.
    std::vector<QByteArray> names;
    names.reserve(300);
    for (int i = 0; i < 300; ++i)
    {
        names.push_back(QByteArray::number(i) + QByteArray("/a").repeated(240));
    }
    std::vector<ArchiveEntry> members{{.name = "a.trk", .bytes = "<a/>"}};
    members.reserve(names.size() + 1);
    for (const auto& name : names)
    {
        members.push_back({.name = name.constData(), .bytes = {}});
    }
    Project deep;
    deep.add(archivedBody(), {}, storedArchiveBytes(members));
    EXPECT_NE(refusalOf(deep).find("too many files and folders together"), std::string::npos);

    // A file with the name of a folder is still found after the limit. So only its source stops, and it counts nothing.
    members.push_back({.name = "299", .bytes = "file"});
    Project colliding;
    colliding.add(archivedBody(), {}, storedArchiveBytes(members));
    colliding.add(archivedBody(), {}, archive);
    const auto rest = colliding.read();
    expectProblem(rest.sources.at(0), Kind::Refused, "Invalid or unsupported Tracker archive");
    expectOpen(rest.sources.at(1));
}

TEST(NativeSources, ACopyHasExactlyItsSize)
{
    for (const qint64 size : {9, 11, 0, -1})
    {
        auto next = [done = false]() mutable
        {
            return std::exchange(done, true) ? QByteArray() : QByteArray(10, 'x');
        };
        EXPECT_THROW(motrack::TrackerArchiveCopy(next, size), motrack::ProjectError) << size;
    }
}

TEST(NativeSources, ARefusedFileHasNoSources)
{
    auto project = projectWithArchives(1);
    project.json = [](QJsonObject& envelope)
    {
        envelope.insert("later", 1);
    };
    EXPECT_NE(refusalOf(project).find("later"), std::string::npos);
    const QTemporaryDir folder;
    EXPECT_THROW(std::ignore = motrack::readNativeSources(folder.filePath("absent.motrack")), motrack::ContainerReadError);
    EXPECT_THROW(std::ignore = motrack::readNativeSources(folder.path()), motrack::ContainerReadError);
}

TEST(NativeSources, MessagesHaveOnlyAShortNameWithoutControlCharacters)
{
    Project project;
    project.add(with(bodyWithMedia({"videos/" + QString("a\nb") + QString(200, 'c')}), "later", 1));
    const auto opened = project.read();
    EXPECT_EQ(opened.sources.at(0).experiments.at(0).name, "a b" + QString(77, 'c'));
    EXPECT_EQ(reasonOf(opened.sources.at(0)).find('\n'), std::string::npos);
}

TEST(NativeSources, StopsWhenCancelled)
{
    const TemporaryFolder temporary;
    const auto project = projectWithArchives(2);
    std::atomic_bool cancelled = false;
    const auto expectCancelled = [&](SparseDevice& device, const SourceReading& reading)
    {
        EXPECT_NE(refusalOf([&] { std::ignore = motrack::detail::readNativeSources(device, reading, &cancelled); }), "opened");
        EXPECT_TRUE(cancelled);
        EXPECT_EQ(temporary.count(), 0);
        cancelled = false;
    };
    const auto whole = project.device();
    std::ignore = motrack::detail::readNativeSources(*whole);
    for (int at = 1; at <= whole->reads; ++at)
    {
        SCOPED_TRACE(at);
        const auto device = project.device();
        device->onRead = [&cancelled, at](int read)
        {
            cancelled = cancelled || read == at;
            return true;
        };
        expectCancelled(*device, {});
    }
    const auto cancel = [&](const auto&)
    {
        cancelled = true;
    };
    expectCancelled(*project.device(), {.freeSpace = {}, .copied = cancel, .extracted = {}});
    int extracted = 0;
    expectCancelled(*project.device(),
                    {.freeSpace = {},
                     .copied = {},
                     .extracted = [&](const auto&)
                     {
                         cancelled = true;
                         ++extracted;
                     }});
    EXPECT_EQ(extracted, 1);
    cancelled = true;
    EXPECT_THROW(std::ignore = motrack::readNativeSources("absent", &cancelled), motrack::ProjectError);
    EXPECT_EQ(refusalOf([&] { std::ignore = motrack::readNativeSources("absent", &cancelled); }), "Opening the project was canceled.");
}

/// Writes the file of a project, and reads it as a window does.
NativeSources openAt(const QString& path, const Project& project)
{
    {
        QFile file(path);
        const auto bytes = project.device()->readAll();
        EXPECT_TRUE(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
    }
    return motrack::readNativeSources(path);
}

TEST(NativeSources, ADamagedFileIsProtectedWithEachOfItsDocuments)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("lab.motrack");
    const auto trz = multitab();
    const auto archivePath = folder.filePath("source.trz");
    {
        QFile file(archivePath);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write(trz) == trz.size());
    }
    const auto archive = motrack::TrackerArchive::open(archivePath);
    ASSERT_GE(archive.projects().size(), 2);
    const auto first = archive.projects().at(0);
    const auto second = archive.projects().at(1);
    Project project;
    project.add(linkedBody());
    project.addGroup(trz, {{first, memberBody(archive, first)}, {second, memberBody(archive, second)}});
    project.add(archivedBody(), {}, archiveWith(EXPERIMENT_BYTES));
    {
        auto opened = openAt(path, project);
        EXPECT_FALSE(motrack::protectNativeSources(path, opened));
        EXPECT_FALSE(documentOf(opened.sources.at(0)).protectedOriginal);
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different);
    }
    // The last archive has other bytes than its record. The digest is of these bytes.
    project.zip = [](Zip& zip)
    {
        entryOf(zip, "tracker/1.trz").content[5] ^= 1;
    };
    auto opened = openAt(path, project);
    EXPECT_TRUE(opened.mustProtect);
    expectProblem(opened.sources.at(2), Kind::Refused, "damaged");
    auto damaged = project.archives[1];
    damaged[5] = static_cast<char>(damaged[5] ^ 1);
    EXPECT_EQ(opened.contents.archiveDigests, (std::vector{sha256(trz), sha256(damaged)}));
    const auto now = motrack::readNativeContents(path);
    ASSERT_TRUE(now);
    EXPECT_EQ(opened.contents, *now);

    auto original = motrack::protectNativeSources(path, opened);
    ASSERT_TRUE(original);
    EXPECT_EQ(documentOf(opened.sources.at(0)).protectedOriginal, original);
    for (const auto& member : std::get<ArchiveGroup>(opened.sources.at(1).content).members)
    {
        EXPECT_EQ(member.document.protectedOriginal, original);
    }
    EXPECT_THROW(motrack::requireUnprotectedDestination(path), motrack::ProtectedDestinationError);
    original.reset();
    EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Protected); // A document keeps it.
    opened = {};
    EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different);
}

TEST(NativeSources, DamagedMediaThatIsFoundLaterProtectsTheFile)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("lab.motrack");
    const auto bytes = mediaBytes(motrack::MEDIA_BLOCK_BYTES + 100);
    Project project;
    project.add(bodyWithMedia({"a.png"}), std::vector{project.addMedia(bytes)});
    project.zip = [](Zip& zip)
    {
        auto& content = entryOf(zip, "media/0").content;
        content[content.size() - 1] ^= 1;
    };
    auto opened = openAt(path, project);
    EXPECT_FALSE(opened.mustProtect); // Nobody has read the media.
    EXPECT_FALSE(motrack::protectNativeSources(path, opened));
    const auto stored =
        motrack::openStoredMedia(path, opened.saveId, std::vector<motrack::ExpectedMedia>{{.record = opened.media.at(0), .name = "a.png"}});
    EXPECT_EQ(stored.state, motrack::StoredMediaState::SameVersion);
    EXPECT_FALSE(stored.newContents);
    EXPECT_EQ(stored.media.at(0)->readAll().size(), 0);
    ASSERT_EQ(stored.media.at(0)->failure(), motrack::MediaFailure::Damaged);
    // While the media is still open.
    const auto original = motrack::protectNativeFile(path, opened.contents);
    EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Protected);
}

TEST(NativeSources, AnArchiveThatWasNotReadHasNoDigest)
{
    auto project = projectWithArchives(1);
    const auto opened = project.read({.freeSpace = [] { return 0; }, .copied = {}, .extracted = {}});
    expectProblem(opened.sources.at(0), Kind::Unreadable, "free space");
    EXPECT_EQ(opened.contents.archiveDigests, std::vector<QByteArray>(1));
    const auto now = motrack::readNativeContents(*project.device());
    EXPECT_NE(opened.contents, now);
    EXPECT_EQ(motrack::matchNativeContents(opened.contents, now), motrack::NativeMatch::Unknown);
    EXPECT_EQ(motrack::matchNativeContents(now, opened.contents), motrack::NativeMatch::Different);
}

} // namespace
