#include "native_envelope.hpp"

#include "archive_members.hpp"
#include "legacy_project.hpp"
#include "native_document.hpp"
#include "workspace_storage.hpp"

#include <QCryptographicHash>
#include <QHash>
#include <QJsonArray>
#include <QJsonValue>
#include <QLatin1StringView>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace motrack
{
namespace
{

constexpr qsizetype HASH_CHUNK_BYTES = qsizetype{1024} * 1024;

/// A broken rule. The reader and the writer have different messages for it, and neither lets it out.
class Refusal final : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

[[noreturn]] void refuse(std::string_view reason)
{
    throw Refusal(std::string(reason));
}

void require(bool valid, std::string_view reason)
{
    if (!valid)
    {
        refuse(reason);
    }
}

void requireRunning(const std::atomic_bool* cancelled)
{
    if (cancelled != nullptr && cancelled->load())
    {
        throw ProjectError("The work on the project's data was canceled.");
    }
}

/// The first key that the format does not have there.
std::optional<std::string> unknownKey(const QJsonObject& object, std::initializer_list<QLatin1StringView> allowed)
{
    for (auto key = object.constBegin(); key != object.constEnd(); ++key)
    {
        if (!std::ranges::contains(allowed, key.key()))
        {
            constexpr qsizetype LONGEST = 80; // It can be as long as the file.
            return key.key().left(LONGEST).toStdString();
        }
    }
    return std::nullopt;
}

/// A reader that ignored such a key would drop it on the next save.
void requireKeys(const QJsonObject& object, std::initializer_list<QLatin1StringView> allowed, std::string_view where)
{
    if (const auto key = unknownKey(object, allowed))
    {
        refuse(std::string(where) + " holds the unknown key \"" + *key + "\".");
    }
}

QJsonObject readObject(const QJsonValue& value, std::string_view reason)
{
    require(value.isObject(), reason);
    return value.toObject();
}

QJsonArray readArray(const QJsonValue& value, std::string_view reason)
{
    require(value.isArray(), reason);
    return value.toArray();
}

QString readString(const QJsonValue& value, std::string_view reason)
{
    require(value.isString(), reason);
    return value.toString();
}

QString idText(const QUuid& id)
{
    return id.toString(QUuid::WithoutBraces);
}

QUuid readId(const QJsonValue& value, std::string_view reason)
{
    const auto text = readString(value, reason);
    const auto id = QUuid::fromString(text);
    require(!id.isNull() && idText(id) == text, reason);
    return id;
}

/// An index into a list with `count` items, or nothing.
std::optional<int> indexOf(const QJsonValue& value, std::size_t count)
{
    const auto number = value.toDouble(-1);
    if (number < 0 || number >= static_cast<double>(count) || number != std::floor(number))
    {
        return std::nullopt;
    }
    return static_cast<int>(number);
}

qint64 readSize(const QJsonValue& value, std::string_view reason)
{
    const auto text = readString(value, reason);
    const auto size = text.toLongLong();
    require(size > 0 && QString::number(size) == text, reason);
    return size;
}

/// Exactly `size` bytes from lowercase hexadecimal digits, or nothing. It needs no other copy of the digits.
QByteArray bytesOfHex(const QString& digits, qint64 size)
{
    if (digits.size() % 2 != 0 || digits.size() / 2 != size)
    {
        return {};
    }
    const auto valueOf = [](QChar digit)
    {
        const int code = digit.unicode();
        if (code >= '0' && code <= '9')
        {
            return code - '0';
        }
        return code >= 'a' && code <= 'f' ? code - 'a' + 10 : -1;
    };
    QByteArray bytes(size, Qt::Uninitialized);
    auto* target = bytes.data();
    const auto* source = digits.constData();
    for (qsizetype i = 0; i < size; ++i)
    {
        const auto high = valueOf(source[2 * i]);
        const auto low = valueOf(source[(2 * i) + 1]);
        if (high < 0 || low < 0)
        {
            return {};
        }
        target[i] = static_cast<char>((high * 16) + low);
    }
    return bytes;
}

std::vector<ArchiveRecord> readArchives(const QJsonValue& value)
{
    constexpr std::string_view TOO_LARGE = "its Tracker files are too large.";
    const auto list = readArray(value, "the Tracker files are not a list.");
    require(list.size() <= MAX_CONTAINER_ARCHIVES, "it has too many Tracker files.");
    std::vector<ArchiveRecord> result;
    result.reserve(static_cast<std::size_t>(list.size()));
    qint64 total = 0;
    for (const auto& entry : list)
    {
        const auto object = readObject(entry, "a Tracker file's record is not an object.");
        requireKeys(object, {QLatin1StringView("size"), QLatin1StringView("sha256")}, "a Tracker file's record");
        ArchiveRecord record{.size = readSize(object.value("size"), "the size of a Tracker file is not valid."), .sha256 = {}};
        // Compared before it is added, so the sum cannot overflow.
        require(record.size <= MAX_TRACKER_ARCHIVE_BYTES, TOO_LARGE);
        total += record.size;
        require(total <= MAX_CONTAINER_ARCHIVE_BYTES, TOO_LARGE);
        record.sha256 = bytesOfHex(readString(object.value("sha256"), "the digest of a Tracker file is not a string."), MEDIA_HASH_BYTES);
        result.push_back(std::move(record));
    }
    return result;
}

/// One block table can have almost all of the JSON, and Qt gives it as UTF-16. That copy ends with this function, so
/// there is never more than one.
MediaRecord readMediaRecord(const QJsonValue& value, const std::atomic_bool* cancelled)
{
    const auto object = readObject(value, "a media record is not an object.");
    requireKeys(object,
                {QLatin1StringView("size"),
                 QLatin1StringView("blockSize"),
                 QLatin1StringView("digest"),
                 QLatin1StringView("blocks"),
                 QLatin1StringView("missing")},
                "a media record");
    MediaRecord record;
    record.size = readSize(object.value("size"), "the size of a media file is not valid.");
    require(object.value("blockSize").toDouble() == static_cast<double>(MEDIA_BLOCK_BYTES),
            "the block size of a media file is not supported.");
    record.missing = object.contains("missing");
    const auto digest = object.value("digest");
    // The digest of media that was left out can be unknown, because the damage was in the digest.
    if (!record.missing || !digest.isNull())
    {
        record.digest = bytesOfHex(readString(digest, "the digest of a media file is not a string."), MEDIA_HASH_BYTES);
    }
    require(!record.missing || object.value("missing").toBool(), "the mark of a media file that was left out is not valid.");
    require(!record.missing || !object.contains("blocks"), "a media file that was left out has a block table.");
    if (record.missing)
    {
        return record; // Nothing of it is left to be damaged.
    }
    record.blocks = bytesOfHex(readString(object.value("blocks"), "the block table of a media file is not a string."),
                               mediaBlockCount(record.size) * MEDIA_HASH_BYTES);
    if (record.digest.isEmpty() || record.blocks.isEmpty() || mediaDigest(record.size, record.blocks, cancelled) != record.digest)
    {
        record.damage = MediaDamage::Record;
    }
    return record;
}

std::vector<MediaRecord> readMedia(const QJsonValue& value, const std::atomic_bool* cancelled)
{
    const auto list = readArray(value, "the media files are not a list.");
    require(list.size() <= MAX_CONTAINER_MEDIA, "it has too many media files.");
    std::vector<MediaRecord> result;
    result.reserve(static_cast<std::size_t>(list.size()));
    std::set<std::pair<qint64, QByteArray>> identities;
    for (const auto& entry : list)
    {
        requireRunning(cancelled);
        auto record = readMediaRecord(entry, cancelled);
        // A wrong digest can look like the one of another file. It damages only its own media.
        const bool known = record.damage == MediaDamage::None && !record.digest.isEmpty();
        require(!known || identities.emplace(record.size, record.digest).second, "two media records are for the same file.");
        result.push_back(std::move(record));
    }
    return result;
}

/// Takes `stored` out of a document, or says what is wrong.
std::optional<std::string> readDocument(const QJsonValue& value, std::size_t mediaCount, EnvelopeExperiment& experiment)
{
    if (!value.isObject())
    {
        return "a document is not an object.";
    }
    auto body = value.toObject();
    for (const auto key : {QLatin1StringView("format"), QLatin1StringView("version"), QLatin1StringView("checksum")})
    {
        if (body.contains(key))
        {
            return "a document holds the unknown key \"" + std::string(key.data(), static_cast<std::size_t>(key.size())) + "\".";
        }
    }
    if (!body.value("media").isObject())
    {
        return "the media fields are not an object.";
    }
    auto media = body.value("media").toObject();
    const auto stored = media.take("stored");
    body.insert("media", media);
    if (stored.isArray())
    {
        const auto list = stored.toArray();
        auto& indexes = experiment.stored.emplace();
        indexes.reserve(static_cast<std::size_t>(list.size()));
        for (const auto& entry : list)
        {
            const auto index = indexOf(entry, mediaCount);
            if (!index)
            {
                return "a document uses a media file that does not exist.";
            }
            indexes.push_back(*index);
        }
    }
    else if (!stored.isNull())
    {
        return "a document's list of media files is neither null nor a list.";
    }
    experiment.body = std::move(body);
    return std::nullopt;
}

/// Reads a group's member, or says what is wrong inside it.
std::optional<std::string>
readMember(const QJsonObject& object, std::size_t mediaCount, QSet<QString>& names, EnvelopeExperiment& experiment)
{
    if (const auto key = unknownKey(object, {QLatin1StringView("id"), QLatin1StringView("member"), QLatin1StringView("document")}))
    {
        return "a member of an archive group holds the unknown key \"" + *key + "\".";
    }
    experiment.member = object.value("member").toString();
    // JSON escapes can spell a lone surrogate, which has no UTF-8 form.
    if (experiment.member.isEmpty() || !experiment.member.isValidUtf16())
    {
        return "the name of a member of an archive group is not valid.";
    }
    const auto name = archiveMemberKey(experiment.member);
    if (names.contains(name))
    {
        return "an archive group has the same member twice.";
    }
    names.insert(name);
    return readDocument(object.value("document"), mediaCount, experiment);
}

/// Reads a source. A wrong kind, archive index or number of members, or an ID that is not valid, refuses the file.
/// Everything else that is wrong stops only this source. Its other members are still read, for their IDs.
EnvelopeSource readSource(const QJsonValue& value, const NativeEnvelope& envelope)
{
    const auto object = readObject(value, "a source is not an object.");
    const auto kind = object.value("kind");
    const bool group = kind == QLatin1StringView("archive-group");
    require(group || kind == QLatin1StringView("document"), "a source has an unknown kind.");
    const auto id = readId(object.value("id"), "the ID of a source is not valid.");
    EnvelopeSource source;
    const auto archive = object.value("archive");
    source.archive = indexOf(archive, envelope.archives.size());
    require(source.archive || (!group && archive.isNull()), "a source names a Tracker file that does not exist.");
    const auto note = [&source](std::optional<std::string> problem)
    {
        if (problem && !source.problem)
        {
            source.problem = {.kind = SourceProblem::Kind::Refused, .reason = std::move(*problem)};
        }
    };
    const auto contentKey = group ? QLatin1StringView("members") : QLatin1StringView("document");
    if (const auto key = unknownKey(object, {QLatin1StringView("kind"), QLatin1StringView("id"), QLatin1StringView("archive"), contentKey}))
    {
        note("a source holds the unknown key \"" + *key + "\".");
    }
    if (!group)
    {
        source.experiments.push_back({.id = id, .member = {}, .body = {}, .stored = {}});
        note(readDocument(object.value("document"), envelope.media.size(), source.experiments.back()));
        return source;
    }
    source.groupId = id;
    const auto members = readArray(object.value("members"), "the members of an archive group are not a list.");
    require(!members.isEmpty(), "an archive group has no members.");
    require(members.size() <= MAX_ENVELOPE_EXPERIMENTS, "it has too many experiments.");
    source.experiments.reserve(static_cast<std::size_t>(members.size()));
    QSet<QString> names;
    for (const auto& entry : members)
    {
        const auto member = readObject(entry, "a member of an archive group is not an object.");
        auto& experiment = source.experiments.emplace_back();
        experiment.id = readId(member.value("id"), "the ID of a member of an archive group is not valid.");
        note(readMember(member, envelope.media.size(), names, experiment));
    }
    return source;
}

std::vector<EnvelopeSource> readSources(const QJsonValue& value, const NativeEnvelope& envelope, const std::atomic_bool* cancelled)
{
    const auto list = readArray(value, "the sources are not a list.");
    require(!list.isEmpty(), "it has no experiments.");
    require(list.size() <= MAX_ENVELOPE_SOURCES, "it has too many sources.");
    std::vector<EnvelopeSource> result;
    result.reserve(static_cast<std::size_t>(list.size()));
    std::size_t experiments = 0;
    QSet<QUuid> ids;
    std::vector<bool> usedArchives(envelope.archives.size());
    const auto requireNew = [&ids](const QUuid& id)
    {
        require(!ids.contains(id), "an ID is used twice.");
        ids.insert(id);
    };
    for (const auto& entry : list)
    {
        requireRunning(cancelled);
        auto source = readSource(entry, envelope);
        experiments += source.experiments.size();
        require(experiments <= MAX_ENVELOPE_EXPERIMENTS, "it has too many experiments.");
        if (source.groupId)
        {
            requireNew(*source.groupId);
        }
        for (const auto& experiment : source.experiments)
        {
            requireNew(experiment.id);
        }
        if (source.archive)
        {
            const auto index = static_cast<std::size_t>(*source.archive);
            require(!usedArchives[index], "two sources have the same Tracker file.");
            usedArchives[index] = true;
        }
        result.push_back(std::move(source));
    }
    require(!std::ranges::contains(usedArchives, false), "a Tracker file belongs to no source.");
    return result;
}

EnvelopeView readView(const QJsonValue& value, const std::vector<EnvelopeSource>& sources)
{
    const auto object = readObject(value, "the view is not an object.");
    requireKeys(object, {QLatin1StringView("shown"), QLatin1StringView("selected")}, "the view");
    constexpr qsizetype HIDDEN = (std::numeric_limits<qsizetype>::max)();
    QHash<QUuid, qsizetype> positions;
    for (const auto& source : sources)
    {
        for (const auto& experiment : source.experiments)
        {
            positions.insert(experiment.id, HIDDEN);
        }
    }
    EnvelopeView view;
    for (const auto& entry : readArray(object.value("shown"), "the shown experiments are not a list."))
    {
        const auto id = readId(entry, "the ID of a shown experiment is not valid.");
        const auto position = positions.find(id);
        require(position != positions.end(), "the view shows an experiment that does not exist.");
        require(*position == HIDDEN, "the view shows an experiment twice.");
        *position = std::ssize(view.shown);
        view.shown.push_back(id);
    }
    if (const auto selected = object.value("selected"); !selected.isNull())
    {
        view.selected = readId(selected, "the ID of the selected experiment is not valid.");
        require(std::ranges::contains(view.shown, *view.selected), "the selected experiment is not shown.");
    }
    qsizetype previous = 0;
    for (const auto& source : sources)
    {
        auto first = HIDDEN;
        for (const auto& experiment : source.experiments)
        {
            first = std::min(first, positions.value(experiment.id));
        }
        require(first >= previous, "the sources are not in the order in which they are shown.");
        previous = first;
    }
    return view;
}

/// Everything that the JSON alone shows.
EnvelopeContents parseEnvelope(const QByteArray& json, const std::atomic_bool* cancelled)
{
    requireRunning(cancelled);
    require(json.size() <= MAX_WORKSPACE_JSON_BYTES, "its data is too large.");
    auto object = parseWorkspaceJson(json);
    require(object.value("format") == QLatin1StringView("MoTrack"), "it is not a MoTrack document.");
    // Before anything else is read, so nothing of a newer format is misread, whatever its checksum is.
    if (const auto version = object.value("version").toInt(); version > NATIVE_ENVELOPE_VERSION)
    {
        throw newerVersionError(version);
    }
    require(object.value("version").toInt() == NATIVE_ENVELOPE_VERSION, "a file with this content must have version 8.");
    EnvelopeContents result;
    result.checksum = detail::takeEnvelopeChecksum(json, object, cancelled);
    requireKeys(object,
                {QLatin1StringView("format"),
                 QLatin1StringView("version"),
                 QLatin1StringView("requires"),
                 QLatin1StringView("saveId"),
                 QLatin1StringView("archives"),
                 QLatin1StringView("media"),
                 QLatin1StringView("sources"),
                 QLatin1StringView("view")},
                "the file");
    for (const auto& feature : readArray(object.value("requires"), "the required features are not a list."))
    {
        // This build implements no optional feature, as in version 7.
        throw missingFeatureError(readString(feature, "a required feature is not a string.").toStdString());
    }
    auto& envelope = result.envelope;
    envelope.saveId = readId(object.value("saveId"), "its save ID is not valid.");
    envelope.archives = readArchives(object.value("archives"));
    envelope.media = readMedia(object.value("media"), cancelled);
    envelope.sources = readSources(object.value("sources"), envelope, cancelled);
    envelope.view = readView(object.value("view"), envelope.sources);
    return result;
}

void compareWithDirectory(NativeEnvelope& envelope, const ContainerDirectory& directory)
{
    require(envelope.saveId == directory.saveId, "it has two different save IDs.");
    const auto sameSize = [](const auto& record, const ContainerEntry& entry)
    {
        return record.size == entry.size;
    };
    require(std::ranges::equal(envelope.archives, directory.archives, sameSize), "its list of Tracker files does not match its content.");
    for (auto& source : envelope.sources)
    {
        if (!source.archive || source.problem)
        {
            continue;
        }
        const auto& entry = directory.archives[static_cast<std::size_t>(*source.archive)];
        if (entry.unreadable)
        {
            source.problem = {.kind = SourceProblem::Kind::Unreadable, .reason = "its Tracker file could not be read."};
        }
        else if (!entry.dataPosition)
        {
            source.problem = {.kind = SourceProblem::Kind::Refused, .reason = "its Tracker file is damaged."};
        }
    }
    constexpr std::string_view WRONG_MEDIA = "its list of media files does not match its content.";
    auto entry = directory.media.begin();
    for (std::size_t i = 0; i < envelope.media.size(); ++i)
    {
        auto& record = envelope.media[i];
        const bool stored = entry != directory.media.end() && std::cmp_equal(entry->index, i);
        require(stored != record.missing, WRONG_MEDIA);
        if (!stored)
        {
            continue;
        }
        require(sameSize(record, *entry), WRONG_MEDIA);
        if (!entry->dataPosition && record.damage == MediaDamage::None)
        {
            record.damage = entry->unreadable ? MediaDamage::Unreadable : MediaDamage::Entry;
        }
        ++entry;
    }
    require(entry == directory.media.end(), WRONG_MEDIA);
}

QString hexText(const QByteArray& bytes)
{
    return QString::fromLatin1(bytes.toHex());
}

QJsonObject mediaObject(const MediaRecord& record)
{
    QJsonObject object{{"size", QString::number(record.size)}, {"blockSize", MEDIA_BLOCK_BYTES}, {"digest", hexText(record.digest)}};
    if (record.missing)
    {
        if (record.digest.isEmpty())
        {
            object.insert("digest", QJsonValue::Null);
        }
        object.insert("missing", true);
    }
    else
    {
        object.insert("blocks", hexText(record.blocks));
    }
    return object;
}

QJsonObject documentObject(const EnvelopeExperiment& experiment)
{
    QJsonValue stored = QJsonValue::Null;
    if (experiment.stored)
    {
        QJsonArray indexes;
        for (const auto index : *experiment.stored)
        {
            indexes.append(index);
        }
        stored = indexes;
    }
    auto body = experiment.body;
    auto media = body.value("media").toObject();
    media.insert("stored", stored);
    body.insert("media", media);
    return body;
}

QJsonObject sourceObject(const EnvelopeSource& source)
{
    QJsonObject object{{"archive", source.archive ? QJsonValue(*source.archive) : QJsonValue(QJsonValue::Null)}};
    if (!source.groupId)
    {
        require(source.experiments.size() == 1, "a source without an archive group must have one experiment.");
        const auto& experiment = source.experiments.front();
        object.insert("kind", "document");
        object.insert("id", idText(experiment.id));
        object.insert("document", documentObject(experiment));
        return object;
    }
    QJsonArray members;
    for (const auto& experiment : source.experiments)
    {
        members.append(QJsonObject{{"id", idText(experiment.id)}, {"member", experiment.member}, {"document", documentObject(experiment)}});
    }
    object.insert("kind", "archive-group");
    object.insert("id", idText(*source.groupId));
    object.insert("members", members);
    return object;
}

/// The envelope as JSON. Only what the JSON cannot show, or what would need too much memory, is checked here. The check
/// of the finished text finds everything else.
QJsonObject envelopeObject(const NativeEnvelope& envelope, const std::atomic_bool* cancelled)
{
    QJsonArray archives;
    for (const auto& record : envelope.archives)
    {
        require(record.sha256.size() == MEDIA_HASH_BYTES, "the digest of a Tracker file is not valid.");
        archives.append(QJsonObject{{"size", QString::number(record.size)}, {"sha256", hexText(record.sha256)}});
    }
    QJsonArray media;
    qint64 tableBytes = 0;
    for (const auto& record : envelope.media)
    {
        requireRunning(cancelled);
        require(record.damage != MediaDamage::Unreadable, "a media file could not be read.");
        require(record.damage == MediaDamage::None, "a media file is damaged.");
        tableBytes += record.blocks.size();
        require(tableBytes <= MAX_WORKSPACE_JSON_BYTES / 2, "its data is too large.");
        media.append(mediaObject(record));
    }
    QJsonArray sources;
    for (const auto& source : envelope.sources)
    {
        requireRunning(cancelled);
        require(!source.problem || source.problem->kind != SourceProblem::Kind::Unreadable, "a Tracker file could not be read.");
        require(!source.problem, "an experiment is damaged.");
        sources.append(sourceObject(source));
    }
    require(usesEveryMediaRecord(envelope), "no experiment uses one of the media files.");
    QJsonArray shown;
    for (const auto& id : envelope.view.shown)
    {
        shown.append(idText(id));
    }
    return {
        {"format", "MoTrack"},
        {"version", NATIVE_ENVELOPE_VERSION},
        {"requires", QJsonArray{}},
        {"saveId", idText(envelope.saveId)},
        {"archives", archives},
        {"media", media},
        {"sources", sources},
        {"view",
         QJsonObject{{"shown", shown},
                     {"selected", envelope.view.selected ? QJsonValue(idText(*envelope.view.selected)) : QJsonValue(QJsonValue::Null)}}}};
}

} // namespace

EnvelopeContents readNativeEnvelope(const QByteArray& json, const ContainerDirectory& directory, const std::atomic_bool* cancelled)
{
    try
    {
        auto result = parseEnvelope(json, cancelled);
        compareWithDirectory(result.envelope, directory);
        return result;
    }
    catch (const Refusal& refusal)
    {
        throw ProjectError("Invalid MoTrack project: " + std::string(refusal.what()));
    }
}

QByteArray writeNativeEnvelope(const NativeEnvelope& envelope, const std::atomic_bool* cancelled)
{
    try
    {
        // Each form of the data can be as large as the limit. This keeps only the last one for the check.
        auto json = detail::sealEnvelopeJson(detail::nativeJson(envelopeObject(envelope, cancelled)), cancelled);
        const auto contents = parseEnvelope(json, cancelled);
        require(contents.checksum == detail::ChecksumResult::Matches && contents.envelope == envelope,
                "its data would not reopen with the same content.");
        return json;
    }
    catch (const Refusal& refusal)
    {
        throw ProjectError("This project cannot be saved: " + std::string(refusal.what()));
    }
}

bool usesEveryMediaRecord(const NativeEnvelope& envelope)
{
    std::vector<bool> used(envelope.media.size());
    for (const auto& source : envelope.sources)
    {
        for (const auto& experiment : source.experiments)
        {
            if (!experiment.stored)
            {
                continue;
            }
            for (const auto index : *experiment.stored)
            {
                if (std::cmp_greater_equal(index, 0) && std::cmp_less(index, used.size()))
                {
                    used[static_cast<std::size_t>(index)] = true;
                }
            }
        }
    }
    return !std::ranges::contains(used, false);
}

qint64 mediaBlockCount(qint64 size)
{
    return ((size - 1) / MEDIA_BLOCK_BYTES) + 1;
}

QByteArray mediaDigest(qint64 size, QByteArrayView blocks, const std::atomic_bool* cancelled)
{
    QCryptographicHash digest(QCryptographicHash::Sha256);
    digest.addData("MoTrack media 1\n" + QByteArray::number(size) + '\n');
    for (qsizetype at = 0; at < blocks.size(); at += HASH_CHUNK_BYTES)
    {
        requireRunning(cancelled);
        digest.addData(blocks.sliced(at, std::min(HASH_CHUNK_BYTES, blocks.size() - at)));
    }
    return digest.result();
}

MediaRecord mediaLeftOut(const MediaRecord& media)
{
    if (media.damage == MediaDamage::Unreadable)
    {
        return media;
    }
    return {.size = media.size,
            .digest = media.damage == MediaDamage::Record ? QByteArray() : media.digest,
            .blocks = {},
            .missing = true,
            .damage = MediaDamage::None};
}

bool matchesMediaBlock(const MediaRecord& media, qint64 index, QByteArrayView bytes)
{
    if (media.damage == MediaDamage::Record || index < 0 || index >= media.blocks.size() / MEDIA_HASH_BYTES)
    {
        return false;
    }
    // The table is right, so this position is inside the file.
    const auto size = std::min(MEDIA_BLOCK_BYTES, media.size - (index * MEDIA_BLOCK_BYTES));
    return bytes.size() == size && QCryptographicHash::hash(bytes, QCryptographicHash::Sha256) ==
                                       QByteArrayView(media.blocks).sliced(index * MEDIA_HASH_BYTES, MEDIA_HASH_BYTES);
}

} // namespace motrack
