#include "native_contents.hpp"

#include "native_container.hpp"
#include "stored_media.hpp"

#include <QCryptographicHash>
#include <QFile>

#include <algorithm>
#include <cstddef>

namespace motrack
{
namespace
{

constexpr qint64 READ_BYTES = qint64{1024} * 1024;

void requireRunning(const std::atomic_bool* cancelled)
{
    if (cancelled != nullptr && cancelled->load())
    {
        throw ProjectError("Reading the project file was canceled.");
    }
}

[[noreturn]] void failAsChanged()
{
    throw ContainerReadError("The project file changed while it was read.");
}

QByteArray archiveDigest(QIODevice& input, const ContainerEntry& entry, const std::atomic_bool* cancelled)
{
    if (entry.unreadable)
    {
        throw ContainerReadError("A Tracker file in the project file could not be read.");
    }
    if (!entry.dataPosition)
    {
        return {};
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (qint64 at = 0; at < entry.size; at += READ_BYTES)
    {
        const auto wanted = (std::min)(READ_BYTES, entry.size - at);
        const auto bytes = detail::readPart(input, *entry.dataPosition + at, wanted, cancelled);
        if (bytes.size() != wanted)
        {
            failAsChanged(); // It was longer when its directory was read.
        }
        digest.addData(bytes);
    }
    return digest.result();
}

/// What the file system says about the open file without reading it. Renaming it changes neither.
struct OpenLook
{
    qint64 size = 0;
    QDateTime modified;

    explicit OpenLook(QIODevice& input) : size(input.size()), modified(detail::changeTime(input))
    {}
    bool operator==(const OpenLook&) const = default;
};

} // namespace

QDateTime detail::changeTime(QIODevice& input)
{
    const auto* const file = qobject_cast<QFileDevice*>(&input);
    // An open QFile keeps its first answer, so another one asks the same handle.
    QFile again;
    // The debug library of Windows ends the program if it is asked about a file that is not open.
    return file != nullptr && file->handle() != -1 &&
                   again.open(file->handle(), QIODevice::ReadOnly | QIODevice::Unbuffered, QFileDevice::DontCloseHandle)
               ? again.fileTime(QFileDevice::FileModificationTime)
               : QDateTime();
}

QByteArray detail::digestOf(QByteArrayView bytes, const std::atomic_bool* cancelled)
{
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (qsizetype at = 0; at < bytes.size(); at += READ_BYTES)
    {
        requireRunning(cancelled);
        digest.addData(bytes.sliced(at, std::min<qsizetype>(READ_BYTES, bytes.size() - at)));
    }
    return digest.result();
}

NativeMatch matchNativeContents(const NativeContents& known, const NativeContents& now)
{
    const auto possible = [](const QByteArray& before, const QByteArray& after)
    {
        return before.isEmpty() || before == after;
    };
    if (known.size != now.size || known.saveId != now.saveId || known.directoryDigest != now.directoryDigest ||
        known.projectDigest != now.projectDigest || !std::ranges::equal(known.archiveDigests, now.archiveDigests, possible))
    {
        return NativeMatch::Different;
    }
    return std::ranges::any_of(known.archiveDigests, &QByteArray::isEmpty) ? NativeMatch::Unknown : NativeMatch::Same;
}

NativeContents describeNativeContents(const ContainerDirectory& directory, qint64 size, const QByteArray& projectDigest)
{
    QCryptographicHash entries(QCryptographicHash::Sha256);
    // No name has a space or a line break. The positions do not count, because a read error can hide one.
    const auto add = [&entries](const ContainerEntry& entry)
    {
        entries.addData(entry.name + ' ' + QByteArray::number(entry.size) + ' ' + QByteArray::number(entry.crc32) + '\n');
    };
    add(directory.save);
    add(directory.project);
    std::ranges::for_each(directory.archives, add);
    std::ranges::for_each(directory.media, add);
    return {.size = size,
            .saveId = directory.saveId,
            .directoryDigest = entries.result(),
            .projectDigest = projectDigest,
            .archiveDigests = std::vector<QByteArray>(directory.archives.size())};
}

NativeContents readNativeContents(QIODevice& input, const std::atomic_bool* cancelled)
{
    const OpenLook before(input);
    const auto requireSame = [&]
    {
        if (OpenLook(input) != before)
        {
            failAsChanged();
        }
    };
    try
    {
        const auto directory = readContainerDirectory(input, cancelled);
        const auto project = detail::digestOf(readContainerProject(input, directory, cancelled), cancelled);
        auto result = describeNativeContents(directory, before.size, project);
        for (std::size_t i = 0; i < directory.archives.size(); ++i)
        {
            result.archiveDigests[i] = archiveDigest(input, directory.archives[i], cancelled);
        }
        requireSame();
        return result;
    }
    catch (const ContainerReadError&)
    {
        throw;
    }
    catch (const ProjectError&)
    {
        requireRunning(cancelled);
        requireSame();
        throw;
    }
}

NativeReading detail::nativeReading(QIODevice& input, const std::atomic_bool* cancelled)
{
    try
    {
        return readNativeContents(input, cancelled);
    }
    catch (const ContainerReadError&)
    {
        return std::unexpected(NativeContentsFailure::NoAnswer);
    }
    catch (const ProjectError&)
    {
        const bool stopped = cancelled != nullptr && cancelled->load();
        return std::unexpected(stopped ? NativeContentsFailure::NoAnswer : NativeContentsFailure::NoContainer);
    }
}

NativeReading readNativeContents(const QString& path, const std::atomic_bool* cancelled)
{
    const auto file = detail::openProjectFile(path);
    return file ? detail::nativeReading(**file, cancelled) : std::unexpected(NativeContentsFailure::NoAnswer);
}

} // namespace motrack
