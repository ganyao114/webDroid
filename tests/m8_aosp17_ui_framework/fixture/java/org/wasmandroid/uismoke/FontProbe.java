package org.wasmandroid.uismoke;

import android.content.Context;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.fonts.Font;
import android.graphics.fonts.FontFamily;
import android.graphics.fonts.FontStyle;
import android.graphics.fonts.FontVariationAxis;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public final class FontProbe {
    private static void check(boolean condition, String detail) {
        if (!condition) throw new IllegalStateException(detail);
    }

    public static void verify(Context context) throws IOException {
        Font regular = new Font.Builder(context.getResources(), R.font.roboto_regular).build();
        ByteBuffer buffer = regular.getBuffer().duplicate().order(ByteOrder.BIG_ENDIAN);
        check(buffer.isDirect() && buffer.isReadOnly() && buffer.getInt(0) == 0x00010000,
                "Font.Builder retains the real OpenType resource");
        check(regular.getStyle().equals(new FontStyle(400, FontStyle.FONT_SLANT_UPRIGHT)),
                "Font.Builder reads weight and slant from the font tables");
        Paint paint = new Paint();
        paint.setTextSize(24);
        Paint.FontMetrics metrics = new Paint.FontMetrics();
        regular.getMetrics(paint, metrics);
        check(metrics.ascent < 0 && metrics.descent > 0
                        && regular.getGlyphBounds(0, paint, new RectF()) > 0,
                "Font exposes scaled metrics and advances from the source face");

        FontVariationAxis[] axes = { new FontVariationAxis("wght", 650) };
        Font alternate = new Font.Builder(regular).setWeight(650)
                .setSlant(FontStyle.FONT_SLANT_ITALIC).setFontVariationSettings(axes).build();
        axes[0] = null;
        check(alternate.getAxes()[0].getStyleValue() == 650
                        && alternate.getSourceIdentifier() == regular.getSourceIdentifier(),
                "A cloned font shares its source identifier and owns its variation settings");

        FontFamily.Builder builder = new FontFamily.Builder(regular).addFont(alternate);
        try {
            builder.addFont(regular);
            throw new IllegalStateException("FontFamily accepted a duplicate style");
        } catch (IllegalArgumentException expected) {}
        FontFamily family = builder.build();
        check(family.getSize() == 2 && family.getFont(1).equals(alternate),
                "FontFamily retains the fonts and order added by its builder");
        Typeface custom = new Typeface.CustomFallbackBuilder(family)
                .setSystemFallback("sans-serif").setStyle(alternate.getStyle()).build();
        check(custom.getWeight() == 650 && custom.isItalic(),
                "CustomFallbackBuilder passes the requested weight and slant to the renderer");
        try {
            new Font.Builder(ByteBuffer.allocateDirect(4)).build();
            throw new IllegalStateException("Font.Builder accepted a truncated font");
        } catch (IOException expected) {}
    }
}
