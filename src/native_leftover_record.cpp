#include "native_leftover_record.hpp"

#include "legacy_project.hpp"
#include "workspace_storage.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QRandomGenerator>
#include <QStringList>

#include <algorithm>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>

namespace motrack::detail
{
namespace
{

constexpr QLatin1StringView NAME_CHARACTERS("abcdefghijklmnopqrstuvwxyz0123456789");
constexpr int NAME_LENGTH = 26;
constexpr QLatin1StringView RECORD_SUFFIX(".motrack-leftover.json");
/// For a long name, instead of the target's `.motrack`, so it always has room. It does not end in "!", "~" or
/// ".motrack-save.json", which belong to paired saves and their lock.
constexpr QLatin1StringView COMPACT_SUFFIX("!left");
/// As for the record of a paired save.
constexpr qsizetype MAX_NAME_BYTES = 248;
constexpr QLatin1StringView FORMAT("MoTrackLeftovers");
constexpr int VERSION = 1;
constexpr int ATTEMPTS = 3;

QString folderOf(const QString& target)
{
    return QFileInfo(target).path();
}

QString shown(const QString& target)
{
    return QFileInfo(leftoverRecordPath(target)).fileName();
}

/// Says what to do: nothing else than moving the file lets the student save again under this name.
LeftoverRecordError unusable(const QString& target, LeftoverRecordProblem problem, CallAnswer answer = {})
{
    const auto reason = [problem]() -> std::string_view
    {
        switch (problem)
        {
        case LeftoverRecordProblem::Damaged:
            return "It is damaged.";
        case LeftoverRecordProblem::Newer:
            return "A newer MoTrack made it.";
        case LeftoverRecordProblem::Full:
            return "There are too many of them.";
        case LeftoverRecordProblem::Unreadable:
            break;
        }
        return "It cannot be read, or it is not a file.";
    };
    return {.unusable = problem,
            .message = "The file \"" + shown(target).toStdString() +
                       "\" is in the way of saving this project. It only lists temporary files that interrupted saves have left in this "
                       "folder. " +
                       std::string(reason()) + " Move it to another folder, and then save again.",
            .answer = std::move(answer)};
}

LeftoverRecordError busy(const QString& target, CallAnswer answer)
{
    return {.unusable = {},
            .busy = true,
            .message = "Another program is using the file \"" + shown(target).toStdString() + "\" at the moment. Try it again.",
            .answer = std::move(answer)};
}

LeftoverRecordError notWritten(const QString& target, CallAnswer answer)
{
    if (answer.result == CallResult::Blocked)
    {
        return busy(target, std::move(answer));
    }
    return {.unusable = {},
            .busy = false,
            .message = "The file \"" + shown(target).toStdString() + "\", which lists the temporary files of a save, could not be written.",
            .answer = std::move(answer)};
}

CallResult resultOf(const CallAnswer& answer)
{
    return answer.result;
}
CallResult resultOf(const OpenedFile& file)
{
    return file ? CallResult::Done : file.error().result;
}

/// Tries a call again while somebody has the file open.
template <typename Work> auto patiently(ReplacementCalls& calls, const std::atomic_bool* cancelled, const Work& work)
{
    constexpr int TRIES = 20;
    constexpr int WAIT_MS = 25;
    for (int attempt = 1;; ++attempt)
    {
        auto result = work();
        if (resultOf(result) != CallResult::Blocked || attempt == TRIES || (cancelled != nullptr && cancelled->load()))
        {
            return result;
        }
        calls.pause(WAIT_MS);
    }
}

// ---- The content

/// Every unit of UTF-16 survives: as UTF-8, U+FEFF at the start and half of a surrogate pair would be lost (#442).
QByteArray quoted(const QString& text)
{
    constexpr int HEX = 16;
    constexpr int DIGITS = 4;
    QByteArray result("\"");
    for (const auto character : text)
    {
        const auto unit = character.unicode();
        if (unit >= ' ' && unit <= '~' && unit != '"' && unit != '\\')
        {
            result += static_cast<char>(unit);
        }
        else
        {
            result += "\\u" + QByteArray::number(unit, HEX).rightJustified(DIGITS, '0');
        }
    }
    return result + '"';
}

QByteArray encode(const QString& target, const LeftoverEntries& entries)
{
    QByteArray files;
    for (const auto& entry : entries)
    {
        files += files.isEmpty() ? "\n" : ",\n";
        files += R"(    {"name": )" + quoted(entry.name) + R"(, "saveId": ")" + entry.saveId.toByteArray(QUuid::WithoutBraces) + '"';
        if (entry.kept)
        {
            files += R"(, "kept": {"size": )" + QByteArray::number(entry.kept->size) + R"(, "sha256": ")" + entry.kept->sha256.toHex() +
                     R"(", "modified": )" + QByteArray::number(entry.kept->modified) + '}';
        }
        files += '}';
    }
    return "{\n  \"format\": " + quoted(FORMAT) + ",\n  \"version\": " + QByteArray::number(VERSION) +
           ",\n  \"target\": " + quoted(QFileInfo(target).fileName()) + ",\n  \"files\": [" + files + "\n  ]\n}\n";
}

bool hasKeys(const QJsonObject& object, const QStringList& keys)
{
    return object.keys() == keys;
}

/// Nothing if it is no whole number from 0.
std::optional<qint64> wholeNumber(const QJsonValue& value)
{
    const auto number = value.toInteger(-1);
    return number < 0 ? std::nullopt : std::optional(number);
}

std::optional<KeptLeftover> decodeKept(const QJsonValue& value)
{
    const auto object = value.toObject();
    const auto size = wholeNumber(object.value("size"));
    const auto modified = wholeNumber(object.value("modified"));
    const auto digits = object.value("sha256").toString().toLatin1();
    const auto digest = QByteArray::fromHex(digits);
    if (!hasKeys(object, {"modified", "sha256", "size"}) || !size || !modified ||
        digest.size() != QCryptographicHash::hashLength(QCryptographicHash::Sha256) || digest.toHex() != digits)
    {
        return std::nullopt;
    }
    return KeptLeftover{.size = *size, .sha256 = digest, .modified = *modified};
}

std::optional<LeftoverEntry> decodeEntry(const QJsonValue& value)
{
    const auto object = value.toObject();
    const bool isKept = object.contains("kept");
    LeftoverEntry entry{.name = object.value("name").toString(), .saveId = QUuid::fromString(object.value("saveId").toString())};
    if (!hasKeys(object, isKept ? QStringList{"kept", "name", "saveId"} : QStringList{"name", "saveId"}) ||
        entry.name.size() != NAME_LENGTH ||
        !std::ranges::all_of(entry.name, [](QChar character) { return NAME_CHARACTERS.contains(character); }) || entry.saveId.isNull() ||
        entry.saveId.toString(QUuid::WithoutBraces) != object.value("saveId").toString())
    {
        return std::nullopt;
    }
    if (isKept)
    {
        entry.kept = decodeKept(object.value("kept"));
        if (!entry.kept)
        {
            return std::nullopt;
        }
    }
    return entry;
}

/// The name in the record can be another one than the target's: the student can have renamed both files. The entries are
/// right then too, because each file shows whose it is. But the name is used to look for a running save, so it is no path.
bool isTargetName(const QString& name, const QString& target)
{
    return name == QFileInfo(target).fileName() ||
           (name.endsWith(".motrack", Qt::CaseInsensitive) && name.toUtf8().size() <= MAX_NAME_BYTES + RECORD_SUFFIX.size() &&
            std::ranges::none_of(name, [](QChar unit) { return unit < QChar(' ') || QStringLiteral("/\\:").contains(unit); }));
}

std::expected<LeftoverRecord, LeftoverRecordError> noRecord(const QString& target)
{
    return LeftoverRecord{.target = QFileInfo(target).fileName(), .files = {}};
}

std::expected<LeftoverRecord, LeftoverRecordError> decode(const QString& target, const QByteArray& bytes)
{
    QJsonObject object;
    try
    {
        object = parseWorkspaceJson(bytes);
    }
    catch (const ProjectError&)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Damaged));
    }
    if (object.value("format") != FORMAT)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Damaged));
    }
    if (wholeNumber(object.value("version")).value_or(0) > VERSION)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Newer));
    }
    const auto files = object.value("files").toArray();
    const auto name = object.value("target").toString();
    if (!hasKeys(object, {"files", "format", "target", "version"}) || object.value("version") != VERSION ||
        !object.value("files").isArray() || !isTargetName(name, target) || files.size() > MAX_LEFTOVERS)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Damaged));
    }
    LeftoverEntries entries;
    for (const auto& file : files)
    {
        auto entry = decodeEntry(file);
        if (!entry || std::ranges::contains(entries, entry->name, &LeftoverEntry::name))
        {
            return std::unexpected(unusable(target, LeftoverRecordProblem::Damaged));
        }
        entries.push_back(*std::move(entry));
    }
    return LeftoverRecord{.target = name, .files = std::move(entries)};
}

// ---- The file

/// The exact bytes. Nothing if there is no record.
std::expected<std::optional<QByteArray>, LeftoverRecordError>
readRecord(ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled)
{
    const auto path = leftoverRecordPath(target);
    if (calls.present(path) == std::optional(false))
    {
        return std::nullopt;
    }
    const auto open = [&]
    {
        return calls.openOwn(path, OwnAccess::Read);
    };
    auto file = patiently(calls, cancelled, open);
    // Windows refuses a file that is just being deleted with another error.
    constexpr int WAIT_MS = 5;
    for (int attempt = 1; resultOf(file) == CallResult::Failed && attempt < ATTEMPTS; ++attempt)
    {
        calls.pause(WAIT_MS);
        file = patiently(calls, cancelled, open);
    }
    if (resultOf(file) == CallResult::Blocked)
    {
        return std::unexpected(busy(target, file.error()));
    }
    if (!file)
    {
        if (file.error().result == CallResult::Missing && calls.present(path) == std::optional(false))
        {
            return std::nullopt;
        }
        return std::unexpected(unusable(target, LeftoverRecordProblem::Unreadable, file.error()));
    }
    auto bytes = (*file)->read(MAX_LEFTOVER_RECORD_BYTES + 1);
    if ((*file)->error() != QFileDevice::NoError)
    {
        return std::unexpected(unusable(
            target, LeftoverRecordProblem::Unreadable, {.result = CallResult::Failed, .error = 0, .cause = (*file)->errorString()}));
    }
    file->reset(); // An open record can be in the way of its replacement.
    if (bytes.size() > MAX_LEFTOVER_RECORD_BYTES)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Damaged));
    }
    return bytes;
}

/// A small file that nobody else has a reason to open.
std::expected<QByteArray, CallAnswer> contentOf(ReplacementCalls& calls, const QString& path)
{
    const auto file = calls.openOwn(path, OwnAccess::Read);
    if (!file)
    {
        return std::unexpected(file.error());
    }
    auto bytes = (*file)->read(MAX_LEFTOVER_RECORD_BYTES + 1);
    if ((*file)->error() != QFileDevice::NoError)
    {
        return std::unexpected(CallAnswer{.result = CallResult::Failed, .error = 0, .cause = (*file)->errorString()});
    }
    return bytes;
}

/// Whether this is surely the file with these bytes, or with only the first of them.
bool isOurs(const std::expected<QByteArray, CallAnswer>& content, const QByteArray& bytes)
{
    return content && !content->isEmpty() && bytes.startsWith(*content);
}

CallAnswer deleteRecord(ReplacementCalls& calls, const QString& path, const QByteArray& known, const std::atomic_bool* cancelled)
{
    auto file = patiently(calls, cancelled, [&] { return calls.openOwn(path, OwnAccess::Alone); });
    if (!file)
    {
        // A drive without locks has no other reader that matters: nobody loses anything if the record goes.
        if (file.error().result != CallResult::NotSupported)
        {
            return file.error().result == CallResult::Missing ? CallAnswer{} : file.error();
        }
        file = calls.openOwn(path, OwnAccess::Read);
        if (!file)
        {
            return file.error();
        }
    }
    if ((*file)->read(MAX_LEFTOVER_RECORD_BYTES + 1) != known)
    {
        return {.result = CallResult::Failed, .error = 0, .cause = {}};
    }
    auto removed = calls.remove(**file, path);
    file->reset();
    if (!removed.done() && contentOf(calls, path) == known)
    {
        removed = calls.removeByName(path); // Without identities, only the content shows which file it is.
    }
    return removed;
}

/// The new record until it has its name.
class NewRecord
{
  public:
    NewRecord(ReplacementCalls& calls, const QString& folder, const QByteArray& bytes) : m_Calls(calls), m_Bytes(bytes)
    {
        for (int attempt = 1; attempt <= ATTEMPTS; ++attempt)
        {
            // Another ending than the one of a project's temporary file, which has none.
            const auto path = QDir(folder).filePath(randomTemporaryName() + ".json");
            auto made = m_Calls.create(path, {});
            if (made)
            {
                m_Path = path;
                m_File = std::move(*made);
                return;
            }
            m_Answer = made.error();
            if (m_Answer.result != CallResult::Exists)
            {
                return;
            }
        }
    }
    ~NewRecord()
    {
        if (m_Path.isEmpty() || (m_File && m_Calls.remove(*m_File, m_Path).done()))
        {
            return;
        }
        m_File.reset();
        // Without identities, only the content shows which file it is. An empty one could be somebody else's, so it stays.
        if (m_Calls.present(m_Path) != std::optional(false) && isOurs(contentOf(m_Calls, m_Path), m_Bytes))
        {
            std::ignore = m_Calls.removeByName(m_Path);
        }
    }
    NewRecord(const NewRecord&) = delete;
    NewRecord& operator=(const NewRecord&) = delete;
    NewRecord(NewRecord&&) = delete;
    NewRecord& operator=(NewRecord&&) = delete;

    CallAnswer write()
    {
        if (!m_File)
        {
            return m_Answer;
        }
        if (m_File->write(m_Bytes) != m_Bytes.size())
        {
            return {.result = CallResult::Failed, .error = 0, .cause = m_File->errorString()};
        }
        const auto synced = m_Calls.sync(*m_File);
        return synced.result == CallResult::NotSupported ? CallAnswer{} : synced;
    }

    /// Replaces the record only while it still has the bytes of `old`, or makes it if there was none.
    CallAnswer moveTo(const QString& path, const std::optional<QByteArray>& old, const std::atomic_bool* cancelled)
    {
        auto answer = tryWays(path, old, cancelled);
        // A network drive can lose the answer of a rename that worked.
        const bool gone = m_Calls.present(m_Path) == std::optional(false);
        if (!answer.done() && gone)
        {
            m_File.reset();
            if (contentOf(m_Calls, path) == m_Bytes)
            {
                answer = {};
            }
        }
        if (answer.done() || gone)
        {
            m_Path.clear();
            m_File.reset(); // On Windows, nobody can read the record while it is open here.
        }
        return answer;
    }
    /// Somebody else has changed or deleted the record since it was read.
    [[nodiscard]] bool foundAnother() const
    {
        return m_FoundAnother;
    }

  private:
    /// Directly before each try. No system has a rename that checks the content, so a change after this look is not seen.
    CallAnswer check(const QString& path, const std::optional<QByteArray>& old)
    {
        if (!old)
        {
            return {};
        }
        const auto now = contentOf(m_Calls, path);
        if (!now && now.error().result == CallResult::Blocked)
        {
            return now.error();
        }
        m_FoundAnother = now ? *now != *old : now.error().result == CallResult::Missing;
        return now && !m_FoundAnother ? CallAnswer{} : CallAnswer{.result = CallResult::Failed, .error = 0, .cause = {}};
    }

    CallAnswer tryWays(const QString& path, const std::optional<QByteArray>& old, const std::atomic_bool* cancelled)
    {
        const auto exists = old ? IfExists::Replace : IfExists::Refuse;
        const auto other = [](const CallAnswer& answer)
        {
            return answer.result == CallResult::NotSupported || answer.result == CallResult::Blocked;
        };
        auto answer =
            patiently(m_Calls,
                      cancelled,
                      [&]
                      {
                          if (auto checked = check(path, old); !checked.done())
                          {
                              return checked;
                          }
                          const auto renamed = m_Calls.rename(*m_File, m_Path, path, exists);
                          return other(renamed) && m_Calls.hasOlderWays() ? m_Calls.plainRename(*m_File, m_Path, path, exists) : renamed;
                      });
        if (m_Calls.hasOlderWays())
        {
            if (other(answer))
            {
                m_File.reset();
                answer = patiently(m_Calls,
                                   cancelled,
                                   [&]
                                   {
                                       auto checked = check(path, old);
                                       return checked.done() ? m_Calls.renameByName(m_Path, path, exists) : checked;
                                   });
            }
        }
        else if (answer.result == CallResult::NotSupported && exists == IfExists::Refuse && m_Calls.present(path) == std::optional(false))
        {
            // Only MoTrack uses this name, and only with the lock that this process has.
            answer = m_Calls.rename(*m_File, m_Path, path, IfExists::Replace);
        }
        return answer;
    }

    ReplacementCalls& m_Calls;
    const QByteArray& m_Bytes;
    QString m_Path; ///< Empty once it is gone.
    std::unique_ptr<QFile> m_File;
    CallAnswer m_Answer;
    bool m_FoundAnother = false;
};

} // namespace

QString randomTemporaryName()
{
    QString name;
    for (int i = 0; i < NAME_LENGTH; ++i)
    {
        name += NAME_CHARACTERS.at(QRandomGenerator::system()->bounded(static_cast<int>(NAME_CHARACTERS.size())));
    }
    return name;
}

QString leftoverRecordPath(const QString& target)
{
    const QFileInfo info(target);
    const auto name = info.fileName() + RECORD_SUFFIX;
    return QDir(info.path()).filePath(name.toUtf8().size() <= MAX_NAME_BYTES ? name : info.completeBaseName() + COMPACT_SUFFIX);
}

std::expected<LeftoverRecord, LeftoverRecordError>
readLeftoverRecord(ReplacementCalls& calls, const QString& target, const std::atomic_bool* cancelled)
{
    const auto bytes = readRecord(calls, target, cancelled);
    if (!bytes)
    {
        return std::unexpected(bytes.error());
    }
    return *bytes ? decode(target, **bytes) : noRecord(target);
}

namespace
{

/// With `again`, it starts anew if somebody else has changed the record. Then nothing was replaced.
std::expected<void, LeftoverRecordError> changeOnce(ReplacementCalls& calls,
                                                    const QString& target,
                                                    const std::function<void(LeftoverEntries&)>& change,
                                                    const std::atomic_bool* cancelled,
                                                    bool& again)
{
    const auto path = leftoverRecordPath(target);
    const auto old = readRecord(calls, target, cancelled);
    if (!old)
    {
        return std::unexpected(old.error());
    }
    auto record = *old ? decode(target, **old) : noRecord(target);
    if (!record)
    {
        return std::unexpected(record.error());
    }
    auto& entries = record->files;
    const auto before = entries;
    change(entries);
    if (entries.size() > MAX_LEFTOVERS)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Full));
    }
    if (entries.empty())
    {
        const auto removed = *old ? deleteRecord(calls, path, **old, cancelled) : CallAnswer{};
        return removed.done() ? std::expected<void, LeftoverRecordError>{} : std::unexpected(notWritten(target, removed));
    }
    if (entries == before)
    {
        return {};
    }
    const auto bytes = encode(target, entries);
    if (bytes.size() > MAX_LEFTOVER_RECORD_BYTES)
    {
        return std::unexpected(unusable(target, LeftoverRecordProblem::Full));
    }
    NewRecord written(calls, folderOf(target), bytes);
    auto answer = written.write();
    if (answer.done())
    {
        answer = written.moveTo(path, *old, cancelled);
    }
    if (!answer.done())
    {
        again = written.foundAnother();
        return std::unexpected(notWritten(target, std::move(answer)));
    }
    // An error here matters only for a power cut, and is no reason to refuse every save on such a drive.
    std::ignore = calls.syncFolder(folderOf(target));
    return {};
}

} // namespace

std::expected<void, LeftoverRecordError> changeLeftoverRecord(ReplacementCalls& calls,
                                                              const QString& target,
                                                              const std::function<void(LeftoverEntries&)>& change,
                                                              const std::atomic_bool* cancelled)
{
    for (int attempt = 1;; ++attempt)
    {
        bool again = false;
        auto changed = changeOnce(calls, target, change, cancelled, again);
        if (changed || !again || attempt == ATTEMPTS)
        {
            return changed;
        }
    }
}

std::expected<void, LeftoverRecordError> forgetLeftover(ReplacementCalls& calls, const QString& target, const QString& name)
{
    for (int attempt = 1;; ++attempt)
    {
        auto changed = changeLeftoverRecord(calls,
                                            target,
                                            [&name](LeftoverEntries& entries)
                                            { std::erase_if(entries, [&name](const auto& entry) { return entry.name == name; }); });
        if (changed || changed.error().busy || attempt == ATTEMPTS)
        {
            return changed;
        }
    }
}

} // namespace motrack::detail
