#pragma once

#include "model/document_history.hpp"
#include "protected_originals.hpp"

#include <QString>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace motrack
{

/// What is in the place of a save target (#255).
struct TargetState
{
    enum class Kind : std::uint8_t
    {
        Unchecked, ///< It could not be read, so nothing is known about it.
        Absent,
        File
    };
    Kind kind = Kind::Unchecked;
    FileContents contents = {}; ///< Only for a file.

    bool operator==(const TargetState&) const = default;
};

/// Reads and hashes the whole file, so never call it on the GUI thread. With `cancelled` set, the answer is Unchecked.
[[nodiscard]] TargetState readTargetState(const QString& path, const std::atomic_bool* cancelled = nullptr);

/// A state that a session knows, and where.
struct KnownTarget
{
    QString path;  ///< Absolute, as the session names it. It can go through links.
    QString place; ///< Where it led when the state was taken (`detail::filePlace`).
    TargetState state = {};
};

/// The state of a source, before it is read. Take it before reading and not after: then it never describes content that
/// is newer than what was read. `physical` is the file that will be read, and `path` the name that the session gets.
[[nodiscard]] KnownTarget readSourceTarget(const QString& path, const QString& physical, const std::atomic_bool* cancelled = nullptr);

/// The same for a source whose content was hashed while it was read, so it is not read once more.
[[nodiscard]] KnownTarget sourceTarget(const QString& path, const QString& physical, FileContents read);

enum class TargetChange : std::uint8_t
{
    Changed,  ///< There is other content than the session opened or last saved, or a file where there was none.
    Deleted,  ///< Nothing is there any more. The file could also have been moved.
    Unchecked ///< It cannot be read now, or could not be read when the source was opened.
};

/// A save target that is not as the session knows it. The save wrote nothing.
struct TargetConflict
{
    model::SaveTarget target = model::SaveTarget::Native;
    QString path; ///< The file that would have been replaced.
    TargetChange change = TargetChange::Changed;
    /// What was found. A save that is repeated with this conflict as its consent may replace exactly this and nothing
    /// else. An unchecked state is no consent: nobody can say what would be lost.
    TargetState found;
};

/// What one session knows about the files that it saves to. The session and its save requests share it, and the writer
/// updates it under the destination lock. So a save that was requested before another one of the same session ended
/// still compares with what that one wrote. Any thread may call it.
class SaveTargets
{
  public:
    explicit SaveTargets(std::optional<KnownTarget> opened = std::nullopt) : m_Opened(std::move(opened))
    {}
    /// The state of the source when it was opened, also if the session saves somewhere else now.
    [[nodiscard]] const std::optional<KnownTarget>& opened() const noexcept
    {
        return m_Opened;
    }
    /// The states in which this session may replace a file. Empty if the session knows nothing about it, as for
    /// Save As to another file. `place` is where `path` leads now. This can ask the file system whether two names are
    /// one file.
    [[nodiscard]] std::vector<TargetState> known(model::SaveTarget target, const QString& path, const QString& place) const;
    /// One more state that the target can have without a change by somebody else.
    void add(model::SaveTarget target, KnownTarget known);
    /// The session wrote this. It replaces everything that was known for this target: the session now saves here.
    void saved(model::SaveTarget target, KnownTarget written);
    /// Adds what another session knows about the same files, when its document joins this session.
    void adopt(const SaveTargets& other);

  private:
    using Entries = std::array<std::vector<KnownTarget>, 2>;
    [[nodiscard]] Entries entries() const;

    std::optional<KnownTarget> m_Opened;
    mutable std::mutex m_Mutex;
    Entries m_Entries;
};

/// What a writer compares its targets with. Without `targets`, it compares and records nothing.
struct SaveExpectation
{
    std::shared_ptr<SaveTargets> targets = {};
    /// The conflicts of a refused save, if the user agreed to replace what was found.
    std::vector<TargetConflict> consent = {};
};

/// The conflict of a target in state `found`, if that is none of the `known` states. An unchecked state is never known.
[[nodiscard]] std::optional<TargetConflict>
targetConflict(model::SaveTarget target, const QString& path, const std::vector<TargetState>& known, const TargetState& found);
/// Whether the user agreed to replace every one of these files as it is now.
[[nodiscard]] bool consented(const std::vector<TargetConflict>& conflicts, const std::vector<TargetConflict>& consent);

} // namespace motrack
