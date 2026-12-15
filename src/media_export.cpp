#include "media_export.hpp"

#include "local_media_path.hpp"
#include "native_file_writer.hpp"
#include "native_leftover_record.hpp"
#include "native_replacement_calls.hpp"
#include "native_sources.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "session_files_guard.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStorageInfo>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <exception>
#include <iterator>
#include <set>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <utility>
#include <variant>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace motrack
{
namespace
{

using detail::CallAnswer;
using detail::CallResult;
using detail::ReplacementCalls;
using Failure = NativeWriteFailure;
using Outcome = NativeSaveOutcome;
using Step = NativeSaveStep;
using Reference = StoredDocumentMedia::Reference;

/// The lock and the record of leftovers have the name and some characters more. So 255 bytes would be too many.
constexpr qsizetype LONGEST_TARGET_NAME = 240;

/// The same on every system, so that the copy can also be taken to another computer.
bool isPossibleTarget(const QString& path)
{
    const auto name = QFileInfo(path).fileName().toUtf8();
    // A movie with the ending of a project would be taken for a broken one. With a dot at the start, the file would be hidden on
    // Linux and macOS, and nobody would find it. The lock or the record of another copy would be lost or deleted with it.
    return name.size() <= LONGEST_TARGET_NAME && isStoredMediaName(name.toStdString()) && !name.startsWith('.') &&
           !isSaveHelperName(QString::fromUtf8(name)) && !isProjectFileName(QString::fromUtf8(name));
}

// ---- The content

/// The first failure of the system in a write. Ask directly after the call.
Failure failureOfWrite(const QFileDevice& file)
{
    const auto error = errno;
#ifdef Q_OS_WIN
    const auto last = GetLastError();
    const bool full = last == ERROR_DISK_FULL || last == ERROR_HANDLE_DISK_FULL || last == ERROR_DISK_QUOTA_EXCEEDED;
    const bool large = last == ERROR_FILE_TOO_LARGE;
#else
    const bool full = error == EDQUOT;
    const bool large = error == EFBIG;
#endif
    return large                                                                   ? Failure::TooLarge
           : full || error == ENOSPC || file.error() == QFileDevice::ResourceError ? Failure::NoSpace
                                                                                   : Failure::WriteFailed;
}

/// Counts the bytes of all files of a copy.
class Progress
{
  public:
    Progress(const std::function<void(qint64, qint64)>& tell, qint64 total) : m_Tell(tell), m_Total(total)
    {}
    void advance(qint64 bytes)
    {
        m_Done += bytes;
        if (m_Tell)
        {
            m_Tell(m_Done, m_Total);
        }
    }
    [[nodiscard]] qint64 done() const
    {
        return m_Done;
    }

  private:
    const std::function<void(qint64, qint64)>& m_Tell;
    qint64 m_Done = 0;
    qint64 m_Total;
};

void requireStored(const StoredMedia& media, int reference)
{
    const auto refuse = [&](Failure failure, const char* reason)
    {
        throw NativeWriteError(failure, '"' + media.name().toStdString() + "\" " + reason, reference);
    };
    switch (media.failure())
    {
    case MediaFailure::None:
        return;
    case MediaFailure::Paused:
        throw NativeWriteError(Failure::Cancelled, "The copy was canceled.", reference); // Only then a wait ends without the file.
    case MediaFailure::Unreadable:
        refuse(Failure::MediaUnreadable, "could not be read from its project file.");
    case MediaFailure::Missing:
        refuse(Failure::MediaUnreadable, "is not in the project file.");
    case MediaFailure::Damaged:
        refuse(Failure::MediaDamaged, "is damaged in its project file.");
    case MediaFailure::Changed:
        refuse(Failure::MediaChanged, "could not be copied, because its project file changed.");
    }
}

/// Whether the file has exactly these bytes. It is read block by block, and `checked` gets the size of each good one. With its
/// answer "false", it ends there, and the answer is "no".
bool hasContent(QFileDevice& file, const MediaRecord& record, const std::function<bool(qint64)>& checked)
{
    if (file.size() != record.size || !file.seek(0))
    {
        return false;
    }
    QByteArray blocks;
    for (qint64 index = 0; index < mediaBlockCount(record.size); ++index)
    {
        const auto size = (std::min)(MEDIA_BLOCK_BYTES, record.size - (index * MEDIA_BLOCK_BYTES));
        const auto block = file.read(size);
        if (block.size() != size || !matchesMediaBlock(record, index, block))
        {
            return false;
        }
        blocks += QCryptographicHash::hash(block, QCryptographicHash::Sha256);
        if (!checked(size))
        {
            return false;
        }
    }
    return mediaDigest(record.size, blocks) == record.digest;
}

bool hasContent(const QString& path, const MediaRecord& record, const std::atomic_bool* cancelled)
{
    const auto file = detail::openProjectFile(path);
    return file && hasContent(**file, record, [cancelled](qint64) { return cancelled == nullptr || !cancelled->load(); });
}

/// Throws unless all bytes were written.
void writeBytes(QFileDevice& output, QByteArrayView bytes, int reference)
{
    for (qint64 done = 0; done < bytes.size();)
    {
        errno = 0;
        const auto written = output.write(bytes.data() + done, bytes.size() - done);
        if (written <= 0 || output.error() != QFileDevice::NoError)
        {
            const auto failure = failureOfWrite(output);
            const auto cause = output.errorString();
            throw NativeWriteError(failure,
                                   failure == Failure::NoSpace    ? "There is not enough space for the file."
                                   : failure == Failure::TooLarge ? "This drive cannot have a file of this size."
                                                                  : "The file could not be written.",
                                   reference,
                                   cause);
        }
        done += written;
    }
}

struct Copied
{
    MediaRecord record; ///< Of the bytes that were written.
    std::vector<qint64> damagedBlocks;
};

/// Gives all blocks from `first` on to `take`, and tells `progress` of each one. Throws at the first one that cannot be used.
void readMedia(StoredMedia& media,
               int reference,
               DamagedBlocks damaged,
               Progress& progress,
               const std::atomic_bool& cancelled,
               const std::function<void(qint64 index, const StoredMedia::Block& block)>& take,
               qint64 first = 0)
{
    requireStored(media, reference);
    media.setCancelled(&cancelled);
    for (qint64 index = first; index < mediaBlockCount(media.size()); ++index)
    {
        if (cancelled.load())
        {
            throw NativeWriteError(Failure::Cancelled, "The copy was canceled.", reference);
        }
        const auto block = media.block(index, damaged);
        requireStored(media, reference);
        if (!block)
        {
            throw NativeWriteError(Failure::MediaUnreadable, "The media could not be read from its project file.", reference);
        }
        take(index, *block);
        progress.advance(block->bytes.size());
    }
}

/// Copies all bytes into an empty file. Each block is checked before it is written. At the end, the file is read back and
/// compared with the block table and the digest, or with what was written if there are damaged blocks. Only the `agreed` ones are
/// copied. Without `agreed`, the media counts as damaged after the first one, and nothing more of it can be read.
Copied copyMedia(StoredMedia& media,
                 int reference,
                 QFileDevice& output,
                 const std::vector<qint64>* agreed,
                 Progress& progress,
                 const std::atomic_bool& cancelled)
{
    Copied result{.record = media.record(), .damagedBlocks = {}};
    readMedia(media,
              reference,
              agreed != nullptr ? DamagedBlocks::Give : DamagedBlocks::Refuse,
              progress,
              cancelled,
              [&](qint64 index, const StoredMedia::Block& block)
              {
                  if (block.damaged && !std::ranges::contains(*agreed, index))
                  {
                      throw NativeWriteError(
                          Failure::MediaDamaged, '"' + media.name().toStdString() + "\" is damaged in its project file.", reference);
                  }
                  writeBytes(output, block.bytes, reference);
                  if (block.damaged)
                  {
                      result.damagedBlocks.push_back(index);
                      const auto hash = QCryptographicHash::hash(block.bytes, QCryptographicHash::Sha256);
                      result.record.blocks.replace(index * hash.size(), hash.size(), hash);
                  }
              });
    if (!result.damagedBlocks.empty())
    {
        result.record.digest = mediaDigest(result.record.size, result.record.blocks);
    }
    const auto requireRunning = [&]
    {
        if (cancelled.load())
        {
            throw NativeWriteError(Failure::Cancelled, "The copy was canceled.", reference);
        }
    };
    const auto checked = [&](qint64 bytes)
    {
        requireRunning();
        progress.advance(bytes);
        return true;
    };
    if (!output.flush() || !hasContent(output, result.record, checked))
    {
        throw NativeWriteError(Failure::CheckFailed, "The copied file does not have the right bytes.", reference, output.errorString());
    }
    requireRunning();
    return result;
}

class MediaContent final : public detail::ReplacementContent
{
  public:
    MediaContent(StoredMedia& media, int reference, const std::vector<qint64>* agreed, Progress& progress)
        : m_Media(media), m_Reference(reference), m_Agreed(agreed), m_Progress(progress),
          m_Copied{.record = media.record(), .damagedBlocks = {}}
    {}
    [[nodiscard]] const std::vector<qint64>& damagedBlocks() const
    {
        return m_Copied.damagedBlocks;
    }
    [[nodiscard]] std::string what() const override
    {
        return "file";
    }
    [[nodiscard]] bool canBeCalled(const QString& path) const override
    {
        return isPossibleTarget(path);
    }
    void write(QFile& output, const Writing& /*to*/, const std::atomic_bool* cancelled) override
    {
        m_Copied = copyMedia(m_Media, m_Reference, output, m_Agreed, m_Progress, *cancelled);
    }
    [[nodiscard]] bool isIn(const QString& path, const std::atomic_bool* cancelled) const override
    {
        return hasContent(path, m_Copied.record, cancelled);
    }
    [[nodiscard]] bool isWholeIn(const QString& /*path*/) const override
    {
        return true; // `isIn` has read everything.
    }

  private:
    StoredMedia& m_Media;
    int m_Reference;
    const std::vector<qint64>* m_Agreed;
    Progress& m_Progress;
    Copied m_Copied;
};

// ---- What may be a target

/// The files of the session, the linked media of its documents, and the files that the request names.
class Targets
{
  public:
    Targets(const MediaExportRequest& request, const QString& path) : m_Guard(request.files, path, {.originals = true, .saveTargets = true})
    {
        for (const auto& used : request.pathsInUse)
        {
            m_InUse.insert(detail::filePlace(used));
        }
        m_InUse.erase(QString()); // Its folder is not there, so nothing can be written into it.
        for (const auto& document : request.linked)
        {
            for (const auto& reference : document.references)
            {
                const auto known = document.locations.value(QString::fromStdString(reference));
                const auto linked = known.isEmpty() ? resolveLocalMediaPath(document.projectPath, reference) : physicalLocalFilePath(known);
                if (!linked.isEmpty())
                {
                    m_InUse.insert(detail::filePlace(linked));
                }
            }
        }
    }
    std::optional<NativeSaveReport> look(const QString& path, const std::atomic_bool* cancelled)
    {
        if (!isFolder(path))
        {
            if (auto refused = m_Guard.look(cancelled))
            {
                return refused;
            }
        }
        if (!isInUse(path))
        {
            return std::nullopt;
        }
        NativeSaveReport report;
        report.path = detail::filePlace(path);
        report.outcome = Outcome::Refused;
        report.refusal = NativeSaveRefusal::SessionFile;
        report.problem = {.step = Step::Target, .message = "An open project uses this file.", .cause = {}};
        return report;
    }
    std::optional<std::shared_lock<std::shared_mutex>> lookAgain(const QString& target)
    {
        return isInUse(target) ? std::nullopt : m_Guard.lookAgain(target);
    }

    /// Folders are only for `exportPictures`, which replaces none. So no check of files is needed for them, and none can give an
    /// answer.
    static bool isFolder(const QString& path)
    {
        return QFileInfo(path).isDir();
    }

  private:
    /// Also if the linked file is missing: otherwise the copy would be taken for it. And if it would be in the new folder.
    [[nodiscard]] bool isInUse(const QString& path) const
    {
        const auto place = detail::filePlace(path);
        const auto inside = place + '/';
        return std::ranges::any_of(m_InUse,
                                   [&](const QString& linked)
                                   {
                                       return linked == place ||
                                              detail::couldBeOnePlace(linked.first((std::min)(linked.size(), inside.size())), inside) ||
                                              detail::couldBeOnePlace(linked, place) || equivalentLocalFiles(linked, place) == true;
                                   });
    }

    detail::SessionFilesGuard m_Guard;
    std::set<QString> m_InUse;
};

// ---- The report

NativeSaveReport failed(const QString& path, Step step, std::string message, const CallAnswer& answer = {})
{
    NativeSaveReport report;
    report.path = path;
    report.outcome = Outcome::Failed;
    report.problem = NativeSaveProblem{.step = step, .message = std::move(message), .cause = answer.cause, .error = answer.error};
    return report;
}

NativeSaveReport refused(const QString& path, NativeSaveRefusal refusal, std::string message)
{
    auto report = failed(path, Step::Target, std::move(message));
    report.outcome = Outcome::Refused;
    report.refusal = refusal;
    return report;
}

NativeSaveReport failed(const QString& path, const NativeWriteError& error)
{
    auto report = failed(path, Step::Write, error.what());
    if (error.failure() == Failure::Cancelled)
    {
        report.outcome = Outcome::Cancelled;
        report.problem.reset();
        return report;
    }
    report.problem = NativeSaveProblem{.step = Step::Write,
                                       .message = error.what(),
                                       .cause = error.cause(),
                                       .error = 0,
                                       .writing = error.failure(),
                                       .media = error.media()};
    return report;
}

/// The open media, or why there is none.
std::variant<std::vector<std::unique_ptr<StoredMedia>>, NativeSaveReport> open(const MediaExportRequest& request, const QString& path)
{
    try
    {
        auto opened = openStoredMedia(*request.stored, request.document, request.cancelled.get());
        if (!opened.media.empty())
        {
            return std::move(opened.media);
        }
        const bool damaged = opened.state == StoredMediaState::Damaged;
        auto report = failed(path,
                             NativeWriteError(damaged                                     ? Failure::MediaDamaged
                                              : opened.state == StoredMediaState::Changed ? Failure::MediaChanged
                                              : opened.state == StoredMediaState::InUse   ? Failure::MediaInUse
                                                                                          : Failure::MediaUnreadable,
                                              damaged ? "The project file with the media is damaged."
                                                      : "The project file with the media could not be read."));
        report.damage = std::move(opened.damage);
        return report;
    }
    catch (const ProjectError&)
    {
        NativeSaveReport report;
        report.path = path;
        report.outcome = Outcome::Cancelled;
        return report;
    }
}

/// Before gigabytes are written for nothing. What is unknown stops nothing.
std::optional<NativeSaveReport> checkSpace(const QString& path, const detail::DriveSpace& space, qint64 total, qint64 largest)
{
    if (space.largestFile && largest > *space.largestFile)
    {
        return failed(path, NativeWriteError(Failure::TooLarge, "This drive cannot have a file of this size."));
    }
    if (space.free && total > *space.free)
    {
        return failed(path, NativeWriteError(Failure::NoSpace, "There is not enough space on the drive."));
    }
    return std::nullopt;
}

/// Whether it is already known that the media cannot be copied.
std::optional<NativeSaveReport> checkStored(const QString& path, const StoredMedia& media, int reference)
{
    try
    {
        requireStored(media, reference);
        return std::nullopt;
    }
    catch (const NativeWriteError& error)
    {
        auto report = failed(path, error);
        report.damage = *media.damage();
        return report;
    }
}

// ---- A folder of pictures

/// One file of the folder.
struct Picture
{
    int reference = 0;
    QString name;
    StoredMedia* media = nullptr;
    /// What the project says about it. `StoredMedia::record` knows no digest if the media could not be opened.
    QByteArray digest = {};
    QUuid document = {};
    QUuid saveId = {};
};

/// Whether a sequence can be copied without this picture. A changed project file, for example, says nothing about a picture.
bool canBeLeftOut(const Picture& picture)
{
    const auto failure = picture.media->failure();
    return failure == MediaFailure::Damaged || failure == MediaFailure::Unreadable || failure == MediaFailure::Missing;
}

MediaLoss::Picture missing(const Picture& picture)
{
    return {.reference = picture.reference,
            .name = picture.name,
            .reason = picture.media->failure(),
            .digest = picture.digest,
            .document = picture.document,
            .saveId = picture.saveId};
}

bool isAgreed(const std::optional<MediaLoss>& agreed, const Picture& picture)
{
    return agreed && agreed->kind == MediaLoss::Kind::MissingPictures &&
           std::ranges::any_of(agreed->missing,
                               [&](const MediaLoss::Picture& known)
                               {
                                   return known.reference == picture.reference && known.name == picture.name &&
                                          known.digest == picture.digest && known.document == picture.document &&
                                          known.saveId == picture.saveId;
                               });
}

/// A picture cannot be copied, and nobody has agreed to that. Reads the ones from `unread` on, so that the student is asked only
/// once.
NativeSaveReport offerTheOthers(
    const QString& path, const std::vector<Picture>& pictures, std::size_t unread, Progress& progress, const std::atomic_bool& cancelled)
{
    MediaLoss offer{.kind = MediaLoss::Kind::MissingPictures};
    const Picture* first = nullptr;
    for (std::size_t i = 0; i < pictures.size(); ++i)
    {
        const auto& picture = pictures[i];
        if (i >= unread && picture.media->failure() == MediaFailure::None)
        {
            try
            {
                readMedia(*picture.media, picture.reference, DamagedBlocks::Refuse, progress, cancelled, [](qint64, const auto&) {});
            }
            catch (const NativeWriteError& error)
            {
                if (!canBeLeftOut(picture))
                {
                    auto stopped = failed(path, error);
                    for (const auto& known : pictures)
                    {
                        stopped.damage = stopped.damage ? stopped.damage : *known.media->damage();
                    }
                    return stopped;
                }
            }
        }
        if (picture.media->failure() == MediaFailure::None)
        {
            ++offer.copied;
            continue;
        }
        first = first != nullptr ? first : &picture;
        offer.missing.push_back(missing(picture));
    }
    auto report = first != nullptr ? checkStored(path, *first->media, first->reference) : std::nullopt;
    if (!report)
    {
        return failed(path, Step::Write, "There is no picture that could be copied.");
    }
    for (const auto& picture : pictures)
    {
        report->damage = report->damage ? report->damage : *picture.media->damage();
    }
    if (offer.copied > 0)
    {
        report->possible = std::move(offer);
    }
    return *std::move(report);
}

class FolderWriter
{
  public:
    FolderWriter(
        QString path, Targets& targets, const std::optional<MediaLoss>& agreed, ReplacementCalls& calls, const std::atomic_bool& cancelled)
        : m_Path(std::move(path)), m_Parent(QFileInfo(m_Path).path()), m_Targets(targets), m_Agreed(agreed), m_Calls(calls),
          m_Cancelled(cancelled)
    {
        m_Report.path = m_Path;
    }

    /// With the lock of the target.
    NativeSaveReport write(const std::vector<Picture>& pictures, Progress& progress)
    {
        m_Pictures = pictures;
        std::exception_ptr thrown;
        try
        {
            if (isFree() && createFolder() && writePictures(pictures, progress))
            {
                m_IsThere ? fillTarget() : moveToTarget();
            }
        }
        catch (const NativeWriteError& error)
        {
            m_Report = failed(m_Path, error);
        }
        catch (const ProtectedDestinationError& error)
        {
            m_Report = refused(m_Path, NativeSaveRefusal::Protected, error.what());
            m_Report.check = error.reason();
        }
        catch (...)
        {
            thrown = std::current_exception();
        }
        settle();
        if (thrown)
        {
            std::rethrow_exception(thrown);
        }
        return std::move(m_Report);
    }

  private:
    struct Moved
    {
        QString path;
        QString temporary;                   ///< Where it was before.
        std::optional<LocalFileStamp> stamp; ///< From after the move, because that can change it.
    };

    bool fail(Step step, std::string message, const CallAnswer& answer = {})
    {
        m_Report = failed(m_Path, step, std::move(message), answer);
        return false;
    }
    bool exists()
    {
        m_Report = refused(m_Path, NativeSaveRefusal::Exists, "There is already a file or folder with this name.");
        return false;
    }

    /// The calls that give the folder or its pictures their names check this again.
    bool isFree()
    {
        const QFileInfo found(m_Path);
        if (m_Calls.present(m_Path) == std::optional(false))
        {
            return true;
        }
        const bool empty = found.isDir() && !found.isSymLink() && !found.isJunction() && found.isReadable() &&
                           QDir(m_Path).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        m_IsThere = empty;
        return empty || exists();
    }

    bool createFolder()
    {
        const auto name = detail::randomTemporaryName();
        if (m_IsThere)
        {
            return createFolder(QDir(m_Path).filePath(name)); // Inside, everybody sees it, so it needs no record.
        }
        const auto recorded = detail::changeLeftoverRecord(
            m_Calls,
            m_Path,
            [&](detail::LeftoverEntries& entries)
            {
                std::erase_if(entries,
                              [this](const detail::LeftoverEntry& entry)
                              { return m_Calls.present(QDir(m_Parent).filePath(entry.name)) == std::optional(false); });
                entries.push_back({.name = name, .saveId = QUuid::createUuid()});
            },
            &m_Cancelled);
        if (!recorded)
        {
            const auto& error = recorded.error();
            fail(Step::Record, error.message, error.answer);
            if (error.busy || error.unusable)
            {
                m_Report.outcome = Outcome::Refused;
                m_Report.refusal = error.busy ? NativeSaveRefusal::Busy : NativeSaveRefusal::Leftovers;
                m_Report.recordProblem = error.unusable;
            }
            return false;
        }
        m_Recorded = name;
        return createFolder(QDir(m_Parent).filePath(name));
    }

    bool createFolder(const QString& folder)
    {
        if (const auto created = m_Calls.createFolder(folder); !created.done())
        {
            return fail(Step::Create, "The new folder could not be created.", created);
        }
        m_Temporary = folder;
        return true;
    }

    bool writePictures(const std::vector<Picture>& pictures, Progress& progress)
    {
        m_Files.reserve(std::ssize(pictures));
        for (const auto& picture : pictures)
        {
            const auto before = progress.done();
            try
            {
                if (!writePicture(picture, progress))
                {
                    return false;
                }
            }
            catch (const NativeWriteError&)
            {
                // Without any picture, there is nothing to agree to.
                if (!canBeLeftOut(picture) || !isAgreed(m_Agreed, picture) || (&picture == &pictures.back() && m_Files.size() == 1))
                {
                    throw;
                }
                if (const auto removed = m_Calls.removeByName(m_Files.back()); !removed.done())
                {
                    return fail(Step::Write, "A part of a damaged picture could not be deleted.", removed);
                }
                m_Files.pop_back();
                progress.advance(before + (2 * picture.media->size()) - progress.done());
            }
        }
        // Its names. An error is told with the one of the folder's own name.
        m_Names = m_Calls.syncFolder(m_Temporary);
        return true;
    }

    bool writePicture(const Picture& picture, Progress& progress)
    {
        const auto path = QDir(m_Temporary).filePath(picture.name);
        auto file = m_Calls.create(path, {});
        if (!file)
        {
            return fail(Step::Create, '"' + picture.name.toStdString() + "\" could not be created.", file.error());
        }
        m_Files.push_back(path);
        std::ignore = copyMedia(*picture.media, picture.reference, **file, nullptr, progress, m_Cancelled);
        const auto synced = m_Calls.sync(**file);
        if (!synced.done() && synced.result != CallResult::NotSupported)
        {
            return fail(Step::Sync, "A picture could not be written to the drive.", synced);
        }
        m_Synced = m_Synced && synced.done();
        return true;
    }

    /// Another program, such as a virus scanner, can have a new picture open for a moment.
    template <typename Work> CallAnswer patiently(const Work& work)
    {
        constexpr int TRIES = 20;
        constexpr int WAIT_MS = 25;
        auto result = work();
        for (int attempt = 1; attempt < TRIES && result.result == CallResult::Blocked; ++attempt)
        {
            m_Calls.pause(WAIT_MS);
            result = work();
        }
        return result;
    }

    /// The student's folder stays, with its rights and its owner. All pictures are complete here, and only get their names in it.
    /// If one cannot, `settle` deletes the ones before it.
    void fillTarget()
    {
        const auto inside = QDir(m_Path).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        if (inside != QStringList{QFileInfo(m_Temporary).fileName()})
        {
            exists();
            return;
        }
        for (const auto& from : std::as_const(m_Files))
        {
            const auto to = QDir(m_Path).filePath(QFileInfo(from).fileName());
            auto moved = patiently([&] { return m_Calls.moveFile(from, to); });
            // As below: a lost answer. Nobody else knows the temporary folder.
            if (!moved.done() && m_Calls.present(from) == std::optional(false) && QFileInfo(to).isFile())
            {
                moved = {};
            }
            if (moved.done() || m_Calls.present(from) != std::optional(true))
            {
                m_Moved.push_back({.path = to, .temporary = from, .stamp = localFileStamp(to)});
            }
            if (moved.result == CallResult::Exists)
            {
                exists();
                return;
            }
            if (!moved.done())
            {
                fail(Step::Replace,
                     moved.result == CallResult::NotSupported
                         ? "This drive has no safe way to put pictures into a folder. A new folder works."
                         : "A picture could not get its name.",
                     moved);
                return;
            }
        }
        if (!m_Calls.removeFolder(m_Temporary).done() && m_Calls.present(m_Temporary) != std::optional(false))
        {
            m_Report.temporaryFile = m_Temporary; // It is empty.
        }
        m_Names = m_Calls.syncFolder(m_Path);
        confirm(m_Names);
    }

    void moveToTarget()
    {
        const auto moved = patiently([this] { return m_Refused ? CallAnswer{} : giveName(); });
        if (m_Refused)
        {
            return;
        }
        if (moved.result == CallResult::Exists)
        {
            exists();
            return;
        }
        if (!moved.done())
        {
            fail(Step::Replace, "The folder could not get its name.", moved);
            return;
        }
        confirm(m_Calls.syncFolder(m_Parent));
    }

    /// One try to give the new folder its name.
    CallAnswer giveName()
    {
        std::optional<std::shared_lock<std::shared_mutex>> unused; // Before the permit, as everywhere.
        std::optional<ReplacementPermit> permit;
        if (!Targets::isFolder(m_Path))
        {
            unused = m_Targets.lookAgain(m_Path);
            if (!unused)
            {
                m_Report = refused(m_Path, NativeSaveRefusal::SessionFile, "A project that is open uses this place.");
                m_Refused = true;
                return {};
            }
            permit.emplace(m_Path);
        }
        auto moved = m_Calls.renameFolder(m_Temporary, m_Path);
        // A network drive can lose the answer of a call that worked.
        const bool worked = !moved.done() && m_Calls.present(m_Temporary) == std::optional(false) && holdsPictures();
        return worked ? CallAnswer{} : moved;
    }

    /// All pictures have their names. `names` is the answer for the folder in which the last ones were given.
    ///
    /// Each one was closed before it got its name, and an answer of the drive can be lost. So they are read again here, without a
    /// permit. Nothing is deleted any more, because a wrong one can be the work of somebody else.
    void confirm(const CallAnswer& names)
    {
        m_Report.inPlace = true;
        QStringList wrong;
        for (const auto& file : std::as_const(m_Files))
        {
            const auto name = QFileInfo(file).fileName();
            const auto picture = std::ranges::find(m_Pictures, name, &Picture::name);
            if (picture == m_Pictures.end() || !hasContent(QDir(m_Path).filePath(name), picture->media->record(), nullptr))
            {
                wrong.push_back(name);
            }
        }
        if (!wrong.isEmpty())
        {
            m_Report.outcome = Outcome::SavedNotAsExpected;
            m_Report.problem =
                NativeSaveProblem{.step = Step::Check,
                                  .message = "These pictures are not what was copied, or cannot be read: " + wrong.join(", ").toStdString(),
                                  .cause = {}};
            return;
        }
        for (const auto* const answer : {&std::as_const(m_Names), &names})
        {
            if (answer->result == CallResult::Failed)
            {
                m_Report.outcome = Outcome::SavedNotConfirmed;
                m_Report.confirmation = SaveConfirmation::Failed;
                m_Report.problem = NativeSaveProblem{.step = Step::Confirm,
                                                     .message = "The pictures were copied, but the drive could not confirm it.",
                                                     .cause = answer->cause,
                                                     .error = answer->error};
                return;
            }
        }
        m_Report.outcome = Outcome::Saved;
        m_Report.confirmation = names.result == CallResult::NotAllowed       ? SaveConfirmation::NotPossible
                                : names.done() && m_Names.done() && m_Synced ? SaveConfirmation::Confirmed
                                                                             : SaveConfirmation::NotSupported;
    }

    [[nodiscard]] bool holdsPictures() const
    {
        return std::ranges::all_of(
            m_Files, [this](const QString& file) { return QFileInfo(QDir(m_Path).filePath(QFileInfo(file).fileName())).isFile(); });
    }

    /// The student can have changed or replaced the picture since it got its name. **So nothing is ever deleted under that name:**
    /// somebody could put another file there after any check. The file goes back into the temporary folder, where only this copy
    /// puts files, and is deleted if it has the bytes of the picture. Otherwise it gets its name again.
    void takeBack(const Moved& moved)
    {
        if (m_Calls.present(moved.path) == std::optional(false))
        {
            return;
        }
        const bool changed = moved.stamp && localFileStamp(moved.path) != moved.stamp;
        if (!changed && patiently([&] { return m_Calls.moveFile(moved.path, moved.temporary); }).done())
        {
            const auto name = QFileInfo(moved.path).fileName();
            const auto picture = std::ranges::find(m_Pictures, name, &Picture::name);
            if (picture != m_Pictures.end() && hasContent(moved.temporary, picture->media->record(), nullptr))
            {
                std::ignore = m_Calls.removeByName(moved.temporary);
                return;
            }
            // If that name is in use again, it stays in the temporary folder, which is reported then.
            if (!patiently([&] { return m_Calls.moveFile(moved.temporary, moved.path); }).done())
            {
                return;
            }
        }
        if (m_Calls.present(moved.path) != std::optional(false))
        {
            m_Report.uncertainFiles.push_back(moved.path);
        }
    }

    /// Deletes only what was created here. A folder with anything else in it stays.
    void settle()
    {
        if (!m_Report.replaced() && !m_Temporary.isEmpty())
        {
            for (const auto& file : m_Files)
            {
                std::ignore = m_Calls.removeByName(file);
            }
            for (const auto& moved : m_Moved)
            {
                takeBack(moved);
            }
            std::ignore = m_Calls.removeFolder(m_Temporary);
            if (m_Calls.present(m_Temporary) != std::optional(false))
            {
                m_Report.temporaryFile = m_Temporary;
            }
        }
        if (!m_Recorded.isEmpty() && m_Report.temporaryFile.isEmpty())
        {
            std::ignore = detail::forgetLeftover(m_Calls, m_Path, m_Recorded);
        }
        const auto record = detail::leftoverRecordPath(m_Path);
        m_Report.leftoverRecord = m_Calls.present(record) != std::optional(false) ? record : QString();
    }

    QString m_Path;
    QString m_Parent;
    Targets& m_Targets;
    const std::optional<MediaLoss>& m_Agreed;
    ReplacementCalls& m_Calls;
    const std::atomic_bool& m_Cancelled;
    NativeSaveReport m_Report;
    QString m_Recorded;
    QString m_Temporary; ///< Empty until it was created.
    QStringList m_Files; ///< All that were created in it.
    std::vector<Picture> m_Pictures;
    std::vector<Moved> m_Moved; ///< The ones that have, or could have, their place in the student's folder.
    bool m_IsThere = false;     ///< The student chose an empty folder.
    bool m_Refused = false;
    CallAnswer m_Names;
    bool m_Synced = true;
};

/// The different files of a sequence.
std::vector<Picture> picturesOf(const MediaExportRequest& request, const std::vector<std::unique_ptr<StoredMedia>>& media)
{
    const auto& stored = *request.stored;
    std::vector<StoredReference> references;
    references.reserve(stored.references.size());
    for (const auto& reference : stored.references)
    {
        references.push_back({.media = reference.index, .name = reference.media.name});
    }
    const auto named = storedMediaNames(references); // The names in a project are right already. This says so for sure.
    std::vector<Picture> result;
    QSet<std::pair<int, QString>> known;
    for (std::size_t i = 0; i < named.size(); ++i)
    {
        // A name that differs only in its case can be the same file on this drive, so it counts as the same one.
        const std::pair key{named[i].media, named[i].name.normalized(QString::NormalizationForm_C).toCaseFolded()};
        if (!known.contains(key))
        {
            known.insert(key);
            auto& picture = result.emplace_back(Picture{.reference = static_cast<int>(i), .name = named[i].name, .media = media[i].get()});
            const auto& record = stored.references[i].media.record;
            if (record.damage != MediaDamage::Record && !record.digest.isEmpty())
            {
                picture.digest = record.digest;
            }
            else
            {
                picture.document = request.document;
                picture.saveId = stored.saveId;
            }
        }
    }
    return result;
}

} // namespace

detail::DriveSpace detail::driveSpace(const QString& folder)
{
    const QStorageInfo storage(folder);
    // Some network drives say nothing, or only zeros.
    if (!storage.isValid() || !storage.isReady() || storage.bytesTotal() <= 0)
    {
        return {};
    }
    constexpr qint64 LARGEST_ON_FAT = (qint64{4} * 1024 * 1024 * 1024) - 1;
    const auto type = storage.fileSystemType().toUpper();
    const bool fat = type == "VFAT" || type == "MSDOS" || type == "FAT32" || type == "FAT";
    return {.free = storage.bytesAvailable(), .largestFile = fat ? std::optional(LARGEST_ON_FAT) : std::nullopt};
}

QString suggestedMediaName(const StoredDocumentMedia& stored, int reference)
{
    constexpr qsizetype LONGEST_ENDING = 32; // A longer one is no ending that a program knows.
    const std::vector<StoredReference> original{{.media = 0, .name = stored.references.at(static_cast<std::size_t>(reference)).media.name}};
    auto name = storedMediaNames(original).front().name;
    if (name.startsWith('.'))
    {
        name.replace(0, 1, '_');
    }
    const auto dot = name.lastIndexOf('.');
    const bool hasEnding = dot > 0 && name.sliced(dot).toUtf8().size() <= LONGEST_ENDING;
    auto base = hasEnding ? name.first(dot) : name;
    auto ending = hasEnding ? name.sliced(dot) : QString();
    while (base.size() > 1 && base.toUtf8().size() + ending.toUtf8().size() > LONGEST_TARGET_NAME)
    {
        base.chop(base.size() > 2 && base.back().isLowSurrogate() ? 2 : 1);
    }
    while (base.size() > 1 && (base.endsWith(' ') || base.endsWith('.')))
    {
        base.chop(1);
    }
    name = base + ending;
    if (isProjectFileName(name))
    {
        name.replace(name.lastIndexOf('.'), 1, '_');
    }
    if (isSaveHelperName(name))
    {
        name.back() = '_';
    }
    return name;
}

NativeSaveReport detail::exportMedia(const MediaExportRequest& request,
                                     int reference,
                                     const QString& path,
                                     const MediaExportOptions& options,
                                     ReplacementCalls& calls,
                                     const AskSpace& space)
{
    const auto* const cancelled = request.cancelled.get();
    const auto place = filePlace(path);
    if (!isPossibleTarget(path) || !isPossibleTarget(place) || !QFileInfo(QFileInfo(place).path()).isDir())
    {
        return refused(place, NativeSaveRefusal::InvalidTarget, "The file cannot have this name.");
    }
    Targets targets(request, path);
    if (auto stopped = targets.look(path, cancelled))
    {
        return *std::move(stopped);
    }
    auto opened = open(request, place);
    if (auto* const report = std::get_if<NativeSaveReport>(&opened))
    {
        return std::move(*report);
    }
    auto& media = *std::get<0>(opened).at(static_cast<std::size_t>(reference));
    const auto damage = media.damage();
    if (auto unusable = checkStored(place, media, reference))
    {
        return *std::move(unusable);
    }
    if (auto full = checkSpace(place, space(QFileInfo(place).path()), media.size(), media.size()))
    {
        return *std::move(full);
    }
    Progress progress(options.progress, 2 * media.size());
    using enum MediaLoss::Kind;
    // A picture of a sequence is different: the sequence can be copied without it.
    const bool isAlone = request.stored->references.size() == 1;
    const auto digest = media.record().digest;
    const bool isAgreedVideo = options.agreed && options.agreed->kind == WrongBytes && options.agreed->digest == digest;
    const auto agreed = isAgreedVideo ? options.agreed->damagedBlocks : std::vector<qint64>{};
    MediaContent content(media, reference, isAlone ? &agreed : nullptr, progress);
    NativeSaveOptions saving;
    saving.expectation = {.targets = {}, .consent = options.consent, .nameChosen = options.nameChosen};
    saving.mayReplace = [&targets](const QString& target)
    {
        return targets.lookAgain(target);
    };
    saving.sessionHasChanges = []
    {
        return true; // The project still has the media, so a copy that nobody can use goes.
    };
    auto report = replaceFile(content, path, saving, calls, cancelled);
    report.damage = *damage;
    const auto firstDamaged = report.damage ? report.damage->block : std::nullopt;
    if (!content.damagedBlocks().empty() && (report.replaced() || report.outcome == Outcome::Unclear))
    {
        report.loss = MediaLoss{.kind = WrongBytes, .missing = {}, .copied = 0, .damagedBlocks = content.damagedBlocks(), .digest = digest};
        report.outcome = report.outcome == Outcome::Saved ? Outcome::SavedWithLoss : report.outcome;
    }
    else if (isAlone && media.failure() == MediaFailure::None && firstDamaged && report.problem &&
             report.problem->writing == Failure::MediaDamaged)
    {
        // The rest too, so that the student is asked only once, and knows all of it.
        MediaLoss offer{.kind = WrongBytes, .missing = {}, .copied = 0, .damagedBlocks = {}, .digest = digest};
        const auto note = [&](qint64 index, const StoredMedia::Block& block)
        {
            if (block.damaged)
            {
                offer.damagedBlocks.push_back(index);
            }
        };
        try
        {
            readMedia(media, reference, DamagedBlocks::Give, progress, *cancelled, note, firstDamaged.value_or(0));
            report.possible = std::move(offer);
        }
        catch (const NativeWriteError& error)
        {
            const auto stopped = failed(place, error);
            report.outcome = stopped.outcome;
            report.problem = stopped.problem;
        }
    }
    return report;
}

NativeSaveReport detail::exportPictures(const MediaExportRequest& request,
                                        const QString& folder,
                                        const MediaExportOptions& options,
                                        ReplacementCalls& calls,
                                        const AskSpace& space)
{
    const auto* const cancelled = request.cancelled.get();
    const auto place = filePlace(folder);
    if (place.isEmpty() || !isPossibleTarget(place) || !QFileInfo(QFileInfo(place).path()).isDir())
    {
        return refused(place, NativeSaveRefusal::InvalidTarget, "The folder cannot have this name.");
    }
    Targets targets(request, place);
    if (auto stopped = targets.look(place, cancelled))
    {
        return *std::move(stopped);
    }
    auto opened = open(request, place);
    if (auto* const report = std::get_if<NativeSaveReport>(&opened))
    {
        return std::move(*report);
    }
    const auto& media = std::get<0>(opened);
    const auto all = picturesOf(request, media);
    std::vector<Picture> pictures; // The ones that nothing is known about.
    qint64 total = 0;
    qint64 largest = 0;
    bool isRefused = false;
    for (const auto& picture : all)
    {
        auto unusable = checkStored(place, *picture.media, picture.reference);
        if (unusable && !canBeLeftOut(picture))
        {
            return *std::move(unusable);
        }
        isRefused = isRefused || (unusable && !isAgreed(options.agreed, picture));
        if (!unusable)
        {
            pictures.push_back(picture);
            total += picture.media->size();
            largest = (std::max)(largest, picture.media->size());
        }
    }
    if (isRefused || pictures.empty())
    {
        Progress reading(options.progress, total);
        return offerTheOthers(place, all, 0, reading, *cancelled);
    }
    if (auto full = checkSpace(place, space(Targets::isFolder(place) ? place : QFileInfo(place).path()), total, largest))
    {
        return *std::move(full);
    }
    Progress progress(options.progress, 2 * total);
    NativeSaveReport report;
    std::exception_ptr thrown;
    try
    {
        if (!Targets::isFolder(place))
        {
            requireUnprotectedDestination(place, cancelled);
        }
        withSaveDestinationLockOnly(place,
                                    [&](const QString& target)
                                    {
                                        try
                                        {
                                            report =
                                                FolderWriter(QDir::fromNativeSeparators(target), targets, options.agreed, calls, *cancelled)
                                                    .write(pictures, progress);
                                        }
                                        catch (...)
                                        {
                                            thrown = std::current_exception();
                                        }
                                    });
    }
    catch (const SaveDestinationError& error)
    {
        return refused(place, NativeSaveRefusal::Busy, error.what());
    }
    catch (const ProtectedDestinationError& error)
    {
        auto stopped = refused(place, NativeSaveRefusal::Protected, error.what());
        stopped.check = error.reason();
        return stopped;
    }
    catch (const ProjectError& error)
    {
        auto stopped = failed(place, Step::Target, error.what());
        if (cancelled->load())
        {
            stopped.outcome = Outcome::Cancelled;
            stopped.problem.reset();
        }
        return stopped;
    }
    if (thrown)
    {
        std::rethrow_exception(thrown);
    }
    const auto culprit = std::ranges::find_if(
        all,
        [&](const Picture& picture)
        { return report.problem && report.problem->media == std::optional(picture.reference) && canBeLeftOut(picture); });
    if (culprit != all.end())
    {
        // What the writer could not delete must still be known.
        auto offer = offerTheOthers(place, all, static_cast<std::size_t>(culprit - all.begin()) + 1, progress, *cancelled);
        offer.temporaryFile = std::move(report.temporaryFile);
        offer.leftoverRecord = std::move(report.leftoverRecord);
        return offer;
    }
    MediaLoss loss{.kind = MediaLoss::Kind::MissingPictures};
    for (const auto& picture : all)
    {
        report.damage = report.damage ? report.damage : *picture.media->damage();
        if (picture.media->failure() == MediaFailure::None)
        {
            ++loss.copied;
        }
        else
        {
            loss.missing.push_back(missing(picture));
        }
    }
    if (!loss.missing.empty() && report.replaced())
    {
        report.loss = std::move(loss);
        report.outcome = report.outcome == Outcome::Saved ? Outcome::SavedWithLoss : report.outcome;
    }
    return report;
}

NativeSaveReport exportMedia(const MediaExportRequest& request, int reference, const QString& path, const MediaExportOptions& options)
{
    return detail::exportMedia(request, reference, path, options, detail::systemReplacementCalls());
}

NativeSaveReport exportPictures(const MediaExportRequest& request, const QString& folder, const MediaExportOptions& options)
{
    return detail::exportPictures(request, folder, options, detail::systemReplacementCalls());
}

} // namespace motrack
