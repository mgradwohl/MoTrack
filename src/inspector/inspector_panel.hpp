#pragma once

#include "inspector/field_editors.hpp"
#include "model/calibration_view.hpp"
#include "model/commands.hpp"
#include "model/tracker_document.hpp"
#include "track_list_model.hpp"

#include <QString>
#include <QWidget>

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

class QFormLayout;
class QGroupBox;
class QLabel;
class QToolButton;
class QVBoxLayout;

/// The inspector (docs/track-ui.md, "Descriptor-driven inspector"): the selected track's fields, made from their
/// descriptors and presentation entries, in the sections **Track**, **Appearance**, **Frame n** and **Details**. A
/// preserved track shows its class, name and references instead. It reads the document only while the window shows
/// it, keeps nothing of it but values and keys, and edits it only through the window's commit function. GUI thread only.
namespace motrack
{

class InspectorPanel final : public QWidget
{
    Q_OBJECT

  public:
    /// Applies and records a command for the track that a key names, then brings every view to the document; the empty
    /// text on success, or why it was refused, for the user. The panel calls it only with a key it shows or showed.
    using Commit = std::function<QString(const TrackKey& key, const model::SetField& command)>;

    InspectorPanel(Commit commit, RefusalText refusal, QWidget* parent = nullptr);

    /// Shows `track`, which `key` names, or nothing. A key of another document, assignment or track builds the editors
    /// again and drops text that was not committed; the same key shows the new values and keeps typed text.
    void showTrack(const model::TrackerDocument* document,
                   const std::optional<TrackKey>& key,
                   const model::ObjectSlot* track,
                   const QString& title,
                   const UnitLabels& units);
    /// The original frame that the window displays, or none. Its values refresh without new widgets.
    void showFrame(std::optional<std::int32_t> frame);
    /// Puts the keyboard focus in the editor of this field, with its text selected; false without one.
    bool focusField(std::string_view field);
    /// The editor of a field, or null.
    [[nodiscard]] FieldEditor* editor(std::string_view field) const;
    /// Commits the text that an editor holds, unless it shows a problem: before a command, such as Save, that may be
    /// chosen without an event that the editor sees, as from macOS's menu bar.
    void commitHeld();

  Q_SIGNALS:
    /// The user chose a preserved track's reference target, to select it.
    void selectRequested(const TrackKey& key);
    /// An editor's problem, for the status bar; empty when it was cleared.
    void problemChanged(const QString& problem);

  private:
    void rebuild(const model::TrackerDocument* document, const model::ObjectSlot* track);
    void refresh(const model::ObjectSlot& track);
    void refreshFrame();
    void addPreserved(const model::TrackerDocument& document, const model::ObjectSlot& track, const TrackKey& shown);
    void addFrameField(const model::FieldDescriptor& field, const model::FieldSemantics& semantics, const FieldPresentation& entry);
    void clearSections();

    Commit m_Commit;
    RefusalText m_Refusal;
    QLabel* m_Title;
    QLabel* m_Empty;
    QGroupBox* m_Track;
    QFormLayout* m_TrackForm;
    QGroupBox* m_Frame;
    QFormLayout* m_FrameForm;
    QGroupBox* m_Details;
    QToolButton* m_DetailsToggle;
    QWidget* m_DetailsBody;
    QFormLayout* m_DetailsForm;

    std::optional<TrackKey> m_Key;
    model::Family m_Family = model::Family::Unknown;
    UnitLabels m_Units;
    std::optional<std::int32_t> m_DisplayedFrame;
    std::vector<FieldEditor*> m_Editors;
    /// The value each editor's field held when the user began to type, or at the last refresh when no text is held: the
    /// `before` of its command, so that a change meanwhile is refused as stale rather than overwritten.
    std::vector<model::CommandValue> m_Before;
    /// The value each editor's field held at the last refresh.
    std::vector<model::CommandValue> m_Latest;
    /// A frame-keyed field's component fields, and the label that says there is no element.
    struct FrameField
    {
        std::string_view field;
        std::vector<QLineEdit*> components;
        /// The coordinate space of each component, in the same order.
        std::vector<model::CoordinateSpace> spaces;
        /// The component in world units, for each image position or displacement component; null for the others.
        std::vector<QLineEdit*> world;
        QLabel* none = nullptr;
    };
    std::vector<FrameField> m_FrameFields;
    std::shared_ptr<const model::TypedValue> m_Value;
    /// The document's calibration when the track was last shown: frame fields show world units with it.
    std::optional<model::CalibrationView> m_Calibration;
};

} // namespace motrack
