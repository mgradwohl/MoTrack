import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import org.opensourcephysics.controls.XMLControl;
import org.opensourcephysics.controls.XMLControlElement;
import org.opensourcephysics.controls.XMLProperty;
import org.opensourcephysics.display.OSPRuntime;
import org.opensourcephysics.media.core.ImageCoordSystem;

/** Reads with the pinned OSP loader and evaluates coordinates with its actual Java implementation.
 * This deliberately does not claim to load a complete GUI Tracker session or validate an export.
 */
public final class TrackerReference {
    private static final String TRACKER = "org.opensourcephysics.cabrillo.tracker.";

    public static void main(String[] args) {
        try {
            if (args.length != 2) throw new IllegalArgumentException("Usage: TrackerReference input.trk output.json");
            if (!OSPRuntime.VERSION.equals(System.getenv("MOTRACK_REFERENCE_VERSION"))) throw new IllegalStateException("Expected Tracker " + System.getenv("MOTRACK_REFERENCE_VERSION"));
            // Use Tracker's resource reader. The File constructor decodes with the platform default
            // charset instead, which corrupts UTF-8 labels on Java 17 Windows.
            XMLControlElement root = new XMLControlElement(Path.of(args[0]).toString());
            if (root.failedToRead() || !root.getObjectClassName().equals(TRACKER + "TrackerPanel"))
                throw new IllegalArgumentException("Reference rejected the TrackerPanel document");
            Map<String, Object> report = map("reference_version", OSPRuntime.VERSION,
                "verification_level", "xml_and_coordinate_api", "project", snapshot(root));
            Files.writeString(Path.of(args[1]), json(report) + "\n", StandardCharsets.UTF_8);
            root.dispose();
            System.exit(0);
        } catch (Throwable error) {
            error.printStackTrace();
            System.exit(1);
        }
    }

    private static Map<String, Object> snapshot(XMLControlElement root) {
        XMLControl clip = root.getChildControl("videoclip");
        int first = integer(clip, "startframe", 0);
        int stride = integer(clip, "stepsize", 1);
        Integer count = has(clip, "stepcount") ? clip.getInt("stepcount") : null;
        if (first < 0 || stride < 1 || (count != null && count < 0))
            throw new IllegalArgumentException("Invalid clip range");
        // A saved clip frame shift (MoTrack #313): VideoClip.Loader subtracts it from the start frame, which
        // setStartFrameNumber keeps at or after 0, and Tracker's application loader removes that many leading
        // slots from every track's framedata (see droppedSlots). getInt reads another property type as MIN_VALUE.
        int shift = has(clip, "frameshift") ? clip.getInt("frameshift") : Integer.MIN_VALUE;
        if (shift != Integer.MIN_VALUE && has(clip, "startframe")) first = Math.max(0, first - shift);
        // getObject instantiates the saved class by name; with untrusted (library) files, load only the
        // expected coordinate system class and reject anything else before OSP touches it.
        XMLControl coordsControl = has(root, "coords") ? root.getChildControl("coords") : null;
        if (coordsControl != null && !ImageCoordSystem.class.getName().equals(coordsControl.getObjectClassName()))
            throw new IllegalArgumentException("Unexpected coordinate system class");
        ImageCoordSystem coords = coordsControl != null ? (ImageCoordSystem) root.getObject("coords") : null;
        List<Object> masses = new ArrayList<>();
        List<Object> vectors = new ArrayList<>();
        List<Object> unsupported = new ArrayList<>();
        for (XMLControl track : objects(property(root, "tracks"))) {
            String type = track.getObjectClassName();
            boolean mass = type.equals(TRACKER + "PointMass");
            boolean vector = type.equals(TRACKER + "Vector");
            if (!mass && !vector) {
                unsupported.add(type);
                continue;
            }
            List<Object> samples = new ArrayList<>();
            int dropped = droppedSlots(property(track, "framedata"), shift);
            for (XMLControl sample : objects(property(track, "framedata"))) {
                String index = sample.getPropertyName();
                int frame = Integer.parseInt(index.substring(1, index.length() - 1));
                if (dropped < 0 || frame < dropped) continue;
                frame -= dropped;
                if (mass) {
                    // getDouble reads a missing or unreadable coordinate as NaN, and PointMass.refreshData removes a step
                    // whose world position is NaN, which a NaN image coordinate always gives, so that frame has no mark
                    // (MoTrack #229). It keeps an infinite one unless the axes turn it into NaN; no library file has one.
                    double x = sample.getDouble("x");
                    double y = sample.getDouble("y");
                    if (Double.isNaN(x) || Double.isNaN(y)) continue;
                    samples.add(map("frame", frame, "image", List.of(x, y), "world", world(coords, frame, x, y)));
                } else {
                    samples.add(map("frame", frame,
                        "tail", List.of(sample.getDouble("xtail"), sample.getDouble("ytail")),
                        "components", List.of(sample.getDouble("xcomponent"), sample.getDouble("ycomponent"))));
                }
            }
            Map<String, Object> item = map("name", string(track, "name", ""), "samples", samples);
            if (mass) {
                item.put("mass", number(track, "mass", 1.0));
                masses.add(item);
            } else vectors.add(item);
        }
        List<Object> coordinateSamples = new ArrayList<>();
        long last = count == null || count == 0 ? first : first + (long) stride * (count - 1);
        if (last > Integer.MAX_VALUE) throw new IllegalArgumentException("Clip frame overflow");
        for (int frame : new int[] {first, (int) last})
            coordinateSamples.add(map("frame", frame, "image", List.of(13.5, 17.25),
                "world", world(coords, frame, 13.5, 17.25)));
        // Unsaved labels take the panel's defaults: Tracker.preferredLengthUnit (SI "m") and "kg"/"s" (#214). The
        // loader assigns saved length and mass labels as they are, an empty one included (#315), but not the time unit.
        Map<String, Object> result = map("source_version", string(root, "semantic_version", ""),
            "length_unit", string(root, "length_unit", "m"), "mass_unit", string(root, "mass_unit", "kg"),
            "time_unit", timeUnit(root),
            "clip", map("first_frame", first, "step_size", stride, "step_count", count,
                "start_ms", number(clip, "starttime", 0.0)),
            "point_masses", masses, "vectors", vectors, "unsupported_tracks", unsupported,
            "coordinate_samples", coordinateSamples);
        if (coords != null) coords.dispose();
        return result;
    }

    /** Leading framedata slots Tracker's application loader removes from a track, or -1 when it removes them all.
     * TrackerIO.AsyncLoader.adjustFrameData (via XMLControlElement.getAdjustedFrameData) copies a positive shift's
     * range of every track array of Java length above 1 and returns null when the array is no longer than the shift.
     * The Java length is the last element's index plus one (XMLControlElement.arrayValue). TrackerPanel loads the
     * coordinate system without the adjuster, so its keys never move.
     */
    static int droppedSlots(XMLProperty frames, int shift) {
        if (frames == null || shift <= 0 || frames.getPropertyContent().isEmpty()) return 0;
        List<Object> content = frames.getPropertyContent();
        String last = ((XMLProperty) content.get(content.size() - 1)).getPropertyName();
        int length = Integer.parseInt(last.substring(1, last.indexOf("]"))) + 1;
        if (length <= 1) return 0;
        return shift >= length ? -1 : shift;
    }

    /** TrackerPanel.Loader passes a saved time_unit to VideoPanel.setTimeUnit, which keeps the default "s" for a missing,
     * unreadable or empty label and for one with a digit, and otherwise trims it (MoTrack #315).
     */
    static String timeUnit(XMLControl root) {
        String unit = has(root, "time_unit") ? root.getString("time_unit") : null;
        if (unit == null || unit.isEmpty()) return "s";
        unit = unit.trim();
        for (char c : unit.toCharArray()) if (Character.isDigit(c)) return "s";
        return unit;
    }

    private static Object world(ImageCoordSystem coords, int frame, double x, double y) {
        return coords == null ? null : List.of(coords.imageToWorldX(frame, x, y), coords.imageToWorldY(frame, x, y));
    }

    static XMLProperty property(XMLControl control, String name) {
        if (control != null) for (XMLProperty value : control.getPropsRaw())
            if (value.getPropertyName().equals(name)) return value;
        return null;
    }

    // Stop at each object: nested color, frame and function objects are not sibling tracks.
    static List<XMLControl> objects(XMLProperty property) {
        List<XMLControl> result = new ArrayList<>();
        if (property != null) for (Object value : property.getPropertyContent()) {
            if (value instanceof XMLControl control) result.add(control);
            else if (value instanceof XMLProperty child) result.addAll(objects(child));
        }
        return result;
    }

    private static boolean has(XMLControl control, String name) { return property(control, name) != null; }
    private static String string(XMLControl c, String name, String fallback) { return has(c, name) ? c.getString(name) : fallback; }
    private static int integer(XMLControl c, String name, int fallback) { return has(c, name) ? c.getInt(name) : fallback; }
    private static double number(XMLControl c, String name, double fallback) { return has(c, name) ? c.getDouble(name) : fallback; }

    static Map<String, Object> map(Object... entries) {
        Map<String, Object> result = new LinkedHashMap<>();
        for (int i = 0; i < entries.length; i += 2) result.put((String) entries[i], entries[i + 1]);
        return result;
    }

    static String json(Object value) {
        if (value == null) return "null";
        if (value instanceof Boolean b) return b.toString();
        if (value instanceof Number n) {
            // JSON has no IEEE specials; write them as the strings the other oracles use.
            double d = n.doubleValue();
            if (Double.isNaN(d)) return "\"NaN\"";
            if (Double.isInfinite(d)) return d > 0 ? "\"Infinity\"" : "\"-Infinity\"";
            return n.toString();
        }
        if (value instanceof Map<?, ?> m) {
            List<String> parts = new ArrayList<>();
            for (Map.Entry<?, ?> e : m.entrySet()) parts.add(json(e.getKey()) + ":" + json(e.getValue()));
            return "{" + String.join(",", parts) + "}";
        }
        if (value instanceof List<?> values) {
            List<String> parts = new ArrayList<>();
            for (Object item : values) parts.add(json(item));
            return "[" + String.join(",", parts) + "]";
        }
        StringBuilder result = new StringBuilder("\"");
        for (char c : value.toString().toCharArray()) {
            if (c == '"' || c == '\\') result.append('\\').append(c);
            else if (c < 32) result.append(String.format("\\u%04x", (int) c));
            else result.append(c);
        }
        return result.append('"').toString();
    }
}
