#include "archive_group.hpp"

#include "archive_group_codec.hpp"
#include "native_document.hpp"
#include "tracker_archive.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>
#include <string>
#include <utility>

namespace motrack
{
namespace
{

/// The group envelope written today: version-7 bodies (native_document.hpp). Version 6 held version-5 bodies.
constexpr int GROUP_VERSION = 7;
constexpr int REDUCED_GROUP_VERSION = 6;
constexpr int REDUCED_MEMBER_VERSION = 5;

void require(bool valid)
{
    if (!valid)
        throw ProjectError("Invalid MoTrack archive group.");
}

void checkCancellation(const std::atomic_bool* cancelled)
{
    if (cancelled && *cancelled)
        throw ProjectError("Archive group operation canceled.");
}

QUuid readId(const QJsonValue& value)
{
    require(value.isString());
    const auto text = value.toString();
    const QUuid id(text);
    require(!id.isNull() && id.toString(QUuid::WithoutBraces) == text);
    return id;
}

void validateMember(const ArchiveGroupMember& member, const std::shared_ptr<const TrackerArchive>& archive)
{
    require(archive && !member.id.isNull() && !member.member.empty());
    const auto& document = member.document;
    require(document.archivePayload == archive && document.archiveReference.empty() && document.archiveMember &&
            archiveMemberKey(*document.archiveMember) == archiveMemberKey(member.member) && document.project.baseline());
    // The archive's own lookup rejects foreign names and paths; it compares NFC identities (#308) and never folds
    // basenames or case.
    (void)archive->projectPath(QString::fromStdString(member.member));
}

void validateMembership(const ArchiveGroup& group, const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    require(!group.id.isNull() && group.archive && !group.members.empty());
    require(std::cmp_less_equal(group.members.size(), group.archive->projects().size()));
    QSet<QUuid> ids;
    QSet<QString> members;
    for (const auto& member : group.members)
    {
        checkCancellation(cancelled);
        validateMember(member, group.archive);
        const auto name = QString::fromStdString(archiveMemberKey(member.member));
        require(!ids.contains(member.id) && !members.contains(name));
        ids.insert(member.id);
        members.insert(name);
    }
}

} // namespace

void validateArchiveGroupMembership(const ArchiveGroup& group)
{
    validateMembership(group, nullptr);
}

ArchiveGroup makeArchiveGroup(WorkspaceDocument document)
{
    if (!document.archivePayload || !document.archiveMember)
        throw ProjectError("Invalid MoTrack archive group.");
    ArchiveGroup result{.id = QUuid::createUuid(), .archive = document.archivePayload, .members = {}};
    ArchiveGroupMember member{.id = QUuid::createUuid(), .member = *document.archiveMember, .document = std::move(document)};
    validateMember(member, result.archive);
    result.members.push_back(std::move(member));
    return result;
}

QUuid appendArchiveGroupDocument(ArchiveGroup& group, WorkspaceDocument document)
{
    validateMembership(group, nullptr);
    if (!document.archiveMember || !std::cmp_less(group.members.size(), group.archive->projects().size()))
        throw ProjectError("Invalid MoTrack archive group.");
    ArchiveGroupMember member{.id = QUuid::createUuid(), .member = *document.archiveMember, .document = std::move(document)};
    validateMember(member, group.archive);
    for (const auto& existing : group.members)
        require(archiveMemberKey(existing.member) != archiveMemberKey(member.member) && existing.id != member.id);
    const auto id = member.id;
    group.members.push_back(std::move(member));
    return id;
}

ArchiveGroup readArchiveGroup(const QString& path, const std::atomic_bool* cancelled)
{
    const auto storage = readWorkspaceStorage(path, cancelled);
    const auto contents = detail::parseNativeStorage(storage, cancelled);
    auto group = detail::decodeArchiveGroup(contents.object, storage.archive, contents.checksum, cancelled);
    detail::protectDamagedOriginal(group, path, storage, cancelled);
    return group;
}

void detail::protectDamagedOriginal(ArchiveGroup& group,
                                    const QString& path,
                                    const WorkspaceStorage& storage,
                                    const std::atomic_bool* cancelled)
{
    if (std::ranges::any_of(group.members, [](const auto& member) { return foundDamage(member.document); }))
    {
        // One damaged member protects the file, so every member keeps it: any of them can be the last one open.
        const auto original = protectWorkspaceStorage(path, storage, cancelled);
        for (auto& member : group.members)
        {
            member.document.protectedOriginal = original;
        }
    }
}

detail::ArchiveGroupDecoder::ArchiveGroupDecoder(const QUuid& id,
                                                 std::shared_ptr<const TrackerArchive> archive,
                                                 std::size_t count,
                                                 ChecksumResult checksum,
                                                 const std::atomic_bool* cancelled)
    : m_Group{.id = id, .archive = std::move(archive), .members = {}}, m_Checksum(checksum), m_Cancelled(cancelled)
{
    require(count > 0 && std::cmp_less_equal(count, m_Group.archive->projects().size()));
    m_Group.members.reserve(count);
}

const WorkspaceDocument* detail::ArchiveGroupDecoder::add(const QUuid& id, std::string_view member, const QJsonObject& document)
{
    checkCancellation(m_Cancelled);
    // Companions saved before #308 may hold macOS's NFD spelling.
    const auto name = archiveMemberKey(member);
    try
    {
        m_Group.members.push_back(
            {.id = id, .member = name, .document = detail::decodeWorkspaceDocument(document, m_Group.archive, m_Checksum)});
        return &m_Group.members.back().document;
    }
    catch (const MissingDataError& error)
    {
        for (auto data : error.missing())
        {
            data.archiveMember = name;
            m_Refused.push_back(std::move(data));
        }
        return nullptr;
    }
}

ArchiveGroup detail::ArchiveGroupDecoder::finish()
{
    if (!m_Refused.empty())
    {
        throw MissingDataError(std::move(m_Refused));
    }
    validateMembership(m_Group, m_Cancelled);
    return std::move(m_Group);
}

ArchiveGroup detail::decodeArchiveGroup(const QJsonObject& input,
                                        std::shared_ptr<const TrackerArchive> archive,
                                        ChecksumResult checksum,
                                        const std::atomic_bool* cancelled)
{
    checkCancellation(cancelled);
    require(input.value("format") == "MoTrack" && input.value("kind") == "archive-group");
    const auto version = input.value("version").toInt();
    if (version > GROUP_VERSION)
    {
        // Refused before anything is read, so nothing of a newer format is misread or changed.
        throw newerVersionError(version);
    }
    require((version == GROUP_VERSION || version == REDUCED_GROUP_VERSION) && archive);
    // Each envelope holds bodies of one version only: version 6 the reduced model, version 7 the typed document.
    const auto memberVersion = version == GROUP_VERSION ? GROUP_VERSION : REDUCED_MEMBER_VERSION;
    require(input.value("sourceDigest").isString() &&
            input.value("sourceDigest").toString() == QString::fromLatin1(archive->sourceDigest().toHex()));
    const auto groupId = readId(input.value("groupId"));
    require(input.value("members").isArray());
    const auto members = input.value("members").toArray();
    ArchiveGroupDecoder decoder(groupId, std::move(archive), static_cast<std::size_t>(members.size()), checksum, cancelled);
    for (const auto& entry : members)
    {
        checkCancellation(cancelled);
        require(entry.isObject());
        const auto member = entry.toObject();
        require(member.value("member").isString() && member.value("document").isObject());
        const auto document = member.value("document").toObject();
        require(document.value("version").toInt() == memberVersion);
        const auto id = readId(member.value("documentId"));
        decoder.add(id, member.value("member").toString().toStdString(), document);
    }
    return decoder.finish();
}

namespace
{

/// Parses and decodes a group's exact bytes before the destination is opened. A body that reopens on its own need not
/// do so in a group, whose envelope adds nesting levels, and JSON text has a depth limit.
void requireReopens(const QByteArray& bytes, const ArchiveGroup& group, const std::atomic_bool* cancelled)
{
    const auto contents = detail::parseNativeStorage({.json = bytes, .archive = group.archive}, cancelled);
    bool same = contents.checksum == detail::ChecksumResult::Matches && !contents.object.isEmpty();
    if (same)
    {
        const auto reopened = detail::decodeArchiveGroup(contents.object, group.archive, contents.checksum, cancelled);
        same = reopened.id == group.id && std::ranges::equal(reopened.members,
                                                             group.members,
                                                             [](const auto& left, const auto& right)
                                                             {
                                                                 return left.id == right.id &&
                                                                        left.member == archiveMemberKey(right.member) &&
                                                                        detail::sameNativeDocument(left.document, right.document);
                                                             });
    }
    if (!same)
    {
        throw ProjectError("This project cannot be saved: its native document would not reopen with the same content.");
    }
}

} // namespace

FileContents writeArchiveGroup(const QString& path,
                               const ArchiveGroup& group,
                               const std::atomic_bool* cancelled,
                               const std::function<void()>& beforeReplacement)
{
    validateMembership(group, cancelled);
    QJsonObject output{{"format", "MoTrack"},
                       {"version", GROUP_VERSION},
                       {"kind", "archive-group"},
                       {"groupId", group.id.toString(QUuid::WithoutBraces)},
                       {"sourceDigest", QString::fromLatin1(group.archive->sourceDigest().toHex())},
                       {"members", QJsonArray{}}};
    qint64 metadataSize = detail::nativeJson(output).size() + detail::NATIVE_CHECKSUM_BYTES;
    QJsonArray members;
    for (const auto& member : group.members)
    {
        checkCancellation(cancelled);
        const bool sourceIntact = group.archive->memberMatchesSource(QString::fromStdString(member.member), cancelled);
        checkCancellation(cancelled);
        require(sourceIntact);
        const auto document = detail::encodeNativeDocument(member.document);
        const QJsonObject encoded{{"documentId", member.id.toString(QUuid::WithoutBraces)},
                                  {"member", QString::fromStdString(member.member)},
                                  {"document", document}};
        const auto size = detail::nativeJson(encoded).size();
        const qint64 separator = members.isEmpty() ? 0 : 1;
        require(size <= MAX_WORKSPACE_JSON_BYTES - metadataSize - separator);
        metadataSize += size + separator;
        members.append(encoded);
    }
    checkCancellation(cancelled);
    output.insert("members", members);
    const auto bytes = detail::sealNativeJson(detail::nativeJson(output), group.archive.get(), cancelled);
    requireReopens(bytes, group, cancelled);
    checkCancellation(cancelled);
    return writeWorkspaceStorage(path, bytes, group.archive, cancelled, {}, beforeReplacement);
}

} // namespace motrack
