#pragma once

#include "paired_save.hpp"
#include "save_targets.hpp"
#include "track_edits.hpp"

#include <QHash>
#include <QList>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

enum class DocumentSourceKind : std::uint8_t
{
    Project,
    Media
};

/// Whether the file of a set (WorkspaceSets) has what a document or group holds when that joins the set.
enum class SetContent : std::uint8_t
{
    HasThis,  ///< A group that is in the set already got a member. What was saved stays saved.
    LacksThis ///< It joins from another file. So it is unsaved until the set is saved.
};

/// What a project that has lost data must not save to.
struct SaveLimits
{
    /// The source file is protected, so it is not a save path.
    bool protectedSource = false;
    /// The project cannot be exported to Tracker. It never needs a paired save and has no Tracker save path, also if it
    /// was saved as a pair before: otherwise, every later save would be an export, which is always refused. Recovery
    /// gives it no save path.
    bool damaged = false;
};

enum class SaveOutcome : std::uint8_t
{
    Saved,
    Failed,
    Stale,
    Replaced,
    Partial,
    Recovered,
    Superseded // A newer native write already owns the destination and bindings.
};

enum class SaveChange : std::uint8_t
{
    Unchanged,
    Saved,
    Invalidated
};

/// Apply every returned action immediately on the owner thread, regardless of outcome.
/// Partial and stale writes can still change individual output checkpoints or media bindings.
struct SaveUpdate
{
    SaveOutcome outcome = SaveOutcome::Failed;
    SaveChange native = SaveChange::Unchanged;
    SaveChange tracker = SaveChange::Unchanged;
    bool adoptMediaLocations = false;
    // The supplied write snapshot owns the latest observed output, even when newer live edits
    // make its completion stale. Recovery has no supplied model and never sets these flags.
    bool nativeSnapshotAccepted = false;
    bool trackerSnapshotAccepted = false;
};

/// Owner-thread save destinations, recovery records and completion ordering, independent of edit history.
/// The owner supplies its revision and applies returned output actions to its own saved checkpoints.
/// Runtime identity survives in pending tokens; persistent document/group UUIDs never substitute for it.
class SaveState
{
    struct Identity
    {};

  public:
    struct Checkpoint
    {
        std::shared_ptr<const Identity> identity;
        std::uint64_t revision;
        QHash<QString, QString> recoveryTransactions;
        std::uint64_t nativeInvalidation = 0;
        std::uint64_t trackerInvalidation = 0;
        /// What the session knows about its files. The writer compares with it and updates it (SaveExpectation).
        std::shared_ptr<SaveTargets> targets = {};
        /// The files of the interrupted save at recoveryPath(), if this session did not start it. Empty if its record
        /// could not be read.
        std::optional<QStringList> othersSave = {};
    };

    /// `opened`: the state of the source, taken before it was read. Without it, the first save over the source compares
    /// nothing. A source that is no save path needs none.
    void reset(const QString& source,
               DocumentSourceKind kind = DocumentSourceKind::Project,
               SaveLimits limits = {},
               std::optional<KnownTarget> opened = std::nullopt);
    /// The files that were opened to get what this state saves: normally one, more for a group that documents joined, and
    /// none for a project that began with a video. They stay the same, whatever is saved later and to where. Without a
    /// `place`, only the name is known.
    [[nodiscard]] const std::vector<KnownTarget>& openedFiles() const noexcept;
    /// A second file that the source names and that was read with it.
    void addOpenedFile(KnownTarget file);
    /// A document of `other` joins what this state saves, so this state also knows the files of that session now.
    void adoptTargets(const SaveState& other);
    /// A project that has lost data joined the group that this state saves. Its native path does not change. A pair
    /// that was already being saved can still set it: that file is complete, and holds the group as it was before.
    void limitToNative() noexcept;
    [[nodiscard]] bool isNativeOnly() const noexcept;
    /// What this state saves belongs to a set now, which saves it. So it has no save path of its own and is no pair any
    /// more. What it knows about its earlier files stays.
    void saveNowhere() noexcept;
    [[nodiscard]] const QString& sourcePath() const;
    [[nodiscard]] const QString& nativeSavePath() const;
    [[nodiscard]] const QString& standardSavePath() const;
    [[nodiscard]] const QString& recoveryPath() const;
    [[nodiscard]] bool requiresPairedSave() const;
    [[nodiscard]] Checkpoint saveCheckpoint(std::uint64_t revision) const;
    [[nodiscard]] SaveUpdate
    completeSave(const Checkpoint& checkpoint, std::uint64_t revision, const QString& destination, const NativeSaveResult& result);
    [[nodiscard]] SaveUpdate completePairedSave(const Checkpoint& checkpoint, std::uint64_t revision, const PairedSaveResult& result);
    /// Recovery always invalidates affected live checkpoints; it cannot establish current model equality.
    [[nodiscard]] SaveUpdate
    completePairedRecovery(const Checkpoint& checkpoint, const QString& requestedRecoveryPath, const PairedSaveResult& result);

    SaveState() = default;
    SaveState(const SaveState&) = delete;
    SaveState& operator=(const SaveState&) = delete;
    // Transfer ownership only; a moved-from state must be reset before reuse.
    SaveState(SaveState&&) noexcept = default;
    SaveState& operator=(SaveState&&) noexcept = default;
    ~SaveState() = default;

  private:
    struct RecoveryObservation
    {
        QString transaction;
        std::uint64_t observation;
    };
    void invalidateSaved(SaveTarget target, SaveUpdate& update);
    void rememberRecovery(const QString& path, const PairedSaveResult& result);
    void forgetRecovery(const QString& path, const QString& transaction, std::uint64_t observation, bool cleared);
    // Tokens retain the identity object, preventing reuse after replacement or destruction, even across sessions.
    std::shared_ptr<const Identity> m_Identity = std::make_shared<const Identity>();
    std::shared_ptr<SaveTargets> m_Targets = std::make_shared<SaveTargets>();
    std::vector<KnownTarget> m_Opened;
    bool m_Damaged = false;
    QString m_SourcePath;
    QString m_NativeSavePath;
    QString m_StandardSavePath;
    QStringList m_RecoveryPaths;
    QHash<QString, QList<RecoveryObservation>> m_RecoveryTransactions;
    QHash<QString, QStringList> m_RecordedFiles; ///< By transaction. Empty for an interrupted save of this session.
    QHash<QString, QHash<QString, std::uint64_t>> m_CompletedRecoveryTransactions;
    QHash<QString, std::uint64_t> m_ClearedRecoveryObservations;
    QHash<QString, std::shared_ptr<const QString>> m_RecoveryLocationIdentities;
    std::uint64_t m_NativeInvalidation = 0;
    std::uint64_t m_TrackerInvalidation = 0;
    std::uint64_t m_MediaObservation = 0;
    std::uint64_t m_NativeDestinationObservation = 0;
    std::uint64_t m_StandardDestinationObservation = 0;
    // Recovery invalidates model knowledge without retargeting ordinary save destinations.
    std::uint64_t m_SnapshotInvalidationObservation = 0;
    bool m_PairedSaving = false;
};

} // namespace motrack
