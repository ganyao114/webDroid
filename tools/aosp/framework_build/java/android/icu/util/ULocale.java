package android.icu.util;

import java.io.Serializable;
import java.util.IllformedLocaleException;
import java.util.Locale;
import java.util.Objects;

/** Locale identifiers backed by the embedded Java locale and resource tables. */
public final class ULocale implements Serializable, Comparable<ULocale> {
    public static final ULocale ROOT = new ULocale("", "");
    public static final ULocale ENGLISH = new ULocale("en", "");
    public static final ULocale FRENCH = new ULocale("fr", "");
    public static final ULocale GERMAN = new ULocale("de", "");
    public static final ULocale ITALIAN = new ULocale("it", "");
    public static final ULocale JAPANESE = new ULocale("ja", "");
    public static final ULocale KOREAN = new ULocale("ko", "");
    public static final ULocale CHINESE = new ULocale("zh", "");
    public static final ULocale SIMPLIFIED_CHINESE = new ULocale("zh", "CN");
    public static final ULocale TRADITIONAL_CHINESE = new ULocale("zh", "TW");
    public static final ULocale FRANCE = new ULocale("fr", "FR");
    public static final ULocale GERMANY = new ULocale("de", "DE");
    public static final ULocale ITALY = new ULocale("it", "IT");
    public static final ULocale JAPAN = new ULocale("ja", "JP");
    public static final ULocale KOREA = new ULocale("ko", "KR");
    public static final ULocale CHINA = SIMPLIFIED_CHINESE;
    public static final ULocale PRC = CHINA;
    public static final ULocale TAIWAN = TRADITIONAL_CHINESE;
    public static final ULocale UK = new ULocale("en", "GB");
    public static final ULocale US = new ULocale("en", "US");
    public static final ULocale CANADA = new ULocale("en", "CA");
    public static final ULocale CANADA_FRENCH = new ULocale("fr", "CA");

    private final Locale locale;
    private final String script;

    private ULocale(Locale locale) {
        this(locale, locale.getScript());
    }

    private ULocale(Locale locale, String script) {
        this.locale = locale;
        this.script = script;
    }

    public ULocale(String id) {
        this(localeFromId(id));
    }

    public ULocale(String language, String country) {
        this(new Locale(language, country));
    }

    public ULocale(String language, String country, String variant) {
        this(new Locale(language, country, variant));
    }

    private static Locale localeFromId(String id) {
        int at = id.indexOf('@');
        String name = at < 0 ? id : id.substring(0, at);
        Locale base = Locale.forLanguageTag(name.replace('_', '-'));
        if (at < 0) return base;
        Locale.Builder builder = new Locale.Builder().setLocale(base);
        for (String keyword : id.substring(at + 1).split(";")) {
            int equals = keyword.indexOf('=');
            if (equals <= 0 || equals + 1 == keyword.length()) continue;
            String key = keyword.substring(0, equals);
            String value = keyword.substring(equals + 1).replace('_', '-');
            switch (key) {
                case "calendar":
                    key = "ca";
                    if (value.equals("gregorian")) value = "gregory";
                    break;
                case "collation": key = "co"; break;
                case "currency": key = "cu"; break;
                case "numbers": key = "nu"; break;
            }
            if (key.length() == 2) {
                try {
                    builder.setUnicodeLocaleKeyword(key, value);
                } catch (IllformedLocaleException ignored) {
                    // ICU keywords without a BCP 47 representation cannot affect Java formatting.
                }
            }
        }
        return builder.build();
    }

    public static ULocale forLocale(Locale locale) { return locale == null ? null : new ULocale(locale); }
    public static ULocale forLanguageTag(String tag) { return forLocale(Locale.forLanguageTag(tag)); }
    public static ULocale createCanonical(String id) { return new ULocale(id); }
    public static ULocale createCanonical(ULocale locale) { return Objects.requireNonNull(locale); }
    public static ULocale getDefault() { return forLocale(Locale.getDefault()); }
    public static synchronized void setDefault(ULocale locale) { Locale.setDefault(locale.toLocale()); }
    public static ULocale[] getAvailableLocales() {
        Locale[] locales = java.text.DateFormatSymbols.getAvailableLocales();
        ULocale[] result = new ULocale[locales.length];
        for (int i = 0; i < locales.length; i++) result[i] = forLocale(locales[i]);
        return result;
    }

    public static ULocale addLikelySubtags(ULocale locale) {
        if (!locale.getScript().isEmpty()) return locale;
        return new ULocale(locale.locale, likelyScript(locale.locale.toLanguageTag()));
    }

    public String getLanguage() { return locale.getLanguage(); }
    public String getScript() { return script; }
    public String getCountry() { return locale.getCountry(); }
    public String getVariant() { return locale.getVariant(); }
    public String getBaseName() {
        String name = getLanguage();
        if (!getScript().isEmpty()) name += "_" + getScript();
        if (!getCountry().isEmpty() || !getVariant().isEmpty()) name += "_" + getCountry();
        if (!getVariant().isEmpty()) name += "_" + getVariant();
        return name;
    }
    public String getName() { return getBaseName(); }
    public Locale toLocale() {
        if (script.equals(locale.getScript())) return locale;
        try {
            return new Locale.Builder().setLocale(locale).setScript(script).build();
        } catch (IllformedLocaleException ignored) {
            // The resource loader accepts legacy Locale identifiers as well as BCP 47 tags.
            return locale;
        }
    }
    public String toLanguageTag() { return toLocale().toLanguageTag(); }
    @Override public String toString() { return getName(); }
    @Override public int hashCode() { return 31 * locale.hashCode() + script.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof ULocale && locale.equals(((ULocale) other).locale)
                && script.equals(((ULocale) other).script);
    }
    @Override public int compareTo(ULocale other) { return toLanguageTag().compareTo(other.toLanguageTag()); }

    private static native String likelyScript(String languageTag);
}
