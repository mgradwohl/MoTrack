#pragma once

#include "model/descriptors.hpp"
#include "model/families.hpp"

#include <QString>

#include <cstdint>
#include <span>
#include <string_view>

/// How the inspector presents the typed fields of a family (docs/track-ui.md, "Descriptor metadata"): label, tooltip,
/// section, order and the row menu's item. What a field means and accepts stays in the Qt-free descriptor
/// (`model::fieldSemantics`), so that `motrack_model` holds no translatable text. Every typed field of a presented family
/// has an entry here, or a `Hidden` one that says why it has no editor; a test enforces it.
namespace motrack
{

/// Where a field appears in the inspector.
enum class InspectorSection : std::uint8_t
{
    Track,      ///< Name, mass and the other per-track values.
    Appearance, ///< Colour, footprint, visibility and trail, once C2 types them.
    Frame,      ///< The frame-keyed values at the displayed original frame.
    Details,    ///< Typed fields that no command edits, read-only.
    /// No editor: the field changes only together with another one (a point mass's key frames, with its marks).
    Hidden,
};

struct FieldPresentation
{
    model::Family family = model::Family::Unknown;
    std::string_view field{};
    /// The label with its mnemonic, untranslated (`QT_TRANSLATE_NOOP` in the context of `context`).
    const char* label = nullptr;
    const char* toolTip = nullptr;
    /// The translation context of `label` and `toolTip`: the family's class, such as "PointMass".
    const char* context = nullptr;
    InspectorSection section = InspectorSection::Hidden;
    /// The row menu's item that focuses the editor, in the window's translation context; none when the field has none.
    const char* menuText = nullptr;
    /// The object name of that menu item, which tests use.
    const char* menuObject = nullptr;
};

/// One member of a frame-keyed field's element, as the **Frame n** section labels it.
struct ComponentPresentation
{
    model::Family family = model::Family::Unknown;
    std::string_view field{};
    std::string_view component{};
    const char* label = nullptr;
    const char* context = nullptr;
};

/// Every entry, in the inspector's order within each section.
[[nodiscard]] std::span<const FieldPresentation> fieldPresentations() noexcept;
/// The entry of a typed field, or null.
[[nodiscard]] const FieldPresentation* findPresentation(model::Family family, std::string_view field) noexcept;
/// The entry of a component, or null.
[[nodiscard]] const ComponentPresentation*
findComponentPresentation(model::Family family, std::string_view field, std::string_view component) noexcept;
/// Whether the inspector presents the typed fields of this family. A preserved track (`Unknown`) has a view of its own.
[[nodiscard]] bool presentsFamily(model::Family family) noexcept;
/// The families the inspector presents.
[[nodiscard]] std::span<const model::Family> presentedFamilies() noexcept;

/// The translated label, with its mnemonic.
[[nodiscard]] QString fieldLabel(const FieldPresentation& entry);
[[nodiscard]] QString fieldToolTip(const FieldPresentation& entry);
[[nodiscard]] QString componentLabel(const ComponentPresentation& entry);
/// A label without its mnemonic marker, for accessible names and the undo menu.
[[nodiscard]] QString plainLabel(const QString& label);

} // namespace motrack
