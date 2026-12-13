#include "native_sources.hpp"

#include "archive_group_codec.hpp"
#include "archive_members.hpp"
#include "native_container.hpp"
#include "native_document.hpp"
#include "protected_originals.hpp"
#include "stored_media.hpp"
#include "workspace_document_codec.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QStorageInfo>
#include <QStringDecoder>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

constexpr qint64 READ_BYTES = qint64{1024} * 1024;

void requireRunning(const std::atomic_bool* cancelled)
{
    if (cancelled != nullptr && cancelled->load())
    {
        throw ProjectError("Opening the project was canceled.");
    }
}

/// A source cannot be opened because of its content.
[[noreturn]] void refuse(const char* reason)
{
    throw ProjectError(reason);
}

[[noreturn]] void refuseTotal()
{
    throw ProjectError("Invalid MoTrack project: its Tracker files are too large together when they are extracted.");
}

QByteArray digestOf(QByteArrayView bytes, const std::atomic_bool* cancelled)
{
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (qsizetype at = 0; at < bytes.size(); at += READ_BYTES)
    {
        requireRunning(cancelled);
        digest.addData(bytes.sliced(at, std::min(READ_BYTES, bytes.size() - at)));
    }
    return digest.result();
}

/// The first text of a list, or nothing.
QString firstText(const QJsonValue& list)
{
    return list.toArray().first().toString();
}

/// The file can hold any text as a name. This is also for a document that cannot be opened.
QString shownName(const EnvelopeExperiment& experiment)
{
    constexpr qsizetype LONGEST = 80;
    const auto media = experiment.body.value("media").toObject();
    auto name = experiment.member;
    if (name.isEmpty())
    {
        name = media.value("archiveMember").toString();
    }
    if (name.isEmpty())
    {
        name = archive_members::fileName(firstText(media.value("references")));
    }
    name.truncate(LONGEST);
    if (!name.isEmpty() && name.back().isHighSurrogate())
    {
        name.chop(1);
    }
    for (auto& character : name)
    {
        if (character.category() == QChar::Other_Control)
        {
            character = ' ';
        }
    }
    return name;
}

std::optional<qint64> freeTemporarySpace()
{
    const QStorageInfo storage(QDir::tempPath());
    const auto free = storage.isValid() && storage.isReady() ? storage.bytesAvailable() : -1;
    return free >= 0 ? std::optional(free) : std::nullopt;
}

/// The media of a document whose media is in the project file.
std::vector<StoredReference> storedReferences(const WorkspaceDocument& document, const std::vector<int>& stored)
{
    const auto& names = document.project.media().references;
    if (stored.size() != names.size())
    {
        refuse("its list of stored media files does not match its media.");
    }
    if (!document.archiveReference.empty())
    {
        refuse("its media is in this project and in another archive.");
    }
    std::vector<StoredReference> result;
    result.reserve(stored.size());
    for (std::size_t i = 0; i < stored.size(); ++i)
    {
        if (!isStoredMediaName(names[i]))
        {
            refuse("the name of a stored media file is not valid.");
        }
        // QString::fromStdString would drop a U+FEFF at the start of the name.
        QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::ConvertInitialBom);
        result.push_back({.media = stored[i], .name = decoder.decode(names[i])});
    }
    return result;
}

class SourceReader
{
  public:
    SourceReader(QIODevice& input, const detail::SourceReading& reading, const std::atomic_bool* cancelled)
        : m_Input(input), m_Reading(reading), m_Cancelled(cancelled)
    {}

    NativeSources read()
    {
        m_Directory = readContainerDirectory(m_Input, m_Cancelled);
        readEnvelope();
        openArchives();
        for (std::size_t i = 0; i < m_Envelope.sources.size(); ++i)
        {
            requireRunning(m_Cancelled);
            readDocuments(i);
        }
        requireRunning(m_Cancelled);
        finish();
        return std::move(m_Result);
    }

  private:
    struct ArchiveWork
    {
        std::size_t source = 0;
        std::size_t index = 0; ///< Of the archive.
        std::shared_ptr<const TrackerArchiveCopy> copy;
    };

    void readEnvelope()
    {
        const auto json = readContainerProject(m_Input, m_Directory, m_Cancelled);
        auto contents = readNativeEnvelope(json, m_Directory, m_Cancelled);
        m_Result.projectDigest = digestOf(json, m_Cancelled);
        m_Checksum = contents.checksum;
        m_Envelope = std::move(contents.envelope);
        m_Result.saveId = m_Envelope.saveId;
        m_Result.view = m_Envelope.view;
        m_Result.sources.reserve(m_Envelope.sources.size());
        for (const auto& source : m_Envelope.sources)
        {
            auto& result = m_Result.sources.emplace_back();
            result.groupId = source.groupId;
            result.experiments.reserve(source.experiments.size());
            for (const auto& experiment : source.experiments)
            {
                result.experiments.push_back({.id = experiment.id, .name = shownName(experiment), .stored = {}});
            }
            if (const auto& problem = source.problem)
            {
                stop(result, problem->kind, problem->reason, onlyName(result));
            }
        }
    }

    /// The name of a standalone experiment. A problem of a group is not a problem of its first member.
    static QString onlyName(const NativeSource& source)
    {
        return source.groupId ? QString() : source.experiments.front().name;
    }

    static void stop(NativeSource& source, SourceProblem::Kind kind, const std::string& reason, const QString& name)
    {
        source.problem = {.kind = kind, .reason = name.isEmpty() ? reason : '"' + name.toStdString() + "\": " + reason};
        source.content = std::monostate();
        for (auto& experiment : source.experiments)
        {
            experiment.stored.reset();
        }
    }

    /// Does a part of the work for one source. An error stops only this source. `intact` says after a refusal whether the
    /// temporary files still have the bytes that were checked. If not, the refusal says nothing about the project.
    void attempt(NativeSource& source, const QString& name, const std::function<void()>& work, const std::function<bool()>& intact = {})
    {
        using Kind = SourceProblem::Kind;
        try
        {
            work();
        }
        catch (const ExtractedTotalError&)
        {
            refuseTotal();
        }
        catch (const ContainerReadError&)
        {
            stop(source, Kind::Unreadable, "its Tracker file could not be read.", name);
        }
        catch (const TemporaryFileError&)
        {
            stop(source, Kind::Unreadable, "its Tracker file could not be written to the temporary folder.", name);
        }
        catch (const ProjectError& error)
        {
            requireRunning(m_Cancelled);
            if (intact && !intact())
            {
                stop(source, Kind::Unreadable, "its temporary files could not be read.", name);
                return;
            }
            stop(source, Kind::Refused, error.what(), name);
            if (const auto* const lost = dynamic_cast<const MissingDataError*>(&error))
            {
                source.missing = lost->missing();
            }
        }
    }

    /// Whether there can be `bytes` more temporary bytes. If not, no source of `works` can be opened now.
    bool hasSpace(const std::vector<ArchiveWork>& works, qint64 bytes)
    {
        const auto free = m_Reading.freeSpace ? m_Reading.freeSpace() : freeTemporarySpace();
        if (!free || *free >= bytes)
        {
            return true;
        }
        for (const auto& work : works)
        {
            auto& source = m_Result.sources[work.source];
            stop(source,
                 SourceProblem::Kind::Unreadable,
                 "there is not enough free space for temporary files to open its Tracker file.",
                 onlyName(source));
        }
        return false;
    }

    void dropStopped(std::vector<ArchiveWork>& works) const
    {
        std::erase_if(works, [this](const ArchiveWork& work) { return m_Result.sources[work.source].problem.has_value(); });
    }

    std::shared_ptr<const TrackerArchiveCopy> copyArchive(std::size_t index)
    {
        const auto& entry = m_Directory.archives[index];
        if (!entry.dataPosition)
        {
            refuse("its Tracker file is damaged."); // Not reached: the envelope gave the source a problem.
        }
        auto at = *entry.dataPosition;
        const auto end = at + entry.size;
        const auto next = [&]
        {
            const auto size = std::min(READ_BYTES, end - at);
            auto bytes = detail::readPart(m_Input, at, size, m_Cancelled);
            if (bytes.size() != size)
            {
                // It was long enough when its directory was read. So it changed, and this is no damage.
                throw ContainerReadError("The project file changed while it was read.");
            }
            at += size;
            return bytes;
        };
        auto copy = std::make_shared<const TrackerArchiveCopy>(next, entry.size, m_Cancelled);
        if (copy->digest() != m_Envelope.archives[index].sha256)
        {
            refuse("its Tracker file is damaged.");
        }
        if (m_Reading.copied)
        {
            m_Reading.copied(*copy);
        }
        return copy;
    }

    /// Copies all archives that are needed, and then extracts them. Each step first checks the space for all of them.
    void openArchives()
    {
        m_Archives.resize(m_Envelope.sources.size());
        std::vector<ArchiveWork> works;
        qint64 stored = 0; // The directory's limit keeps the sum small.
        for (std::size_t i = 0; i < m_Envelope.sources.size(); ++i)
        {
            const auto& source = m_Envelope.sources[i];
            if (source.archive && !source.problem)
            {
                works.push_back({.source = i, .index = static_cast<std::size_t>(*source.archive), .copy = {}});
                stored += m_Directory.archives[works.back().index].size;
            }
        }
        if (works.empty() || !hasSpace(works, stored))
        {
            return;
        }
        qint64 announced = 0;
        for (auto& work : works)
        {
            requireRunning(m_Cancelled);
            auto& source = m_Result.sources[work.source];
            attempt(source,
                    onlyName(source),
                    [&]
                    {
                        work.copy = copyArchive(work.index);
                        const auto bytes = work.copy->announcedBytes(m_Cancelled);
                        if (bytes > std::min(m_Reading.archiveExtractedBytes, MAX_TRACKER_EXTRACTED_BYTES))
                        {
                            refuse("its Tracker file is too large when it is extracted.");
                        }
                        announced += bytes;
                    });
        }
        dropStopped(works);
        if (announced > m_Reading.extractedBytes)
        {
            refuseTotal();
        }
        if (!hasSpace(works, announced))
        {
            return;
        }
        auto total = m_Reading.extractedBytes;
        for (auto& work : works)
        {
            requireRunning(m_Cancelled);
            auto& source = m_Result.sources[work.source];
            const auto extract = [&]
            {
                auto archive = std::make_shared<const TrackerArchive>(TrackerArchive::open(work.copy, total, m_Cancelled));
                if (m_Reading.extracted)
                {
                    m_Reading.extracted(*archive);
                }
                m_Archives[work.source] = std::move(archive);
            };
            const auto intact = [&]
            {
                const FileContents expected{.size = m_Directory.archives[work.index].size, .sha256 = work.copy->digest()};
                const auto now = readFileContents(work.copy->path(), m_Cancelled);
                requireRunning(m_Cancelled);
                return now == expected;
            };
            attempt(source, onlyName(source), extract, intact);
            work.copy.reset(); // The archive keeps it. After an error, nothing does.
        }
    }

    /// The decoder of version 7 needs the keys that the envelope has for all documents.
    static QJsonObject takeBody(EnvelopeExperiment& experiment)
    {
        auto body = std::exchange(experiment.body, {});
        body.insert("format", "MoTrack");
        body.insert("version", detail::NATIVE_DOCUMENT_VERSION);
        return body;
    }

    void readDocuments(std::size_t index)
    {
        auto& source = m_Envelope.sources[index];
        auto& result = m_Result.sources[index];
        if (result.problem)
        {
            return;
        }
        const auto archive = std::move(m_Archives[index]);
        // Whether the Tracker file that a document needs can still be read.
        const auto intact = [&](const QString& member)
        {
            return !archive || !archive->memberDigests().contains(archiveMemberKey(member)) ||
                   archive->memberMatchesSource(member, m_Cancelled);
        };
        if (source.groupId)
        {
            readGroup(source, result, archive, intact);
            return;
        }
        auto& experiment = source.experiments.front();
        auto body = takeBody(experiment);
        const auto member = body.value("media").toObject().value("archiveMember").toString();
        const auto decode = [&]
        {
            auto document = detail::decodeNativeDocument(std::exchange(body, {}), archive, m_Checksum);
            if (experiment.stored)
            {
                result.experiments.front().stored = storedReferences(document, *experiment.stored);
            }
            else if (archive)
            {
                // It refuses a reference to a member with an unsafe name, as when a version-7 file is opened.
                std::ignore = archive->resolvedMedia(document.project.media().references, {});
            }
            result.content = std::move(document);
        };
        attempt(result, onlyName(result), decode, [&] { return intact(member); });
    }

    void readGroup(EnvelopeSource& source,
                   NativeSource& result,
                   const std::shared_ptr<const TrackerArchive>& archive,
                   const std::function<bool(const QString&)>& intact)
    {
        std::optional<detail::ArchiveGroupDecoder> decoder;
        attempt(result, {}, [&] { decoder.emplace(*source.groupId, archive, source.experiments.size(), m_Checksum, m_Cancelled); });
        for (std::size_t i = 0; i < source.experiments.size() && !result.problem; ++i)
        {
            auto& experiment = source.experiments[i];
            const auto decode = [&]
            {
                const auto* const document = decoder->add(experiment.id, experiment.member.toStdString(), takeBody(experiment));
                if (document != nullptr && experiment.stored)
                {
                    result.experiments[i].stored = storedReferences(*document, *experiment.stored);
                }
            };
            attempt(result, result.experiments[i].name, decode, [&] { return intact(experiment.member); });
        }
        if (!result.problem)
        {
            attempt(result, {}, [&] { result.content = decoder->finish(); });
        }
    }

    void finish()
    {
        using Kind = SourceProblem::Kind;
        const auto stopped = [](const NativeSource& source)
        {
            return source.problem.has_value();
        };
        m_Result.verified = m_Checksum == detail::ChecksumResult::Matches;
        if (m_Result.verified && std::ranges::none_of(m_Result.sources, stopped) && !usesEveryMediaRecord(m_Envelope))
        {
            throw ProjectError("Invalid MoTrack project: no experiment uses one of the media files.");
        }
        const auto damagedSource = [](const NativeSource& source)
        {
            if (source.problem)
            {
                return source.problem->kind == Kind::Refused;
            }
            if (const auto* const group = std::get_if<ArchiveGroup>(&source.content))
            {
                return std::ranges::any_of(group->members, [](const auto& member) { return detail::foundDamage(member.document); });
            }
            return detail::foundDamage(std::get<WorkspaceDocument>(source.content));
        };
        const auto damagedMedia = [](const MediaRecord& record)
        {
            return record.damage == MediaDamage::Record || record.damage == MediaDamage::Entry;
        };
        m_Result.mustProtect = !m_Result.verified || std::ranges::any_of(m_Result.sources, damagedSource) ||
                               std::ranges::any_of(m_Envelope.media, damagedMedia);
        m_Result.media = std::move(m_Envelope.media);
    }

    QIODevice& m_Input;
    const detail::SourceReading& m_Reading;
    const std::atomic_bool* m_Cancelled;
    ContainerDirectory m_Directory;
    NativeEnvelope m_Envelope;
    detail::ChecksumResult m_Checksum = detail::ChecksumResult::DoesNotMatch;
    std::vector<std::shared_ptr<const TrackerArchive>> m_Archives; ///< By source.
    NativeSources m_Result;
};

} // namespace

bool isStoredMediaName(std::string_view name)
{
    const auto text = QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    return !text.contains('/') && archive_members::safeMember(text);
}

NativeSources detail::readNativeSources(QIODevice& input, const SourceReading& reading, const std::atomic_bool* cancelled)
{
    return SourceReader(input, reading, cancelled).read();
}

NativeSources readNativeSources(const QString& path, const std::atomic_bool* cancelled)
{
    requireRunning(cancelled);
    const auto file = detail::openProjectFile(path);
    if (!file)
    {
        throw ContainerReadError(file.error() == StoredMediaState::InUse
                                     ? "Another program uses this project file, so it cannot be read safely."
                                     : "The project file could not be opened.");
    }
    return detail::readNativeSources(**file, {}, cancelled);
}

} // namespace motrack
