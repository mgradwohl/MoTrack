// libarchive's Windows headers would otherwise define min and max macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "container_writer.hpp"

#include "utf8_thread_locale.hpp"

#include <QFileDevice>

#include <algorithm>
#include <cerrno>
#include <optional>
#include <utility>

#include <archive.h>
#include <archive_entry.h>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace motrack::detail
{
namespace
{

constexpr int WRITE_BYTES = 1024 * 1024;

void clearSystemError()
{
    errno = 0;
#ifdef Q_OS_WIN
    SetLastError(ERROR_SUCCESS);
#endif
}

/// Whether the call that just failed found a full drive. Ask directly after it. Qt has no single answer for this: it
/// depends on the system and on how the file was opened.
bool isFull(const QFileDevice& file)
{
    const auto error = errno;
#ifdef Q_OS_WIN
    const auto last = GetLastError();
    if (last == ERROR_DISK_FULL || last == ERROR_HANDLE_DISK_FULL || last == ERROR_DISK_QUOTA_EXCEEDED)
    {
        return true;
    }
#else
    if (error == EDQUOT)
    {
        return true;
    }
#endif
    return error == ENOSPC || file.error() == QFileDevice::ResourceError;
}

} // namespace

ContainerWriteError::ContainerWriteError(QString cause, bool full)
    : ProjectError((full ? "There is not enough space to save the project" : "The project file could not be written") +
                   (cause.isEmpty() ? std::string() : " (" + cause.toStdString() + ")") + "."),
      m_Cause(std::move(cause)), m_Full(full)
{}

struct ContainerWriter::Output
{
    explicit Output(QFileDevice& device) : file(device)
    {}

    QFileDevice& file;
    ScopedUtf8ThreadLocale names; ///< libarchive converts names through the thread's LC_CTYPE on POSIX.
    qint64 size = 0;
    std::optional<ContainerWriteError> error; ///< The first one.

    /// Only once, directly after the call that failed.
    void keepError()
    {
        const bool full = isFull(file);
        error.emplace(file.errorString(), full);
    }

    static la_ssize_t write(archive* /*writer*/, void* context, const void* data, std::size_t size)
    {
        auto& output = *static_cast<Output*>(context);
        const auto* bytes = static_cast<const char*>(data);
        // A short write says nothing about its reason. The next one does.
        for (std::size_t done = 0; done < size;)
        {
            if (output.error)
            {
                return -1;
            }
            clearSystemError();
            const auto count = output.file.write(bytes + done, static_cast<qint64>(size - done));
            if (count <= 0 || output.file.error() != QFileDevice::NoError)
            {
                output.keepError();
                return -1;
            }
            done += static_cast<std::size_t>(count);
            output.size += count;
        }
        return static_cast<la_ssize_t>(size);
    }
};

ContainerWriter::ContainerWriter(QFileDevice& output)
    : m_Output(std::make_unique<Output>(output)), m_Writer(archive_write_new(), &archive_write_free)
{
    auto* const writer = m_Writer.get();
    output.unsetError();
    // Without the last setting, libarchive fills the last block with zeros, and our reader refuses bytes after the end.
    require(writer != nullptr && archive_write_set_format_zip(writer) == ARCHIVE_OK &&
            archive_write_set_options(writer, "zip:compression=store,zip:hdrcharset=UTF-8") == ARCHIVE_OK &&
            archive_write_set_bytes_per_block(writer, WRITE_BYTES) == ARCHIVE_OK &&
            archive_write_set_bytes_in_last_block(writer, 1) == ARCHIVE_OK);
    require(archive_write_open(writer, m_Output.get(), nullptr, &Output::write, nullptr) == ARCHIVE_OK);
}

ContainerWriter::~ContainerWriter()
{
    if (!m_Done && m_Writer)
    {
        // Otherwise freeing it would write the directory, and the unfinished file would look complete.
        archive_write_fail(m_Writer.get());
    }
}

void ContainerWriter::require(bool valid)
{
    if (valid)
    {
        return;
    }
    if (!m_Output->error)
    {
        const auto* const reason = m_Writer ? archive_error_string(m_Writer.get()) : nullptr;
        m_Output->error.emplace(reason == nullptr ? QString() : QString::fromUtf8(reason), false);
    }
    throw ContainerWriteError(*m_Output->error);
}

void ContainerWriter::begin(const QByteArray& name, qint64 size)
{
    require(!m_Done && !m_Output->error && m_Left == 0 && size >= 0);
    const std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), &archive_entry_free);
    require(entry != nullptr);
    archive_entry_set_pathname_utf8(entry.get(), name.constData());
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0600);
    archive_entry_set_size(entry.get(), size);
    require(archive_write_header(m_Writer.get(), entry.get()) == ARCHIVE_OK);
    // All bytes until here, also those that libarchive still keeps.
    const qint64 position = archive_filter_bytes(m_Writer.get(), 0);
    require(position > 0);
    m_Entries.push_back({.name = name, .position = position, .size = size});
    m_Left = size;
}

void ContainerWriter::write(QByteArrayView bytes)
{
    // libarchive would silently drop what is more than the size.
    require(!m_Output->error && bytes.size() <= m_Left);
    if (!bytes.isEmpty())
    {
        require(archive_write_data(m_Writer.get(), bytes.data(), static_cast<std::size_t>(bytes.size())) == bytes.size());
        m_Left -= bytes.size();
    }
}

void ContainerWriter::end()
{
    require(!m_Output->error && m_Left == 0);
    require(archive_write_finish_entry(m_Writer.get()) == ARCHIVE_OK);
}

qint64 ContainerWriter::finish()
{
    require(!m_Done && !m_Output->error && m_Left == 0);
    require(archive_write_close(m_Writer.get()) == ARCHIVE_OK);
    clearSystemError();
    if (!m_Output->file.flush() || m_Output->file.error() != QFileDevice::NoError)
    {
        m_Output->keepError();
        require(false);
    }
    m_Done = true;
    return m_Output->size;
}

} // namespace motrack::detail
