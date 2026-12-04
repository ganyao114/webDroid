package android.icu.text;

public class DecimalFormat extends NumberFormat {
    DecimalFormat(java.text.DecimalFormat format) { super(format); }
    public DecimalFormat() { this(new java.text.DecimalFormat()); }
    public DecimalFormat(String pattern) { this(new java.text.DecimalFormat(pattern)); }
    public DecimalFormat(String pattern, DecimalFormatSymbols symbols) {
        this(new java.text.DecimalFormat(pattern, symbols.symbols));
    }

    private java.text.DecimalFormat delegate() { return (java.text.DecimalFormat) format; }

    public String toPattern() { return delegate().toPattern(); }
    public String toLocalizedPattern() { return delegate().toLocalizedPattern(); }
    public void applyPattern(String pattern) { delegate().applyPattern(pattern); }
    public void applyLocalizedPattern(String pattern) { delegate().applyLocalizedPattern(pattern); }
    public DecimalFormatSymbols getDecimalFormatSymbols() {
        return new DecimalFormatSymbols(delegate().getDecimalFormatSymbols());
    }
    public void setDecimalFormatSymbols(DecimalFormatSymbols symbols) { delegate().setDecimalFormatSymbols(symbols.symbols); }
    public String getPositivePrefix() { return delegate().getPositivePrefix(); }
    public void setPositivePrefix(String value) { delegate().setPositivePrefix(value); }
    public String getNegativePrefix() { return delegate().getNegativePrefix(); }
    public void setNegativePrefix(String value) { delegate().setNegativePrefix(value); }
    public String getPositiveSuffix() { return delegate().getPositiveSuffix(); }
    public void setPositiveSuffix(String value) { delegate().setPositiveSuffix(value); }
    public String getNegativeSuffix() { return delegate().getNegativeSuffix(); }
    public void setNegativeSuffix(String value) { delegate().setNegativeSuffix(value); }
    public int getMultiplier() { return delegate().getMultiplier(); }
    public void setMultiplier(int value) { delegate().setMultiplier(value); }
    public int getGroupingSize() { return delegate().getGroupingSize(); }
    public void setGroupingSize(int value) { delegate().setGroupingSize(value); }
    public boolean isDecimalSeparatorAlwaysShown() { return delegate().isDecimalSeparatorAlwaysShown(); }
    public void setDecimalSeparatorAlwaysShown(boolean value) { delegate().setDecimalSeparatorAlwaysShown(value); }
    public boolean isParseBigDecimal() { return delegate().isParseBigDecimal(); }
    public void setParseBigDecimal(boolean value) { delegate().setParseBigDecimal(value); }
}
