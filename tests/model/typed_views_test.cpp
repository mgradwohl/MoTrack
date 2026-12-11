#include "../corpus_documents.hpp"
#include "legacy_view.hpp"
#include "measurements.hpp"
#include "model/calibration_view.hpp"
#include "model/clip_view.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace
{

using motrack::model::CalibrationTransform;
using motrack::model::CalibrationView;
using motrack::model::ClipTimeline;

TEST(ClipView, MapsOriginalFramesAndStepsWithinTheClip)
{
    const ClipTimeline clip{.firstFrame = 4, .stepSize = 3, .stepCount = 3};
    EXPECT_EQ(motrack::model::clipStepOfFrame(clip, 4), 0);
    EXPECT_EQ(motrack::model::clipStepOfFrame(clip, 10), 2);
    for (const std::int32_t frame : {3, 5, 13, -2})
    {
        EXPECT_EQ(motrack::model::clipStepOfFrame(clip, frame), std::nullopt) << frame;
    }
    EXPECT_EQ(motrack::model::clipFrameOfStep(clip, 2), 10);
    EXPECT_EQ(motrack::model::clipFrameOfStep(clip, 3), std::nullopt);
    // Without a step count the clip is open after its first frame up to the last int32 frame; a frame beyond int32 is
    // no frame.
    // In parentheses: on Windows a system header that this file reaches defines max as a macro.
    constexpr std::int32_t LAST_FRAME = (std::numeric_limits<std::int32_t>::max)();
    const ClipTimeline open{.firstFrame = 1, .stepSize = 2};
    EXPECT_EQ(motrack::model::clipStepOfFrame(open, 1001), 500);
    EXPECT_EQ(motrack::model::clipFrameOfStep(open, LAST_FRAME), std::nullopt);
    EXPECT_EQ(motrack::model::clipStepOfFrame(ClipTimeline{.firstFrame = 0, .stepSize = 1}, LAST_FRAME), LAST_FRAME);
}

TEST(ClipView, TimesFramesOnlyWithAPositiveSavedDuration)
{
    ClipTimeline clip{.firstFrame = 2, .stepSize = 1, .startTimeMs = -250.0};
    EXPECT_EQ(motrack::model::clipFrameTimeMs(clip, 3), std::nullopt);
    clip.frameDurationMs = 40.0;
    // -250 ms + (7 - 2) * 40 ms.
    EXPECT_EQ(motrack::model::clipFrameTimeMs(clip, 7), -50.0);
    EXPECT_EQ(motrack::model::clipFrameTimeMs(clip, 0), -330.0);
}

TEST(CalibrationView, InvertsTheRotatedScaledTransformWithTheImageYAxisDownwards)
{
    // Origin (100, 200) px, x axis at 30 degrees, 2 px per unit along x and 4 along y. The image point (110, 180) is 5
    // units along x and +5 units up in the unrotated frame (image y grows downwards); rotated by 30 degrees:
    // x = 5 cos 30 + 5 sin 30 = 6.8301270189, y = -5 sin 30 + 5 cos 30 = 1.8301270189.
    const CalibrationView view(
        {{.frame = 0, .originX = 100, .originY = 200, .angleDegrees = 30, .scaleX = 2, .scaleY = 4}}, false, false, false);
    const auto point = view.world(3, 110, 180);
    ASSERT_TRUE(point);
    EXPECT_NEAR(point->x, 6.8301270189221932, 1e-12);
    EXPECT_NEAR(point->y, 1.8301270189221932, 1e-12);
    EXPECT_EQ(view.at(-1), std::nullopt);
    EXPECT_EQ(view.world(-1, 110, 180), std::nullopt);
    const CalibrationView flat(
        {{.frame = 0, .originX = 0, .originY = 0, .angleDegrees = 0, .scaleX = 0, .scaleY = 1}}, false, false, false);
    EXPECT_EQ(flat.world(0, 1, 1), std::nullopt);
}

TEST(CalibrationView, FixedFieldsTakeTheirKeyAtEveryFrame)
{
    const std::vector<CalibrationTransform> keys{
        {.frame = 0, .originX = 1, .originY = 2, .angleDegrees = 10, .scaleX = 3, .scaleY = 4},
        {.frame = 10, .originX = 5, .originY = 6, .angleDegrees = 20, .scaleX = 7, .scaleY = 8},
    };
    const CalibrationView moving(keys, false, false, false);
    EXPECT_EQ(moving.at(9), (CalibrationTransform{.frame = 9, .originX = 1, .originY = 2, .angleDegrees = 10, .scaleX = 3, .scaleY = 4}));
    EXPECT_EQ(moving.at(12), (CalibrationTransform{.frame = 12, .originX = 5, .originY = 6, .angleDegrees = 20, .scaleX = 7, .scaleY = 8}));
    // A fixed origin and angle take the last key's values, a fixed scale the first key's, as Tracker's loader leaves them.
    const CalibrationView fixed(keys, true, true, true);
    EXPECT_EQ(fixed.at(0), (CalibrationTransform{.frame = 0, .originX = 5, .originY = 6, .angleDegrees = 20, .scaleX = 3, .scaleY = 4}));
    EXPECT_EQ(fixed.at(12), (CalibrationTransform{.frame = 12, .originX = 5, .originY = 6, .angleDegrees = 20, .scaleX = 3, .scaleY = 4}));
}

TEST(UnitLabels, ShowTrackersReadingOfABoundPanelAndTheStoredLabelsOfACreatedOne)
{
    using motrack::model::PanelState;
    using motrack::model::Read;
    const PanelState missing{};
    EXPECT_EQ(motrack::model::unitLabels(missing, true), (motrack::model::UnitLabels{.length = "m", .mass = "kg", .time = "s"}));
    EXPECT_EQ(motrack::model::unitLabels(missing, false), (motrack::model::UnitLabels{.length = "m", .mass = "kg", .time = "s"}));
    PanelState empty{};
    empty.lengthUnit = Read<std::string>(std::string());
    empty.massUnit = Read<std::string>(std::string());
    empty.timeUnit = Read<std::string>(std::string());
    // Tracker keeps a saved empty length and mass unit (#214, #315) but not an empty time unit; MoTrack's own labels show
    // as stored.
    EXPECT_EQ(motrack::model::unitLabels(empty, true), (motrack::model::UnitLabels{.length = "", .mass = "", .time = "s"}));
    EXPECT_EQ(motrack::model::unitLabels(empty, false), (motrack::model::UnitLabels{.length = "", .mass = "", .time = ""}));
}

std::string plotText(const motrack::PlotSeries& series)
{
    return std::to_string(static_cast<int>(series.timed)) + std::to_string(static_cast<int>(series.calibrated)) + series.timeUnit + "\n" +
           motrack::plotCsv(series, "value");
}

TEST(TypedMeasurements, EveryCorpusFileExportsAndPlotsAsTheLegacyViewDid)
{
    constexpr std::array QUANTITIES{motrack::PlotQuantity::PositionX,
                                    motrack::PlotQuantity::PositionY,
                                    motrack::PlotQuantity::VelocityX,
                                    motrack::PlotQuantity::VelocityY,
                                    motrack::PlotQuantity::Speed,
                                    motrack::PlotQuantity::AccelerationX,
                                    motrack::PlotQuantity::AccelerationY,
                                    motrack::PlotQuantity::MomentumX,
                                    motrack::PlotQuantity::MomentumY,
                                    motrack::PlotQuantity::KineticEnergy};
    std::size_t documents = 0;
    std::size_t calibratedTimedSeries = 0;
    std::size_t samples = 0;
    for (const auto& corpus : motrack::test::corpusDocuments())
    {
        SCOPED_TRACE(corpus.label);
        std::optional<motrack::model::TrackerDocument> typed;
        try
        {
            typed = motrack::importTypedTracker(corpus.bytes);
        }
        catch (const motrack::ProjectError&)
        {
            continue;
        }
        ++documents;
        const auto legacy = motrack::legacyProject(*typed);
        EXPECT_EQ(motrack::measurementsCsv(*typed), motrack::measurementsCsv(legacy));
        EXPECT_EQ(motrack::supportsConstantClipTimingEdits(*typed), motrack::supportsConstantClipTimingEdits(legacy));
        EXPECT_EQ(motrack::model::clipTimeline(*typed), motrack::clipTimeline(legacy.clip));
        for (const auto& row : motrack::model::trackRows(*typed))
        {
            if (row.family != motrack::model::Family::PointMass)
            {
                EXPECT_TRUE(motrack::measurementPlot(*typed, row.id, motrack::PlotQuantity::PositionX).samples.empty());
                continue;
            }
            const auto index = std::ranges::find(legacy.pointMasses, row.id.value, &motrack::PointMass::id);
            ASSERT_NE(index, legacy.pointMasses.end());
            const auto position = static_cast<std::size_t>(index - legacy.pointMasses.begin());
            for (const auto quantity : QUANTITIES)
            {
                const auto typedSeries = motrack::measurementPlot(*typed, row.id, quantity);
                const auto legacySeries = motrack::measurementPlot(legacy, position, quantity);
                EXPECT_EQ(plotText(typedSeries), plotText(legacySeries)) << row.label << ' ' << static_cast<int>(quantity);
                samples += typedSeries.samples.size();
                calibratedTimedSeries += typedSeries.calibrated && typedSeries.timed && !typedSeries.samples.empty() ? 1 : 0;
            }
        }
    }
    // The comparison covers real experiments with calibrated, timed derivatives, not a vacuous subset.
    EXPECT_GT(documents, 45U) << documents;
    EXPECT_GT(calibratedTimedSeries, 80U) << calibratedTimedSeries;
    EXPECT_GT(samples, 300U) << samples;
    RecordProperty("documents", static_cast<int>(documents));
    RecordProperty("calibratedTimedSeries", static_cast<int>(calibratedTimedSeries));
    RecordProperty("samples", static_cast<int>(samples));
}

} // namespace
