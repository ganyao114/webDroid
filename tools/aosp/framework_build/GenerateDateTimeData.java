import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileSystems;
import java.nio.file.Files;
import java.nio.file.Path;
import java.text.DateFormatSymbols;
import java.time.DayOfWeek;
import java.time.LocalDate;
import java.time.Month;
import java.time.chrono.IsoChronology;
import java.time.format.DateTimeFormatter;
import java.time.format.DateTimeFormatterBuilder;
import java.time.format.FormatStyle;
import java.time.format.TextStyle;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Calendar;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;
import java.util.zip.GZIPOutputStream;

class GenerateDateTimeData {
    private static final String HEADER = "// Generated from the build JDK's locale and time-zone data.\n";
    private static final String LOCALE_PACKAGE = "sun.util.locale.provider";
    private static final char FIELD = 30;
    private static final char ITEM = 31;
    private static final TextStyle[] TEXT_STYLES = TextStyle.values();

    public static void main(String[] args) throws IOException {
        Path output = Path.of(args[0]);
        Path tzdb = Path.of(System.getProperty("java.home"), "lib", "tzdb.dat");
        Path hijrah = FileSystems.getFileSystem(URI.create("jrt:/")).getPath(
                "/modules/java.base/java/time/chrono/hijrah-config-Hijrah-umalqura_islamic-umalqura.properties");
        binary(output, "java.time.zone", "EmbeddedTzdb", Files.readAllBytes(tzdb));
        binary(output, "java.time.chrono", "EmbeddedHijrahConfig", Files.readAllBytes(hijrah));
        localeData(output);
    }

    private static void binary(Path output, String pkg, String cls, byte[] bytes) throws IOException {
        String data = Base64.getEncoder().encodeToString(bytes);
        StringBuilder code = start(pkg, cls);
        code.append("    static java.io.InputStream open() {\n")
                .append("        StringBuilder data = new StringBuilder(").append(data.length()).append(");\n");
        for (int start = 0; start < data.length(); start += 16000) {
            code.append("        data.append(")
                    .append(quote(data.substring(start, Math.min(start + 16000, data.length()))))
                    .append(");\n");
        }
        code.append("        return new java.io.ByteArrayInputStream(\n")
                .append("                java.util.Base64.getDecoder().decode(data.toString()));\n")
                .append("    }\n");
        write(output, pkg, cls, code);
    }

    private static List<String> localeRow(Locale locale) {
        DateFormatSymbols symbols = DateFormatSymbols.getInstance(locale);
        Calendar calendar = Calendar.getInstance(locale);
        List<String> fields = new ArrayList<>();
        fields.add(Integer.toString(calendar.getFirstDayOfWeek()));
        fields.add(Integer.toString(calendar.getMinimalDaysInFirstWeek()));
        fields.add(String.join(String.valueOf(ITEM), symbols.getEras()));
        fields.add(String.join(String.valueOf(ITEM), symbols.getAmPmStrings()));
        for (TextStyle style : TEXT_STYLES) {
            List<String> months = new ArrayList<>();
            for (Month month : Month.values()) months.add(month.getDisplayName(style, locale));
            fields.add(String.join(String.valueOf(ITEM), months));
            List<String> days = new ArrayList<>();
            for (DayOfWeek day : DayOfWeek.values()) days.add(day.getDisplayName(style, locale));
            fields.add(String.join(String.valueOf(ITEM), days));
            String pattern = (style.isStandalone() ? "q" : "Q").repeat(switch (style.asNormal()) {
                case FULL -> 4;
                case SHORT -> 3;
                default -> 5;
            });
            DateTimeFormatter formatter = DateTimeFormatter.ofPattern(pattern, locale);
            List<String> quarters = new ArrayList<>();
            for (int i = 1; i <= 12; i += 3) quarters.add(formatter.format(LocalDate.of(2000, i, 1)));
            fields.add(String.join(String.valueOf(ITEM), quarters));
        }
        for (int date = -1; date < 4; date++) {
            for (int time = -1; time < 4; time++) {
                if (date == -1 && time == -1) continue;
                fields.add(DateTimeFormatterBuilder.getLocalizedDateTimePattern(
                        date < 0 ? null : FormatStyle.values()[date],
                        time < 0 ? null : FormatStyle.values()[time], IsoChronology.INSTANCE, locale));
            }
        }
        return fields;
    }

    private static void localeData(Path output) throws IOException {
        Map<String, List<Locale>> languages = new TreeMap<>();
        for (Locale locale : DateFormatSymbols.getAvailableLocales()) {
            if (locale.hasExtensions()) continue;
            languages.computeIfAbsent(locale.getLanguage(), ignored -> new ArrayList<>()).add(locale);
        }
        String cls = "DateTimeLocaleData";
        StringBuilder code = start(LOCALE_PACKAGE, cls);
        code.append("    static String[] locales() {\n        return new String[] {\n");
        Arrays.stream(DateFormatSymbols.getAvailableLocales()).filter(locale -> !locale.hasExtensions())
                .map(Locale::toLanguageTag).distinct().sorted()
                .forEach(tag -> code.append("            ").append(quote(tag)).append(",\n"));
        code.append("        };\n    }\n");
        code.append("    static String lookup(String language, String tag) {\n")
                .append("        switch (language) {\n");
        int group = 0;
        for (String language : languages.keySet()) {
            if (!language.isEmpty()) code.append("            case ").append(quote(language))
                    .append(": return language").append(group++).append("(tag);\n");
        }
        code.append("            default: return ").append(row(Locale.ROOT)).append(";\n")
                .append("        }\n    }\n");
        group = 0;
        for (var entry : languages.entrySet()) {
            if (entry.getKey().isEmpty()) continue;
            code.append("    private static String language").append(group++).append("(String tag) {\n")
                    .append("        switch (tag) {\n");
            Locale fallback = Locale.forLanguageTag(entry.getKey());
            List<Locale> locales = entry.getValue().stream()
                    .sorted(java.util.Comparator.comparing(Locale::toLanguageTag)).toList();
            String defaultRow = row(fallback);
            for (Locale locale : locales) {
                if (locale.equals(fallback)) continue;
                String value = row(locale);
                if (!value.equals(defaultRow)) code.append("            case ").append(quote(locale.toLanguageTag()))
                        .append(": return ").append(value).append(";\n");
            }
            code.append("            default: return ").append(defaultRow).append(";\n")
                    .append("        }\n    }\n");
        }
        code.append("    static String[] zoneNames() {\n        return new String[] {\n");
        for (String[] zone : DateFormatSymbols.getInstance(Locale.ENGLISH).getZoneStrings()) {
            code.append("            ").append(quote(String.join(String.valueOf(ITEM), zone))).append(",\n");
        }
        code.append("        };\n    }\n");
        write(output, LOCALE_PACKAGE, cls, code);
    }

    private static String row(Locale locale) throws IOException {
        byte[] data = String.join(String.valueOf(FIELD), localeRow(locale)).getBytes(StandardCharsets.UTF_8);
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (GZIPOutputStream compressed = new GZIPOutputStream(bytes)) {
            compressed.write(data);
        }
        return quote(Base64.getEncoder().encodeToString(bytes.toByteArray()));
    }

    private static StringBuilder start(String pkg, String cls) {
        return new StringBuilder(HEADER).append("package ").append(pkg)
                .append(";\n\nfinal class ").append(cls).append(" {\n");
    }

    private static void write(Path output, String pkg, String cls, StringBuilder code) throws IOException {
        Path path = output.resolve(pkg.replace('.', '/') + "/" + cls + ".java");
        Files.createDirectories(path.getParent());
        Files.writeString(path, code.append("}\n"));
    }

    private static String quote(String text) {
        return "\"" + text.replace("\\", "\\\\").replace("\"", "\\\"")
                .replace("\r", "\\r").replace("\n", "\\n")
                .replace(String.valueOf(FIELD), "\\036").replace(String.valueOf(ITEM), "\\037") + "\"";
    }
}
