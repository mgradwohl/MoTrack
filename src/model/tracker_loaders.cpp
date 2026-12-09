#include "model/tracker_loaders.hpp"

#include <cmath>
#include <limits>
#include <ranges>

namespace motrack::tracker
{

std::optional<osp::NodeId> childObject(const osp::Source& source, osp::NodeId object, std::string_view name)
{
    return osp::ObjectView(source, object).child(name).transform([](const osp::ObjectView& child) { return child.id(); });
}

std::optional<osp::NodeId> propertyNode(const osp::Source& source, osp::NodeId object, std::string_view name)
{
    return osp::ObjectView(source, object).property(name).transform([](const osp::PropertyView& property) { return property.id(); });
}

std::vector<ArrayElement> arrayElements(const osp::Source& source, osp::NodeId array)
{
    std::vector<ArrayElement> result;
    for (const auto& element : osp::PropertyView(source, array).elements())
    {
        result.push_back({.property = element.id(),
                          .index = element.elementIndex(),
                          .object = element.object().transform([](const osp::ObjectView& object) { return object.id(); })});
    }
    return result;
}

namespace
{

/// `getObject(name)` of an object array: the last property with the name, when it is an array.
std::optional<osp::NodeId> arrayNode(const osp::Source& source, osp::NodeId object, std::string_view name)
{
    const auto property = osp::ObjectView(source, object).property(name);
    if (!property || property->type() != osp::PropertyType::Array)
    {
        return std::nullopt;
    }
    return property->id();
}

template <typename Data, typename Decode>
std::optional<FrameArray<Data>> loadFrames(const osp::Source& source, osp::NodeId object, Decode decode)
{
    const auto array = arrayNode(source, object, "framedata");
    if (!array)
    {
        return std::nullopt;
    }
    FrameArray<Data> result{.property = *array, .className = std::string(source.node(*array).className), .frames = {}};
    for (auto& element : arrayElements(source, *array))
    {
        Frame<Data> frame{.element = element, .data = {}};
        if (element.object)
        {
            frame.data = decode(osp::ObjectView(source, *element.object));
        }
        result.frames.push_back(std::move(frame));
    }
    return result;
}

/// `(int[]) getObject(name)` (XMLControlElement.arrayValue): empty, a compact "array" string or `[n]` ints.
Read<std::vector<std::int32_t>> intArray(const osp::PropertyView& property)
{
    if (property.type() != osp::PropertyType::Array || property.className() != "[I")
    {
        return osp::makeUnexpected(osp::DecodeError::WrongType);
    }
    const auto elements = property.elements();
    if (elements.empty())
    {
        return std::vector<std::int32_t>{};
    }
    if (elements.front().name() == "array")
    {
        auto compact = property.compactArray();
        if (!compact)
        {
            return osp::makeUnexpected(compact.error());
        }
        return std::move(compact->ints);
    }
    const auto slots = property.indexedElements();
    if (!slots)
    {
        return osp::makeUnexpected(slots.error());
    }
    // Java allocates the whole array; refuse an extent no Tracker key list reaches instead of allocating it.
    constexpr std::size_t MAX_KEY_FRAMES = 1'000'000;
    if (slots->length > MAX_KEY_FRAMES)
    {
        return osp::makeUnexpected(osp::DecodeError::OutOfRange);
    }
    std::vector<std::int32_t> values(slots->length, 0); // Java leaves an absent int element at its default.
    for (const auto& [index, element] : slots->elements)
    {
        const auto value = element.intValue();
        if (!value)
        {
            return osp::makeUnexpected(value.error());
        }
        values[index] = *value;
    }
    return values;
}

VideoLoad loadVideo(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    VideoLoad video{.object = object,
                    .className = std::string(view.className()),
                    .path = view.getString("path"),
                    .deltaT = view.getDouble("delta_t"),
                    .paths = std::nullopt,
                    .pathElements = {}};
    if (const auto paths = view.property("paths"); paths && paths->type() == osp::PropertyType::Array)
    {
        video.paths = paths->id();
        for (const auto& element : paths->elements())
        {
            video.pathElements.push_back({.element = {.property = element.id(), .index = element.elementIndex(), .object = std::nullopt},
                                          .value = element.stringValue()});
        }
    }
    return video;
}

VideoClipLoad loadVideoClip(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    VideoClipLoad clip{.object = object,
                       .className = std::string(view.className()),
                       .startFrame = view.getInt("startframe"),
                       .stepSize = view.getInt("stepsize"),
                       .stepCount = view.getInt("stepcount"),
                       .frameCount = view.getInt("video_framecount"),
                       .frameShift = view.getInt("frameshift"),
                       .startTime = view.getDouble("starttime"),
                       .video = std::nullopt};
    if (const auto video = childObject(source, object, "video"))
    {
        clip.video = loadVideo(source, *video);
    }
    return clip;
}

ClipControlLoad loadClipControl(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    return {.object = object,
            .className = std::string(view.className()),
            .rate = view.getDouble("rate"),
            .deltaT = view.getDouble("delta_t"),
            .frame = view.getInt("frame"),
            .looping = view.getBoolean("looping")};
}

} // namespace

std::optional<UnloadableShape> unloadableShape(const osp::Source& source, osp::NodeId container, std::string_view expectedClass)
{
    const osp::PropertyView property(source, container);
    if (property.type() != osp::PropertyType::Array && property.type() != osp::PropertyType::Collection)
    {
        return std::nullopt;
    }
    if (property.className() != expectedClass)
    {
        return UnloadableShape::WrongClass;
    }
    if (property.type() == osp::PropertyType::Collection)
    {
        return std::nullopt; // collectionValue adds elements in order, whatever their names.
    }
    const auto elements = property.elements();
    if (elements.empty() || elements.front().name() == "array")
    {
        return std::nullopt; // Empty, or the compact form, which arrayValue reads without indices.
    }
    return property.indexedElements() ? std::nullopt : std::optional(UnloadableShape::UnplacedIndex);
}

std::optional<Unloadable> findUnloadable(const osp::Source& source, const PanelLoad& panel)
{
    const auto check = [&](UnloadablePlace place,
                           std::optional<osp::NodeId> container,
                           std::string_view expectedClass,
                           std::string track = {}) -> std::optional<Unloadable>
    {
        const auto shape = container ? unloadableShape(source, *container, expectedClass) : std::nullopt;
        if (!shape)
        {
            return std::nullopt;
        }
        return Unloadable{.place = place,
                          .shape = *shape,
                          .container = *container,
                          .property = std::string(osp::PropertyView(source, *container).name().value_or(std::string_view{})),
                          .expectedClass = std::string(expectedClass),
                          .track = std::move(track)};
    };
    if (const auto& clip = panel.videoClip; clip && clip->video && clip->video->className == IMAGE_VIDEO_CLASS)
    {
        // VideoClip.Loader reads `paths` only when getString("path") is null; with a string `path`, ImageVideoType falls
        // back to the numbered images that start there.
        const auto place = clip->video->path ? UnloadablePlace::ImagePathFallback : UnloadablePlace::ImagePaths;
        if (auto problem = check(place, clip->video->paths, STRING_ARRAY_CLASS))
        {
            return problem;
        }
    }
    if (panel.coords && panel.coords->className == COORD_SYSTEM_CLASS && panel.coords->frames)
    {
        if (auto problem = check(UnloadablePlace::Coordinates, panel.coords->frames->property, "[L" + std::string(COORD_FRAME_CLASS) + ";"))
        {
            return problem;
        }
    }
    if (panel.tracks)
    {
        // TrackerPanel.Loader casts getObject("tracks") to an ArrayList; a property of another kind is no list of tracks.
        const auto type = osp::PropertyView(source, *panel.tracks).type();
        if (type == osp::PropertyType::Array)
        {
            return Unloadable{.place = UnloadablePlace::TrackList,
                              .shape = UnloadableShape::WrongClass,
                              .container = *panel.tracks,
                              .property = "tracks",
                              .expectedClass = std::string(ARRAY_LIST_CLASS),
                              .track = {}};
        }
        if (auto problem = check(UnloadablePlace::TrackList, panel.tracks, ARRAY_LIST_CLASS))
        {
            return problem;
        }
    }
    for (const auto& item : panel.trackItems)
    {
        if (!item.object || (item.className != POINT_MASS_CLASS && item.className != VECTOR_CLASS))
        {
            continue;
        }
        const auto object = *item.object;
        const auto saved = osp::ObjectView(source, object).getString("name");
        const auto name = saved ? *saved : std::string{};
        // PointMass.Loader reads `framedata`, then `keyFrames`; Vector.Loader reads only `framedata`.
        const auto frameClass = "[L" + item.className + "$FrameData;";
        if (auto problem = check(UnloadablePlace::TrackArray, propertyNode(source, object, "framedata"), frameClass, name))
        {
            return problem;
        }
        if (item.className == POINT_MASS_CLASS)
        {
            if (auto problem = check(UnloadablePlace::TrackArray, propertyNode(source, object, "keyFrames"), INT_ARRAY_CLASS, name))
            {
                return problem;
            }
        }
    }
    return std::nullopt;
}
CoordSystemLoad loadCoordSystem(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    return {.object = object,
            .className = std::string(view.className()),
            .fixedOrigin = view.getBoolean("fixedorigin"),
            .fixedAngle = view.getBoolean("fixedangle"),
            .fixedScale = view.getBoolean("fixedscale"),
            .locked = view.getBoolean("locked"),
            .frames = loadFrames<CoordFrameData>(source,
                                                 object,
                                                 [](const osp::ObjectView& frame)
                                                 {
                                                     return CoordFrameData{.xorigin = frame.getDouble("xorigin"),
                                                                           .yorigin = frame.getDouble("yorigin"),
                                                                           .angle = frame.getDouble("angle"),
                                                                           .xscale = frame.getDouble("xscale"),
                                                                           .yscale = frame.getDouble("yscale")};
                                                 })};
}

PointMassLoad loadPointMass(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    PointMassLoad track{
        .object = object,
        .name = view.getString("name"),
        .mass = view.getDouble("mass"),
        .frames = loadFrames<PointMassFrameData>(source,
                                                 object,
                                                 [](const osp::ObjectView& frame)
                                                 { return PointMassFrameData{.x = frame.getDouble("x"), .y = frame.getDouble("y")}; }),
        .keyFramesProperty = std::nullopt,
        .keyFrames = osp::makeUnexpected(osp::DecodeError::Missing)};
    if (const auto keys = view.property("keyFrames"))
    {
        track.keyFramesProperty = keys->id();
        track.keyFrames = intArray(*keys);
    }
    return track;
}

VectorLoad loadVector(const osp::Source& source, osp::NodeId object)
{
    const osp::ObjectView view(source, object);
    return {.object = object,
            .name = view.getString("name"),
            .frames = loadFrames<VectorFrameData>(source,
                                                  object,
                                                  [](const osp::ObjectView& frame)
                                                  {
                                                      return VectorFrameData{.xtail = frame.getDouble("xtail"),
                                                                             .ytail = frame.getDouble("ytail"),
                                                                             .xcomponent = frame.getDouble("xcomponent"),
                                                                             .ycomponent = frame.getDouble("ycomponent")};
                                                  })};
}

std::optional<VectorValues> vectorValues(const VectorFrameData& data)
{
    const auto number = [](const Read<double>& value)
    {
        return value ? *value : std::numeric_limits<double>::quiet_NaN();
    };
    VectorValues values{.xTail = number(data.xtail), .yTail = number(data.ytail), .xComponent = 0.0, .yComponent = 0.0};
    if (const auto xComponent = number(data.xcomponent); !std::isnan(xComponent))
    {
        values.xComponent = xComponent;
        values.yComponent = number(data.ycomponent);
    }
    if (!std::isfinite(values.xTail) || !std::isfinite(values.yTail) || !std::isfinite(values.xComponent) ||
        !std::isfinite(values.yComponent))
    {
        return std::nullopt;
    }
    return values;
}

PanelLoad loadPanel(const osp::Source& source)
{
    const auto root = source.root();
    const osp::ObjectView view(source, root);
    PanelLoad panel{.object = root,
                    .className = std::string(view.className()),
                    .semanticVersion = view.getString("semantic_version"),
                    .description = view.getString("description"),
                    .lengthUnit = view.getString("length_unit"),
                    .massUnit = view.getString("mass_unit"),
                    .timeUnit = view.getString("time_unit"),
                    .referenceFrame = view.getString("referenceframe"),
                    .selectedTrack = view.getString("selectedtrack"),
                    .videoClip = std::nullopt,
                    .clipControl = std::nullopt,
                    .coords = std::nullopt,
                    .tracks = std::nullopt,
                    .trackItems = {}};
    if (const auto clip = childObject(source, root, "videoclip"))
    {
        panel.videoClip = loadVideoClip(source, *clip);
    }
    if (const auto control = childObject(source, root, "clipcontrol"))
    {
        panel.clipControl = loadClipControl(source, *control);
    }
    if (const auto coords = childObject(source, root, "coords"))
    {
        panel.coords = loadCoordSystem(source, *coords);
    }
    if (const auto tracks = view.property("tracks"))
    {
        panel.tracks = tracks->id();
        std::size_t ordinal = 0;
        for (const auto& element : tracks->elements())
        {
            const auto object = element.object();
            panel.trackItems.push_back({.ordinal = ordinal++,
                                        .property = element.id(),
                                        .object = object.transform([](const osp::ObjectView& item) { return item.id(); }),
                                        .className = object ? std::string(object->className()) : std::string{}});
        }
    }
    return panel;
}

TabsetLoad loadTabset(const osp::Source& source)
{
    const auto root = source.root();
    const osp::ObjectView view(source, root);
    TabsetLoad tabset{.object = root,
                      .className = std::string(view.className()),
                      .basepath = view.getString("basepath"),
                      .tabs = std::nullopt,
                      .tabsProperties = 0,
                      .tabElements = {}};
    for (const auto& property : view.properties())
    {
        if (property.name() == "tabs")
        {
            ++tabset.tabsProperties;
        }
    }
    const auto tabs = view.property("tabs");
    if (!tabs)
    {
        return tabset;
    }
    tabset.tabs = tabs->id();
    if (tabs->type() != osp::PropertyType::Array)
    {
        return tabset;
    }
    for (const auto& element : tabs->elements())
    {
        TabsetTabLoad tab{.element = {.property = element.id(), .index = element.elementIndex(), .object = std::nullopt},
                          .type = element.type(),
                          .className = {},
                          .paths = {}};
        if (element.type() == osp::PropertyType::Array)
        {
            tab.className = std::string(element.className());
            for (const auto& path : element.elements())
            {
                tab.paths.push_back({.element = {.property = path.id(), .index = path.elementIndex(), .object = std::nullopt},
                                     .value = path.stringValue()});
            }
        }
        tabset.tabElements.push_back(std::move(tab));
    }
    return tabset;
}

} // namespace motrack::tracker
