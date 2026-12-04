package android.icu.text;

import android.icu.util.ULocale;
import java.io.Serializable;
import java.util.Locale;

public class DecimalFormatSymbols implements Serializable, Cloneable {
    final java.text.DecimalFormatSymbols symbols;

    DecimalFormatSymbols(java.text.DecimalFormatSymbols symbols) { this.symbols = symbols; }
    public DecimalFormatSymbols() { this(java.text.DecimalFormatSymbols.getInstance()); }
    public DecimalFormatSymbols(Locale locale) { this(java.text.DecimalFormatSymbols.getInstance(locale)); }
    public DecimalFormatSymbols(ULocale locale) { this(locale.toLocale()); }
    public static DecimalFormatSymbols getInstance() { return new DecimalFormatSymbols(); }
    public static DecimalFormatSymbols getInstance(Locale locale) { return new DecimalFormatSymbols(locale); }
    public static DecimalFormatSymbols getInstance(ULocale locale) { return new DecimalFormatSymbols(locale); }

    public char getZeroDigit() { return symbols.getZeroDigit(); }
    public void setZeroDigit(char value) { symbols.setZeroDigit(value); }
    public String[] getDigitStrings() {
        String[] digits = new String[10];
        for (int i = 0; i < digits.length; i++) digits[i] = String.valueOf((char) (getZeroDigit() + i));
        return digits;
    }
    public char getDecimalSeparator() { return symbols.getDecimalSeparator(); }
    public String getDecimalSeparatorString() { return String.valueOf(getDecimalSeparator()); }
    public void setDecimalSeparator(char value) { symbols.setDecimalSeparator(value); }
    public char getGroupingSeparator() { return symbols.getGroupingSeparator(); }
    public void setGroupingSeparator(char value) { symbols.setGroupingSeparator(value); }
    public char getMinusSign() { return symbols.getMinusSign(); }
    public String getMinusSignString() { return String.valueOf(getMinusSign()); }
    public String getPlusSignString() { return "+"; }
    public void setMinusSign(char value) { symbols.setMinusSign(value); }
    public char getPercent() { return symbols.getPercent(); }
    public void setPercent(char value) { symbols.setPercent(value); }
    public char getPerMill() { return symbols.getPerMill(); }
    public void setPerMill(char value) { symbols.setPerMill(value); }
    public char getDigit() { return symbols.getDigit(); }
    public void setDigit(char value) { symbols.setDigit(value); }
    public char getPatternSeparator() { return symbols.getPatternSeparator(); }
    public void setPatternSeparator(char value) { symbols.setPatternSeparator(value); }
    public char getMonetaryDecimalSeparator() { return symbols.getMonetaryDecimalSeparator(); }
    public void setMonetaryDecimalSeparator(char value) { symbols.setMonetaryDecimalSeparator(value); }
    public String getCurrencySymbol() { return symbols.getCurrencySymbol(); }
    public void setCurrencySymbol(String value) { symbols.setCurrencySymbol(value); }
    public String getInternationalCurrencySymbol() { return symbols.getInternationalCurrencySymbol(); }
    public void setInternationalCurrencySymbol(String value) { symbols.setInternationalCurrencySymbol(value); }
    public String getNaN() { return symbols.getNaN(); }
    public void setNaN(String value) { symbols.setNaN(value); }
    public String getInfinity() { return symbols.getInfinity(); }
    public void setInfinity(String value) { symbols.setInfinity(value); }
    public String getExponentSeparator() { return symbols.getExponentSeparator(); }
    public void setExponentSeparator(String value) { symbols.setExponentSeparator(value); }
    @Override public Object clone() { return new DecimalFormatSymbols((java.text.DecimalFormatSymbols) symbols.clone()); }
    @Override public int hashCode() { return symbols.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof DecimalFormatSymbols && symbols.equals(((DecimalFormatSymbols) other).symbols);
    }
}
