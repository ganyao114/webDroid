import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.charset.StandardCharsets;
import java.text.DecimalFormat;
import java.text.DecimalFormatSymbols;
import java.text.NumberFormat;
import java.util.Currency;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;

/** Makes the JDK's CLDR number resources available without a locale service in the guest. */
class GenerateNumberFormatData {
    public static void main(String[] args) throws Exception {
        Path output = Path.of(args[0]);
        Files.createDirectories(output.resolve("java/text"));
        Files.createDirectories(output.resolve("java/util"));
        Map<String, String[]> numbers = new TreeMap<>();
        Map<String, String> currencySymbols = new TreeMap<>();
        for (Locale locale : NumberFormat.getAvailableLocales()) {
            DecimalFormatSymbols symbols = DecimalFormatSymbols.getInstance(locale);
            String tag = locale.toLanguageTag();
            numbers.put(tag, new String[] {
                    ((DecimalFormat) NumberFormat.getNumberInstance(locale)).toPattern(),
                    ((DecimalFormat) NumberFormat.getCurrencyInstance(locale)).toPattern(),
                    ((DecimalFormat) NumberFormat.getPercentInstance(locale)).toPattern(),
                    "" + symbols.getDecimalSeparator() + symbols.getGroupingSeparator()
                            + symbols.getMonetaryDecimalSeparator() + symbols.getMonetaryGroupingSeparator()
                            + symbols.getZeroDigit() + symbols.getMinusSign()
                            + symbols.getPercent() + symbols.getPerMill(),
                    symbols.getExponentSeparator(), symbols.getInfinity(), symbols.getNaN()
            });
            Currency currency = symbols.getCurrency();
            if (currency != null) {
                currencySymbols.put(tag, currency.getCurrencyCode() + symbols.getCurrencySymbol());
            }
        }
        try (PrintWriter out = new PrintWriter(output.resolve("java/text/NumberFormatLocaleData.java").toFile(),
                StandardCharsets.UTF_8)) {
            out.println("package java.text;");
            out.println("final class NumberFormatLocaleData {");
            rows(out, "FORMATS", numbers);
            out.println("}");
        }

        Map<String, String> countries = new TreeMap<>();
        for (String country : Locale.getISOCountries()) {
            try {
                Currency currency = Currency.getInstance(new Locale("", country));
                countries.put(country, currency == null ? "" : currency.getCurrencyCode());
            } catch (IllegalArgumentException ignored) {
                // ISO codes without a corresponding currency entry are excluded.
            }
        }
        Map<String, String[]> currencies = new TreeMap<>();
        for (Currency currency : Currency.getAvailableCurrencies()) {
            currencies.put(currency.getCurrencyCode(), new String[] {
                    Integer.toString(currency.getDefaultFractionDigits()),
                    Integer.toString(currency.getNumericCode()),
                    currency.getSymbol(Locale.US), currency.getDisplayName(Locale.ENGLISH)
            });
        }
        try (PrintWriter out = new PrintWriter(output.resolve("java/util/CurrencyLocaleData.java").toFile(),
                StandardCharsets.UTF_8)) {
            out.println("package java.util;");
            out.println("final class CurrencyLocaleData {");
            pairs(out, "COUNTRIES", countries);
            pairs(out, "SYMBOLS", currencySymbols);
            rows(out, "CURRENCIES", currencies);
            out.println("}");
        }
    }

    private static String literal(String value) {
        return "\"" + value.replace("\\", "\\\\").replace("\"", "\\\"") + "\"";
    }

    private static void pairs(PrintWriter out, String field, Map<String, String> map) {
        out.println("    static final String[] " + field + " = {");
        for (var entry : map.entrySet()) {
            out.println("        " + literal(entry.getKey()) + ", " + literal(entry.getValue()) + ",");
        }
        out.println("    };");
    }

    private static void rows(PrintWriter out, String field, Map<String, String[]> map) {
        // Intern identical records so regional variants only repeat the locale name.
        Map<String, Integer> values = new TreeMap<>();
        Map<String, Integer> keys = new TreeMap<>();
        for (var entry : map.entrySet()) {
            String row = String.join(", ", java.util.Arrays.stream(entry.getValue())
                    .map(GenerateNumberFormatData::literal).toArray(String[]::new));
            keys.put(entry.getKey(), values.computeIfAbsent(row, unused -> values.size()));
        }
        String[] rows = new String[values.size()];
        values.forEach((row, index) -> rows[index] = row);
        out.println("    static final String[][] " + field + " = {");
        for (String row : rows) out.println("        {" + row + "},");
        out.println("    };");
        out.println("    static final String[] " + field + "_KEYS = {");
        for (String key : keys.keySet()) out.println("        " + literal(key) + ",");
        out.println("    };");
        out.println("    static final short[] " + field + "_INDEX = {");
        for (int index : keys.values()) out.println("        " + index + ",");
        out.println("    };");
    }
}
