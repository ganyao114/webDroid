package org.wasmandroid.test;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.Paint;
import android.graphics.PaintFlagsDrawFilter;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffColorFilter;
import android.graphics.PorterDuffXfermode;
import android.graphics.Rect;

import java.util.Arrays;

public final class CanvasProbe {
    private static void check(boolean condition, String message) {
        if (!condition) throw new IllegalStateException(message);
    }

    private static Bitmap bitmap(int width, int height) {
        return Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
    }

    private static int[] pixels(Bitmap bitmap) {
        int width = bitmap.getWidth();
        int height = bitmap.getHeight();
        int[] pixels = new int[width * height];
        bitmap.getPixels(pixels, 0, width, 0, 0, width, height);
        return pixels;
    }

    private static void checkText(Bitmap bitmap, Rect bounds, int rgb, int maxAlpha, boolean antiAlias) {
        int count = 0;
        int width = bitmap.getWidth();
        boolean hasEdge = false;
        boolean hasInterior = false;
        int[] pixels = pixels(bitmap);
        for (int i = 0; i < pixels.length; ++i) {
            int alpha = pixels[i] >>> 24;
            if (alpha == 0) continue;
            check(bounds.contains(i % width, i / width), "Glyph coverage escaped text bounds");
            check((pixels[i] & 0xffffff) == rgb && alpha <= maxAlpha, "Glyph paint color or alpha was lost");
            hasInterior |= alpha == maxAlpha;
            hasEdge |= alpha < maxAlpha;
            ++count;
        }
        check(count > 25 && hasInterior, "Text did not fill the bitmap with visible glyphs");
        check(hasEdge == antiAlias, "Glyph edge coverage did not respect anti-aliasing");
    }

    public static void offscreenText() {
        Bitmap target = bitmap(128, 52);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(0xc044a0e0);
        paint.setTextSize(27f);
        int generation = target.getGenerationId();
        canvas.drawText("Hi 123", 9.25f, 35.5f, paint);
        check(target.getGenerationId() != generation, "Drawing text did not update the bitmap generation");
        checkText(target, new Rect(8, 10, 108, 38), 0x44a0e0, 0xc0, true);

        target.eraseColor(0);
        paint.setTextSize(28f);
        canvas.drawText("O", 10, 36, paint);
        check(target.getPixel(20, 26) == 0 && target.getPixel(12, 26) != 0,
                "The O outline did not preserve its counter");

        target.eraseColor(0);
        paint.setTextAlign(Paint.Align.RIGHT);
        paint.setTextSize(18);
        paint.setColorFilter(new PorterDuffColorFilter(0xff2659c0, PorterDuff.Mode.SRC_IN));
        String text = "zzHi 123zz";
        canvas.save();
        canvas.translate(72, 6);
        canvas.scale(1.25f, 1.5f);
        canvas.clipRect(-32f, 4f, 0f, 28f);
        canvas.drawTextRun(text, 2, 8, 0, 10, 0, 24, false, paint);
        checkText(target, new Rect(32, 12, 72, 44), 0x2659c0, 0xc0, true);
        int[] stringRun = pixels(target);
        target.eraseColor(0);
        canvas.drawTextRun(text.toCharArray(), 2, 6, 0, 10, 0, 24, false, paint);
        check(Arrays.equals(stringRun, pixels(target)), "String and char[] text runs produced different glyphs");
        canvas.restore();

        target.eraseColor(0xff123456);
        paint.setTextAlign(Paint.Align.CENTER);
        paint.setColor(0xff765432);
        paint.setTextSize(27);
        ColorMatrix alpha = new ColorMatrix();
        alpha.setScale(1, 1, 1, 0.5f);
        paint.setColorFilter(new ColorMatrixColorFilter(alpha));
        paint.setXfermode(new PorterDuffXfermode(PorterDuff.Mode.DST_OUT));
        canvas.drawText("Hi", 64, 36, paint);
        int changed = 0;
        boolean fullCoverage = false;
        int[] cutout = pixels(target);
        for (int i = 0; i < cutout.length; ++i) {
            if (cutout[i] == 0xff123456) continue;
            check((cutout[i] & 0xffffff) == 0x123456 && (cutout[i] >>> 24) >= 127,
                    "Text DST_OUT lost destination RGB or filtered alpha");
            check(i % 128 >= 46 && i % 128 < 82, "Center alignment misplaced the text cutout");
            fullCoverage |= (cutout[i] >>> 24) == 127;
            ++changed;
        }
        check(changed > 25 && fullCoverage, "Text coverage did not apply the PorterDuff transfer mode");
    }

    private static float[] swapAndOffset() {
        return new float[] {
            0, 0, 1, 0, 70,
            0, 1, 0, 0, -120,
            1, 0, 0, 0.5f, -4,
            1, 0, 0, 0.5f, 20
        };
    }

    public static void colorMatrix() {
        Bitmap target = bitmap(6, 3);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint();
        float[] grayscale = {
            0.25f, 0.5f, 0.25f, 0, 0,
            0.25f, 0.5f, 0.25f, 0, 0,
            0.25f, 0.5f, 0.25f, 0, 0,
            0, 0, 0, 1, 0
        };
        ColorMatrixColorFilter filter = new ColorMatrixColorFilter(grayscale);
        grayscale[0] = 0;
        paint.setColorFilter(filter);
        paint.setColor(0xff3264c8);
        canvas.drawRect(0, 0, 2, 2, paint);
        check(target.getPixel(1, 1) == 0xff717171, "Grayscale weights did not transform a solid paint");

        Paint copy = new Paint(paint);
        Bitmap source = bitmap(1, 1);
        source.setPixel(0, 0, 0x803264c8);
        filter.setColorMatrixArray(swapAndOffset());
        canvas.drawBitmap(source, 2, 0, copy);
        check(target.getPixel(2, 0) == 0x86ff006e, "The updated matrix did not mix and clamp all four channels");
        filter.setColorMatrix(null);
        canvas.drawBitmap(source, 3, 0, paint);
        check(target.getPixel(3, 0) == 0x803264c8, "Resetting the color matrix did not restore the source");
        paint.setColorFilter(null);
        filter.setColorMatrixArray(swapAndOffset());
        canvas.drawBitmap(source, 4, 0, paint);
        check(target.getPixel(4, 0) == 0x803264c8, "Removing the filter changed the source bitmap");
        check(source.getPixel(0, 0) == 0x803264c8, "Filtering mutated the source bitmap");
    }

    public static void drawFilter() {
        Bitmap scale = bitmap(8, 3);
        Canvas canvas = new Canvas(scale);
        Paint paint = new Paint();
        Bitmap source = bitmap(2, 1);
        source.setPixel(0, 0, 0xffff0000);
        source.setPixel(1, 0, 0xff0000ff);
        int filtering = Paint.FILTER_BITMAP_FLAG;
        paint.setFilterBitmap(true);
        int flags = paint.getFlags();
        PaintFlagsDrawFilter nearest = new PaintFlagsDrawFilter(filtering, 0);
        canvas.setDrawFilter(nearest);
        check(canvas.getDrawFilter() == nearest, "Canvas did not retain the draw filter");
        canvas.drawBitmap(source, null, new Rect(0, 0, 8, 1), paint);
        check(scale.getPixel(3, 0) == 0xffff0000 && paint.getFlags() == flags,
                "Clearing bitmap filtering did not use nearest-neighbor sampling");

        paint.setFilterBitmap(false);
        flags = paint.getFlags();
        canvas.setDrawFilter(new PaintFlagsDrawFilter(filtering, filtering));
        canvas.drawBitmap(source, null, new Rect(0, 1, 8, 2), paint);
        check(scale.getPixel(3, 1) == 0xff9f0060 && paint.getFlags() == flags,
                "Set bits did not take precedence over clear bits");
        canvas.setDrawFilter(null);
        canvas.drawBitmap(source, null, new Rect(0, 2, 8, 3), paint);
        check(scale.getPixel(3, 2) == 0xffff0000, "Clearing the draw filter did not restore the paint flags");

        Bitmap text = bitmap(48, 40);
        canvas.setBitmap(text);
        paint.setColor(0xff702080);
        paint.setTextSize(24f);
        paint.setAntiAlias(true);
        int antialias = Paint.ANTI_ALIAS_FLAG;
        canvas.setDrawFilter(new PaintFlagsDrawFilter(antialias, 0));
        canvas.drawText("Hi", 5.25f, 32.5f, paint);
        checkText(text, new Rect(4, 10, 40, 36), 0x702080, 255, false);
        check(paint.isAntiAlias(), "Draw filter modified the source Paint's anti-alias flag");
        text.eraseColor(0);
        paint.setAntiAlias(false);
        canvas.setDrawFilter(new PaintFlagsDrawFilter(0, antialias));
        canvas.drawText("Hi", 5.25f, 32.5f, paint);
        checkText(text, new Rect(4, 10, 40, 36), 0x702080, 255, true);
        check(!paint.isAntiAlias(), "Drawing did not preserve the source Paint's anti-alias flag");
    }

    public static void recordColorMatrix(Canvas canvas) {
        Paint paint = new Paint();
        ColorMatrixColorFilter filter = new ColorMatrixColorFilter(swapAndOffset());
        paint.setColorFilter(filter);
        paint.setColor(0xff3264c8);
        canvas.drawRect(0, 0, 3, 3, paint);
        paint.setTextSize(12);
        canvas.drawText("Hi", 1, 15, paint);
        Bitmap source = bitmap(1, 1);
        source.setPixel(0, 0, 0x803264c8);
        canvas.drawBitmap(source, 6, 1, paint);
        filter.setColorMatrix(null);
        canvas.drawRect(9, 0, 12, 3, paint);
    }
}
