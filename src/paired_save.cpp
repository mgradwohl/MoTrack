#include "paired_save.hpp"

#include "archive_group.hpp"
#include "legacy_view.hpp"
#include "local_media_path.hpp"
#include "protected_originals.hpp"
#include "save_observation.hpp"
#include "save_targets.hpp"
#include "track_edits.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"
#include "workspace_storage.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSet>
#include <QTemporaryFile>
#include <QUuid>

#include <array>
#include <cmath>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace motrack
{
namespace
{
void stampObservation(PairedSaveResult& result)
{
    if (result.observation == 0)
        result.observation = nextSaveObservation();
}

constexpr qint64 BLOCK_BYTES = qint64{64} * 1024;
constexpr qint64 MAX_RECORD_BYTES = qint64{64} * 1024;
constexpr qint64 MAX_NATIVE_BYTES = MAX_WORKSPACE_JSON_BYTES + MAX_TRACKER_ARCHIVE_BYTES + qint64{8} * 1024 * 1024;
constexpr auto RECORD_SUFFIX = ".motrack-save.json";

struct Cancelled : std::exception
{
    [[nodiscard]] const char* what() const noexcept override
    {
        return "Paired save canceled.";
    }
};

void require(bool condition, const char* message)
{
    if (!condition)
        throw ProjectError(message);
}

void checkCancelled(const std::atomic_bool* cancelled)
{
    if (cancelled && cancelled->load())
        throw Cancelled{};
}

/// Runs a protection check, with this file's own way to report that a save was cancelled.
template <typename Check> auto checkProtection(const Check& check)
{
    try
    {
        return check();
    }
    catch (const DestinationCheckCancelled&)
    {
        throw Cancelled{};
    }
}

/// The same for an output of a pair, so that the result says which one was refused.
template <typename Check> auto checkOutput(const QString& path, PairedSaveResult& result, const Check& check)
{
    try
    {
        return checkProtection(check);
    }
    catch (const ProtectedDestinationError& error)
    {
        result.refusal = error.reason();
        result.refusedPath = path;
        throw;
    }
}

void requireUnprotected(const QString& path, PairedSaveResult& result, const std::atomic_bool* cancelled)
{
    checkOutput(path, result, [&] { requireUnprotectedDestination(path, cancelled); });
}

ReplacementPermit permitReplacement(const QString& path, PairedSaveResult& result, const std::atomic_bool* cancelled)
{
    return checkOutput(path, result, [&] { return ReplacementPermit(path, cancelled); });
}

void notify(const PairedSaveObserver& observer, PairedSaveProgress progress)
{
    if (observer)
        observer(progress);
}

using Fingerprint = FileContents;

struct Output
{
    QString name;
    QString stage;
    std::optional<Fingerprint> before;
    Fingerprint after;
};

struct Record
{
    QString directory;
    QString name;
    QString transactionId;
    std::array<Output, 2> outputs;
};

/// The targets of a save are not as its session knows them. Nothing was replaced.
class TargetChangedError final : public ProjectError
{
  public:
    explicit TargetChangedError(std::vector<TargetConflict> conflicts)
        : ProjectError("A save target changed since it was opened or last saved. Nothing was replaced."), m_Conflicts(std::move(conflicts))
    {}
    [[nodiscard]] const std::vector<TargetConflict>& conflicts() const noexcept
    {
        return m_Conflicts;
    }

  private:
    std::vector<TargetConflict> m_Conflicts;
};

bool safeName(const QString& name)
{
    static const QRegularExpression forbidden(R"([\\/:*?"<>|])");
    return !name.isEmpty() && name.size() <= 512 && name != "." && name != ".." && !name.contains(forbidden) &&
           !name.contains(QChar::Null) && !name.endsWith('.') && !name.endsWith(' ');
}

QString legacyRecordName(const QString& stem)
{
    return '.' + stem + RECORD_SUFFIX;
}

bool compactRecord(const QString& name)
{
    return name.endsWith('!');
}

QString recordStem(const QString& name)
{
    if (compactRecord(name))
        return name.chopped(1);
    if (name.startsWith('.') && name.endsWith(RECORD_SUFFIX))
        return name.sliced(1).chopped(QString::fromLatin1(RECORD_SUFFIX).size());
    return {};
}

bool hasTemporaryNameRoom(const QString& name)
{
    // Leave room for Qt's seven-character .XXXXXX or .rmlock suffix on filesystems
    // with a 255-byte component limit; UTF-8 also bounds UTF-16 component length.
    return name.toUtf8().size() <= 248;
}

QString recordName(const QString& stem)
{
    const auto legacy = legacyRecordName(stem);
    return hasTemporaryNameRoom(legacy) ? legacy : stem + '!';
}

QString lockPath(const QString& recordPath)
{
    const QFileInfo info(recordPath);
    return info.absoluteDir().filePath(recordStem(info.fileName()) + '~');
}

bool present(const QString& path)
{
    return QFileInfo::exists(path) || QFileInfo(path).isSymLink();
}

QString otherRecordPath(const QString& path)
{
    const QFileInfo info(path);
    const auto stem = recordStem(info.fileName());
    return info.absoluteDir().filePath(compactRecord(info.fileName()) ? legacyRecordName(stem) : stem + '!');
}

class DestinationLock
{
  public:
    explicit DestinationLock(const QString& recoveryPath) : DestinationLock(lockPath(recoveryPath), recoveryPath)
    {}
    /// Without a recovery record, it is the lock of a media copy.
    DestinationLock(const QString& path, const QString& recoveryPath) : m_Primary(path)
    {
        acquire(m_Primary);
        if (recoveryPath.isEmpty())
            return;
        const QFileInfo info(recoveryPath);
        const auto legacy = '.' + recordStem(info.fileName()) + ".motrack-save.lock";
        const auto legacyPath = info.absoluteDir().filePath(legacy);
        if (hasTemporaryNameRoom(legacy))
        {
            // Cooperate with older writers as well as the shared compact lock.
            m_Legacy = std::make_unique<QLockFile>(legacyPath);
            acquire(*m_Legacy);
        }
        else
            require(!present(legacyPath), "An older save lock requires attention before this destination can be replaced.");
    }

  private:
    /// Whether something of the student has the name of the lock. An empty file can be a lock that is just being made.
    static bool isNoLock(const QString& path)
    {
        if (QFileInfo(path).isDir())
            return true;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        constexpr qint64 LONGEST_NUMBER = 24;
        const auto start = file.readLine(LONGEST_NUMBER);
        bool isNumber = false;
        std::ignore = start.trimmed().toLongLong(&isNumber); // A lock begins with the number of its process.
        return !start.isEmpty() && !isNumber;
    }

    static void acquire(QLockFile& lock)
    {
        lock.setStaleLockTime(0);
        if (lock.tryLock(0))
            return;
        if (lock.error() == QLockFile::LockFailedError)
        {
            if (isNoLock(lock.fileName()))
                throw ProjectError(
                    '"' + QFileInfo(lock.fileName()).fileName().toStdString() +
                    "\" is in the way. MoTrack needs this name for a moment. Move it to another folder, or choose another name.");
            throw SaveDestinationError(SaveDestinationConflict::Busy);
        }
        throw ProjectError("Could not create the project save lock in the destination directory.");
    }

    // The whole stem preserves the directory's own case/Unicode alias rules.
    // One extra character leaves Qt's stale-lock suffix within a native name's length.
    QLockFile m_Primary;
    std::unique_ptr<QLockFile> m_Legacy;
};

qint64 fileLimit(const QString& name)
{
    if (name.endsWith(".trk", Qt::CaseInsensitive))
        return qint64{32} * 1024 * 1024;
    if (name.endsWith(".trz", Qt::CaseInsensitive))
        return MAX_TRACKER_ARCHIVE_BYTES;
    require(name.endsWith(".motrack", Qt::CaseInsensitive), "Unsupported paired-save filename.");
    return MAX_NATIVE_BYTES;
}

/// Whether there is a file that a pair may read here. Throws for anything else than a bounded file or nothing.
bool requireReadable(const QString& path, const QString& directory, const std::atomic_bool* cancelled)
{
    checkCancelled(cancelled);
    const QFileInfo info(path);
    require(!info.isSymLink(), "Paired saving cannot replace file aliases.");
    if (!info.exists())
        return false;
    require(info.isFile() && QFileInfo(info.canonicalFilePath()).path() == directory,
            "A paired-save file is outside its physical destination directory.");
    require(info.size() <= fileLimit(info.fileName()), "Paired-save file size limit exceeded.");
    return true;
}

std::optional<Fingerprint> fingerprint(const QString& path, const QString& directory, const std::atomic_bool* cancelled)
{
    if (!requireReadable(path, directory, cancelled))
        return std::nullopt;
    auto contents = readFileContents(path, cancelled);
    checkCancelled(cancelled);
    require(contents.has_value(), "Could not read a paired-save file, or it changed while reading.");
    return contents;
}

/// What was last read in the place of each output.
using PairReadings = std::array<TargetReading, 2>;

/// The fingerprint of an output that can be in use by other programs. A file is read again only if it changed since
/// `reading`, which this brings up to date (`currentReading`).
std::optional<Fingerprint>
currentFingerprint(const QString& path, const QString& directory, TargetReading& reading, const std::atomic_bool* cancelled)
{
    if (!requireReadable(path, directory, cancelled))
        return std::nullopt;
    reading = currentReading(path, std::move(reading), cancelled);
    checkCancelled(cancelled);
    if (reading.state.kind == TargetState::Kind::Absent)
        return std::nullopt;
    require(reading.state.kind == TargetState::Kind::File, "Could not read a paired-save file, or it changed while reading.");
    return reading.state.contents;
}

QJsonObject jsonFingerprint(const Fingerprint& value)
{
    return {{"size", value.size}, {"sha256", QString::fromLatin1(value.sha256.toHex())}};
}

Fingerprint parseFingerprint(const QJsonValue& value, qint64 limit)
{
    require(value.isObject(), "Invalid paired-save fingerprint.");
    const auto object = value.toObject();
    const auto size = object.value("size");
    const auto digest = object.value("sha256");
    static const QRegularExpression sha256("^[0-9a-f]{64}$");
    require(size.isDouble() && std::isfinite(size.toDouble()) && size.toDouble() >= 0 && size.toDouble() <= static_cast<double>(limit) &&
                std::trunc(size.toDouble()) == size.toDouble() && digest.isString() && digest.toString().contains(sha256),
            "Invalid paired-save fingerprint.");
    return {.size = static_cast<qint64>(size.toDouble()), .sha256 = QByteArray::fromHex(digest.toString().toLatin1())};
}

void validateRecord(const Record& record)
{
    const QUuid transaction(record.transactionId);
    require(!transaction.isNull() && transaction.toString(QUuid::WithoutBraces) == record.transactionId,
            "Invalid paired-save transaction identity.");
    const auto& standard = record.outputs[0];
    const auto& native = record.outputs[1];
    require(standard.name.endsWith(".trk", Qt::CaseInsensitive) || standard.name.endsWith(".trz", Qt::CaseInsensitive),
            "Paired saving requires a Tracker standard filename.");
    const auto stem = QFileInfo(standard.name).completeBaseName();
    require(!stem.isEmpty() && native.name == stem + ".motrack" && (record.name == legacyRecordName(stem) || record.name == stem + '!'),
            "Paired-save filenames do not describe one sibling pair.");
    QSet<QString> names;
    for (const auto& name : {record.name, standard.name, native.name, standard.stage, native.stage})
    {
        const auto key = name.normalized(QString::NormalizationForm_C).toCaseFolded();
        require(safeName(name) && !names.contains(key), "Ambiguous or escaping paired-save filename.");
        names.insert(key);
    }
    for (const auto& output : record.outputs)
    {
        require(output.stage.startsWith(".motrack-stage-") &&
                    QFileInfo(output.stage).suffix().compare(QFileInfo(output.name).suffix(), Qt::CaseInsensitive) == 0 &&
                    output.after.size > 0 && output.after.size <= fileLimit(output.name),
                "Invalid paired-save staging file.");
    }
}

void writeRecord(const Record& record)
{
    validateRecord(record);
    QJsonArray outputs;
    for (const auto& output : record.outputs)
        outputs.append(QJsonObject{{"name", output.name},
                                   {"stage", output.stage},
                                   {"before", output.before ? QJsonValue(jsonFingerprint(*output.before)) : QJsonValue::Null},
                                   {"after", jsonFingerprint(output.after)}});
    const auto bytes =
        QJsonDocument(
            QJsonObject{{"format", "MoTrackPairedSave"}, {"version", 1}, {"transaction", record.transactionId}, {"outputs", outputs}})
            .toJson();
    require(bytes.size() <= MAX_RECORD_BYTES, "Paired-save recovery record exceeds its limit.");
    QSaveFile file(QDir(record.directory).filePath(record.name));
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit(),
            "Could not record paired-save recovery information.");
}

Record readRecord(const QString& path, const QString& directory)
{
    const QFileInfo info(path);
    require(info.isFile() && !info.isSymLink() && QFileInfo(info.canonicalFilePath()).path() == directory,
            "Invalid paired-save recovery location.");
    QFile input(path);
    require(input.open(QIODevice::ReadOnly) && input.size() > 0 && input.size() <= MAX_RECORD_BYTES,
            "Could not read bounded paired-save recovery information.");
    const auto bytes = input.read(MAX_RECORD_BYTES + 1);
    require(bytes.size() <= MAX_RECORD_BYTES && input.atEnd(), "Paired-save recovery record changed while reading.");
    const auto object = parseWorkspaceJson(bytes);
    require(!object.isEmpty(), "Invalid paired-save recovery JSON.");
    require(object.value("format") == "MoTrackPairedSave" && object.value("version") == 1 && object.value("outputs").isArray(),
            "Unsupported paired-save recovery record.");
    const auto outputs = object.value("outputs").toArray();
    require(outputs.size() == 2, "Paired-save recovery requires exactly two outputs.");
    Record result{.directory = directory, .name = {}, .transactionId = object.value("transaction").toString(), .outputs = {}};
    for (int i = 0; i < 2; ++i)
    {
        require(outputs[i].isObject(), "Invalid paired-save output record.");
        const auto item = outputs[i].toObject();
        auto& output = result.outputs[static_cast<std::size_t>(i)];
        require(item.value("name").isString() && item.value("stage").isString() && item.contains("before"),
                "Invalid paired-save output fields.");
        output.name = item.value("name").toString();
        output.stage = item.value("stage").toString();
        const auto limit = fileLimit(output.name);
        output.after = parseFingerprint(item.value("after"), limit);
        if (!item.value("before").isNull())
            output.before = parseFingerprint(item.value("before"), limit);
    }
    const auto stem = QFileInfo(result.outputs[0].name).completeBaseName();
    result.name = compactRecord(info.fileName()) ? stem + '!' : legacyRecordName(stem);
    validateRecord(result);
    const auto declaredPath = QDir(directory).filePath(result.name);
    // Both spellings must use the lock already held by this caller. File identity alone would
    // also accept a hard-linked journal under a different stem, whose outputs are not locked.
    require(sameLocalFile(path, declaredPath) && QFileInfo::exists(lockPath(declaredPath)) &&
                sameLocalFile(lockPath(path), lockPath(declaredPath)),
            "Paired-save recovery filename does not match its locked sibling pair.");
    return result;
}

std::optional<Fingerprint> inspectDestination(
    const Record& record, std::size_t index, PairedSaveResult& result, PairReadings& readings, const std::atomic_bool* cancelled)
{
    auto& current = index == 0 ? result.standardCurrent : result.nativeCurrent;
    try
    {
        const auto actual = currentFingerprint(
            QDir(record.directory).filePath(record.outputs[index].name), record.directory, readings.at(index), cancelled);
        current = actual == std::optional(record.outputs[index].after);
        return actual;
    }
    catch (const Cancelled&)
    {
        throw; // Cancellation does not disprove a known successful commit.
    }
    catch (const std::exception&)
    {
        current = false;
        throw;
    }
}

std::array<std::optional<Fingerprint>, 2>
inspectDestinations(const Record& record, PairedSaveResult& result, PairReadings& readings, const std::atomic_bool* cancelled)
{
    std::array<std::optional<Fingerprint>, 2> actual{};
    std::exception_ptr firstError;
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        try
        {
            actual[i] = inspectDestination(record, i, result, readings, cancelled);
        }
        catch (const Cancelled&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            if (!firstError)
                firstError = std::current_exception();
        }
    }
    if (firstError)
        std::rethrow_exception(firstError);
    return actual;
}

void validateDestinations(const Record& record,
                          const std::array<bool, 2>& committed,
                          PairedSaveResult& result,
                          PairReadings& readings,
                          const std::atomic_bool* cancelled)
{
    const auto actual = inspectDestinations(record, result, readings, cancelled);
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        const auto expected = committed[i] ? std::optional(record.outputs[i].after) : record.outputs[i].before;
        require(actual[i] == expected, "A destination changed during paired saving; no further replacement is allowed.");
    }
}

void validateStages(const Record& record, const std::array<bool, 2>& committed, const std::atomic_bool* cancelled)
{
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        const auto& output = record.outputs[i];
        const auto staged = fingerprint(QDir(record.directory).filePath(output.stage), record.directory, cancelled);
        require(staged ? staged == std::optional(output.after) : committed[i], "Prepared paired-save content is missing or changed.");
    }
}

/// Copies a prepared file, and checks that it still holds what was prepared.
void copyPrepared(const QString& stage, QSaveFile& output, const Fingerprint& prepared, const std::atomic_bool* cancelled)
{
    QFile input(stage);
    require(input.open(QIODevice::ReadOnly), "Could not reopen prepared save content.");
    require(output.open(QIODevice::WriteOnly), "Could not open the save destination.");
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::array<char, BLOCK_BYTES> buffer{};
    qint64 copied = 0;
    for (;;)
    {
        checkCancelled(cancelled);
        const auto count = input.read(buffer.data(), BLOCK_BYTES);
        require(count >= 0 && count <= prepared.size - copied, "Prepared save content changed while copying.");
        if (count == 0)
            break;
        require(output.write(buffer.data(), count) == count, "Could not write the save content.");
        hash.addData(QByteArrayView(buffer.data(), count));
        copied += count;
    }
    require(copied == prepared.size && hash.result() == prepared.sha256, "Prepared save content changed while copying.");
}

void copyAtomic(const Record& record,
                const Output& entry,
                const std::array<bool, 2>& committed,
                PairedSaveResult& result,
                PairReadings& readings,
                const std::atomic_bool* cancelled)
{
    const QDir directory(record.directory);
    QSaveFile output(directory.filePath(entry.name));
    copyPrepared(directory.filePath(entry.stage), output, entry.after, cancelled);
    validateStages(record, committed, cancelled);
    require(syncLocalFile(output), "Could not write paired-save content.");
    validateDestinations(record, committed, result, readings, cancelled);
    const auto permit = permitReplacement(directory.filePath(entry.name), result, cancelled);
    // Again, and both of them: each one could change while the other one was read. This compares only their stamps,
    // where the drive has them.
    validateDestinations(record, committed, result, readings, cancelled);
    require(output.commit(), "Could not replace a paired-save destination.");
}

/// Called for each output that holds the new content, before any observer. `replaced` is false if it did already.
using PairCommitted = std::function<void(std::size_t index, bool replaced)>;

void commitPair(const Record& record,
                PairedSaveResult& result,
                PairReadings& readings,
                const std::atomic_bool* cancelled,
                const PairedSaveObserver& observer,
                const PairCommitted& committed = {})
{
    const QDir directory(record.directory);
    std::array<bool, 2> current{};
    const auto actual = inspectDestinations(record, result, readings, cancelled);
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        const auto& output = record.outputs[i];
        current[i] = actual[i] == std::optional(output.after);
        require(current[i] || actual[i] == output.before, "A destination changed since paired saving; no further replacement is allowed.");
    }
    validateStages(record, current, cancelled);
    // Before the first replacement, so that a refused output does not leave half of a pair.
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        if (!current[i])
            requireUnprotected(directory.filePath(record.outputs[i].name), result, cancelled);
    }
    for (std::size_t i = 0; i < record.outputs.size(); ++i)
    {
        checkCancelled(cancelled);
        const bool replace = !current[i];
        if (replace)
            copyAtomic(record, record.outputs[i], current, result, readings, cancelled);
        current[i] = true;
        if (committed)
            committed(i, replace);
        if (i == 0)
        {
            result.standardCurrent = true;
            notify(observer, PairedSaveProgress::StandardSaved);
        }
        else
        {
            result.nativeCurrent = true;
            notify(observer, PairedSaveProgress::NativeSaved);
        }
    }
    // A conflict or unreadable output clears its current flag. Cancellation and cleanup errors
    // retain successful output status so callers can distinguish saved data from leftover journals.
    validateDestinations(record, current, result, readings, cancelled);
    validateStages(record, current, cancelled);
    // Keep the record until cleanup is complete; recovery accepts already committed outputs even
    // if an interruption occurred after deleting one of these stages.
    for (const auto& output : record.outputs)
    {
        const auto path = directory.filePath(output.stage);
        require(!QFileInfo::exists(path) || QFile::remove(path), "Saved content is complete, but recovery staging cleanup failed.");
    }
    require(QFile::remove(result.recoveryPath), "Saved content is complete, but recovery record cleanup failed.");
    result.recoveryPath.clear();
    result.status = PairedSaveStatus::Saved;
}

void validateNativeSnapshot(const WorkspaceDocument& before, const WorkspaceDocument& after)
{
    // The time base is written only with frame times, which it describes.
    const auto writtenTimeBase = before.movieFrameTimes.empty() ? FrameTimeBase{} : before.movieTimeBase;
    // The companion stores the reduced model (native versions 5 and 6), so that is what reopening must give back.
    const auto sourceBefore = trackerSourceView(before);
    const auto sourceAfter = trackerSourceView(after);
    require(legacyProject(before.project) == legacyProject(after.project) && before.movieFrameTimes == after.movieFrameTimes &&
                writtenTimeBase == after.movieTimeBase && before.movie == after.movie &&
                before.useDisplayOrientation == after.useDisplayOrientation && before.alignMovieToClip == after.alignMovieToClip &&
                before.archiveReference == after.archiveReference && before.archiveMember == after.archiveMember &&
                static_cast<bool>(before.archivePayload) == static_cast<bool>(after.archivePayload) &&
                sourceBefore.has_value() == sourceAfter.has_value(),
            "Prepared native companion did not preserve its snapshot.");
    if (sourceBefore && sourceAfter)
        require(sourceBefore->xml == sourceAfter->xml && sourceBefore->bindings == sourceAfter->bindings,
                "Prepared native companion did not preserve its source envelope.");
}

/// Refuses a save whose files are, or are among, the ones that the project itself is read from. `outputs` are names in
/// the physical folder `folder`.
void protectSourceFiles(const QString& folder,
                        const QStringList& outputs,
                        const WorkspaceDocument& document,
                        const QString& mediaProjectPath)
{
    const QDir directory(folder);
    if (document.archivePayload)
    {
        for (const auto& root : {document.archivePayload->root(), QFileInfo(document.archivePayload->sourcePath()).path()})
        {
            const auto physical = QFileInfo(root).canonicalFilePath();
            require(!physical.isEmpty() && folder != physical && !folder.startsWith(physical + '/'),
                    "Saving cannot replace the archive files that the project is read from.");
        }
    }
    else
    {
        for (const auto& reference : document.project.media().references)
        {
            const auto media = workspaceMediaPath(document, mediaProjectPath, reference);
            for (const auto& output : outputs)
                require(media.isEmpty() || !sameLocalFile(media, directory.filePath(output)), "Saving cannot overwrite linked media.");
        }
    }
}

QString createStage(const QString& nameTemplate)
{
    QTemporaryFile file(nameTemplate);
    require(file.open(), "Could not create a temporary file in the destination directory.");
    const auto path = file.fileName();
    file.setAutoRemove(false);
    // Destruction releases the native handle. QTemporaryFile::close alone may retain it,
    // preventing an atomic writer from replacing this reserved file on Windows.
    return path;
}

QString stageTemplate(const QDir& directory, const QString& suffix)
{
    return directory.filePath(".motrack-stage-XXXXXX." + suffix);
}

std::shared_ptr<const QString> observeRecoveryIdentity(const QString& path)
{
    // Called with this journal's lock held. Its real lock file lets the filesystem decide
    // case/Unicode equivalence, including per-directory policies, without inventing a fold.
    // Weak entries live only while results or sessions retain the identity.
    static std::mutex mutex;
    static std::vector<std::weak_ptr<const QString>> observed;
    const std::scoped_lock guard(mutex);
    std::erase_if(observed, [](const auto& identity) { return identity.expired(); });
    for (const auto& candidate : observed)
        if (auto identity = candidate.lock(); identity &&
                                              compactRecord(QFileInfo(*identity).fileName()) == compactRecord(QFileInfo(path).fileName()) &&
                                              sameLocalFile(lockPath(*identity), lockPath(path)))
            return identity;
    auto identity = std::make_shared<const QString>(path);
    observed.emplace_back(identity);
    return identity;
}

void failed(PairedSaveResult& result, const std::exception& error, bool cancelled)
{
    result.diagnostic = QString::fromUtf8(error.what());
    result.status = !result.recoveryPath.isEmpty() ? PairedSaveStatus::RecoveryRequired
                    : cancelled                    ? PairedSaveStatus::Cancelled
                                                   : PairedSaveStatus::Failed;
}
} // namespace

std::array<QString, 2> pairedPaths(const QString& standardPath)
{
    const QFileInfo target(standardPath);
    const QDir folder(target.absoluteDir().canonicalPath());
    return {folder.filePath(target.fileName()), folder.filePath(target.completeBaseName() + ".motrack")};
}

namespace
{
struct LockedDestination
{
    QString physical; ///< The file that is replaced.
    QString lock;
    QString recovery; ///< The record of an interrupted paired save. Empty for a copy of media.
};

LockedDestination lockedDestination(const QString& path)
{
    const auto physical = physicalLocalFilePath(path);
    require(!physical.isEmpty(), "Could not resolve the project destination.");
    const QFileInfo target(physical);
    const auto parent = QFileInfo(target.absolutePath()).canonicalFilePath();
    require(!parent.isEmpty(), "The destination directory must exist.");
    require(safeName(target.fileName()), "Invalid project filename.");
    if (!isProjectFileName(target.fileName()))
    {
        // Copying a movie can take minutes, and a project beside it can be saved meanwhile. So no project can have this lock,
        // whatever its name is: all locks of projects end with "~" or ".lock".
        return {.physical = physical, .lock = QDir(parent).filePath(target.fileName() + "~media"), .recovery = {}};
    }
    require(!target.completeBaseName().isEmpty(), "Invalid project filename.");
    const auto recovery = QDir(parent).filePath(recordName(target.completeBaseName()));
    return {.physical = physical, .lock = lockPath(recovery), .recovery = recovery};
}
} // namespace

bool isProjectFileName(const QString& name)
{
    constexpr std::array ENDINGS{".motrack", ".trk", ".trz"};
    return std::ranges::any_of(ENDINGS,
                               [&name](const char* ending) { return name.endsWith(QLatin1StringView(ending), Qt::CaseInsensitive); });
}

bool isSaveHelperName(const QString& name)
{
    // QLockFile uses .rmlock for a moment, when it removes the lock of a program that has ended.
    static const QRegularExpression helpers(R"(~(media)?(\.rmlock)?$|\.motrack-leftover\.json$|!left$)",
                                            QRegularExpression::CaseInsensitiveOption);
    return name.contains(helpers);
}

void withSaveDestinationLockOnly(const QString& path, const std::function<void(const QString&)>& work)
{
    const auto destination = lockedDestination(path);
    const DestinationLock lock(destination.lock, destination.recovery);
    work(destination.physical);
}

QString saveDestinationLockPath(const QString& path)
{
    try
    {
        return lockedDestination(path).lock;
    }
    catch (const ProjectError&)
    {
        return {};
    }
}

void withSaveDestinationLock(const QString& path, const std::atomic_bool* cancelled, const std::function<void(const QString&)>& write)
{
    checkCancelled(cancelled);
    const auto destination = lockedDestination(path);
    const auto& [physical, lockFile, recovery] = destination;
    const DestinationLock lock(lockFile, recovery);
    if (!recovery.isEmpty() && (present(recovery) || present(otherRecordPath(recovery))))
        throw SaveDestinationError(SaveDestinationConflict::PendingRecovery);
    checkProtection([&] { requireUnprotectedDestination(physical, cancelled); });
    checkCancelled(cancelled);
    write(physical);
}

namespace
{

/// Prepares a snapshot for writing it to `outputs`, the Tracker file first.
void prepareSnapshot(const QString& folder,
                     const QStringList& outputs,
                     WorkspaceDocument& snapshot,
                     const QString& mediaProjectPath,
                     QHash<QString, QString>& mediaLocations)
{
    refreshWorkspaceMediaLocations(snapshot, mediaProjectPath);
    mediaLocations = snapshot.mediaLocations;
    protectSourceFiles(folder, outputs, snapshot, mediaProjectPath);
}

void prepareSnapshot(
    const QString& folder, const QStringList& outputs, const ArchiveGroup& snapshot, const QString&, QHash<QString, QString>&)
{
    require(outputs.front().endsWith(".trz", Qt::CaseInsensitive), "Archive groups require a Tracker archive filename.");
    require(snapshot.archive && !snapshot.members.empty(), "Invalid MoTrack archive group.");
    for (const auto& member : snapshot.members)
    {
        require(member.document.archivePayload == snapshot.archive, "Archive group members must share their original source owner.");
        protectSourceFiles(folder, outputs, member.document, {});
    }
}

void writeStandard(const QString& path,
                   const WorkspaceDocument& snapshot,
                   const QString& mediaProjectPath,
                   const std::atomic_bool* cancelled)
{
    if (path.endsWith(".trz", Qt::CaseInsensitive))
        writeTrackerArchiveDocument(path, snapshot, cancelled);
    else
        writeTrackerDocument(path, snapshot, mediaProjectPath);
}

void writeStandard(const QString& path, const ArchiveGroup& snapshot, const QString&, const std::atomic_bool* cancelled)
{
    std::vector<WorkspaceDocument> documents;
    documents.reserve(snapshot.members.size());
    for (const auto& member : snapshot.members)
        documents.push_back(member.document);
    writeTrackerArchiveDocuments(path, documents, cancelled);
}

/// Writes the Tracker file to `stage`, and returns what was written.
template <typename Snapshot>
Fingerprint
prepareStandard(const QString& stage, const Snapshot& snapshot, const QString& mediaProjectPath, const std::atomic_bool* cancelled)
{
    writeStandard(stage, snapshot, mediaProjectPath, cancelled);
    const auto prepared = fingerprint(stage, QFileInfo(stage).path(), cancelled);
    if (!prepared)
        throw ProjectError("Prepared standard file disappeared.");
    return *prepared;
}

/// Only standalone documents need a private copy, for their media; groups stay immutable.
template <typename Snapshot>
using PreparedSnapshot = std::conditional_t<std::is_same_v<Snapshot, WorkspaceDocument>, Snapshot, const Snapshot&>;

void writePairNative(const QString& path,
                     WorkspaceDocument& snapshot,
                     const QString& mediaProjectPath,
                     const QString& destination,
                     const std::atomic_bool* cancelled)
{
    rebaseWorkspaceMedia(snapshot, mediaProjectPath, destination);
    writeWorkspaceDocument(path, snapshot, cancelled);
    validateNativeSnapshot(snapshot, readWorkspaceDocument(path, cancelled));
}

void writePairNative(const QString& path, const ArchiveGroup& snapshot, const QString&, const QString&, const std::atomic_bool* cancelled)
{
    writeArchiveGroup(path, snapshot, cancelled);
    const auto reopened = readArchiveGroup(path, cancelled);
    require(snapshot.id == reopened.id && snapshot.archive->sourceDigest() == reopened.archive->sourceDigest() &&
                snapshot.members.size() == reopened.members.size(),
            "Prepared native group did not preserve its snapshot.");
    for (std::size_t i = 0; i < snapshot.members.size(); ++i)
    {
        const auto& before = snapshot.members[i];
        const auto& after = reopened.members[i];
        require(before.id == after.id && before.member == after.member, "Prepared native group changed a member identity.");
        validateNativeSnapshot(before.document, after.document);
    }
}

void requireComplete(const WorkspaceDocument& document, bool& damaged)
{
    damaged = damaged || hasDamage(document);
    requireUndamaged(document);
}

void requireComplete(const ArchiveGroup& group, bool& damaged)
{
    for (const auto& member : group.members)
        requireComplete(member.document, damaged);
}

/// The two files of a pair as its session knows them. The outputs of a pair are the Tracker file and then the native one.
class PairTargets
{
  public:
    PairTargets(const SaveExpectation& expectation, const QFileInfo& requested, const PairedSaveResult& result) : m_Expectation(expectation)
    {
        // The session can know the files under the requested name, which can go through a link to a folder.
        const auto standard = requested.absoluteFilePath();
        const auto native = requested.absoluteDir().filePath(QFileInfo(result.nativePath).fileName());
        m_Files = {File{.target = SaveTarget::Tracker, .path = standard, .physical = result.standardPath},
                   File{.target = SaveTarget::Native, .path = native, .physical = result.nativePath}};
    }

    /// Reads what is in the place of both files now, and throws TargetChangedError for files that the session knows
    /// otherwise and that the user did not agree to replace. Both are read before anything is refused, so that one
    /// question can cover them.
    void requireKnown(Record& record, PairReadings& readings, const std::atomic_bool* cancelled)
    {
        std::vector<TargetConflict> conflicts;
        for (std::size_t i = 0; i < m_Files.size(); ++i)
        {
            auto& file = m_Files[i];
            auto& before = record.outputs[i].before;
            const auto known = knownStates(file);
            file.known = !known.empty();
            if (!file.known)
            {
                before = currentFingerprint(file.physical, record.directory, readings.at(i), cancelled);
                continue;
            }
            require(!QFileInfo(file.physical).isSymLink(), "Paired saving cannot replace file aliases.");
            readings.at(i) = currentReading(file.physical, std::move(readings.at(i)), cancelled);
            checkCancelled(cancelled);
            const auto& found = readings.at(i).state;
            if (auto conflict = targetConflict(file.target, file.physical, known, found))
                conflicts.push_back(*std::move(conflict));
            before = found.kind == TargetState::Kind::File ? std::optional(found.contents) : std::nullopt;
        }
        if (!consented(conflicts, m_Expectation))
            throw TargetChangedError(std::move(conflicts));
        // Also what the user agreed to replace must fit in a recovery record, or that record could never be read.
        for (const auto& output : record.outputs)
            require(!output.before || output.before->size <= fileLimit(output.name), "Paired-save file size limit exceeded.");
    }

    /// An interrupted save of somebody else is in the way, and this session can get the two paths as its own now. Once
    /// that save is finished, the files hold work that this session never saw. What is there before it lets the next
    /// save notice that.
    void rememberFound(const std::atomic_bool* cancelled) const
    {
        for (const auto& file : m_Files)
        {
            if (!m_Expectation.targets || !m_Expectation.targets->known(file.target, file.path, file.physical).empty())
                continue;
            auto found = readTargetState(file.physical, cancelled);
            checkCancelled(cancelled);
            m_Expectation.targets->add(file.target, {.path = file.path, .place = file.physical, .state = std::move(found)});
        }
    }

    void committed(const Record& record, std::size_t index, bool replaced)
    {
        auto& file = m_Files.at(index);
        file.current = true;
        m_Replaced = m_Replaced || replaced;
        if (m_Expectation.targets)
            m_Expectation.targets->saved(file.target, state(file, record.outputs.at(index).after));
    }

    /// After a failure: if it left both files alone and one that the session knows is no longer as `requireKnown` read
    /// it, that is the reason. This takes back the prepared files and the record, which would only block later saves.
    [[nodiscard]] std::vector<TargetConflict>
    takeBackChanged(const Record& record, PairedSaveResult& result, PairReadings& readings, const std::atomic_bool* cancelled) const
    {
        std::vector<TargetConflict> conflicts;
        if (m_Replaced || result.refusal || (!result.recoveryPath.isEmpty() && !isRecorded(record, result)))
            return conflicts;
        for (std::size_t i = 0; i < m_Files.size(); ++i)
        {
            const auto& file = m_Files.at(i);
            if (!file.known)
                continue;
            // The new content of this save is nobody else's work.
            const std::vector expected{state(file, record.outputs.at(i).before).state, state(file, record.outputs.at(i).after).state};
            readings.at(i) = currentReading(file.physical, std::move(readings.at(i)), cancelled);
            if (auto conflict = targetConflict(file.target, file.physical, expected, readings.at(i).state))
                conflicts.push_back(*std::move(conflict));
        }
        if (conflicts.empty() || (cancelled && cancelled->load()))
            return {};
        if (!result.recoveryPath.isEmpty())
        {
            // The record first: without its prepared files it could never be finished.
            if (!QFile::remove(result.recoveryPath))
                return {};
            for (const auto& output : record.outputs)
                QFile::remove(QDir(record.directory).filePath(output.stage));
            result.recoveryPath.clear();
            result.transactionId.clear();
        }
        result.standardCurrent = false;
        result.nativeCurrent = false;
        return conflicts;
    }

    /// An interrupted save of this session can be finished later, also by another window. So a file that was not
    /// replaced can then have the old or the prepared content, and neither is a change by somebody else.
    void rememberInterrupted(const Record& record, const PairedSaveResult& result) const
    {
        if (!m_Expectation.targets || !isRecorded(record, result))
            return;
        for (std::size_t i = 0; i < m_Files.size(); ++i)
        {
            const auto& file = m_Files.at(i);
            if (file.current)
                continue;
            for (const auto& contents : {record.outputs.at(i).before, std::optional(record.outputs.at(i).after)})
            {
                auto known = state(file, contents);
                known.written = nextSaveObservation();
                m_Expectation.targets->add(file.target, std::move(known));
            }
        }
    }

  private:
    struct File
    {
        SaveTarget target;
        QString path;
        QString physical;
        bool known = false;
        bool current = false; ///< It holds the new content.
    };

    [[nodiscard]] std::vector<TargetState> knownStates(const File& file) const
    {
        return m_Expectation.targets ? m_Expectation.targets->known(file.target, file.path, file.physical) : std::vector<TargetState>{};
    }

    /// Whether the recovery record in `result` is the one of this save.
    static bool isRecorded(const Record& record, const PairedSaveResult& result)
    {
        return !result.recoveryPath.isEmpty() && result.transactionId == record.transactionId;
    }

    static KnownTarget state(const File& file, const std::optional<Fingerprint>& contents)
    {
        return {.path = file.path,
                .place = file.physical,
                .state = contents ? TargetState{.kind = TargetState::Kind::File, .contents = *contents}
                                  : TargetState{.kind = TargetState::Kind::Absent}};
    }

    const SaveExpectation& m_Expectation;
    std::array<File, 2> m_Files;
    bool m_Replaced = false;
};

template <typename Snapshot>
PairedSaveResult writePairedSnapshot(const QString& standardPath,
                                     const Snapshot& document,
                                     const QString& mediaProjectPath,
                                     const std::atomic_bool* cancelled,
                                     const PairedSaveObserver& observer,
                                     const SaveExpectation& expectation)
{
    PairedSaveResult result;
    Record record;
    // Both outlive the try block: after a failure, the targets are looked at while nobody else can save there.
    std::optional<DestinationLock> lock;
    std::optional<PairTargets> targets;
    PairReadings readings;
    try
    {
        checkCancelled(cancelled);
        requireComplete(document, result.damaged);
        const QFileInfo target(standardPath);
        require(!target.isSymLink(), "Paired saving cannot replace file aliases.");
        const auto parent = QFileInfo(target.absolutePath()).canonicalFilePath();
        require(!parent.isEmpty(), "The paired-save destination directory must exist.");
        const QDir directory(parent);
        const auto stem = target.completeBaseName();
        record = {.directory = parent,
                  .name = recordName(stem),
                  .transactionId = QUuid::createUuid().toString(QUuid::WithoutBraces),
                  .outputs = {}};
        record.outputs[0].name = target.fileName();
        record.outputs[1].name = stem + ".motrack";
        result.standardPath = directory.filePath(record.outputs[0].name);
        result.nativePath = directory.filePath(record.outputs[1].name);
        require((target.suffix().compare("trk", Qt::CaseInsensitive) == 0 || target.suffix().compare("trz", Qt::CaseInsensitive) == 0) &&
                    !stem.isEmpty() && safeName(record.name) && safeName(record.outputs[0].name) && safeName(record.outputs[1].name),
                "Paired saving requires a standard Tracker filename and a same-stem native companion.");
        auto recoveryPath = directory.filePath(record.name);
        lock.emplace(recoveryPath);
        const auto observation = qScopeGuard([&result] { stampObservation(result); });
        if (!present(recoveryPath) && present(otherRecordPath(recoveryPath)))
            recoveryPath = otherRecordPath(recoveryPath);
        result.observedRecoveryPath = recoveryPath;
        result.recoveryIdentity = observeRecoveryIdentity(recoveryPath);
        if (present(recoveryPath))
        {
            // First: a cancelled save must not give the session paths of which it knows nothing.
            PairTargets(expectation, target, result).rememberFound(cancelled);
            result.recoveryPath = recoveryPath;
            const auto found = readRecord(recoveryPath, parent);
            result.transactionId = found.transactionId;
            result.recorded = {directory.filePath(found.outputs[0].name), directory.filePath(found.outputs[1].name)};
            throw ProjectError("Resolve the previous paired save before replacing either output.");
        }
        // The companion too: nobody chose its name.
        requireUnprotected(result.standardPath, result, cancelled);
        requireUnprotected(result.nativePath, result, cancelled);
        PreparedSnapshot<Snapshot> snapshot = document;
        prepareSnapshot(parent, {record.outputs[0].name, record.outputs[1].name}, snapshot, mediaProjectPath, result.mediaLocations);
        targets.emplace(expectation, target, result);
        targets->requireKnown(record, readings, cancelled);
        QString standard;
        QString native;
        bool retainStages = false;
        const auto cleanup = qScopeGuard(
            [&]
            {
                if (!retainStages)
                {
                    if (!standard.isEmpty())
                        QFile::remove(standard);
                    if (!native.isEmpty())
                        QFile::remove(native);
                }
            });
        standard = createStage(stageTemplate(directory, target.suffix()));
        native = createStage(stageTemplate(directory, "motrack"));
        record.outputs[0].stage = QFileInfo(standard).fileName();
        record.outputs[1].stage = QFileInfo(native).fileName();
        record.outputs[0].after = prepareStandard(standard, snapshot, mediaProjectPath, cancelled);
        notify(observer, PairedSaveProgress::StandardPrepared);
        checkCancelled(cancelled);
        writePairNative(native, snapshot, mediaProjectPath, result.nativePath, cancelled);
        const auto nativeFingerprint = fingerprint(native, parent, cancelled);
        if (!nativeFingerprint)
            throw ProjectError("Prepared native file disappeared.");
        record.outputs[1].after = *nativeFingerprint;
        notify(observer, PairedSaveProgress::NativePrepared);
        for (std::size_t i = 0; i < record.outputs.size(); ++i)
        {
            const auto& output = record.outputs.at(i);
            const auto prepared = fingerprint(directory.filePath(output.stage), parent, cancelled);
            if (!prepared)
                throw ProjectError("Prepared paired-save file disappeared.");
            require(*prepared == output.after, "A prepared paired-save file changed.");
            const auto found = currentFingerprint(directory.filePath(output.name), parent, readings.at(i), cancelled);
            require(found == output.before || found == std::optional(output.after),
                    "A destination changed during paired-save preparation.");
        }
        // Again before there is a record, which a later refusal would leave.
        requireUnprotected(result.standardPath, result, cancelled);
        requireUnprotected(result.nativePath, result, cancelled);
        checkCancelled(cancelled);
        writeRecord(record);
        retainStages = true;
        result.recoveryPath = std::move(recoveryPath);
        result.transactionId = record.transactionId;
        notify(observer, PairedSaveProgress::RecoveryRecorded);
        commitPair(record,
                   result,
                   readings,
                   cancelled,
                   observer,
                   [&](std::size_t index, bool replaced) { targets->committed(record, index, replaced); });
    }
    catch (const Cancelled& error)
    {
        failed(result, error, true);
    }
    catch (const TargetChangedError& error)
    {
        result.conflicts = error.conflicts();
        failed(result, error, false);
    }
    catch (const std::exception& error)
    {
        if (targets)
            result.conflicts = targets->takeBackChanged(record, result, readings, cancelled);
        failed(result, error, cancelled && cancelled->load());
    }
    if (targets)
        targets->rememberInterrupted(record, result);
    return result;
}

} // namespace

PairedSaveResult writePairedDocuments(const QString& standardPath,
                                      const WorkspaceDocument& document,
                                      const QString& mediaProjectPath,
                                      const std::atomic_bool* cancelled,
                                      const PairedSaveObserver& observer,
                                      const SaveExpectation& expectation)
{
    return writePairedSnapshot(standardPath, document, mediaProjectPath, cancelled, observer, expectation);
}

PairedSaveResult writePairedArchiveGroup(const QString& standardPath,
                                         const ArchiveGroup& group,
                                         const std::atomic_bool* cancelled,
                                         const PairedSaveObserver& observer,
                                         const SaveExpectation& expectation)
{
    return writePairedSnapshot(standardPath, group, {}, cancelled, observer, expectation);
}

SaveDestinationError::SaveDestinationError(SaveDestinationConflict conflict)
    : ProjectError(conflict == SaveDestinationConflict::Busy ? "Another save for this project is already in progress."
                                                             : "An interrupted paired save requires recovery before replacement."),
      m_Conflict(conflict)
{}

namespace
{

template <typename Writer>
NativeSaveResult writeNativeSnapshot(const QString& path,
                                     NativeSaveResult result,
                                     const std::atomic_bool* cancelled,
                                     const PairedSaveObserver& observer,
                                     const SaveExpectation& expectation,
                                     const Writer& write)
{
    checkCancelled(cancelled);
    require(path.endsWith(".motrack", Qt::CaseInsensitive), "Choose a native project filename.");
    const auto& targets = expectation.targets;
    const auto name = QFileInfo(path).absoluteFilePath();
    TargetReading reading;
    const auto requireKnown = [&](const QString& physical, const QString& place)
    {
        const auto known = targets ? targets->known(SaveTarget::Native, name, place) : std::vector<TargetState>{};
        if (known.empty())
            return;
        reading = currentReading(physical, std::move(reading), cancelled);
        checkCancelled(cancelled);
        if (auto conflict = targetConflict(SaveTarget::Native, physical, known, reading.state))
            if (std::vector conflicts{*std::move(conflict)}; !consented(conflicts, expectation))
                throw TargetChangedError(std::move(conflicts));
    };
    const auto save = [&](const QString& physical)
    {
        // The name can be a link to a Tracker file or a video, and the file behind the link is what would be replaced.
        require(physical.endsWith(".motrack", Qt::CaseInsensitive), "This name leads to a file that is no MoTrack project.");
        const auto place = detail::filePlace(physical);
        requireKnown(physical, place); // Before the work of writing. This reads the file, and the second one normally not.
        const auto written = write(physical, [&] { requireKnown(physical, place); });
        if (targets)
            targets->saved(SaveTarget::Native,
                           {.path = name, .place = place, .state = {.kind = TargetState::Kind::File, .contents = written}});
        const auto completed = [&result]
        {
            result.saved = true;
            result.observation = nextSaveObservation();
        };
        try
        {
            notify(observer, PairedSaveProgress::NativeSaved);
        }
        catch (...)
        {
            // Report the committed replacement even if its progress observer fails.
            completed();
            return;
        }
        completed(); // Stamp before withSaveDestinationLock releases the shared lock.
    };
    try
    {
        withSaveDestinationLock(path, cancelled, save);
    }
    catch (const TargetChangedError& error)
    {
        result.conflicts = error.conflicts();
    }
    return result;
}

} // namespace

NativeSaveResult writeNativeDocument(const QString& path,
                                     const WorkspaceDocument& document,
                                     const std::atomic_bool* cancelled,
                                     const PairedSaveObserver& observer,
                                     const SaveExpectation& expectation)
{
    return writeNativeSnapshot(path,
                               {.mediaLocations = document.mediaLocations},
                               cancelled,
                               observer,
                               expectation,
                               [&](const QString& physical, const std::function<void()>& beforeReplacement)
                               { return writeWorkspaceDocument(physical, document, cancelled, beforeReplacement); });
}

NativeSaveResult writeNativeArchiveGroup(const QString& path,
                                         const ArchiveGroup& group,
                                         const std::atomic_bool* cancelled,
                                         const PairedSaveObserver& observer,
                                         const SaveExpectation& expectation)
{
    return writeNativeSnapshot(path,
                               {},
                               cancelled,
                               observer,
                               expectation,
                               [&](const QString& physical, const std::function<void()>& beforeReplacement)
                               { return writeArchiveGroup(physical, group, cancelled, beforeReplacement); });
}

namespace
{

class TrackerSaveRefused final : public ProjectError
{
  public:
    TrackerSaveRefused(TrackerSaveStatus status, const char* reason) : ProjectError(reason), m_Status(status)
    {}
    [[nodiscard]] TrackerSaveStatus status() const noexcept
    {
        return m_Status;
    }

  private:
    TrackerSaveStatus m_Status;
};

bool isFromArchive(const WorkspaceDocument& document)
{
    return static_cast<bool>(document.archivePayload);
}

bool isFromArchive(const ArchiveGroup&)
{
    return true;
}

void requireFree(const SessionFiles& files, const QString& path, const std::atomic_bool* cancelled)
{
    const auto use = files.check(path, cancelled);
    checkCancelled(cancelled);
    switch (use)
    {
    case SessionFile::None:
        return;
    case SessionFile::Original:
        throw TrackerSaveRefused(TrackerSaveStatus::Original, "This file was opened in this window. Choose another name or folder.");
    case SessionFile::SaveTarget:
        throw TrackerSaveRefused(TrackerSaveStatus::SessionFile,
                                 "A project that is open saves to this file. Choose another name or folder.");
    case SessionFile::PossiblyOriginal:
        break;
    }
    throw TrackerSaveRefused(TrackerSaveStatus::PossiblyOriginal,
                             "This could be a file that was opened in this window. Choose another name or folder.");
}

/// The file that is replaced, as the session left it or as it was when the save began.
class TrackerTarget
{
  public:
    TrackerTarget(QString name, QString physical, const SessionFiles& files, const TrackerSaveOptions& options)
        : m_Name(std::move(name)), m_Physical(std::move(physical)), m_Place(detail::filePlace(m_Physical)),
          m_Expected(files.written(m_Name, m_Place)), m_Options{.consent = options.consent, .nameChosen = options.nameChosen}
    {}

    void begin(const std::atomic_bool* cancelled)
    {
        read(cancelled);
        if (m_Expected.empty())
        {
            // The file dialog has asked about a file that the session does not know. Without it, nobody has.
            m_Expected = {m_Options.nameChosen ? m_Reading.state : TargetState{.kind = TargetState::Kind::Absent}};
        }
        requireExpected();
    }

    void requireUnchanged(const std::atomic_bool* cancelled)
    {
        read(cancelled);
        requireExpected();
    }

    /// What the session knows about the file after it was replaced. `replacement` is the stamp of the new file before.
    [[nodiscard]] KnownTarget written(const Fingerprint& contents, const std::optional<LocalFileStamp>& replacement) const
    {
        // The change time can be another one now. Another file would also have another identity.
        auto stamp = localFileStamp(m_Physical);
        if (!stamp || !replacement || stamp->identity != replacement->identity)
            stamp.reset();
        return {
            .path = m_Name, .place = m_Place, .state = {.kind = TargetState::Kind::File, .contents = contents}, .stamp = std::move(stamp)};
    }

  private:
    void read(const std::atomic_bool* cancelled)
    {
        m_Reading = currentReading(m_Physical, std::move(m_Reading), cancelled);
        checkCancelled(cancelled);
    }

    void requireExpected() const
    {
        if (auto conflict = targetConflict(SaveTarget::Tracker, m_Physical, m_Expected, m_Reading.state))
            if (std::vector conflicts{*std::move(conflict)}; !consented(conflicts, m_Options))
                throw TargetChangedError(std::move(conflicts));
    }

    QString m_Name;
    QString m_Physical;
    QString m_Place;
    std::vector<TargetState> m_Expected;
    SaveExpectation m_Options;
    TargetReading m_Reading;
};

/// With the destination locked. An exception always means that nothing was replaced.
template <typename Snapshot>
void replaceTrackerFile(const QString& physical,
                        TrackerTarget& target,
                        const Snapshot& document,
                        const QString& mediaProjectPath,
                        SessionFiles& files,
                        const std::atomic_bool* cancelled,
                        const PairedSaveObserver& observer)
{
    const QFileInfo info(physical);
    const QDir directory(info.path());
    target.begin(cancelled);
    PreparedSnapshot<Snapshot> snapshot = document;
    QHash<QString, QString> mediaLocations; // The session does not take them over.
    prepareSnapshot(info.path(), {info.fileName()}, snapshot, mediaProjectPath, mediaLocations);
    const auto stage = createStage(stageTemplate(directory, info.suffix()));
    const auto cleanup = qScopeGuard([&] { QFile::remove(stage); });
    const auto prepared = prepareStandard(stage, snapshot, mediaProjectPath, cancelled);
    notify(observer, PairedSaveProgress::StandardPrepared);
    QSaveFile output(physical);
    copyPrepared(stage, output, prepared, cancelled);
    require(syncLocalFile(output), "Could not write the save content.");
    const auto replacement = localFileStamp(output);
    const auto generation = files.generation();
    requireFree(files, physical, cancelled);
    target.requireUnchanged(cancelled);
    {
        const auto replacing = files.replacing(); // Before the permit, as everywhere.
        const ReplacementPermit permit(physical, cancelled);
        // Again, because both can change during the other checks. This normally reads no file.
        if (files.generation() != generation)
            requireFree(files, physical, cancelled);
        target.requireUnchanged(cancelled);
        require(output.commit(), "Could not replace the Tracker file.");
        try
        {
            notify(observer, PairedSaveProgress::StandardSaved);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            // The file is saved, whatever its observer does.
        }
        try
        {
            // Still with `replacing`: if the new file could be opened before this, it would be taken for the session's own
            // file again after it became an original.
            files.saved(target.written(prepared, replacement));
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            // The file is saved. If the session does not remember that, the next save over it asks.
        }
    }
}

template <typename Snapshot>
TrackerSaveResult writeTrackerSnapshot(const QString& path,
                                       const Snapshot& document,
                                       const QString& mediaProjectPath,
                                       SessionFiles& files,
                                       const TrackerSaveOptions& options,
                                       const std::atomic_bool* cancelled,
                                       const PairedSaveObserver& observer)
{
    TrackerSaveResult result;
    const auto refused = [&result](TrackerSaveStatus status, const std::exception& error)
    {
        result.status = status;
        result.diagnostic = QString::fromUtf8(error.what());
    };
    bool damaged = false;
    try
    {
        checkCancelled(cancelled);
        requireComplete(document, damaged);
        const QFileInfo requested(path);
        result.path = detail::filePlace(path);
        require(!result.path.isEmpty(), "Could not resolve the save destination.");
        // First, so that the reason is also clear for a .zip or .motrack file, a link, or an interrupted save there.
        checkProtection([&] { requireUnprotectedDestination(path, cancelled); });
        requireFree(files, path, cancelled);
        require(!requested.isSymLink(), "A save cannot replace a link to a file.");
        const auto suffix = requested.suffix();
        if (isFromArchive(document))
            require(suffix.compare("trz", Qt::CaseInsensitive) == 0, "A project from a Tracker archive needs a .trz filename.");
        else
            require(suffix.compare("trk", Qt::CaseInsensitive) == 0, "This project needs a .trk filename.");
        withSaveDestinationLock(path,
                                cancelled,
                                [&](const QString& destination)
                                {
                                    const QFileInfo file(destination);
                                    // As the pair names it: the folder as the file system spells it.
                                    const auto physical =
                                        QDir(QFileInfo(file.absolutePath()).canonicalFilePath()).filePath(file.fileName());
                                    result.path = physical;
                                    TrackerTarget target(requested.absoluteFilePath(), physical, files, options);
                                    replaceTrackerFile(physical, target, document, mediaProjectPath, files, cancelled, observer);
                                    result.status = TrackerSaveStatus::Saved;
                                });
    }
    catch (const Cancelled&)
    {
        refused(TrackerSaveStatus::Cancelled, ProjectError("The save was canceled."));
    }
    catch (const DestinationCheckCancelled& error)
    {
        refused(TrackerSaveStatus::Cancelled, error);
    }
    catch (const TargetChangedError& error)
    {
        result.conflicts = error.conflicts();
        refused(TrackerSaveStatus::Conflict, error);
    }
    catch (const TrackerSaveRefused& error)
    {
        refused(error.status(), error);
    }
    catch (const ProtectedDestinationError& error)
    {
        result.refusal = error.reason();
        refused(TrackerSaveStatus::Protected, error);
    }
    catch (const SaveDestinationError& error)
    {
        refused(error.conflict() == SaveDestinationConflict::Busy ? TrackerSaveStatus::Busy : TrackerSaveStatus::PendingRecovery, error);
    }
    catch (const std::exception& error)
    {
        refused(damaged                          ? TrackerSaveStatus::Damaged
                : cancelled && cancelled->load() ? TrackerSaveStatus::Cancelled
                                                 : TrackerSaveStatus::Failed,
                error);
    }
    if (result.status != TrackerSaveStatus::Saved)
        return result;
    const QFileInfo saved(result.path);
    const auto native = saved.absoluteDir().filePath(saved.completeBaseName() + ".motrack");
    if (present(native))
        result.nativeBeside = native;
    return result;
}

} // namespace

TrackerSaveResult writeTrackerFile(const QString& path,
                                   const WorkspaceDocument& document,
                                   const QString& mediaProjectPath,
                                   SessionFiles& files,
                                   const TrackerSaveOptions& options,
                                   const std::atomic_bool* cancelled,
                                   const PairedSaveObserver& observer)
{
    return writeTrackerSnapshot(path, document, mediaProjectPath, files, options, cancelled, observer);
}

TrackerSaveResult writeTrackerFile(const QString& path,
                                   const ArchiveGroup& group,
                                   SessionFiles& files,
                                   const TrackerSaveOptions& options,
                                   const std::atomic_bool* cancelled,
                                   const PairedSaveObserver& observer)
{
    return writeTrackerSnapshot(path, group, {}, files, options, cancelled, observer);
}

PairedSaveResult recoverPairedDocuments(const QString& recoveryPath,
                                        const std::atomic_bool* cancelled,
                                        const PairedSaveObserver& observer,
                                        const std::optional<QString>& expectedTransaction,
                                        const RecoveryConsent& consent)
{
    PairedSaveResult result;
    result.recoveryPath = QFileInfo(recoveryPath).absoluteFilePath();
    try
    {
        checkCancelled(cancelled);
        const QFileInfo info(recoveryPath);
        const auto parent = QFileInfo(info.absolutePath()).canonicalFilePath();
        require(!parent.isEmpty() && safeName(info.fileName()) && !recordStem(info.fileName()).isEmpty(),
                "Invalid paired-save recovery filename.");
        result.recoveryPath = QDir(parent).filePath(info.fileName());
        const DestinationLock lock(result.recoveryPath);
        const auto observation = qScopeGuard([&result] { stampObservation(result); });
        result.observedRecoveryPath = result.recoveryPath;
        result.recoveryIdentity = observeRecoveryIdentity(result.recoveryPath);
        require(!expectedTransaction || expectedTransaction->isEmpty() ||
                    (!QUuid(*expectedTransaction).isNull() &&
                     QUuid(*expectedTransaction).toString(QUuid::WithoutBraces) == *expectedTransaction),
                "Invalid expected recovery transaction.");
        if (!QFileInfo::exists(result.recoveryPath) && !QFileInfo(result.recoveryPath).isSymLink())
        {
            result.transactionId = expectedTransaction.value_or(QString{});
            result.status = PairedSaveStatus::RecoveryNotNeeded;
            stampObservation(result); // Set before return-value construction, independently of NRVO.
            return result;
        }
        const auto record = readRecord(result.recoveryPath, parent);
        result.transactionId = record.transactionId;
        result.standardPath = QDir(parent).filePath(record.outputs[0].name);
        result.nativePath = QDir(parent).filePath(record.outputs[1].name);
        result.recorded = {result.standardPath, result.nativePath};
        require(!expectedTransaction || *expectedTransaction == record.transactionId,
                "The pending save changed in another instance. Confirm recovery of the new transaction before continuing.");
        require(!present(otherRecordPath(result.recoveryPath)), "Two recovery records claim this project; no output was replaced.");
        PairReadings readings;
        commitPair(record, result, readings, cancelled, observer);
        const auto agreed = pairedPaths(consent.standardPath);
        for (std::size_t i = 0; consent.targets && i < record.outputs.size(); ++i)
        {
            const auto file = result.recorded.at(static_cast<qsizetype>(i));
            if (std::ranges::any_of(agreed, [&](const auto& path) { return sameLocalFile(path, file); }))
                consent.targets->saved(
                    i == 0 ? SaveTarget::Tracker : SaveTarget::Native,
                    {.path = file, .place = file, .state = {.kind = TargetState::Kind::File, .contents = record.outputs.at(i).after}});
        }
    }
    catch (const Cancelled& error)
    {
        failed(result, error, true);
    }
    catch (const std::exception& error)
    {
        failed(result, error, cancelled && cancelled->load());
    }
    return result;
}
} // namespace motrack
