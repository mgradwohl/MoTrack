#include "recording_state.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace motrack
{
namespace
{

constexpr int FORMAT = 1;
constexpr std::array<std::pair<RecordingPhase, std::string_view>, 8> PHASES{{{RecordingPhase::Recording, "recording"},
                                                                             {RecordingPhase::Finishing, "finishing"},
                                                                             {RecordingPhase::Finished, "finished"},
                                                                             {RecordingPhase::Saving, "saving"},
                                                                             {RecordingPhase::Kept, "kept"},
                                                                             {RecordingPhase::Saved, "saved"},
                                                                             {RecordingPhase::Discarded, "discarded"},
                                                                             {RecordingPhase::Removing, "removing"}}};

QString text(std::string_view value)
{
    return QString::fromLatin1(value.data(), static_cast<qsizetype>(value.size()));
}

/// Whether the file gives this text back. A name on Linux or Windows can have parts that are no Unicode.
bool isExact(const QString& value)
{
    return !value.contains(QChar{0}) && QString::fromUtf8(value.toUtf8()) == value;
}

bool isFileName(const QString& value)
{
    return !value.contains('/') && !value.contains('\\') && value != "." && value != "..";
}

template <typename T> std::optional<T> number(const QJsonObject& object, const char* key)
{
    // A fraction or a number that is too large for an exact value gives the default value.
    const auto value = object.value(QLatin1StringView(key)).toInteger(-1);
    return value >= 0 && std::in_range<T>(value) ? std::optional(static_cast<T>(value)) : std::nullopt;
}

} // namespace

QByteArray writeRecordingState(const RecordingState& state)
{
    QJsonObject object{{"format", FORMAT},
                       {"state", text(std::ranges::find(PHASES, state.phase, &decltype(PHASES)::value_type::first)->second)}};
    const auto add = [&object](const char* key, const auto& value)
    {
        if (value)
            object.insert(QLatin1StringView(key), static_cast<qint64>(*value));
    };
    add("ended", state.ended);
    add("frames", state.frames);
    add("durationUs", state.durationUs);
    add("width", state.width);
    add("height", state.height);
    add("size", state.size);
    if (!state.sha256.isEmpty())
        object.insert("sha256", QString::fromLatin1(state.sha256.toHex()));
    for (const auto& [key, value] :
         {std::pair{"target", &state.target}, std::pair{"part", &state.part}, std::pair{"partIdentity", &state.partIdentity}})
        if (!value->isEmpty() && isExact(*value))
            object.insert(QLatin1StringView(key), *value);
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}

std::variant<RecordingState, NoRecordingState> readRecordingState(const QByteArray& bytes)
{
    if (bytes.size() > MAX_RECORDING_STATE)
        return NoRecordingState::Damaged;
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject())
        return NoRecordingState::Damaged;
    const auto object = document.object();
    const auto format = number<int>(object, "format");
    if (!format || *format < FORMAT)
        return NoRecordingState::Damaged;
    if (*format > FORMAT)
        return NoRecordingState::Unknown;
    const auto name = object.value("state").toString();
    if (name.isEmpty())
        return NoRecordingState::Damaged;
    const auto phase = std::ranges::find_if(PHASES, [&name](const auto& known) { return name == text(known.second); });
    if (phase == PHASES.end())
        return NoRecordingState::Unknown;
    RecordingState state{.phase = phase->first,
                         .ended = number<qint64>(object, "ended"),
                         .frames = number<qint64>(object, "frames"),
                         .durationUs = number<qint64>(object, "durationUs"),
                         .width = number<int>(object, "width"),
                         .height = number<int>(object, "height"),
                         .size = number<qint64>(object, "size"),
                         .sha256 = QByteArray::fromHex(object.value("sha256").toString().toLatin1()),
                         .target = object.value("target").toString(),
                         .part = object.value("part").toString(),
                         .partIdentity = object.value("partIdentity").toString()};
    const bool hasHash = state.sha256.isEmpty() || state.sha256.size() == QCryptographicHash::hashLength(QCryptographicHash::Sha256);
    // Everything else that is not exactly as it was written: other keys or types, two values for one key, a cut-off end.
    if (!hasHash || !isFileName(state.part) || writeRecordingState(state) != bytes)
        return NoRecordingState::Damaged;
    return state;
}

} // namespace motrack
