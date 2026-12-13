#pragma once

#include "save_targets.hpp"

#include <QString>
#include <QStringList>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace motrack
{

/// What a file is for the projects that are open in one workspace session.
enum class SessionFile : std::uint8_t
{
    None,
    PossiblyOriginal, ///< Nobody can say that it is not the file that a project was opened from.
    SaveTarget,       ///< A project saves to it, or did.
    Original          ///< A project was opened from it.
};

/// The files of all projects in one workspace session, and the Tracker files that the session wrote beside them (#469).
/// The session and its requests share it, so a writer also sees a project that was opened after its request. It ends
/// with the session. Any thread may call it. `check` and `saved` ask the file system; the others do not.
class SessionFiles
{
  public:
    /// A source joined the session, or a document joined this source. `files`: all of its SaveState::openedFiles. A file
    /// that the session wrote before and that is now opened is an original, so `written` forgets it.
    void opened(const QUuid& source, std::vector<KnownTarget> files, std::shared_ptr<SaveTargets> targets);
    /// Where the source saves to now. `targets` above also knows the files of saves that have not been completed yet.
    void savesTo(const QUuid& source, const QStringList& paths);
    void closed(const QUuid& source);

    /// With `cancelled` set, the answer says nothing.
    [[nodiscard]] SessionFile check(const QString& path, const std::atomic_bool* cancelled = nullptr) const;
    /// Another number than before if `check` could have another answer because of the session itself.
    [[nodiscard]] std::uint64_t generation() const;

    /// The states in which the session left this file, as SaveTargets::known. Empty if it did not write it.
    [[nodiscard]] std::vector<TargetState> written(const QString& path, const QString& place) const;
    void saved(KnownTarget file);

  private:
    struct Source
    {
        QUuid id;
        std::vector<KnownTarget> originals;
        QStringList saves;
        std::shared_ptr<SaveTargets> targets;
    };

    mutable std::mutex m_Mutex;
    std::vector<Source> m_Sources;
    std::uint64_t m_Generation = 0;
    SaveTargets m_Written; ///< It has a lock of its own.
};

} // namespace motrack
