#include "inspector/field_presentation.hpp"

#include <QCoreApplication>

#include <algorithm>
#include <array>

namespace motrack
{
namespace
{

using model::Family;

// Labels and tooltips are in the context of the family's class. The menu items keep the window's context, where the
// dialogs they replace had them translated.
constexpr std::array FIELDS{
    FieldPresentation{.family = Family::PointMass,
                      .field = "name",
                      .label = QT_TRANSLATE_NOOP("PointMass", "&Name"),
                      .toolTip = QT_TRANSLATE_NOOP("PointMass", "The track's name. No other track can have it."),
                      .context = "PointMass",
                      .section = InspectorSection::Track,
                      .menuText = QT_TRANSLATE_NOOP("MainWindow", "&Rename track…"),
                      .menuObject = "renameRowTrack"},
    FieldPresentation{.family = Family::PointMass,
                      .field = "mass",
                      .label = QT_TRANSLATE_NOOP("PointMass", "&Mass"),
                      .toolTip = QT_TRANSLATE_NOOP("PointMass", "The mass of the point mass, which momentum and energy use."),
                      .context = "PointMass",
                      .section = InspectorSection::Track,
                      .menuText = QT_TRANSLATE_NOOP("MainWindow", "Set &mass…"),
                      .menuObject = "setRowMass"},
    FieldPresentation{.family = Family::PointMass,
                      .field = "framedata",
                      .label = QT_TRANSLATE_NOOP("PointMass", "Mark"),
                      .toolTip = QT_TRANSLATE_NOOP("PointMass", "The mark at this frame, in image pixels from the top left."),
                      .context = "PointMass",
                      .section = InspectorSection::Frame},
    // A key frame is added or removed in the same edit as the mark that it records.
    FieldPresentation{.family = Family::PointMass, .field = "keyFrames", .context = "PointMass", .section = InspectorSection::Hidden},
    FieldPresentation{.family = Family::Vector,
                      .field = "name",
                      .label = QT_TRANSLATE_NOOP("Vector", "&Name"),
                      .toolTip = QT_TRANSLATE_NOOP("Vector", "The track's name. No other track can have it."),
                      .context = "Vector",
                      .section = InspectorSection::Track,
                      .menuText = QT_TRANSLATE_NOOP("MainWindow", "&Rename track…"),
                      .menuObject = "renameRowTrack"},
    FieldPresentation{.family = Family::Vector,
                      .field = "framedata",
                      .label = QT_TRANSLATE_NOOP("Vector", "Vector"),
                      .toolTip = QT_TRANSLATE_NOOP("Vector", "The vector at this frame, in image pixels from the top left."),
                      .context = "Vector",
                      .section = InspectorSection::Frame},
};

constexpr std::array COMPONENTS{
    ComponentPresentation{.family = Family::PointMass,
                          .field = "framedata",
                          .component = "x",
                          .label = QT_TRANSLATE_NOOP("PointMass", "x"),
                          .context = "PointMass"},
    ComponentPresentation{.family = Family::PointMass,
                          .field = "framedata",
                          .component = "y",
                          .label = QT_TRANSLATE_NOOP("PointMass", "y"),
                          .context = "PointMass"},
    ComponentPresentation{.family = Family::Vector,
                          .field = "framedata",
                          .component = "xtail",
                          .label = QT_TRANSLATE_NOOP("Vector", "Tail x"),
                          .context = "Vector"},
    ComponentPresentation{.family = Family::Vector,
                          .field = "framedata",
                          .component = "ytail",
                          .label = QT_TRANSLATE_NOOP("Vector", "Tail y"),
                          .context = "Vector"},
    ComponentPresentation{.family = Family::Vector,
                          .field = "framedata",
                          .component = "xcomponent",
                          .label = QT_TRANSLATE_NOOP("Vector", "Component x"),
                          .context = "Vector"},
    ComponentPresentation{.family = Family::Vector,
                          .field = "framedata",
                          .component = "ycomponent",
                          .label = QT_TRANSLATE_NOOP("Vector", "Component y"),
                          .context = "Vector"},
};

constexpr std::array PRESENTED{Family::PointMass, Family::Vector};

} // namespace

std::span<const FieldPresentation> fieldPresentations() noexcept
{
    return FIELDS;
}

const FieldPresentation* findPresentation(Family family, std::string_view field) noexcept
{
    const auto found = std::ranges::find_if(FIELDS, [&](const auto& entry) { return entry.family == family && entry.field == field; });
    return found != FIELDS.end() ? &*found : nullptr;
}

const ComponentPresentation* findComponentPresentation(Family family, std::string_view field, std::string_view component) noexcept
{
    const auto found = std::ranges::find_if(
        COMPONENTS, [&](const auto& entry) { return entry.family == family && entry.field == field && entry.component == component; });
    return found != COMPONENTS.end() ? &*found : nullptr;
}

bool presentsFamily(Family family) noexcept
{
    return std::ranges::contains(PRESENTED, family);
}

std::span<const Family> presentedFamilies() noexcept
{
    return PRESENTED;
}

QString fieldLabel(const FieldPresentation& entry)
{
    return entry.label != nullptr ? QCoreApplication::translate(entry.context, entry.label) : QString();
}

QString fieldToolTip(const FieldPresentation& entry)
{
    return entry.toolTip != nullptr ? QCoreApplication::translate(entry.context, entry.toolTip) : QString();
}

QString componentLabel(const ComponentPresentation& entry)
{
    return QCoreApplication::translate(entry.context, entry.label);
}

QString plainLabel(const QString& label)
{
    QString plain;
    plain.reserve(label.size());
    for (qsizetype i = 0; i < label.size(); ++i)
    {
        // Catalogs for scripts without the label's letters add one in parentheses, as "質量(&M)": drop all of it.
        if (label[i] == '(' && i + 3 < label.size() && label[i + 1] == '&' && label[i + 3] == ')')
        {
            i += 3;
            continue;
        }
        if (label[i] == '&' && i + 1 < label.size())
        {
            ++i; // "&&" is a literal ampersand; any other "&" marks the next letter.
        }
        plain.push_back(label[i]);
    }
    return plain;
}

} // namespace motrack
