// What a waiting recording remembers about itself (#464). A state that cannot be trusted must never look like a valid one,
// because some states let MoTrack delete the recording without a question.

#include "recording_state.hpp"

#include <QByteArray>
#include <QString>
#include <gtest/gtest.h>

#include <array>
#include <stdexcept>
#include <utility>
#include <variant>

namespace
{

using motrack::NoRecordingState;
using motrack::readRecordingState;
using motrack::RecordingPhase;
using motrack::RecordingState;
using motrack::writeRecordingState;

constexpr std::array ALL{RecordingPhase::Recording,
                         RecordingPhase::Finishing,
                         RecordingPhase::Finished,
                         RecordingPhase::Saving,
                         RecordingPhase::Kept,
                         RecordingPhase::Saved,
                         RecordingPhase::Discarded,
                         RecordingPhase::Removing};

RecordingState full(RecordingPhase phase = RecordingPhase::Saving)
{
    return {.phase = phase,
            .ended = 1'796'000'000'123,
            .frames = 360,
            .durationUs = 12'000'000,
            .width = 1920,
            .height = 1080,
            .size = 5'000'000'000,
            .sha256 = QByteArray(32, '\xa5'),
            .target = QString::fromUtf8("C:/Vidéos/Übung 1.mov"),
            .part = QString::fromUtf8(".Übung 1.mov.1.part"),
            .partIdentity = "1:2:3"};
}

NoRecordingState refusal(const QByteArray& bytes)
{
    const auto read = readRecordingState(bytes);
    const auto* reason = std::get_if<NoRecordingState>(&read);
    if (!reason)
        throw std::runtime_error("This must not be a state: " + bytes.toStdString());
    return *reason;
}

TEST(RecordingState, EveryStateIsReadBackExactly)
{
    for (const auto phase : ALL)
    {
        for (const auto& state : {RecordingState{.phase = phase}, full(phase)})
        {
            const auto read = readRecordingState(writeRecordingState(state));
            ASSERT_TRUE(std::holds_alternative<RecordingState>(read));
            EXPECT_EQ(std::get<RecordingState>(read), state);
        }
    }
}

TEST(RecordingState, AStateThatWasCutShortOrChangedIsDamaged)
{
    const auto bytes = writeRecordingState(full());
    for (qsizetype length = 0; length < bytes.size(); ++length)
        EXPECT_EQ(refusal(bytes.first(length)), NoRecordingState::Damaged) << length;
    EXPECT_EQ(refusal(bytes + ' '), NoRecordingState::Damaged);
    EXPECT_EQ(refusal(QByteArray(bytes.size(), '\0')), NoRecordingState::Damaged); // As after a power cut.
    EXPECT_EQ(refusal(bytes + QByteArray(motrack::MAX_RECORDING_STATE, '\n')), NoRecordingState::Damaged);
    for (const auto& [from, to] : {std::pair{R"("frames":360)", R"("frames":360.5)"},
                                   std::pair{R"("frames":360)", R"("frames":-1)"},
                                   std::pair{R"("frames":360)", R"("frames":"360")"},
                                   std::pair{R"("frames":360)", R"("frames":360,"other":1)"},
                                   std::pair{R"("width":1920)", R"("width":4294969216)"}, // 1920 again in 32 bits.
                                   std::pair{R"("sha256":"a5)", R"("sha256":")"},
                                   std::pair{R"("part":".)", R"("part":"../.)"},
                                   std::pair{R"("format":1)", R"("format":0)"},
                                   std::pair{R"("state":"saving")", R"("state":7)"},
                                   std::pair{R"("state":"saving")", R"("state":"saving","state":"saved")"}})
    {
        auto changed = bytes;
        changed.replace(from, to);
        ASSERT_NE(changed, bytes) << from;
        EXPECT_EQ(refusal(changed), NoRecordingState::Damaged) << to;
    }
}

TEST(RecordingState, AStateFromANewerVersionIsNotCalledDamaged)
{
    const auto bytes = writeRecordingState(full());
    EXPECT_EQ(refusal(QByteArray(bytes).replace(R"("format":1)", R"("format":2,"new":[])")), NoRecordingState::Unknown);
    EXPECT_EQ(refusal(QByteArray(bytes).replace("saving", "archived")), NoRecordingState::Unknown);
    EXPECT_EQ(refusal(QByteArray(bytes).replace("saving", "Saving")), NoRecordingState::Unknown);
}

TEST(RecordingState, APathThatCannotBeReadBackIsNotStored)
{
    auto state = full();
    state.target = QString("C:/videos/") + QChar(0xD800) + ".mov"; // Half of a character, which Windows allows in a name.
    const auto read = readRecordingState(writeRecordingState(state));
    ASSERT_TRUE(std::holds_alternative<RecordingState>(read));
    state.target.clear();
    EXPECT_EQ(std::get<RecordingState>(read), state);
}

} // namespace
