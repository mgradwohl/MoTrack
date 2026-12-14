#include "native_file_writer.hpp"

#include "archive_group_codec.hpp"
#include "archive_members.hpp"
#include "container_writer.hpp"
#include "local_media_path.hpp"
#include "model/commands.hpp"
#include "native_document.hpp"
#include "tracker_archive.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QSet>
#include <QTextBoundaryFinder>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <limits>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

using Failure = NativeWriteFailure;

constexpr qint64 ARCHIVE_READ_BYTES = qint64{1024} * 1024;
/// So many local files stay open from the check until they are copied. On Windows, nobody can write to them meanwhile.
/// A longer image sequence would need too many handles, so its files are opened again and compared.
constexpr std::size_t MAX_OPEN_LOCAL_FILES = 64;

bool isCancelled(const std::atomic_bool* cancelled)
{
    return cancelled != nullptr && cancelled->load();
}

[[noreturn]] void refuse(const std::string& reason)
{
    throw NativeWriteError(Failure::Refused, "This project cannot be saved: " + reason);
}

void require(bool valid, const char* reason)
{
    if (!valid)
    {
        refuse(reason);
    }
}

/// Runs a part of the work. An error that does not say what it is gets `failure`.
template <typename Work> auto guarded(Failure failure, const std::atomic_bool* cancelled, Work&& work)
{
    try
    {
        return std::forward<Work>(work)();
    }
    catch (const NativeWriteError&)
    {
        throw;
    }
    catch (const detail::ContainerWriteError& error)
    {
        throw NativeWriteError(error.full() ? Failure::NoSpace : Failure::WriteFailed, error.what(), {}, error.cause());
    }
    catch (const ContainerReadError& error)
    {
        throw NativeWriteError(failure, error.what());
    }
    catch (const ProjectError& error)
    {
        // The code below has no own error for a cancellation.
        throw NativeWriteError(isCancelled(cancelled) ? Failure::Cancelled : failure, error.what());
    }
}

// ---- The names of stored media

constexpr qsizetype LONGEST_NAME_BYTES = 255;
constexpr qsizetype LONGEST_EXTENSION_BYTES = 32;
constexpr qsizetype KEPT_END_BYTES = 60; ///< Often a picture's number is at the end of a long name.
constexpr QChar ELLIPSIS(0x2026);

qsizetype byteCount(QStringView text)
{
    return text.toUtf8().size();
}

bool fits(const QString& name)
{
    return name.isValidUtf16() && isStoredMediaName(name.toStdString());
}

/// The places where `text` can be cut, without 0: after each grapheme, or after each character if one grapheme alone is
/// longer than `most` bytes.
std::vector<qsizetype> cuts(const QString& text, qsizetype most)
{
    std::vector<qsizetype> result;
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, text);
    qsizetype start = 0;
    for (auto end = finder.toNextBoundary(); end >= 0; end = finder.toNextBoundary())
    {
        if (byteCount(QStringView(text).sliced(start, end - start)) > most)
        {
            for (auto at = start + 1; at < end; ++at)
            {
                if (!text.at(at).isLowSurrogate())
                {
                    result.push_back(at);
                }
            }
        }
        result.push_back(end);
        start = end;
    }
    return result;
}

/// At most `most` bytes, without its middle if it is longer.
QString shortened(const QString& text, qsizetype most)
{
    if (byteCount(text) <= most)
    {
        return text;
    }
    const auto places = cuts(text, KEPT_END_BYTES);
    const auto all = byteCount(text);
    const auto room = [&](qsizetype end)
    {
        return most - end - byteCount(QStringView(&ELLIPSIS, 1));
    };
    // Each step counts only its own part, so that a name of any length takes linear time.
    qsizetype tail = 0;
    qsizetype endBytes = all;
    for (const auto at : places)
    {
        if (endBytes <= (std::min)(KEPT_END_BYTES, most / 4))
        {
            break;
        }
        endBytes -= byteCount(QStringView(text).sliced(tail, at - tail));
        tail = at;
    }
    const auto end = text.sliced(tail);
    qsizetype head = 0;
    qsizetype headBytes = 0;
    for (const auto at : places)
    {
        headBytes += byteCount(QStringView(text).sliced(head, at - head));
        if (headBytes > room(endBytes))
        {
            break;
        }
        head = at;
    }
    return text.first(head) + ELLIPSIS + end;
}

struct NameParts
{
    QString base;
    QString extension; ///< With its dot.

    /// A name that is only an extension gets a readable start before the addition.
    [[nodiscard]] QString with(const QString& addition) const
    {
        const auto start = base.isEmpty() && !addition.isEmpty() ? QStringLiteral("media") : base;
        return shortened(start, LONGEST_NAME_BYTES - byteCount(addition) - byteCount(extension)) + addition + extension;
    }
};

NameParts partsOf(const QString& name)
{
    const auto dot = name.lastIndexOf('.');
    const auto extension = dot >= 0 ? name.sliced(dot) : QString();
    if (extension.contains(' ') || byteCount(extension) > LONGEST_EXTENSION_BYTES)
    {
        return {.base = name, .extension = {}};
    }
    return {.base = name.first(name.size() - extension.size()), .extension = extension};
}

/// The name as `isStoredMediaName` accepts it.
QString fittingName(const QString& original)
{
    auto name = original.sliced(original.lastIndexOf('/') + 1);
    if (fits(name))
    {
        return name;
    }
    constexpr QStringView FORBIDDEN(u"\\:*?\"<>|");
    const auto isMark = [](char16_t code)
    {
        return code == 0x061c || code == 0x200e || code == 0x200f || (code >= 0x202a && code <= 0x202e) ||
               (code >= 0x2066 && code <= 0x2069);
    };
    QString result;
    result.reserve(name.size() + 1);
    for (qsizetype i = 0; i < name.size(); ++i)
    {
        const auto character = name.at(i);
        const auto code = character.unicode();
        if (character.isHighSurrogate() && i + 1 < name.size() && name.at(i + 1).isLowSurrogate())
        {
            result += character;
            result += name.at(++i);
        }
        else if (code < 0x20 || (code >= 0x7f && code <= 0x9f) || character.isSurrogate() || character == QChar::ReplacementCharacter ||
                 FORBIDDEN.contains(character))
        {
            result += '_';
        }
        // A U+FEFF at the start is invisible and can hide a device name.
        else if (!isMark(code) && (code != QChar::ByteOrderMark || !result.isEmpty()))
        {
            result += character;
        }
    }
    while (result.endsWith('.') || result.endsWith(' '))
    {
        result.chop(1);
    }
    if (result.isEmpty())
    {
        return QStringLiteral("media");
    }
    result = partsOf(result).with({});
    if (!fits(result))
    {
        result = partsOf('_' + result).with({}); // It was the name of a device.
    }
    return fits(result) ? result : QStringLiteral("media");
}

// ---- Local files

/// What the system says about an open file without reading it.
struct LocalLook
{
    qint64 size = 0;
    QDateTime modified;
    std::optional<LocalFileStamp> stamp; ///< Nothing on drives without file identities.

    LocalLook() = default;
    explicit LocalLook(QFileDevice& file) : size(file.size()), modified(detail::changeTime(file)), stamp(localFileStamp(file))
    {}
    bool operator==(const LocalLook&) const = default;
};

/// Whether both paths name one file, or could. Without file identities, the system can take any two existing files for
/// one, so only the paths count there. They are compared without case, because the drive can ignore it.
bool couldBeSameFile(const QString& first, const QString& second)
{
    const auto key = [](const QString& path)
    {
        return physicalLocalFilePath(path).normalized(QString::NormalizationForm_C).toCaseFolded();
    };
    const auto answer = equivalentLocalFiles(first, second);
    return answer ? *answer : key(first) == key(second);
}

/// One used entry of `NativeSave::media`.
struct Item
{
    int input = 0;
    QString name; ///< For messages.
    qint64 size = 0;
    const LocalMedia* local = nullptr;
    StoredMedia* stored = nullptr;
    LocalLook look;              ///< Of a local file, from before its check.
    std::unique_ptr<QFile> file; ///< A local file that is still open.
    MediaRecord record;          ///< Without digest if it is not known yet, or never.
    bool twin = false;           ///< The file system says that it is the same file as an earlier one.
    std::size_t source = 0;      ///< The item whose content is stored for this one. Maybe itself.

    [[nodiscard]] bool known() const
    {
        return !record.digest.isEmpty();
    }
};

struct PreparedExperiment
{
    QUuid id;
    QString member;
    WorkspaceDocument document; ///< As it must be in the file.
    MediaInside inside;         ///< With the final names, and first with the input's indexes.
};

struct PreparedSource
{
    std::optional<QUuid> groupId;
    std::shared_ptr<const TrackerArchive> archive;
    std::vector<PreparedExperiment> experiments;
};

class FileWriter
{
  public:
    FileWriter(QFileDevice& output,
               const NativeSave& save,
               const NativeWriteOptions& options,
               const detail::NativeWriting& writing,
               const std::atomic_bool* cancelled)
        : m_Output(output), m_Save(save), m_Options(options), m_Writing(writing), m_Cancelled(cancelled)
    {}

    /// Everything that can be refused is refused here, before anything is written.
    void prepare()
    {
        requireRunning();
        require(m_Output.isOpen() && m_Output.isReadable() && m_Output.isWritable() && !m_Output.isSequential() &&
                    !m_Output.isTextModeEnabled() && (m_Output.openMode() & QIODevice::Unbuffered) != 0 && m_Output.pos() == 0 &&
                    m_Output.size() == 0,
                "the new file is not empty, or is not open as it must be.");
        require(!m_Save.sources.empty(), "it has no experiments.");
        m_Destination = m_Save.destination.isEmpty() ? QString() : localProjectPath(m_Save.destination);
        require(!m_Destination.isEmpty(), "its folder does not exist.");
        for (const auto& source : m_Save.sources)
        {
            requireRunning();
            std::visit([this](const auto& value) { prepareSource(value); }, source);
        }
        prepareArchives();
        prepareMedia();
        findSameMedia();
        numberMedia();
        rehearse();
    }

    void write()
    {
        requireRunning();
        m_Began = true;
        detail::ContainerWriter container(m_Output);
        const auto add = [&](const QByteArray& name, const QByteArray& content)
        {
            container.begin(name, content.size());
            for (qsizetype at = 0; at < content.size(); at += ARCHIVE_READ_BYTES)
            {
                requireRunning();
                container.write(QByteArrayView(content).sliced(at, (std::min)(ARCHIVE_READ_BYTES, content.size() - at)));
            }
            container.end();
        };
        add("save", m_Envelope.saveId.toByteArray(QUuid::WithoutBraces));
        for (std::size_t i = 0; i < m_Archives.size(); ++i)
        {
            copyArchive(container, i);
        }
        for (std::size_t i = 0; i < m_Stored.size(); ++i)
        {
            auto& item = m_Items[m_Stored[i]];
            if (!item.record.missing)
            {
                container.begin("media/" + QByteArray::number(i), item.size);
                item.local != nullptr ? copyLocal(container, item) : copyStored(container, item);
                container.end();
            }
            m_Envelope.media[i] = item.record;
        }
        // These were only read for the comparison, or not at all, so nothing has looked at them since.
        for (auto& item : m_Items)
        {
            if (item.local != nullptr && &m_Items[item.source] != &item)
            {
                requireRunning();
                requireSame(item, *open(item));
            }
        }
        add("project.json", writeNativeEnvelope(m_Envelope, m_Cancelled));
        requireRunning();
        m_Size = container.finish();
        m_Entries = container.entries();
    }

    [[nodiscard]] NativeContents check()
    {
        if (m_Writing.written)
        {
            m_Writing.written();
        }
        const auto same = [](bool valid, const char* what)
        {
            if (!valid)
            {
                throw NativeWriteError(Failure::CheckFailed, std::string("The saved file is not right: ") + what);
            }
        };
        requireRunning();
        same(m_Output.size() == m_Size, "it has another size.");
        {
            const auto directory = readContainerDirectory(m_Output, m_Cancelled);
            std::vector<const ContainerEntry*> entries{&directory.save};
            const auto add = [&entries](const ContainerEntry& entry)
            {
                entries.push_back(&entry);
            };
            std::ranges::for_each(directory.archives, add);
            std::ranges::for_each(directory.media, add);
            add(directory.project);
            same(std::ranges::equal(
                     entries,
                     m_Entries,
                     [](const ContainerEntry* entry, const detail::WrittenEntry& written)
                     { return entry->name == written.name && entry->size == written.size && entry->dataPosition == written.position; }),
                 "its list of contents does not match what was written.");
        }
        auto reading = m_Writing.reading;
        reading.copied = [this](const TrackerArchiveCopy& copy)
        {
            if (m_Writing.reading.copied)
            {
                m_Writing.reading.copied(copy);
            }
            advance(m_Envelope.archives[m_ArchivesChecked++].size);
        };
        const auto opened = detail::readNativeSources(m_Output, reading, m_Cancelled);
        for (const auto& source : opened.sources)
        {
            if (source.problem)
            {
                throw NativeWriteError(Failure::CheckFailed, "The saved file could not be opened: " + source.problem->reason);
            }
        }
        same(opened.saveId == m_Envelope.saveId && opened.verified && !opened.mustProtect, "its checksum does not match.");
        same(opened.view == m_Envelope.view, "it shows other experiments.");
        same(opened.media == m_Envelope.media, "its media is different.");
        same(std::ranges::equal(opened.sources, m_Sources, sameSource), "its experiments are different.");
        if (m_Options.readMediaBack)
        {
            readMediaBack();
        }
        requireRunning();
        return opened.contents;
    }

    /// After an error: nobody may take the file for a project, also not one that failed only its check.
    void abandon()
    {
        if (m_Began)
        {
            std::ignore = m_Output.resize(0);
        }
    }

    [[nodiscard]] bool readsMediaBack() const noexcept
    {
        return m_Options.readMediaBack;
    }
    /// What `progress` threw, if it did.
    [[nodiscard]] const std::exception_ptr& thrown() const noexcept
    {
        return m_Thrown;
    }

    [[nodiscard]] std::vector<MediaRecord> takeMedia()
    {
        return std::move(m_Envelope.media);
    }
    [[nodiscard]] std::vector<std::optional<int>> takeRecordOf()
    {
        return std::move(m_RecordOf);
    }
    [[nodiscard]] std::vector<WrittenExperiment> takeExperiments()
    {
        std::vector<WrittenExperiment> result;
        for (auto& source : m_Sources)
        {
            for (auto& experiment : source.experiments)
            {
                result.push_back(
                    {.id = experiment.id,
                     .references = experiment.document.project.media().references,
                     .stored = experiment.inside,
                     .mediaLocations = experiment.inside ? QHash<QString, QString>() : std::move(experiment.document.mediaLocations)});
            }
        }
        return result;
    }

  private:
    void requireRunning() const
    {
        if (isCancelled(m_Cancelled))
        {
            throw NativeWriteError(Failure::Cancelled, "The save was canceled.");
        }
    }

    void advance(qint64 bytes)
    {
        m_Done += bytes;
        report();
    }
    void report()
    {
        if (m_Thrown)
        {
            std::rethrow_exception(m_Thrown);
        }
        if (m_Options.progress)
        {
            try
            {
                m_Options.progress(m_Done, m_Total);
            }
            catch (...)
            {
                // The readers in between can make another error of it, or go on with the next archive.
                m_Thrown = std::current_exception();
                throw;
            }
        }
    }

    [[noreturn]] static void fail(const Item& item, Failure failure, const std::string& reason, const QString& cause = {})
    {
        throw NativeWriteError(failure, '"' + item.name.toStdString() + "\" " + reason, item.input, cause);
    }

    // ---- Documents

    PreparedExperiment
    prepareExperiment(const QUuid& id, const QString& member, const WorkspaceDocument& document, const MediaInside& inside)
    {
        PreparedExperiment result{.id = id, .member = member, .document = document, .inside = {}};
        if (!inside)
        {
            return result;
        }
        require(inside->size() == document.project.media().references.size(), "only some media of an experiment would be in the project.");
        require(document.archiveReference.empty(), "the media of an experiment is in another archive.");
        for (const auto& reference : *inside)
        {
            require(reference.media >= 0 && std::cmp_less(reference.media, m_Save.media.size()),
                    "an experiment uses a media file that is not there.");
            if (!m_ItemOf.contains(reference.media))
            {
                m_ItemOf.insert(reference.media, m_Items.size());
                auto& item = m_Items.emplace_back();
                item.input = reference.media;
                item.name = fittingName(reference.name);
            }
        }
        result.inside = storedMediaNames(*inside);
        std::vector<std::string> names;
        names.reserve(result.inside->size());
        for (const auto& reference : *result.inside)
        {
            names.push_back(reference.name.toStdString());
        }
        result.document.project = model::resolveArchiveMedia(std::move(result.document.project), std::move(names));
        return result;
    }

    void prepareSource(const StandaloneToSave& source)
    {
        auto experiment = prepareExperiment(source.id, {}, source.document, source.inside);
        if (!experiment.inside)
        {
            refreshWorkspaceMediaLocations(experiment.document, source.mediaProjectPath);
            rebaseWorkspaceMedia(experiment.document, source.mediaProjectPath, m_Save.destination);
        }
        PreparedSource prepared{.groupId = {}, .archive = source.document.archivePayload, .experiments = {}};
        prepared.experiments.push_back(std::move(experiment));
        addSource(std::move(prepared));
    }

    void prepareSource(const GroupToSave& source)
    {
        const auto& group = source.group;
        validateArchiveGroupMembership(group);
        require(source.inside.empty() || source.inside.size() == group.members.size(), "the media of an archive group is not complete.");
        PreparedSource prepared{.groupId = group.id, .archive = group.archive, .experiments = {}};
        prepared.experiments.reserve(group.members.size());
        for (std::size_t i = 0; i < group.members.size(); ++i)
        {
            const auto& member = group.members[i];
            const auto name = QString::fromStdString(member.member);
            prepared.experiments.push_back(
                prepareExperiment(member.id, name, member.document, source.inside.empty() ? MediaInside() : source.inside[i]));
        }
        addSource(std::move(prepared));
    }

    /// Encodes the documents of a source, and checks that they would open as they are.
    void addSource(PreparedSource source)
    {
        EnvelopeSource encoded{.groupId = source.groupId, .archive = {}, .experiments = {}, .problem = {}};
        if (source.archive)
        {
            encoded.archive = static_cast<int>(m_Archives.size());
            m_Archives.push_back(source.archive);
        }
        std::optional<detail::ArchiveGroupDecoder> group;
        if (source.groupId)
        {
            group.emplace(*source.groupId, source.archive, source.experiments.size(), detail::ChecksumResult::Matches, m_Cancelled);
        }
        for (const auto& experiment : source.experiments)
        {
            requireRunning();
            // The reader takes the member's bytes from the archive, so the extracted ones must still be the same.
            if (source.archive && experiment.document.archiveMember)
            {
                const auto member = QString::fromStdString(*experiment.document.archiveMember);
                std::ignore = source.archive->projectPath(member); // It refuses a name that is not in the archive.
                if (!source.archive->memberMatchesSource(member, m_Cancelled))
                {
                    failArchive();
                }
            }
            auto body = detail::encodeNativeDocument(experiment.document);
            std::optional<WorkspaceDocument> alone;
            const WorkspaceDocument* reopened = nullptr;
            if (group)
            {
                reopened = group->add(experiment.id, experiment.member.toStdString(), body);
            }
            else
            {
                reopened = &alone.emplace(detail::decodeNativeDocument(body, source.archive, detail::ChecksumResult::Matches));
            }
            require(reopened != nullptr && detail::sameNativeDocument(*reopened, experiment.document),
                    "an experiment would not reopen with the same content.");
            if (source.archive && !experiment.inside)
            {
                // It refuses a reference to a member with an unsafe name. The reader asks the same.
                std::ignore = source.archive->resolvedMedia(experiment.document.project.media().references, {});
            }
            body.remove("format");
            body.remove("version");
            encoded.experiments.push_back({.id = experiment.id, .member = experiment.member, .body = body, .stored = {}});
        }
        if (group)
        {
            std::ignore = group->finish();
        }
        m_Envelope.sources.push_back(std::move(encoded));
        m_Sources.push_back(std::move(source));
    }

    static bool sameDocument(const WorkspaceDocument& opened, const WorkspaceDocument& expected)
    {
        if (static_cast<bool>(opened.archivePayload) != static_cast<bool>(expected.archivePayload) ||
            (expected.archivePayload && opened.archivePayload->sourceContents() != expected.archivePayload->sourceContents()))
        {
            return false;
        }
        // The opened one owns its own copy of the archive, with the same bytes.
        auto document = opened;
        document.archivePayload = expected.archivePayload;
        return detail::sameNativeDocument(document, expected);
    }

    static bool sameSource(const NativeSource& opened, const PreparedSource& expected)
    {
        if (opened.groupId != expected.groupId || opened.experiments.size() != expected.experiments.size())
        {
            return false;
        }
        const auto* const group = std::get_if<ArchiveGroup>(&opened.content);
        const auto* const alone = std::get_if<WorkspaceDocument>(&opened.content);
        if ((group != nullptr) != expected.groupId.has_value() || (alone != nullptr) == expected.groupId.has_value())
        {
            return false;
        }
        for (std::size_t i = 0; i < expected.experiments.size(); ++i)
        {
            const auto& experiment = expected.experiments[i];
            if (opened.experiments[i].id != experiment.id || opened.experiments[i].stored != experiment.inside ||
                (group != nullptr && (group->members[i].id != experiment.id ||
                                      group->members[i].member != archiveMemberKey(experiment.member).toStdString())) ||
                !sameDocument(group != nullptr ? group->members[i].document : *alone, experiment.document))
            {
                return false;
            }
        }
        return true;
    }

    // ---- Archives

    [[noreturn]] static void failArchive()
    {
        throw NativeWriteError(Failure::ArchiveUnreadable, "The temporary copy of a Tracker file could not be read, or changed.");
    }

    void prepareArchives()
    {
        const auto& reading = m_Writing.reading;
        qint64 extracted = 0;
        qint64 paths = 0;
        for (const auto& archive : m_Archives)
        {
            requireRunning();
            const auto contents = archive->sourceContents();
            if (contents.size <= 0)
            {
                failArchive();
            }
            // `project.json` has the rules for the sizes of the archives themselves.
            const auto needed =
                guarded(Failure::ArchiveUnreadable, m_Cancelled, [&] { return archive->announced(reading.extractedPaths, m_Cancelled); });
            require(needed.bytes <= (std::min)(reading.archiveExtractedBytes, MAX_TRACKER_EXTRACTED_BYTES),
                    "its Tracker files are too large when they are extracted.");
            extracted += needed.bytes;
            require(extracted <= reading.extractedBytes, "its Tracker files are too large together when they are extracted.");
            paths += needed.paths.value_or(0);
            require(paths <= reading.extractedPaths, "its Tracker files have too many files and folders together.");
            m_Envelope.archives.push_back({.size = contents.size, .sha256 = contents.sha256});
        }
    }

    void copyArchive(detail::ContainerWriter& container, std::size_t index)
    {
        const auto& record = m_Envelope.archives[index];
        QFile file(m_Archives[index]->sourcePath());
        if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
        {
            failArchive();
        }
        container.begin("tracker/" + QByteArray::number(index) + ".trz", record.size);
        QCryptographicHash digest(QCryptographicHash::Sha256);
        for (qint64 at = 0; at < record.size; at += ARCHIVE_READ_BYTES)
        {
            const auto size = (std::min)(ARCHIVE_READ_BYTES, record.size - at);
            const auto bytes =
                guarded(Failure::ArchiveUnreadable, m_Cancelled, [&] { return detail::readPart(file, at, size, m_Cancelled); });
            digest.addData(bytes);
            container.write(bytes);
            advance(size);
        }
        if (digest.result() != record.sha256)
        {
            failArchive();
        }
        container.end();
    }

    // ---- Media

    /// Opens a local file again, or takes the handle that is still open.
    std::unique_ptr<QFile> open(Item& item)
    {
        if (item.file)
        {
            return std::move(item.file);
        }
        std::unique_ptr<QFile> file;
        if (m_Writing.openLocal)
        {
            file = m_Writing.openLocal(item.local->path);
        }
        else if (auto opened = detail::openProjectFile(item.local->path))
        {
            file = std::move(*opened);
        }
        else if (opened.error() == StoredMediaState::InUse)
        {
            fail(item, Failure::MediaInUse, "is used by another program, so it cannot be copied safely.");
        }
        if (!file)
        {
            fail(item, Failure::MediaUnreadable, "could not be opened.");
        }
        return file;
    }

    static void requireSame(const Item& item, QFile& file)
    {
        if (LocalLook(file) != item.look)
        {
            fail(item, Failure::MediaChanged, "changed while the project was saved.");
        }
    }

    void prepareLocal(Item& item)
    {
        const auto& path = item.local->path;
        if (!m_Options.checkLocal)
        {
            fail(item, Failure::Refused, "cannot be copied, because nothing checks that it is still the same file.");
        }
        if (couldBeSameFile(path, m_Destination))
        {
            fail(item, Failure::Refused, "cannot be replaced by the project that it belongs to.");
        }
        auto file = open(item);
        item.look = LocalLook(*file);
        item.size = item.look.size;
        if (!item.look.modified.isValid())
        {
            fail(item, Failure::MediaUncertain, "has no time, so it could not be checked.");
        }
        auto answer = LocalMediaAnswer::Uncertain;
        try
        {
            answer = m_Options.checkLocal(item.input, path, *file);
        }
        catch (const ProjectError& error)
        {
            requireRunning();
            fail(item, Failure::MediaUncertain, std::string("could not be checked: ") + error.what());
        }
        requireRunning();
        switch (answer)
        {
        case LocalMediaAnswer::Same:
            break;
        case LocalMediaAnswer::Changed:
            fail(item, Failure::MediaChanged, "is not the file that was opened.");
        case LocalMediaAnswer::OtherIdentity:
            fail(item, Failure::MediaOtherIdentity, "could be another file than the one that was opened.");
        case LocalMediaAnswer::Uncertain:
            fail(item, Failure::MediaUncertain, "could not be checked.");
        }
        requireSame(item, *file);
        if (m_OpenFiles < MAX_OPEN_LOCAL_FILES)
        {
            ++m_OpenFiles;
            item.file = std::move(file);
        }
    }

    static void prepareStored(Item& item)
    {
        item.record = item.stored->record();
        item.size = item.record.size;
        if (!item.known())
        {
            failStored(item);
            fail(item, Failure::Refused, "has no valid record.");
        }
        item.record.damage = MediaDamage::None; // It could be opened, so its record and its entry are right.
    }

    /// Throws if the device has failed. If it failed before the save, this is asked only when its bytes are needed.
    static void failStored(const Item& item)
    {
        switch (item.stored->failure())
        {
        case MediaFailure::None:
            return;
        case MediaFailure::Unreadable:
        case MediaFailure::Paused: // The writer waits, so it never finds this.
        case MediaFailure::Missing:
            fail(item, Failure::MediaUnreadable, "could not be read from its project file.");
        case MediaFailure::Damaged:
            fail(item, Failure::MediaDamaged, "is damaged in its project file.");
        case MediaFailure::Changed:
            fail(item, Failure::MediaChanged, "could not be copied, because its project file changed.");
        }
    }

    void prepareMedia()
    {
        for (auto& item : m_Items)
        {
            requireRunning();
            const auto& media = m_Save.media[static_cast<std::size_t>(item.input)];
            if (const auto* const local = std::get_if<LocalMedia>(&media))
            {
                item.local = local;
                prepareLocal(item);
            }
            else if (const auto* const stored = std::get_if<MediaInProject>(&media))
            {
                item.stored = stored->media.get();
                if (item.stored == nullptr)
                {
                    fail(item, Failure::Refused, "is not open.");
                }
                prepareStored(item);
            }
            else
            {
                item.record = std::get<MediaLeftOut>(media).record;
                item.size = item.record.size;
                if (!item.record.missing || !item.record.blocks.isEmpty() || item.record.damage != MediaDamage::None ||
                    (item.known() && item.record.digest.size() != MEDIA_HASH_BYTES))
                {
                    fail(item, Failure::Refused, "was not left out before.");
                }
            }
            if (item.size < 1)
            {
                fail(item, Failure::Refused, "is empty.");
            }
            // Also so that no table of an absurd size is made below.
            if (!item.record.missing && mediaBlockCount(item.size) > MAX_WORKSPACE_JSON_BYTES / (2 * MEDIA_HASH_BYTES))
            {
                fail(item, Failure::Refused, "is too large for a project.");
            }
        }
    }

    void addToTotal(qint64 bytes)
    {
        require(bytes <= (std::numeric_limits<qint64>::max)() - m_Total, "its media is too large.");
        m_Total += bytes;
    }

    /// Finds the items with the same content. Only the content and the file system's identity count, never a name, a size
    /// or a time.
    void findSameMedia()
    {
        QHash<qint64, int> sizes; ///< How many different files there are of each size.
        QHash<QString, std::size_t> identities;
        for (std::size_t i = 0; i < m_Items.size(); ++i)
        {
            auto& item = m_Items[i];
            item.source = i;
            if (item.local != nullptr && item.look.stamp)
            {
                const auto first = identities.constFind(item.look.stamp->identity);
                // Both were open when they got the identity, but not at once. So everything else must be equal too.
                if (first != identities.cend() && m_Items[*first].look == item.look)
                {
                    item.twin = true;
                    item.source = *first;
                    item.file.reset();
                    continue;
                }
                identities.insert(item.look.stamp->identity, i);
            }
            if (!item.record.missing || item.known())
            {
                ++sizes[item.size];
            }
        }
        const auto mustCompare = [&sizes](const Item& item)
        {
            return item.local != nullptr && !item.twin && sizes.value(item.size) > 1;
        };
        const auto writtenBytes = [this](const Item& item)
        {
            addToTotal(item.size);
            if (m_Options.readMediaBack)
            {
                addToTotal(item.size);
            }
        };
        for (const auto& archive : m_Envelope.archives)
        {
            addToTotal(archive.size);
            addToTotal(archive.size);
        }
        for (const auto& item : m_Items)
        {
            if (mustCompare(item))
            {
                addToTotal(item.size);
            }
            if (!item.twin && !item.record.missing)
            {
                writtenBytes(item);
            }
        }
        report();
        for (auto& item : m_Items)
        {
            if (mustCompare(item))
            {
                const bool keep = item.file != nullptr;
                auto file = open(item);
                item.record = readLocal(item, *file, {});
                if (keep)
                {
                    item.file = std::move(file);
                }
            }
        }
        // A local file was just read completely, but stored media can turn out to be damaged. Media that is known to have
        // failed comes after that, and a record without any content last. So the order of the input decides only which of
        // two stored copies is read, if nobody knows yet that one of them is damaged.
        const auto rankOf = [](const Item& item)
        {
            if (item.local != nullptr)
            {
                return 0;
            }
            if (item.stored != nullptr)
            {
                return item.stored->failure() == MediaFailure::None ? 1 : 2;
            }
            return 3;
        };
        QHash<std::pair<qint64, QByteArray>, std::size_t> contents;
        for (const int rank : {0, 1, 2, 3})
        {
            for (std::size_t i = 0; i < m_Items.size(); ++i)
            {
                auto& item = m_Items[i];
                if (item.twin || !item.known() || rankOf(item) != rank)
                {
                    continue;
                }
                const std::pair key(item.size, item.record.digest);
                const auto first = contents.constFind(key);
                if (first == contents.cend())
                {
                    contents.insert(key, i);
                    continue;
                }
                item.source = *first;
                if (!item.record.missing)
                {
                    advance(m_Options.readMediaBack ? 2 * item.size : item.size); // It is not written.
                }
            }
        }
        for (auto& item : m_Items)
        {
            if (item.twin)
            {
                item.source = m_Items[item.source].source;
            }
        }
        for (std::size_t i = 0; i < m_Items.size(); ++i)
        {
            if (m_Items[i].stored != nullptr && m_Items[i].source == i)
            {
                failStored(m_Items[i]);
            }
        }
    }

    void numberMedia()
    {
        m_RecordOf.resize(m_Save.media.size());
        std::vector<std::optional<int>> numbers(m_Items.size());
        for (const auto& item : m_Items)
        {
            auto& number = numbers[item.source];
            if (!number)
            {
                number = static_cast<int>(m_Stored.size());
                m_Stored.push_back(item.source);
            }
            m_RecordOf[static_cast<std::size_t>(item.input)] = number;
        }
        for (std::size_t i = 0; i < m_Sources.size(); ++i)
        {
            for (std::size_t j = 0; j < m_Sources[i].experiments.size(); ++j)
            {
                auto& inside = m_Sources[i].experiments[j].inside;
                if (!inside)
                {
                    continue;
                }
                auto& stored = m_Envelope.sources[i].experiments[j].stored.emplace();
                stored.reserve(inside->size());
                for (auto& reference : *inside)
                {
                    reference.media = m_RecordOf[static_cast<std::size_t>(reference.media)].value_or(0);
                    stored.push_back(reference.media);
                }
            }
        }
    }

    /// Makes `project.json` with made-up digests of the right length. So the reader's own rules, the limits and the depth
    /// are checked before anything is written.
    void rehearse()
    {
        m_Envelope.saveId = m_Writing.saveId.value_or(QUuid::createUuid());
        m_Envelope.view = m_Save.view;
        qint64 digits = 0;
        for (const auto index : m_Stored)
        {
            requireRunning();
            auto record = m_Items[index].record;
            if (!record.missing)
            {
                digits += 2 * MEDIA_HASH_BYTES * mediaBlockCount(m_Items[index].size);
                require(digits <= MAX_WORKSPACE_JSON_BYTES, "it has too much media.");
            }
            if (!m_Items[index].known() && !record.missing)
            {
                // No other media has this size, so the made-up digest is the only one of its kind.
                record.size = m_Items[index].size;
                record.blocks = QByteArray(mediaBlockCount(record.size) * MEDIA_HASH_BYTES, '\0');
                record.digest = mediaDigest(record.size, record.blocks, m_Cancelled);
            }
            m_Envelope.media.push_back(std::move(record));
        }
        std::ignore = writeNativeEnvelope(m_Envelope, m_Cancelled);
    }

    /// Reads a whole local file once, block by block, and returns the record of exactly the bytes that `use` gets.
    MediaRecord readLocal(const Item& item, QFile& file, const std::function<void(QByteArrayView)>& use)
    {
        requireSame(item, file);
        MediaRecord record{.size = item.size, .digest = {}, .blocks = {}};
        record.blocks.reserve(mediaBlockCount(item.size) * MEDIA_HASH_BYTES);
        for (qint64 at = 0; at < item.size; at += MEDIA_BLOCK_BYTES)
        {
            requireRunning();
            const auto size = (std::min)(MEDIA_BLOCK_BYTES, item.size - at);
            QByteArray bytes;
            try
            {
                bytes = detail::readPart(file, at, size, m_Cancelled);
            }
            catch (const ContainerReadError&)
            {
                fail(item,
                     Failure::MediaUnreadable,
                     "could not be read.",
                     file.error() == QFileDevice::NoError ? QString() : file.errorString());
            }
            if (bytes.size() != size)
            {
                fail(item, Failure::MediaChanged, "changed while the project was saved.");
            }
            record.blocks += QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
            if (use)
            {
                use(bytes);
            }
            advance(size);
        }
        requireSame(item, file);
        record.digest = mediaDigest(record.size, record.blocks, m_Cancelled);
        return record;
    }

    void copyLocal(detail::ContainerWriter& container, Item& item)
    {
        const auto file = open(item);
        auto record = readLocal(item, *file, [&container](QByteArrayView bytes) { container.write(bytes); });
        // Otherwise the comparison with other media was of other bytes.
        if (item.known() && record != item.record)
        {
            fail(item, Failure::MediaChanged, "changed while the project was saved.");
        }
        item.record = std::move(record);
    }

    /// The record stays the same. `StoredMedia` checks each block before it gives any of its bytes.
    void copyStored(detail::ContainerWriter& container, const Item& item)
    {
        auto& media = *item.stored;
        QByteArray buffer(MEDIA_BLOCK_BYTES, Qt::Uninitialized);
        if (!media.seek(0))
        {
            fail(item, Failure::MediaUnreadable, "could not be read from its project file.");
        }
        for (qint64 at = 0; at < item.size;)
        {
            requireRunning();
            const auto count = media.read(buffer.data(), (std::min)(MEDIA_BLOCK_BYTES, item.size - at));
            failStored(item);
            if (count <= 0)
            {
                fail(item, Failure::MediaUnreadable, "could not be read from its project file.");
            }
            container.write(QByteArrayView(buffer).first(count));
            at += count;
            advance(count);
        }
    }

    void readMediaBack()
    {
        // `save` and the archives come first.
        auto entry = m_Entries.begin() + 1 + std::ssize(m_Archives);
        for (const auto& record : m_Envelope.media)
        {
            if (record.missing)
            {
                continue;
            }
            for (qint64 index = 0; index < mediaBlockCount(record.size); ++index)
            {
                const auto at = index * MEDIA_BLOCK_BYTES;
                const auto size = (std::min)(MEDIA_BLOCK_BYTES, record.size - at);
                if (!matchesMediaBlock(record, index, detail::readPart(m_Output, entry->position + at, size, m_Cancelled)))
                {
                    throw NativeWriteError(Failure::CheckFailed, "The saved file is not right: its media has other bytes.");
                }
                advance(size);
            }
            ++entry;
        }
    }

    QFileDevice& m_Output;
    const NativeSave& m_Save;
    const NativeWriteOptions& m_Options;
    const detail::NativeWriting& m_Writing;
    const std::atomic_bool* m_Cancelled;
    QString m_Destination; ///< The file that the save will replace.
    bool m_Began = false;
    qint64 m_Done = 0;
    qint64 m_Total = 0;
    std::exception_ptr m_Thrown;
    NativeEnvelope m_Envelope;
    std::vector<PreparedSource> m_Sources; ///< As `m_Envelope.sources`.
    std::vector<std::shared_ptr<const TrackerArchive>> m_Archives;
    std::size_t m_ArchivesChecked = 0;
    std::vector<Item> m_Items;
    QHash<int, std::size_t> m_ItemOf; ///< By the index in the input.
    std::size_t m_OpenFiles = 0;
    std::vector<std::size_t> m_Stored;          ///< For each record, the item that it is of.
    std::vector<std::optional<int>> m_RecordOf; ///< For each media entry of the input.
    qint64 m_Size = 0;
    std::vector<detail::WrittenEntry> m_Entries;
};

} // namespace

NativeWriteError::NativeWriteError(NativeWriteFailure failure, const std::string& message, std::optional<int> media, QString cause)
    : ProjectError(message), m_Failure(failure), m_Media(media), m_Cause(std::move(cause))
{}

std::vector<StoredReference> storedMediaNames(std::span<const StoredReference> references)
{
    std::vector<StoredReference> result(references.begin(), references.end());
    QHash<QString, int> media; ///< By the form that is the same for names that a system could take for equal.
    const auto take = [&media](const QString& name, int index)
    {
        const auto key = archive_members::memberKey(name);
        const auto found = media.constFind(key);
        if (found == media.cend())
        {
            media.insert(key, index);
            return true;
        }
        return *found == index;
    };
    // Names that can stay come first, so that a changed one never takes the name of another reference.
    std::vector<std::size_t> others;
    for (std::size_t i = 0; i < result.size(); ++i)
    {
        auto& [index, name] = result[i];
        auto fitting = fittingName(name);
        const bool stays = fitting == name && take(name, index);
        name = std::move(fitting);
        if (!stays)
        {
            others.push_back(i);
        }
    }
    // The next number to try for each name without its number. Long names that differ only in the part that is cut share
    // it. How much is cut depends on the count of digits, so each count has its own.
    QHash<QString, int> numbers;
    const auto numbered = [](const NameParts& parts, int number)
    {
        return parts.with(" (" + QString::number(number) + ')');
    };
    for (const auto i : others)
    {
        auto& [index, name] = result[i];
        if (take(name, index))
        {
            continue;
        }
        const auto parts = partsOf(name);
        bool found = false;
        for (int first = 1; !found; first *= 10)
        {
            auto& number = numbers[archive_members::memberKey(numbered(parts, first))];
            number = (std::max)({number, first, 2});
            for (; !found && number < 10 * first; ++number)
            {
                auto next = numbered(parts, number);
                if (take(next, index))
                {
                    name = std::move(next);
                    found = true;
                }
            }
        }
    }
    return result;
}

/// The only code that makes a `CheckedNativeFile`.
struct detail::NativeFileAccess
{
    static CheckedNativeFile run(FileWriter& writer, const std::atomic_bool* cancelled)
    {
        guarded(Failure::Refused, cancelled, [&] { writer.prepare(); });
        guarded(Failure::WriteFailed, cancelled, [&] { writer.write(); });
        CheckedNativeFile result;
        result.m_Contents = guarded(Failure::CheckFailed, cancelled, [&] { return writer.check(); });
        result.m_Media = writer.takeMedia();
        result.m_Experiments = writer.takeExperiments();
        result.m_RecordOf = writer.takeRecordOf();
        result.m_MediaReadBack = writer.readsMediaBack();
        return result;
    }
};

CheckedNativeFile detail::writeNativeFile(QFileDevice& output,
                                          const NativeSave& save,
                                          const NativeWriteOptions& options,
                                          const NativeWriting& writing,
                                          const std::atomic_bool* cancelled)
{
    FileWriter writer(output, save, options, writing, cancelled);
    try
    {
        return NativeFileAccess::run(writer, cancelled);
    }
    catch (...)
    {
        writer.abandon();
        if (writer.thrown())
        {
            std::rethrow_exception(writer.thrown());
        }
        throw;
    }
}

CheckedNativeFile
writeNativeFile(QFileDevice& output, const NativeSave& save, const NativeWriteOptions& options, const std::atomic_bool* cancelled)
{
    return detail::writeNativeFile(output, save, options, {}, cancelled);
}

} // namespace motrack
