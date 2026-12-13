#pragma once

#include "legacy_project.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QString>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

class QFileDevice;

// Of libarchive. Only the .cpp file includes its headers.
struct archive;

namespace motrack::detail
{

/// The system could not write the file. `cause` is what it said, when it happened.
class ContainerWriteError final : public ProjectError
{
  public:
    ContainerWriteError(QString cause, bool full);
    [[nodiscard]] const QString& cause() const noexcept
    {
        return m_Cause;
    }
    /// The drive or the user's quota is full.
    [[nodiscard]] bool full() const noexcept
    {
        return m_Full;
    }

  private:
    QString m_Cause;
    bool m_Full = false;
};

/// What was written for one entry.
struct WrittenEntry
{
    QByteArray name;
    qint64 position = 0; ///< Where its content starts in the file.
    qint64 size = 0;
};

/// Writes the container of a version-8 file (docs/native-format.md, "Container") from front to back: a ZIP with stored
/// entries, ZIP64 where it is needed, and nothing after the end record. It knows neither the order nor the names.
///
/// Everything throws ContainerWriteError with the first error, and nothing is written after it. Without `finish`, the
/// file has no directory, so no reader takes it for a ZIP: the destructor writes nothing.
class ContainerWriter
{
  public:
    /// `output` must be open for writing, empty and unbuffered, and outlive this object.
    explicit ContainerWriter(QFileDevice& output);
    ~ContainerWriter();
    ContainerWriter(const ContainerWriter&) = delete;
    ContainerWriter& operator=(const ContainerWriter&) = delete;
    ContainerWriter(ContainerWriter&&) = delete;
    ContainerWriter& operator=(ContainerWriter&&) = delete;

    /// Starts an entry. Exactly `size` bytes must follow.
    void begin(const QByteArray& name, qint64 size);
    void write(QByteArrayView bytes);
    void end();
    /// Writes the directory and flushes the file. Returns the size of the file.
    [[nodiscard]] qint64 finish();
    /// In the order in which they were written.
    [[nodiscard]] const std::vector<WrittenEntry>& entries() const noexcept
    {
        return m_Entries;
    }

  private:
    struct Output;
    void require(bool valid);

    std::unique_ptr<Output> m_Output;
    std::unique_ptr<archive, int (*)(archive*)> m_Writer;
    std::vector<WrittenEntry> m_Entries;
    qint64 m_Left = 0; ///< Of the current entry.
    bool m_Done = false;
};

} // namespace motrack::detail
