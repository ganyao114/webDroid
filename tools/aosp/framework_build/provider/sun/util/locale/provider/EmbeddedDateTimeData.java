package sun.util.locale.provider;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.Calendar;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.zip.GZIPInputStream;

public final class EmbeddedDateTimeData {
    private static final ConcurrentHashMap<Locale, String[]> ROWS = new ConcurrentHashMap<>();
    private static final String FIELD = "\036";
    private static final String ITEM = "\037";
    private static final int[] STYLES = {
            Calendar.LONG, Calendar.LONG_STANDALONE, Calendar.SHORT, Calendar.SHORT_STANDALONE,
            Calendar.NARROW_FORMAT, Calendar.NARROW_STANDALONE
    };

    private EmbeddedDateTimeData() {}

    private static String[] row(Locale locale) {
        return ROWS.computeIfAbsent(locale, EmbeddedDateTimeData::readLocaleRow);
    }

    private static String[] readLocaleRow(Locale locale) {
        String encoded = DateTimeLocaleData.lookup(locale.getLanguage(), locale.toLanguageTag());
        byte[] compressed = Base64.getDecoder().decode(encoded);
        try (GZIPInputStream input = new GZIPInputStream(new ByteArrayInputStream(compressed))) {
            return new String(input.readAllBytes(), StandardCharsets.UTF_8).split(FIELD, -1);
        } catch (IOException e) {
            throw new IllegalStateException("Cannot read embedded locale data for " + locale, e);
        }
    }

    public static Locale[] locales() {
        String[] tags = DateTimeLocaleData.locales();
        Locale[] locales = new Locale[tags.length];
        for (int i = 0; i < tags.length; i++) locales[i] = Locale.forLanguageTag(tags[i]);
        return locales;
    }

    public static String[][] zoneStrings() {
        String[] zones = DateTimeLocaleData.zoneNames();
        String[][] names = new String[zones.length][];
        for (int i = 0; i < zones.length; i++) names[i] = zones[i].split(ITEM, -1);
        return names;
    }

    public static int firstDayOfWeek(Locale locale) {
        return Integer.parseInt(row(locale)[0]);
    }

    public static int minimalDaysInFirstWeek(Locale locale) {
        return Integer.parseInt(row(locale)[1]);
    }

    public static String pattern(int date, int time, Locale locale) {
        return row(locale)[21 + (date + 1) * 5 + time + 1];
    }

    private static int styleIndex(int style) {
        for (int i = 0; i < STYLES.length; i++) {
            if (STYLES[i] == style) return i;
        }
        return 0;
    }

    private static String[] symbols(int field, int style, Locale locale) {
        int column = switch (field) {
            case Calendar.ERA -> 2;
            case Calendar.AM_PM -> 3;
            case Calendar.MONTH -> 4 + styleIndex(style) * 3;
            case Calendar.DAY_OF_WEEK -> 5 + styleIndex(style) * 3;
            default -> throw new IllegalArgumentException("Unsupported calendar field " + field);
        };
        return row(locale)[column].split(ITEM, -1);
    }

    public static String[] months(int style, Locale locale) {
        String[] months = symbols(Calendar.MONTH, style, locale);
        String[] result = new String[13];
        System.arraycopy(months, 0, result, 0, months.length);
        result[12] = "";
        return result;
    }

    public static String[] weekdays(int style, Locale locale) {
        String[] days = symbols(Calendar.DAY_OF_WEEK, style, locale);
        String[] result = new String[8];
        result[0] = "";
        result[1] = days[6];
        System.arraycopy(days, 0, result, 2, 6);
        return result;
    }

    public static String[] quarters(int style, Locale locale) {
        return row(locale)[6 + styleIndex(style) * 3].split(ITEM, -1);
    }

    public static String retrieveJavaTimeFieldValueName(String calendar, int field, int value,
            int style, Locale locale) {
        if (field == Calendar.ERA && !"gregory".equals(calendar) && !"iso8601".equals(calendar)) {
            return null;
        }
        if (field == Calendar.DAY_OF_WEEK) value = value == Calendar.SUNDAY ? 6 : value - 2;
        String[] names = symbols(field, style, locale);
        return value >= 0 && value < names.length ? names[value] : null;
    }

    public static Map<String, Integer> retrieveJavaTimeFieldValueNames(String calendar, int field,
            int style, Locale locale) {
        Map<String, Integer> names = new LinkedHashMap<>();
        for (int selected : style == Calendar.ALL_STYLES ? STYLES : new int[] {style}) {
            int first = field == Calendar.DAY_OF_WEEK ? 1 : 0;
            int count = symbols(field, selected, locale).length;
            for (int value = first; value < first + count; value++) {
                String name = retrieveJavaTimeFieldValueName(calendar, field, value, selected, locale);
                if (name != null && !name.isEmpty()) names.putIfAbsent(name, value);
            }
        }
        return names.isEmpty() ? null : names;
    }
}
