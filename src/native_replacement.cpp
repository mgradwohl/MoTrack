#include "native_replacement.hpp"

#include "local_media_path.hpp"
#include "native_contents.hpp"
#include "native_leftover_record.hpp"
#include "native_replacement_calls.hpp"
#include "paired_save.hpp"
#include "save_observation.hpp"
#include "stored_media.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QUuid>

#include <algorithm>
#include <exception>
#include <expected>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{
namespace
{

using detail::CallAnswer;
using detail::CallResult;
using detail::IfExists;
using detail::ReplacementCalls;
using detail::ReplacementWay;
using Outcome = NativeSaveOutcome;
using Step = NativeSaveStep;

/// How often something is tried again that another program can get in the way of.
constexpr int ATTEMPTS = 3;

/// Another MoTrack can have the target's lock for a moment, when it keeps or deletes a leftover. So a save waits half a second.
constexpr int LOCK_WAITS = 20;
constexpr unsigned long LOCK_WAIT_MS = 25;

bool isCancelled(const std::atomic_bool* cancelled)
{
    return cancelled != nullptr && cancelled->load();
}

/// A small new file next to the target, for a moment. `path` gets its name.
detail::OpenedFile createRandom(ReplacementCalls& calls, const QString& folder, ReplacementCalls::NewFile kind, QString& path)
{
    for (int attempt = 1;; ++attempt)
    {
        path = QDir(folder).filePath(detail::randomTemporaryName());
        auto file = calls.create(path, kind);
        if (file || file.error().result != CallResult::Exists || attempt == ATTEMPTS)
        {
            return file;
        }
    }
}

// ---- What the drive can do

struct DriveWays
{
    bool deletesOnClose = false;
    std::optional<ReplacementWay> existing; ///< For a target that exists.
    std::optional<ReplacementWay> fresh;    ///< For one that does not.
};

/// The way after one that the drive does not have. Nothing if there is no other one.
std::optional<ReplacementWay> nextWay(const ReplacementCalls& calls, ReplacementWay way, bool exists)
{
    using enum ReplacementWay;
    if (calls.hasOlderWays())
    {
        return way == Rename ? std::optional(PlainRename) : way == PlainRename ? std::optional(ByName) : std::nullopt;
    }
    return way == Rename && !exists ? std::optional(Placeholder) : std::nullopt;
}

/// Tries the calls with two small files next to the target. It deletes them, and a killed process can leave them.
class DriveProbe
{
  public:
    DriveProbe(ReplacementCalls& calls, QString folder) : m_Calls(calls), m_Folder(std::move(folder))
    {}

    std::expected<DriveWays, CallAnswer> run()
    {
        for (int attempt = 1;; ++attempt)
        {
            auto ways = once(true);
            // Another program, such as a virus scanner, can have opened a new file for a moment.
            if (ways || ways.error().result != CallResult::Blocked || attempt == ATTEMPTS)
            {
                return ways;
            }
        }
    }

  private:
    static constexpr QByteArrayView FIRST{"MoTrack tries this drive: new."};
    static constexpr QByteArrayView SECOND{"MoTrack tries this drive: old."};

    /// Removes both files again. Their names are random, and their content says whose they are.
    struct Files
    {
        explicit Files(ReplacementCalls& system) : calls(system)
        {}
        ~Files()
        {
            if (moving)
            {
                std::ignore = calls.remove(*moving, movingPath);
                moving.reset();
            }
            for (const auto& path : {movingPath, otherPath})
            {
                if (const auto bytes = read(path); bytes == FIRST || bytes == SECOND)
                {
                    std::ignore = calls.removeByName(path);
                }
            }
        }
        Files(const Files&) = delete;
        Files& operator=(const Files&) = delete;
        Files(Files&&) = delete;
        Files& operator=(Files&&) = delete;

        static QByteArray read(const QString& path)
        {
            QFile file(path);
            return !path.isEmpty() && QFileInfo(path).isFile() && file.open(QIODevice::ReadOnly) ? file.read(2 * FIRST.size())
                                                                                                 : QByteArray();
        }

        ReplacementCalls& calls;
        std::unique_ptr<QFile> moving;
        QString movingPath;
        QString otherPath;
    };

    CallAnswer create(std::unique_ptr<QFile>& file, QString& path, bool deletedOnClose, QByteArrayView content)
    {
        auto made = createRandom(m_Calls, m_Folder, {.deletedOnClose = deletedOnClose, .privately = true}, path);
        if (!made)
        {
            path.clear();
            return made.error();
        }
        file = std::move(*made);
        if (file->write(content.data(), content.size()) != content.size())
        {
            return {.result = CallResult::Failed, .error = 0, .cause = file->errorString()};
        }
        return {};
    }

    CallAnswer rename(ReplacementWay way, Files& files, const QString& to, IfExists exists)
    {
        auto result = way == ReplacementWay::Rename ? m_Calls.rename(*files.moving, files.movingPath, to, exists)
                                                    : m_Calls.plainRename(*files.moving, files.movingPath, to, exists);
        if (result.done())
        {
            files.movingPath = to;
        }
        return result;
    }

    std::expected<DriveWays, CallAnswer> once(bool tryDeletion)
    {
        using enum ReplacementWay;
        DriveWays ways;
        Files files(m_Calls);
        if (tryDeletion)
        {
            auto made = create(files.moving, files.movingPath, true, FIRST);
            if (made.done())
            {
                made = m_Calls.keep(*files.moving);
            }
            if (made.result == CallResult::NotSupported)
            {
                return once(false); // Closing the file deletes it, if it was created.
            }
            if (!made.done())
            {
                return std::unexpected(made);
            }
            ways.deletesOnClose = true;
        }
        else if (auto made = create(files.moving, files.movingPath, false, FIRST); !made.done())
        {
            return std::unexpected(made);
        }
        std::unique_ptr<QFile> other;
        if (auto made = create(other, files.otherPath, false, SECOND); !made.done())
        {
            return std::unexpected(made);
        }
        other.reset();

        std::vector<ReplacementWay> handleWays{Rename};
        if (m_Calls.hasOlderWays())
        {
            handleWays.push_back(PlainRename);
        }
        // A new name first: the call must refuse one that exists, and then work for a free one.
        for (const auto way : handleWays)
        {
            auto refused = rename(way, files, files.otherPath, IfExists::Refuse);
            if (refused.result == CallResult::NotSupported)
            {
                continue;
            }
            if (refused.done())
            {
                break; // It replaced the file, so this drive ignores what it was asked. The other ways could do the same.
            }
            if (refused.result != CallResult::Exists)
            {
                return std::unexpected(refused);
            }
            auto moved = rename(way, files, QDir(m_Folder).filePath(detail::randomTemporaryName()), IfExists::Refuse);
            if (!moved.done())
            {
                return std::unexpected(moved);
            }
            ways.fresh = way;
            break;
        }
        for (const auto way : handleWays)
        {
            auto replaced = rename(way, files, files.otherPath, IfExists::Replace);
            if (replaced.done())
            {
                ways.existing = way;
                break;
            }
            if (replaced.result != CallResult::NotSupported)
            {
                return std::unexpected(replaced);
            }
        }
        if (m_Calls.hasOlderWays())
        {
            ways.existing = ways.existing.value_or(ByName);
            ways.fresh = ways.fresh.value_or(ByName);
        }
        else if (!ways.fresh && ways.existing)
        {
            ways.fresh = Placeholder;
        }
        // Whether the file is still there after it was closed shows that the deletion on close was really turned off.
        const bool here = ways.existing == ByName || files.movingPath == files.otherPath;
        files.moving.reset();
        if (!here || Files::read(files.movingPath) != FIRST)
        {
            if (tryDeletion && ways.deletesOnClose)
            {
                return once(false);
            }
            return std::unexpected(CallAnswer{.result = CallResult::Failed, .error = 0, .cause = {}});
        }
        return ways;
    }

    ReplacementCalls& m_Calls;
    QString m_Folder;
};

// ---- What the target is

enum class Likeness : std::uint8_t
{
    Same,
    Different,
    Unknown
};

/// Whether a target that is known as `known` was found. Only complete information makes it the same one.
Likeness compare(const TargetState& known, const TargetState& found)
{
    if (known.kind == TargetState::Kind::Unchecked || found.kind == TargetState::Kind::Unchecked)
    {
        return Likeness::Unknown;
    }
    if (known.kind != found.kind)
    {
        return Likeness::Different;
    }
    if (known.kind == TargetState::Kind::Absent)
    {
        return Likeness::Same;
    }
    if (!known.contents.sha256.isEmpty() && !found.contents.sha256.isEmpty())
    {
        return known.contents == found.contents ? Likeness::Same : Likeness::Different;
    }
    if (known.native && found.native)
    {
        const auto match = matchNativeContents(*known.native, *found.native);
        return match == NativeMatch::Same ? Likeness::Same : match == NativeMatch::Different ? Likeness::Different : Likeness::Unknown;
    }
    return known.native ? Likeness::Different : Likeness::Unknown; // Then it is no version-8 file any more.
}

bool hasUnreadArchive(const NativeContents& contents)
{
    return std::ranges::any_of(contents.archiveDigests, &QByteArray::isEmpty);
}

/// What is at `path` now. If its stamp is still the one of `earlier`, that is the answer, as in `currentReading`. Of a
/// version-8 file, it does not read the media, unless `whole` asks for the checksum of everything.
TargetReading readNow(const QString& path, TargetReading earlier, bool whole, const std::atomic_bool* cancelled)
{
    for (int attempt = 0; attempt < ATTEMPTS; ++attempt)
    {
        const auto before = localFileStamp(path);
        if (before && before == earlier.stamp)
        {
            return earlier;
        }
        earlier = {.state = {.kind = TargetState::Kind::File}, .stamp = before};
        auto& state = earlier.state;
        if (const auto native = readNativeContents(path, cancelled))
        {
            state.native = *native;
        }
        else if (native.error() == NativeContentsFailure::NoAnswer)
        {
            return {};
        }
        if (whole || !state.native || hasUnreadArchive(*state.native))
        {
            auto contents = readFileContents(path, cancelled);
            if (!contents)
            {
                return {};
            }
            state.contents = *std::move(contents);
        }
        // Another file can take the place while this one is read.
        if (!before || localFileStamp(path) == before)
        {
            return earlier;
        }
    }
    return {}; // It changes all the time, so nobody can say what would be replaced.
}

// ---- The save

/// The new file until it has the target's name.
struct TemporaryFile
{
    QString path;
    std::unique_ptr<QFile> file; ///< The only handle. Nothing before the first use, and once `ByName` was tried.
    bool deletedOnClose = false;
    bool complete = false; ///< Written, checked and on the drive.

    [[nodiscard]] bool used() const
    {
        return !path.isEmpty();
    }
    /// Whether its name leads to it. Nothing if that cannot be said.
    [[nodiscard]] std::optional<bool> inPlace() const
    {
        const auto own = file ? localFileIdentity(*file) : std::nullopt;
        return own ? std::optional(localFileIdentity(path) == own) : std::nullopt;
    }
};

/// A version-8 file.
class ProjectContent final : public detail::ReplacementContent
{
  public:
    ProjectContent(NativeSave save, const NativeSaveOptions& options, const detail::NativeWriting& writing)
        : m_Save(std::move(save)), m_Options(options), m_Writing(writing)
    {}

    [[nodiscard]] std::string what() const override
    {
        return "project file";
    }
    [[nodiscard]] bool canBeCalled(const QString& path) const override
    {
        return path.endsWith(".motrack", Qt::CaseInsensitive);
    }
    void write(QFile& output, const Writing& to, const std::atomic_bool* cancelled) override
    {
        auto writing = m_Options.writing;
        writing.readMediaBack = writing.readMediaBack || (to.replacesKnownFile && hasStoredMedia());
        auto content = m_Writing;
        content.saveId = to.id;
        m_Save.destination = to.path;
        m_File = detail::writeNativeFile(output, m_Save, writing, content, cancelled);
        m_Save = {}; // Its media can be in the target, which must be closed on some drives.
        if (writing.readMediaBack && !m_File->mediaReadBack())
        {
            throw NativeWriteError(NativeWriteFailure::CheckFailed, "The media in the new project file was not checked.");
        }
    }
    [[nodiscard]] bool isIn(const QString& path, const std::atomic_bool* cancelled) const override
    {
        return m_File && readNativeContents(path, cancelled) == m_File->contents();
    }
    [[nodiscard]] bool isWholeIn(const QString& path) const override
    {
        return m_File && hasAllMedia(path, *m_File);
    }
    [[nodiscard]] std::optional<NativeContents> native() const override
    {
        return m_File ? std::optional(m_File->contents()) : std::nullopt;
    }
    [[nodiscard]] std::optional<CheckedNativeFile> take()
    {
        return std::move(m_File);
    }

  private:
    [[nodiscard]] bool hasStoredMedia() const
    {
        return std::ranges::any_of(m_Save.media, [](const MediaToSave& media) { return std::holds_alternative<MediaInProject>(media); });
    }

    [[nodiscard]] static bool hasAllMedia(const QString& path, const CheckedNativeFile& written)
    {
        std::vector<ExpectedMedia> expected;
        for (const auto& record : written.media())
        {
            if (!record.missing)
            {
                expected.push_back({.record = record, .name = QStringLiteral("media")});
            }
        }
        auto file = detail::openProjectFile(path); // Without the wait for the end of this save.
        if (!file)
        {
            return false;
        }
        auto opened = detail::openStoredMedia(std::move(*file), path, written.contents().saveId, expected);
        if (opened.state != StoredMediaState::SameVersion || opened.media.size() != expected.size())
        {
            return false;
        }
        QByteArray buffer(MEDIA_BLOCK_BYTES, Qt::Uninitialized);
        return std::ranges::all_of(opened.media,
                                   [&buffer](const auto& media)
                                   {
                                       qint64 total = 0;
                                       for (auto count = media->read(buffer.data(), buffer.size()); count > 0;
                                            count = media->read(buffer.data(), buffer.size()))
                                       {
                                           total += count;
                                       }
                                       return media->failure() == MediaFailure::None && total == media->size();
                                   });
    }

    NativeSave m_Save;
    const NativeSaveOptions& m_Options;
    const detail::NativeWriting& m_Writing;
    std::optional<CheckedNativeFile> m_File;
};

class FileReplacer
{
  public:
    FileReplacer(detail::ReplacementContent& content,
                 QString destination,
                 const NativeSaveOptions& options,
                 ReplacementCalls& calls,
                 const std::atomic_bool* cancelled)
        : m_Content(content), m_Destination(std::move(destination)), m_Options(options), m_Calls(calls), m_Cancelled(cancelled)
    {}

    NativeSaveReport run()
    {
        const auto& path = m_Destination;
        const auto physical = path.isEmpty() ? QString() : physicalLocalFilePath(path);
        m_Report.path = QDir::fromNativeSeparators(physical);
        // A link's name says nothing about the file that a save would replace.
        const auto refuseTarget = [this]
        {
            refuse(NativeSaveRefusal::InvalidTarget, "The " + m_Content.what() + " cannot have this name.");
        };
        if (!m_Content.canBeCalled(path) || !m_Content.canBeCalled(physical) || !QFileInfo(QFileInfo(physical).path()).isDir())
        {
            refuseTarget();
            return std::move(m_Report);
        }
        m_Name = QFileInfo(path).absoluteFilePath();
        bool locked = false;
        std::exception_ptr thrown;
        try
        {
            const auto save = [&](const QString& target)
            {
                locked = true;
                if (!m_Content.canBeCalled(target)) // The link leads elsewhere by now.
                {
                    refuseTarget();
                    return;
                }
                try
                {
                    saveTo(target);
                }
                catch (...)
                {
                    thrown = std::current_exception();
                }
                settle();
                finishRecord();
            };
            for (int waits = 0;; ++waits)
            {
                try
                {
                    // It also refuses a protected target and one that an interrupted paired save still needs.
                    withSaveDestinationLock(path, m_Cancelled, save);
                    break;
                }
                catch (const SaveDestinationError& error)
                {
                    if (locked || error.conflict() != SaveDestinationConflict::Busy || waits == LOCK_WAITS)
                    {
                        throw;
                    }
                    QThread::msleep(LOCK_WAIT_MS); // The next try notices a cancellation.
                }
            }
        }
        catch (const SaveDestinationError& error)
        {
            refuse(error.conflict() == SaveDestinationConflict::Busy ? NativeSaveRefusal::Busy : NativeSaveRefusal::PendingRecovery,
                   error.what());
        }
        catch (const ProtectedDestinationError& error)
        {
            refuseProtected(error);
        }
        catch (const std::exception& error)
        {
            if (locked)
            {
                throw;
            }
            if (isCancelled(m_Cancelled))
            {
                m_Report.outcome = Outcome::Cancelled;
            }
            else
            {
                fail(Step::Target, error.what());
            }
        }
        if (thrown && !m_Report.replaced())
        {
            std::rethrow_exception(thrown);
        }
        return std::move(m_Report);
    }

  private:
    // ---- The report. Each function returns false, so that its caller can stop with it.

    bool fail(Step step, std::string message, const CallAnswer& answer = {})
    {
        m_Report.outcome = Outcome::Failed;
        m_Report.problem = NativeSaveProblem{.step = step, .message = std::move(message), .cause = answer.cause, .error = answer.error};
        return false;
    }
    bool refuse(NativeSaveRefusal refusal, std::string message, const CallAnswer& answer = {})
    {
        fail(Step::Target, std::move(message), answer);
        m_Report.outcome = Outcome::Refused;
        m_Report.refusal = refusal;
        return false;
    }
    bool refuseProtected(const ProtectedDestinationError& error)
    {
        m_Report.check = error.reason();
        return refuse(NativeSaveRefusal::Protected, error.what());
    }
    bool conflict(TargetChange change)
    {
        m_Report.outcome = Outcome::Conflict;
        m_Report.conflict = TargetConflict{.target = model::SaveTarget::Native, .path = m_Path, .change = change, .found = m_Reading.state};
        return false;
    }
    /// Only before the replacement starts.
    bool goesOn()
    {
        if (isCancelled(m_Cancelled))
        {
            m_Report.outcome = Outcome::Cancelled;
            return false;
        }
        return true;
    }

    void saveTo(const QString& physical)
    {
        // On Windows, a missing file has another spelling than an existing one. A consent compares the paths.
        m_Path = QDir::fromNativeSeparators(physical);
        m_Report.path = m_Path;
        m_Folder = QFileInfo(m_Path).path();
        m_Place = detail::filePlace(m_Path);
        if (!goesOn() || !look(m_Cancelled) || !accept() || !checkRecord() || !findWays() || !goesOn() || !writeTemporary() || !goesOn())
        {
            return; // That was the last point where the save can be cancelled.
        }
        replace();
    }

    // ---- The target: steps 1 and 5

    [[nodiscard]] bool targetExists() const
    {
        return m_Reading.state.kind == TargetState::Kind::File;
    }

    [[nodiscard]] std::vector<TargetState> knownStates() const
    {
        const auto& targets = m_Options.expectation.targets;
        return targets ? targets->known(model::SaveTarget::Native, m_Name, m_Place) : std::vector<TargetState>{};
    }

    /// Opens the target and finds out what it is. It stays open until it is replaced.
    bool look(const std::atomic_bool* cancelled)
    {
        const auto hasChecksum = [](const TargetState& state)
        {
            return !state.contents.sha256.isEmpty();
        };
        const bool whole = std::ranges::any_of(knownStates(), hasChecksum) ||
                           std::ranges::any_of(m_Options.expectation.consent, hasChecksum, &TargetConflict::found);
        auto earlier = std::exchange(m_Reading, {});
        for (int attempt = 0; attempt < ATTEMPTS; ++attempt)
        {
            if (detail::filePlace(m_Path) != m_Place)
            {
                m_Reading = {};
                return conflict(TargetChange::Changed); // A link is in the way now.
            }
            auto target = m_Calls.openTarget(m_Path);
            if (!target)
            {
                m_Old.reset();
                if (target.error().result == CallResult::Missing)
                {
                    m_Reading = {.state = {.kind = TargetState::Kind::Absent}};
                    return true;
                }
                return target.error().result == CallResult::Blocked
                           ? refuse(NativeSaveRefusal::InUse, "Another program is using the " + m_Content.what() + '.', target.error())
                           : refuse(NativeSaveRefusal::Unopenable, "The file that would be replaced cannot be opened.", target.error());
            }
            m_Old = std::move(*target);
            if (m_Calls.readOnly(m_Path, *m_Old))
            {
                return refuse(NativeSaveRefusal::ReadOnly, "The " + m_Content.what() + " is read-only.");
            }
            m_Reading = readNow(m_Path, std::move(earlier), whole, cancelled);
            if (isCancelled(cancelled))
            {
                return goesOn();
            }
            // The path must lead to the file that is open here.
            const auto open = localFileIdentity(*m_Old);
            if (!open || !m_Reading.stamp || m_Reading.stamp->identity == *open)
            {
                return true;
            }
            earlier = m_Reading;
        }
        m_Reading = {};
        return true;
    }

    /// Whether this session may replace what `look` found.
    bool accept()
    {
        using enum TargetState::Kind;
        const auto& found = m_Reading.state;
        const auto& expectation = m_Options.expectation;
        const bool first = !m_First;
        if (first)
        {
            m_First = found;
        }
        if (found.kind == Unchecked)
        {
            return conflict(TargetChange::Unchecked);
        }
        // Everything was prepared for a new file, and for what is known about it. So all starts again, also with consent.
        if (found.kind == File && m_First->kind == Absent)
        {
            return conflict(TargetChange::Changed);
        }
        if (!first && compare(*m_First, found) == Likeness::Same)
        {
            return true;
        }
        const auto known = knownStates();
        if (known.empty() && first && (found.kind == Absent || expectation.nameChosen))
        {
            return true;
        }
        bool comparable = false;
        bool uncertain = false;
        for (const auto& state : known)
        {
            const auto likeness = compare(state, found);
            if (likeness == Likeness::Same)
            {
                return true;
            }
            comparable = comparable || state.kind != Unchecked;
            uncertain = uncertain || (state.kind != Unchecked && likeness == Likeness::Unknown);
        }
        const bool agreed = std::ranges::any_of(expectation.consent,
                                                [&](const TargetConflict& consent)
                                                {
                                                    return consent.target == model::SaveTarget::Native && consent.path == m_Path &&
                                                           compare(consent.found, found) == Likeness::Same;
                                                });
        if (agreed || (found.kind == Absent && expectation.nameChosen))
        {
            return true;
        }
        if (found.kind == Absent)
        {
            return conflict(TargetChange::Deleted);
        }
        return conflict(!known.empty() && (!comparable || uncertain) ? TargetChange::Unchecked : TargetChange::Changed);
    }

    // ---- Steps 1 to 3: the new file

    bool findWays()
    {
        const auto ways = DriveProbe(m_Calls, m_Folder).run();
        if (!ways)
        {
            return fail(Step::Drive, "MoTrack could not find out how to replace files in this folder.", ways.error());
        }
        m_Ways = *ways;
        return true;
    }

    /// Whether the session had a file here, also if it is gone: a reader can still have it open.
    [[nodiscard]] bool replacesKnownFile() const
    {
        return targetExists() ||
               std::ranges::any_of(knownStates(), [](const TargetState& state) { return state.kind == TargetState::Kind::File; });
    }

    // ---- The record of leftovers. Its entry is on the drive before the temporary file is created.

    bool failRecord(const detail::LeftoverRecordError& error)
    {
        if (error.busy)
        {
            return goesOn() && refuse(NativeSaveRefusal::Busy, error.message, error.answer);
        }
        m_Report.recordProblem = error.unusable;
        return error.unusable ? refuse(NativeSaveRefusal::Leftovers, error.message, error.answer)
                              : fail(Step::Record, error.message, error.answer);
    }

    /// Before any work: a record that cannot be used stops the save.
    bool checkRecord()
    {
        const auto found = detail::readLeftoverRecord(m_Calls, m_Path, m_Cancelled);
        return found ? true : failRecord(found.error());
    }

    /// Also removes the entries of files that are surely gone, for example because Windows has deleted them on close.
    bool record(const QString& name, const QUuid& saveId)
    {
        const auto changed = detail::changeLeftoverRecord(
            m_Calls,
            m_Path,
            [&](detail::LeftoverEntries& entries)
            {
                std::erase_if(entries,
                              [this](const detail::LeftoverEntry& entry)
                              { return m_Calls.present(QDir(m_Folder).filePath(entry.name)) == std::optional(false); });
                entries.push_back({.name = name, .saveId = saveId});
            },
            m_Cancelled);
        return changed ? true : failRecord(changed.error());
    }

    /// The entry stays while the file could still be there. An entry without a file does no harm.
    void finishRecord()
    {
        const auto path = detail::leftoverRecordPath(m_Path);
        if (!m_Recorded.isEmpty() && (m_NameIsForeign || m_Calls.present(QDir(m_Folder).filePath(m_Recorded)) == std::optional(false)))
        {
            try
            {
                std::ignore = detail::forgetLeftover(m_Calls, m_Path, m_Recorded);
            }
            catch (const std::exception&) // NOLINT(bugprone-empty-catch) The save is finished, whatever happens here.
            {}
        }
        m_Report.leftoverRecord = m_Calls.present(path) != std::optional(false) ? path : QString();
    }

    bool createTemporary()
    {
        for (int attempt = 1;; ++attempt)
        {
            m_Recorded = detail::randomTemporaryName();
            m_SaveId = QUuid::createUuid();
            if (!record(m_Recorded, m_SaveId))
            {
                return false;
            }
            const auto path = QDir(m_Folder).filePath(m_Recorded);
            auto file = m_Calls.create(path, {.deletedOnClose = m_Ways.deletesOnClose, .privately = m_Old != nullptr});
            if (file)
            {
                m_Temporary.path = path;
                m_Temporary.file = std::move(*file);
                m_Temporary.deletedOnClose = m_Ways.deletesOnClose;
                // The target's lock shows a running save too. This one also counts if the target has another name by now.
                std::ignore = m_Calls.claim(*m_Temporary.file);
                return true;
            }
            const bool taken = file.error().result == CallResult::Exists;
            m_NameIsForeign = taken;
            if (!taken || attempt == ATTEMPTS)
            {
                return fail(Step::Create, "The new " + m_Content.what() + " could not be created.", file.error());
            }
            std::ignore = detail::forgetLeftover(m_Calls, m_Path, m_Recorded);
            m_NameIsForeign = false;
        }
    }

    bool writeTemporary()
    {
        if (!createTemporary())
        {
            return false;
        }
        try
        {
            m_Content.write(*m_Temporary.file, {.path = m_Path, .id = m_SaveId, .replacesKnownFile = replacesKnownFile()}, m_Cancelled);
            m_Written = true;
        }
        catch (const NativeWriteError& error)
        {
            if (error.failure() == NativeWriteFailure::Cancelled)
            {
                m_Report.outcome = Outcome::Cancelled;
                return false;
            }
            fail(Step::Write, error.what());
            m_Report.problem->cause = error.cause();
            m_Report.problem->writing = error.failure();
            m_Report.problem->media = error.media();
            if (error.failure() == NativeWriteFailure::Refused)
            {
                m_Report.outcome = Outcome::Refused;
                m_Report.refusal = NativeSaveRefusal::Project;
            }
            return false;
        }
        if (m_Old)
        {
            m_Calls.takeRights(*m_Temporary.file, *m_Old);
        }
        const auto synced = m_Calls.sync(*m_Temporary.file);
        if (!synced.done() && synced.result != CallResult::NotSupported)
        {
            return fail(Step::Sync, "The new " + m_Content.what() + " could not be written to the drive.", synced);
        }
        m_Synced = synced.done();
        m_Temporary.complete = true;
        return true;
    }

    // ---- Steps 5 to 7: the replacement

    /// The only code that turns the deletion on close off and that gives the new file the target's name. **In this order:**
    /// with the other one, both files can be lost (measured on Windows). So if the first call does not work, for whatever
    /// reason, the second one is never made.
    CallAnswer moveToTarget(ReplacementWay way, IfExists exists)
    {
        using enum ReplacementWay;
        if (m_Temporary.inPlace() == std::optional(false))
        {
            return {.result = CallResult::Failed, .error = 0, .cause = {}}; // Its name does not lead to the checked file any more.
        }
        m_Moving = true;
        if (m_Temporary.deletedOnClose)
        {
            if (auto kept = m_Calls.keep(*m_Temporary.file); !kept.done())
            {
                kept.result = CallResult::Failed; // No other way can help.
                return kept;
            }
            m_Temporary.deletedOnClose = false;
        }
        switch (way)
        {
        case Rename:
            m_LinksBefore = m_Old ? m_Calls.links(*m_Old) : std::nullopt;
            return m_Calls.rename(*m_Temporary.file, m_Temporary.path, m_Path, exists);
        case PlainRename:
            m_Old.reset();
            return m_Calls.plainRename(*m_Temporary.file, m_Temporary.path, m_Path, exists);
        case ByName:
            m_Old.reset();
            m_Temporary.file.reset();
            return m_Calls.renameByName(m_Temporary.path, m_Path, exists);
        case Placeholder:
            return replacePlaceholder();
        }
        return {.result = CallResult::Failed, .error = 0, .cause = {}};
    }

    /// For a new target, where no rename refuses to overwrite.
    CallAnswer replacePlaceholder()
    {
        auto created = m_Calls.create(m_Path, {.deletedOnClose = false, .privately = true});
        if (!created)
        {
            return created.error();
        }
        auto& empty = **created;
        const auto own = localFileIdentity(empty);
        const auto stillEmpty = [&]
        {
            return (!own || localFileIdentity(m_Path) == own) && QFileInfo(m_Path).isFile() && QFileInfo(m_Path).size() == 0;
        };
        if (!stillEmpty())
        {
            return {.result = CallResult::Exists, .error = 0, .cause = {}};
        }
        auto result = m_Calls.rename(*m_Temporary.file, m_Temporary.path, m_Path, IfExists::Replace);
        if (!result.done() && stillEmpty() && !m_Calls.remove(empty, m_Path).done())
        {
            m_Report.emptyFileLeft = true;
        }
        return result;
    }

    /// Whether this is the file that was written. `false` also if it cannot be read.
    [[nodiscard]] bool hasOurContent(const QString& path, const std::atomic_bool* cancelled = nullptr) const
    {
        return m_Written && m_Content.isIn(path, cancelled);
    }

    /// For a new file that was closed for an earlier try, so that only its content can tell. That can take as long as the copy.
    /// So it is read without a permit, because protecting any file would wait for it. `checked` is the stamp of the good file,
    /// and another call reads the content only if that changed. Under the permit, `checked` must still be right. This can be
    /// cancelled, also if the content is right: a cancelled save replaces nothing.
    bool isStillOurs(std::optional<LocalFileStamp>& checked, const std::optional<CallAnswer>& firstError)
    {
        const auto& path = m_Temporary.path;
        const auto now = localFileStamp(path);
        if (now && now == checked)
        {
            return goesOn();
        }
        const bool ours = couldBePresent(path) && hasOurContent(path, m_Cancelled);
        checked = ours && now && localFileStamp(path) == now ? now : std::nullopt;
        return goesOn() && (ours || fail(Step::Replace,
                                         "The temporary " + m_Content.what() + " cannot be recognised any more.",
                                         firstError.value_or(CallAnswer{})));
    }

    /// Only a clear answer means that it is gone.
    [[nodiscard]] bool couldBePresent(const QString& path) const
    {
        return m_Calls.present(path) != std::optional(false);
    }

    enum class Moved : std::uint8_t
    {
        No,
        Yes,
        Unknown ///< Only the content of the target can tell.
    };
    /// After a call that said anything but "done". Network drives can lose an answer, or repeat a call that worked.
    Moved whereIsIt()
    {
        if (!m_Moving || m_Calls.present(m_Temporary.path) == std::optional(true))
        {
            return Moved::No;
        }
        // Without its name, nothing more can be done with it. So it can be closed, and then also Windows can read it.
        const auto own = m_Temporary.file ? localFileIdentity(*m_Temporary.file) : std::nullopt;
        if (own && localFileIdentity(m_Path) == own)
        {
            return Moved::Yes;
        }
        m_Temporary.file.reset();
        return Moved::Unknown;
    }

    void unclear(const CallAnswer& answer)
    {
        fail(Step::Replace, "Nobody can say whether the " + m_Content.what() + " was replaced.", answer);
        m_Report.outcome = Outcome::Unclear;
        // The next save must not take its own file for the one of somebody else. What was known before stays known.
        if (const auto& targets = m_Options.expectation.targets; targets && m_Content.native())
        {
            targets->add(model::SaveTarget::Native,
                         {.path = m_Name,
                          .place = m_Place,
                          .state = {.kind = TargetState::Kind::File, .contents = {}, .native = m_Content.native()}});
        }
    }

    /// Once the new file was closed, only `ByName` can still be used: nobody can open it again as it was.
    [[nodiscard]] std::optional<ReplacementWay> firstWay(bool exists) const
    {
        if (!m_Temporary.file)
        {
            return ReplacementWay::ByName;
        }
        return exists ? m_Ways.existing : m_Ways.fresh;
    }

    /// Never call it with a permit: a reader can wait for that.
    bool closeReaders()
    {
        try
        {
            if (m_Options.closeReaders)
            {
                m_Options.closeReaders();
            }
            m_ReadersClosed = true;
            return true;
        }
        catch (const std::exception& error)
        {
            return fail(Step::Replace, "The " + m_Content.what() + " is still in use: " + error.what());
        }
    }

    void replace()
    {
        using enum ReplacementWay;
        constexpr int MOST_TRIES = 10;
        bool exists = targetExists();
        auto way = firstWay(exists);
        std::optional<CallAnswer> firstError;
        CallAnswer notSupported;
        std::optional<LocalFileStamp> checked;
        for (int tries = 0; way && tries < MOST_TRIES; ++tries)
        {
            if (exists && (*way == PlainRename || *way == ByName) && !m_ReadersClosed && !closeReaders())
            {
                return;
            }
            if (!m_Temporary.file && !isStillOurs(checked, firstError))
            {
                return;
            }
            CallAnswer answer;
            bool asExpected = false;
            bool unknown = false;
            {
                // The lock of the session comes before the permit, as everywhere (`SessionFiles::replacing`).
                const auto unused = m_Options.mayReplace ? m_Options.mayReplace(m_Path) : std::shared_lock<std::shared_mutex>();
                if (!unused)
                {
                    refuse(NativeSaveRefusal::SessionFile, "A project that is open uses this file.");
                    return;
                }
                std::optional<ReplacementPermit> permit;
                try
                {
                    permit.emplace(m_Path);
                }
                catch (const ProtectedDestinationError& error)
                {
                    refuseProtected(error);
                    return;
                }
                // Normally, this only compares stamps. It reads the content again if the drive has none or if the file changed, and
                // that can be cancelled. It comes before the last look at the target.
                if (!m_Temporary.file && !isStillOurs(checked, firstError))
                {
                    return;
                }
                if (!look(nullptr) || !accept())
                {
                    return;
                }
                if (exists != targetExists())
                {
                    exists = !exists;
                    way = firstWay(exists);
                    continue;
                }
                answer = moveToTarget(*way, exists ? IfExists::Replace : IfExists::Refuse);
                const auto moved = answer.done() ? Moved::Yes : whereIsIt();
                unknown = moved == Moved::Unknown;
                if (moved == Moved::Yes)
                {
                    answer = {};
                }
                if (answer.done())
                {
                    asExpected = finishGuarded([&] { return checkNames(*way); });
                }
            }
            if (unknown) // Without the permit, because it can read the whole file.
            {
                if (!hasOurContent(m_Path))
                {
                    unclear(answer);
                    return;
                }
                answer = {};
                asExpected = finishGuarded([&] { return checkNames(*way); });
            }
            if (answer.done())
            {
                finish(*way, asExpected);
                return;
            }
            if (answer.result == CallResult::NotSupported)
            {
                notSupported = answer;
            }
            else if (!firstError)
            {
                firstError = answer;
            }
            switch (answer.result)
            {
            case CallResult::Exists:
                continue; // Then `look` finds what has appeared.
            case CallResult::NotSupported:
                way = nextWay(m_Calls, *way, exists);
                continue;
            case CallResult::Blocked:
                if (exists && !m_ReadersClosed && m_Options.closeReaders)
                {
                    if (!closeReaders())
                    {
                        return;
                    }
                    continue;
                }
                if (*way == PlainRename)
                {
                    way = ByName;
                    continue;
                }
                break;
            default:
                break;
            }
            fail(Step::Replace, "The " + m_Content.what() + " could not be replaced.", firstError.value_or(answer));
            return;
        }
        if (firstError)
        {
            fail(Step::Replace, "The " + m_Content.what() + " could not be replaced.", *firstError);
            return;
        }
        fail(Step::Replace, "This drive has no safe way to replace the " + m_Content.what() + '.', notSupported);
    }

    // ---- After the replacement. Nothing here makes it a failed save.

    void unexpected(std::string message)
    {
        if (!m_Report.problem)
        {
            m_Report.problem = NativeSaveProblem{.step = Step::Check, .message = std::move(message), .cause = {}};
        }
    }

    template <typename Work> bool finishGuarded(const Work& work)
    {
        try
        {
            return work();
        }
        catch (const std::exception& error)
        {
            unexpected("The saved " + m_Content.what() + " could not be checked: " + error.what());
            return false;
        }
    }

    /// The part of step 7 that needs the open files.
    bool checkNames(ReplacementWay way)
    {
        bool good = true;
        const auto own = m_Temporary.file ? localFileIdentity(*m_Temporary.file) : std::nullopt;
        if (couldBePresent(m_Temporary.path))
        {
            // A rename does nothing if both names are the same file (measured on Linux).
            m_Report.temporaryFile = m_Temporary.path;
            m_Report.temporaryComplete = own && localFileIdentity(m_Temporary.path) == own; // Or `checkContent` says it.
            m_Report.temporaryUnchecked = !m_Report.temporaryComplete;
            unexpected("The temporary name of the new " + m_Content.what() + " is still in use.");
            good = false;
        }
        m_ContentUnknown = !own;
        if (own && localFileIdentity(m_Path) != own)
        {
            unexpected("Another file has the name of the " + m_Content.what() + " now.");
            good = false;
        }
        if (way == ReplacementWay::Rename && m_Old && m_LinksBefore && m_Calls.links(*m_Old) != *m_LinksBefore - 1)
        {
            unexpected("Another program changed the old " + m_Content.what() + " while it was replaced.");
            good = false;
        }
        return good;
    }

    /// Without an identity, only the content shows that this is the new file. If nobody had it open for a moment, it could
    /// have been changed then, so the media is read too.
    bool checkContent(ReplacementWay way)
    {
        if (m_ContentUnknown && m_Report.temporaryUnchecked)
        {
            m_Report.temporaryComplete = hasOurContent(m_Temporary.path);
            m_Report.temporaryUnchecked = !m_Report.temporaryComplete;
        }
        if (m_ContentUnknown && !hasOurContent(m_Path))
        {
            unexpected("The saved " + m_Content.what() + " is not the one that was written, or cannot be read.");
            return false;
        }
        if (way == ReplacementWay::ByName && !m_Content.isWholeIn(m_Path))
        {
            unexpected("The content of the saved " + m_Content.what() + " is not what was written, or cannot be read.");
            return false;
        }
        return true;
    }

    void finish(ReplacementWay way, bool asExpected)
    {
        // Closing them is the end of the old file.
        m_Temporary.file.reset();
        m_Old.reset();
        m_Report.inPlace = true;
        m_Report.outcome = Outcome::SavedNotAsExpected; // Until everything below says something better.
        if (m_Options.readersMayOpen)
        {
            finishGuarded(
                [&]
                {
                    m_Options.readersMayOpen();
                    return true;
                });
        }
        asExpected = finishGuarded([&] { return checkContent(way); }) && asExpected;
        finishGuarded(
            [&]
            {
                // Also if something is wrong with it: then the next save finds another file and asks.
                if (const auto& targets = m_Options.expectation.targets; targets && m_Content.native())
                {
                    targets->saved(model::SaveTarget::Native,
                                   {.path = m_Name,
                                    .place = m_Place,
                                    .state = {.kind = TargetState::Kind::File, .contents = {}, .native = m_Content.native()}});
                }
                return true;
            });
        m_Report.observation = nextSaveObservation();

        const auto folder = m_Calls.syncFolder(m_Folder);
        const bool supported = folder.result != CallResult::NotSupported;
        m_Report.confirmation = supported && !folder.done() ? SaveConfirmation::Failed
                                : supported && m_Synced     ? SaveConfirmation::Confirmed
                                                            : SaveConfirmation::NotSupported;
        if (folder.result == CallResult::NotAllowed)
        {
            m_Report.confirmation = SaveConfirmation::NotPossible;
        }
        const bool confirmed = m_Report.confirmation != SaveConfirmation::Failed;
        m_Report.outcome = !asExpected ? Outcome::SavedNotAsExpected : !confirmed ? Outcome::SavedNotConfirmed : Outcome::Saved;
        if (!confirmed && !m_Report.problem)
        {
            m_Report.problem = NativeSaveProblem{.step = Step::Confirm,
                                                 .message = "The project was saved, but the drive could not confirm it.",
                                                 .cause = folder.cause,
                                                 .error = folder.error};
        }
    }

    // ---- The temporary file after a save that replaced nothing

    [[nodiscard]] bool sessionHasChanges() const
    {
        try
        {
            return m_Options.sessionHasChanges && m_Options.sessionHasChanges();
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    /// Deletes the temporary file, or says where it is. A complete one can be the only copy of the changes.
    void settle()
    {
        m_Old.reset();
        if (!m_Temporary.used() || m_Report.replaced())
        {
            return;
        }
        auto file = std::move(m_Temporary.file);
        const auto own = file ? localFileIdentity(*file) : std::nullopt;
        if (m_Temporary.complete && !sessionHasChanges())
        {
            if (file && m_Temporary.deletedOnClose)
            {
                std::ignore = m_Calls.keep(*file); // If it does not work, the file is gone below.
            }
        }
        else if (file && !m_Temporary.deletedOnClose)
        {
            std::ignore = m_Calls.remove(*file, m_Temporary.path);
        }
        else if (!file && hasOurContent(m_Temporary.path))
        {
            std::ignore = m_Calls.removeByName(m_Temporary.path);
        }
        // Only while the file is open, another identity shows that the name belongs to somebody else. Some drives can give a
        // file another one after it was closed.
        const auto named = own ? localFileIdentity(m_Temporary.path) : std::nullopt;
        m_NameIsForeign = named && named != own;
        file.reset();
        if (m_NameIsForeign || !couldBePresent(m_Temporary.path))
        {
            return; // It is gone, or the name belongs to somebody else.
        }
        // From here on, it could be there. So it is reported, also if nobody can say what it is.
        const bool ours = (own && localFileIdentity(m_Temporary.path) == own) ||
                          (m_Temporary.complete ? hasOurContent(m_Temporary.path) : !own.has_value());
        m_Report.temporaryFile = m_Temporary.path;
        m_Report.temporaryComplete = ours && m_Temporary.complete;
        m_Report.temporaryUnchecked = !ours;
    }

    detail::ReplacementContent& m_Content;
    QString m_Destination; ///< As the caller names it.
    const NativeSaveOptions& m_Options;
    ReplacementCalls& m_Calls;
    const std::atomic_bool* m_Cancelled;

    NativeSaveReport m_Report;
    QString m_Name;   ///< As the session names the target.
    QString m_Path;   ///< The file that is replaced.
    QString m_Place;  ///< `detail::filePlace` of it.
    QString m_Folder; ///< Of both files.
    DriveWays m_Ways;
    std::unique_ptr<QFile> m_Old; ///< The target, if there is one.
    TargetReading m_Reading;
    std::optional<TargetState> m_First; ///< What the target was when the save started.
    TemporaryFile m_Temporary;
    QString m_Recorded; ///< The name in the record. Empty before the first entry.
    QUuid m_SaveId;
    bool m_NameIsForeign = false; ///< The file with that name is surely not the one of this save.
    bool m_Written = false;       ///< `m_Content` can say now which file is the new one.
    std::optional<int> m_LinksBefore;
    bool m_Synced = false;
    bool m_Moving = false; ///< A call that gives the new file the target's name was made.
    bool m_ReadersClosed = false;
    bool m_ContentUnknown = false;
};

} // namespace

NativeSaveReport detail::saveNativeFile(NativeSave save,
                                        const NativeSaveOptions& options,
                                        const NativeWriting& writing,
                                        ReplacementCalls& calls,
                                        const std::atomic_bool* cancelled)
{
    const auto destination = save.destination;
    ProjectContent content(std::move(save), options, writing);
    auto report = replaceFile(content, destination, options, calls, cancelled);
    if (report.replaced())
    {
        report.file = content.take();
    }
    return report;
}

NativeSaveReport detail::replaceFile(ReplacementContent& content,
                                     const QString& destination,
                                     const NativeSaveOptions& options,
                                     ReplacementCalls& calls,
                                     const std::atomic_bool* cancelled)
{
    return FileReplacer(content, destination, options, calls, cancelled).run();
}

NativeSaveReport saveNativeFile(NativeSave save, const NativeSaveOptions& options, const std::atomic_bool* cancelled)
{
    return detail::saveNativeFile(std::move(save), options, {}, detail::systemReplacementCalls(), cancelled);
}

} // namespace motrack
