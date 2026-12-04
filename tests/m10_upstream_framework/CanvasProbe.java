package org.wasmandroid.test;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.BitmapRegionDecoder;
import android.graphics.Camera;
import android.graphics.Canvas;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.ColorSpace;
import android.graphics.ComposePathEffect;
import android.graphics.CornerPathEffect;
import android.graphics.DashPathEffect;
import android.graphics.DiscretePathEffect;
import android.graphics.EmbossMaskFilter;
import android.graphics.ImageFormat;
import android.graphics.LightingColorFilter;
import android.graphics.Matrix;
import android.graphics.Movie;
import android.graphics.Paint;
import android.graphics.PaintFlagsDrawFilter;
import android.graphics.Path;
import android.graphics.PathDashPathEffect;
import android.graphics.PathIterator;
import android.graphics.PorterDuff;
import android.graphics.PorterDuffColorFilter;
import android.graphics.PorterDuffXfermode;
import android.graphics.Rect;
import android.graphics.SumPathEffect;
import android.graphics.TableMaskFilter;
import android.graphics.YuvImage;
import android.renderscript.Allocation;
import android.renderscript.Element;
import android.renderscript.RenderScript;
import android.renderscript.RSIllegalArgumentException;
import android.renderscript.Script;
import android.renderscript.ScriptIntrinsicBlur;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.FileDescriptor;
import java.io.IOException;
import java.util.Arrays;
import java.util.Base64;
import java.util.ConcurrentModificationException;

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

    private static int regionColor(int x, int y) {
        return 0xff000040 | x * 32 << 16 | y * 40 << 8;
    }

    public static void bitmapRegions() throws IOException {
        Bitmap source = bitmap(6, 5);
        for (int y = 0; y < 5; ++y) {
            for (int x = 0; x < 6; ++x) source.setPixel(x, y, regionColor(x, y));
        }
        ByteArrayOutputStream png = new ByteArrayOutputStream();
        check(source.compress(Bitmap.CompressFormat.PNG, 100, png), "Encode the region fixture");
        byte[] encoded = png.toByteArray();
        byte[] framed = new byte[encoded.length + 9];
        System.arraycopy(encoded, 0, framed, 4, encoded.length);
        BitmapRegionDecoder decoder = BitmapRegionDecoder.newInstance(framed, 4, encoded.length);
        try {
            check(decoder.getWidth() == 6 && decoder.getHeight() == 5, "Region decoder image dimensions");
            BitmapFactory.Options options = new BitmapFactory.Options();
            Rect rect = new Rect(1, 1, 5, 5);
            Bitmap cropped = decoder.decodeRegion(rect, options);
            check(cropped.getWidth() == 4 && cropped.getHeight() == 4
                    && options.outWidth == 4 && options.outHeight == 4
                    && "image/png".equals(options.outMimeType), "Cropped PNG metadata");
            for (int y = 0; y < 4; ++y) {
                for (int x = 0; x < 4; ++x) {
                    check(cropped.getPixel(x, y) == regionColor(x + 1, y + 1), "Crop selects source pixels");
                }
            }
            options.inSampleSize = 2;
            Bitmap sampled = decoder.decodeRegion(rect, options);
            check(sampled.getWidth() == 2 && sampled.getHeight() == 2
                    && options.outWidth == 2 && options.outHeight == 2
                    && sampled.getPixel(0, 0) == regionColor(2, 2)
                    && sampled.getPixel(1, 1) == regionColor(4, 4), "Region samples inside the crop");
            options.inJustDecodeBounds = true;
            check(decoder.decodeRegion(rect, options) == null && options.outWidth == 4
                    && options.outHeight == 4 && "image/png".equals(options.outMimeType), "Read region bounds only");
            Bitmap padded = decoder.decodeRegion(new Rect(-1, -1, 2, 2), null);
            check(padded.getWidth() == 3 && padded.getHeight() == 3 && padded.getPixel(0, 0) == 0
                    && padded.getPixel(1, 1) == regionColor(0, 0), "A partially overlapping region is padded");
            try {
                decoder.decodeRegion(new Rect(6, 0, 8, 2), null);
                throw new AssertionError("A region outside the image must throw");
            } catch (IllegalArgumentException expected) {
                // The right and bottom edges are exclusive.
            }
        } finally {
            decoder.recycle();
        }
        check(decoder.isRecycled(), "Region decoder releases its peer");
        try {
            decoder.getWidth();
            throw new AssertionError("A recycled decoder must throw");
        } catch (IllegalStateException expected) {
            // The Java wrapper guards the released peer.
        }
        BitmapRegionDecoder streamed = BitmapRegionDecoder.newInstance(new ByteArrayInputStream(encoded));
        try {
            check(streamed.decodeRegion(new Rect(5, 4, 6, 5), null).getPixel(0, 0) == regionColor(5, 4),
                    "Stream constructor keeps the last image pixel");
        } finally {
            streamed.recycle();
        }
        try {
            BitmapRegionDecoder.newInstance(new byte[8], 0, 8);
            throw new AssertionError("Malformed image must throw IOException");
        } catch (IOException expected) {
            // A decoder is only created for a supported image.
        }
        try {
            BitmapRegionDecoder.newInstance(new FileDescriptor(), false);
            throw new AssertionError("Invalid descriptor must throw IOException");
        } catch (IOException expected) {
            // The native code rejects closed and invalid descriptors.
        }

        int jpeg = encodedRegionPixel("image/jpeg", 8, 8,
                "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYIDAoMDAs"
                + "KCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkFBQkUDQsNFBQUFB"
                + "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBT/wAARCAAIAAgDA"
                + "SIAAhEBAxEB/8QAFQABAQAAAAAAAAAAAAAAAAAAAAf/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/8QA"
                + "FQEBAQAAAAAAAAAAAAAAAAAABgj/xAAUEQEAAAAAAAAAAAAAAAAAAAAA/9oADAMBAAIRAxEAPwC"
                + "dAAi+3//Z");
        check(jpeg >>> 24 == 255 && Math.abs(((jpeg >>> 16) & 255) - 234) <= 2
                && Math.abs(((jpeg >>> 8) & 255) - 42) <= 2 && Math.abs((jpeg & 255) - 63) <= 2,
                "The region decoder crops JPEG pixels");
        int webp = encodedRegionPixel("image/webp", 3, 2,
                "UklGRkoAAABXRUJQVlA4TD4AAAAvAkAAAC9ApG2DNzwh92/mtogESBqJB/6f5gOTiSDbZiDLvU9"
                + "zozPMf2SCPJaz9Q0Uso0Ah+71OIWL6H8sLw==");
        check(webp == 0xff004080, "The region decoder crops lossless WebP pixels");
    }

    private static int encodedRegionPixel(String mime, int width, int height, String base64) throws IOException {
        byte[] data = Base64.getDecoder().decode(base64);
        BitmapRegionDecoder decoder = BitmapRegionDecoder.newInstance(data, 0, data.length);
        try {
            BitmapFactory.Options options = new BitmapFactory.Options();
            Bitmap region = decoder.decodeRegion(new Rect(width - 1, height - 1, width, height), options);
            check(decoder.getWidth() == width && decoder.getHeight() == height
                    && mime.equals(options.outMimeType) && options.outWidth == 1 && options.outHeight == 1,
                    "The region decoder reports " + mime + " metadata");
            return region.getPixel(0, 0);
        } finally {
            decoder.recycle();
        }
    }

    private static void near(float actual, float expected, String message) {
        check(Math.abs(actual - expected) < 0.0002f, message);
    }

    public static void cameraProjection() {
        Camera camera = new Camera();
        Matrix matrix = new Matrix();
        camera.getMatrix(matrix);
        check(matrix.isIdentity() && camera.getLocationX() == 0 && camera.getLocationY() == 0
                && camera.getLocationZ() == -8 && camera.dotWithNormal(0, 0, 1) == -1,
                "Default Camera looks along the Z axis from eight inches away");
        camera.save();
        camera.translate(12, -14, 72);
        camera.rotateY(60);
        camera.getMatrix(matrix);
        float[] values = new float[9];
        matrix.getValues(values);
        near(values[Matrix.MSCALE_X], 0.5f * 576f / 648f, "Camera projects the rotated X axis");
        near(values[Matrix.MPERSP_0], 0.8660254f / 648f, "Camera has the expected perspective sign");
        near(values[Matrix.MTRANS_X], 12f * 576f / 648f, "Camera projects X translation");
        near(values[Matrix.MTRANS_Y], 14f * 576f / 648f, "Camera projects Y translation into screen space");
        near(camera.dotWithNormal(1, 0, 0), 0.8660254f, "Rotating Y also rotates the surface normal");

        Bitmap direct = bitmap(40, 40);
        Bitmap viaMatrix = bitmap(40, 40);
        Canvas canvas = new Canvas(direct);
        Canvas comparison = new Canvas(viaMatrix);
        Paint paint = new Paint();
        paint.setColor(0xff3366cc);
        canvas.translate(2, 3);
        comparison.translate(2, 3);
        camera.applyToCanvas(canvas);
        comparison.concat(matrix);
        canvas.drawRect(0, 0, 12, 12, paint);
        comparison.drawRect(0, 0, 12, 12, paint);
        check(Arrays.equals(pixels(direct), pixels(viaMatrix)) && direct.getPixel(15, 20) == 0xff3366cc
                && direct.getPixel(4, 4) == 0 && direct.getPixel(26, 20) == 0,
                "Camera applies the projective matrix to the canvas pixels");

        camera.restore();
        camera.getMatrix(matrix);
        check(matrix.isIdentity(), "Camera.restore restores the saved transform");
        camera.rotate(15, 25, 35);
        Camera individual = new Camera();
        individual.rotateX(15);
        individual.rotateY(25);
        individual.rotateZ(35);
        Matrix individualMatrix = new Matrix();
        camera.getMatrix(matrix);
        individual.getMatrix(individualMatrix);
        check(matrix.equals(individualMatrix), "Camera.rotate composes X, Y and Z in order");
        camera.save();
        camera.setLocation(0.25f, 0.5f, -4);
        camera.restore();
        check(camera.getLocationX() == 0.25f && camera.getLocationY() == 0.5f && camera.getLocationZ() == -4,
                "Camera location is expressed in inches outside the transform stack");
    }

    private static void checkSegment(PathIterator iterator, int verb, float... expected) {
        check(iterator.peek() == verb && iterator.peek() == verb, "PathIterator.peek leaves the cursor unchanged");
        check(iterator.hasNext() && iterator.hasNext(), "PathIterator.hasNext caches one operation");
        PathIterator.Segment segment = iterator.next();
        check(segment.getVerb() == verb, "PathIterator returns the expected verb");
        float[] points = segment.getPoints();
        for (int i = 0; i < expected.length; ++i) {
            check(points[i] == expected[i], "PathIterator preserves exact coordinates");
        }
        if (verb == PathIterator.VERB_CONIC) {
            check(segment.getConicWeight() == expected[6], "PathIterator retains the conic weight");
        }
    }

    public static void pathIterator() {
        Path path = new Path();
        path.moveTo(1, 2);
        path.lineTo(3, 4);
        path.quadTo(5, 6, 7, 8);
        path.conicTo(9, 10, 11, 12, 0.75f);
        path.cubicTo(13, 14, 15, 16, 17, 18);
        path.close();
        path.rLineTo(1, 2);
        PathIterator iterator = path.getPathIterator();
        checkSegment(iterator, PathIterator.VERB_MOVE, 1, 2);
        checkSegment(iterator, PathIterator.VERB_LINE, 1, 2, 3, 4);
        checkSegment(iterator, PathIterator.VERB_QUAD, 3, 4, 5, 6, 7, 8);
        checkSegment(iterator, PathIterator.VERB_CONIC, 7, 8, 9, 10, 11, 12, 0.75f);
        checkSegment(iterator, PathIterator.VERB_CUBIC, 11, 12, 13, 14, 15, 16, 17, 18);
        checkSegment(iterator, PathIterator.VERB_CLOSE);
        float[] values = new float[11];
        check(iterator.next(values, 3) == PathIterator.VERB_MOVE && values[3] == 1 && values[4] == 2,
                "A new contour begins at the previous contour's start");
        check(iterator.next(values, 3) == PathIterator.VERB_LINE && values[3] == 1 && values[4] == 2
                && values[5] == 2 && values[6] == 4, "PathIterator writes at the caller's offset");
        check(iterator.peek() == PathIterator.VERB_DONE && !iterator.hasNext()
                && iterator.next().getVerb() == PathIterator.VERB_DONE, "PathIterator reaches a stable end");
        PathIterator changed = path.getPathIterator();
        path.lineTo(20, 20);
        try {
            changed.next();
            throw new AssertionError("PathIterator must reject a modified path");
        } catch (ConcurrentModificationException expected) {
            // A path mutation invalidates native iteration.
        }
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

    public static void lightingColorFilter() {
        Bitmap target = bitmap(6, 3);
        Canvas canvas = new Canvas(target);
        drawLighting(canvas);
        check(target.getPixel(1, 1) == 0x801c42ff, "Lighting filter lost alpha or failed to clamp blue");
        check(target.getPixel(3, 1) == 0x801c42ff, "Bitmap draw did not apply the lighting filter");
        check(target.getPixel(5, 1) == 0x80016666, "Lighting updates did not reach a copied Paint");
    }

    public static void drawLighting(Canvas canvas) {
        Paint paint = new Paint();
        paint.setColor(0x803264c8);
        LightingColorFilter filter = new LightingColorFilter(0x008080ff, 0xcc031080);
        paint.setColorFilter(filter);
        canvas.drawRect(0, 0, 2, 2, paint);
        Bitmap source = bitmap(1, 1);
        source.setPixel(0, 0, 0x803264c8);
        Paint copy = new Paint(paint);
        copy.setAlpha(255);
        canvas.drawBitmap(source, 3, 1, copy);
        copy.setAlpha(128);
        filter.setColorMultiply(0xff00ff7f);
        filter.setColorAdd(0x80010203);
        canvas.drawRect(4, 0, 6, 2, copy);
        check(source.getPixel(0, 0) == 0x803264c8, "Lighting filter modified the source bitmap");
    }

    public static void pathEffects() {
        Bitmap target = bitmap(28, 26);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint();
        paint.setColor(0x80336699);
        paint.setPathEffect(new CornerPathEffect(8));
        canvas.drawRect(3, 3, 20, 20, paint);
        check(target.getPixel(3, 3) == 0 && target.getPixel(11, 3) == 0x80336699
                && target.getPixel(10, 10) == 0x80336699, "Corner effect did not round a closed fill");

        target.eraseColor(0);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(2);
        Path elbow = new Path();
        elbow.moveTo(2, 10);
        elbow.lineTo(10, 10);
        elbow.lineTo(10, 22);
        paint.setPathEffect(new ComposePathEffect(new CornerPathEffect(5),
                new DashPathEffect(new float[] {12, 100}, 0)));
        canvas.drawPath(elbow, paint);
        int[] composed = pixels(target);
        Path expected = new Path();
        expected.moveTo(2, 10);
        expected.lineTo(6, 10);
        expected.quadTo(10, 10, 10, 12);
        expected.lineTo(10, 14);
        target.eraseColor(0);
        paint.setPathEffect(null);
        canvas.drawPath(expected, paint);
        check(Arrays.equals(composed, pixels(target)), "Composition did not apply the outer effect after the inner one");

        target.eraseColor(0);
        paint.setPathEffect(new SumPathEffect(new DashPathEffect(new float[] {6, 6}, 0),
                new DashPathEffect(new float[] {6, 6}, 3)));
        canvas.drawLine(2, 6, 26, 6, paint);
        check(target.getPixel(3, 6) == 0x80336699 && target.getPixel(6, 6) == 0x80336699
                && target.getPixel(9, 6) == 0 && target.getPixel(12, 6) == 0x80336699,
                "Sum did not combine both dash paths into a single stroke");
    }

    public static void recordEffects(Canvas canvas) {
        drawLighting(canvas);
        Paint paint = new Paint();
        paint.setPathEffect(new CornerPathEffect(3));
        canvas.drawRect(0, 4, 10, 14, paint);
    }

    private static final class JpegOutput extends ByteArrayOutputStream {
        int writes;

        @Override
        public void write(int value) {
            throw new AssertionError("JPEG must use bulk stream writes");
        }

        @Override
        public void write(byte[] bytes, int offset, int length) {
            ++writes;
            super.write(bytes, offset, length);
        }
    }

    private static byte ySample(int x, int y) {
        int noise = (x * 13 ^ y * 11) & 31;
        if ((x < 40 && y < 40) || (x >= 104 && y >= 88)) noise = 16;
        return (byte) (96 + (x >= 72 ? 56 : 0) + (y >= 64 ? 24 : 0) + noise - 16);
    }

    private static void checkRgb(int color, int red, int green, int blue, String operation) {
        check(Math.abs((color >>> 16 & 255) - red) <= 6
                && Math.abs((color >>> 8 & 255) - green) <= 6
                && Math.abs((color & 255) - blue) <= 6, operation);
    }

    private static byte[] animatedGif() {
        // GIF89a, 3 x 2, with red and blue frames lasting 40 ms and 90 ms.
        return Base64.getDecoder().decode("R0lGODlhAwACAIEAAAAAAP8AAAD/AAAA/yH5BAQEAAAALAAAAAADAAIAAAICjF8A"
                + "IfkEBAkAAAAsAAAAAAMAAgAAAgKcXwA7");
    }

    public static void movieFrames() {
        byte[] gif = animatedGif();
        byte[] padded = new byte[gif.length + 5];
        System.arraycopy(gif, 0, padded, 3, gif.length);
        Movie movie = Movie.decodeByteArray(padded, 3, gif.length);
        check(movie != null && movie.width() == 3 && movie.height() == 2 && movie.isOpaque()
                && movie.duration() == 130, "Movie decodes both GIF frames and their delays");

        Bitmap image = bitmap(9, 4);
        Canvas canvas = new Canvas(image);
        movie.setTime(0);
        movie.draw(canvas, 1, 1);
        check(!movie.setTime(39) && movie.setTime(40) && !movie.setTime(129), "Select GIF frames at delay boundaries");
        movie.draw(canvas, 5, 1, new Paint());
        check(image.getPixel(2, 2) == 0xffff0000 && image.getPixel(6, 2) == 0xff0000ff
                && image.getPixel(4, 2) == 0, "Draw both GIF frames at the requested positions");
        check(movie.setTime(0), "Movie can seek back to its first frame");

        // Four subframes exercise transparent pixels, restore-previous, and restore-background.
        byte[] disposal = Base64.getDecoder().decode("R0lGODlhAwABAIEAAAAAAP8AAAD/AAAA/yH5BAUBAAAALAAAAAADAAEAAAIDDEEU"
                + "ACH5BA0BAAAALAAAAAACAAEAAAICFFUAIfkECQEAAAAsAQAAAAIAAQAAAgIcUQAsAgAAAAEAAQAAAgJUAQA7");
        Movie transparent = Movie.decodeStream(new ByteArrayInputStream(disposal));
        check(transparent != null && !transparent.isOpaque() && transparent.duration() == 30,
                "Decode GIF stream transparency and frame controls");
        Bitmap row = bitmap(3, 1);
        Canvas rowCanvas = new Canvas(row);
        int[][] expected = {{0xffff0000, 0, 0}, {0xff00ff00, 0xff00ff00, 0},
                {0xffff0000, 0xff0000ff, 0}, {0xffff0000, 0, 0xff00ff00}};
        for (int i = 0; i < expected.length; i++) {
            row.eraseColor(0);
            transparent.setTime(10 * i);
            transparent.draw(rowCanvas, 0, 0);
            check(Arrays.equals(pixels(row), expected[i]), "Composite GIF subframe " + i);
        }
        check(Movie.decodeByteArray(gif, 0, gif.length - 3) == null, "Reject truncated GIF image data");

        byte[] legacy = Base64.getDecoder().decode("R0lGODdhAwACAIEAAAAAAP8AAAD/AAAA/ywAAAAAAwACAAACAoxfACwAAAAAAwACAAACApxfADs=");
        Movie gif87a = Movie.decodeByteArray(legacy, 0, legacy.length);
        check(gif87a != null && gif87a.duration() == 200 && gif87a.setTime(100),
                "GIF87a images without timing receive a playback interval");

        ByteArrayOutputStream png = new ByteArrayOutputStream();
        check(row.compress(Bitmap.CompressFormat.PNG, 100, png), "Encode a still image for Movie");
        Movie still = Movie.decodeStream(new ByteArrayInputStream(png.toByteArray()));
        check(still != null && still.width() == 3 && still.height() == 1 && still.duration() == 0,
                "Movie accepts a still PNG");
        row.eraseColor(0);
        still.draw(rowCanvas, 0, 0);
        check(Arrays.equals(pixels(row), expected[3]), "Draw the still PNG through Movie");
    }

    public static void recordMovie(Canvas canvas) {
        byte[] gif = animatedGif();
        Movie movie = Movie.decodeByteArray(gif, 0, gif.length);
        movie.setTime(0);
        movie.draw(canvas, 1, 1);
        movie.setTime(40);
        movie.draw(canvas, 7, 1);
    }

    public static void embossMask() {
        Bitmap target = bitmap(24, 14);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint();
        paint.setColor(0xffa0a0a0);
        paint.setMaskFilter(new EmbossMaskFilter(new float[] {4, 0, 1}, 0.2f, 0, 2));
        canvas.drawRect(5, 3, 19, 11, paint);
        int shadow = target.getPixel(5, 7), lit = target.getPixel(18, 7);
        check(target.getPixel(4, 7) == 0 && shadow >>> 24 == 255 && lit >>> 24 == 255
                && (lit & 255) - (shadow & 255) > 30, "Emboss shades both edges within the mask");
        Paint reversed = new Paint(paint);
        reversed.setMaskFilter(new EmbossMaskFilter(new float[] {-8, 0, 2}, 0.2f, 0, 2));
        target.eraseColor(0);
        canvas.drawRect(5, 3, 19, 11, reversed);
        check(target.getPixel(5, 7) == lit && target.getPixel(18, 7) == shadow,
                "Reversing the normalized light reverses the lit edges");

        Bitmap alpha = Bitmap.createBitmap(24, 14, Bitmap.Config.ALPHA_8);
        Paint fill = new Paint();
        new Canvas(alpha).drawRect(5, 3, 19, 11, fill);
        target.eraseColor(0);
        canvas.drawBitmap(alpha, 0, 0, paint);
        check(target.getPixel(4, 7) == 0 && target.getPixel(5, 7) == shadow && target.getPixel(18, 7) == lit,
                "Emboss uses the alpha bitmap's coverage as the height field");

        paint.setMaskFilter(new EmbossMaskFilter(new float[] {0, 0, 1}, 0.2f, 8, 2));
        canvas.drawRect(5, 3, 19, 11, paint);
        check(target.getPixel(12, 7) == 0xffffffff, "A specular highlight brightens the directly lit surface");
    }

    public static void yuvJpegR() {
        int width = 16, height = 12;
        YuvImage hdr = new YuvImage(new byte[width * height * 3], ImageFormat.YCBCR_P010, width, height,
                null, ColorSpace.get(ColorSpace.Named.BT2020_HLG));
        byte[] exif = {'I', 'I', 42, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        for (int format : new int[] {ImageFormat.NV21, ImageFormat.YUY2, ImageFormat.YUV_420_888}) {
            boolean packed = format == ImageFormat.YUY2;
            byte[] sdr = new byte[width * height * (packed ? 4 : 3) / 2];
            Arrays.fill(sdr, (byte) 128);
            for (int i = 0; i < width * height; i++) sdr[packed ? 2 * i : i] = 84;
            YuvImage image = new YuvImage(sdr, format, width, height, null);
            JpegOutput stream = new JpegOutput();
            check(packed ? hdr.compressToJpegR(image, 95, stream) : hdr.compressToJpegR(image, 95, stream, exif),
                    "Encode an SDR JPEG base image from YUV format " + format);
            byte[] bytes = stream.toByteArray();
            check((bytes[0] & 255) == 255 && (bytes[1] & 255) == 216 && (bytes[bytes.length - 1] & 255) == 217,
                    "JPEG/R fallback has JPEG markers");
            if (!packed) {
                check((bytes[3] & 255) == 225 && bytes[6] == 'E' && bytes[9] == 'f'
                        && Arrays.equals(exif, Arrays.copyOfRange(bytes, 12, 12 + exif.length)),
                        "JPEG/R fallback preserves the supplied EXIF TIFF payload");
            }
            Bitmap decoded = BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
            check(decoded != null && decoded.getWidth() == width && decoded.getHeight() == height,
                    "Decode the JPEG/R SDR base dimensions");
            checkRgb(decoded.getPixel(8, 6), 84, 84, 84, "JPEG/R preserves SDR luma");
        }
    }

    public static void yuvJpeg() {
        final int width = 144, height = 128;
        for (int format : new int[] { ImageFormat.NV21, ImageFormat.YUY2 }) {
            boolean nv21 = format == ImageFormat.NV21;
            int stride = (nv21 ? width : width * 2) + 12;
            int chromaStride = width + 20;
            byte[] yuv = new byte[stride * height + (nv21 ? chromaStride * height / 2 : 0)];
            Arrays.fill(yuv, (byte) 0xc7);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; x += 2) {
                    byte cb = (byte) (x < 72 ? 92 : 180);
                    byte cr = (byte) (x < 72 ? 166 : 95);
                    int row = y * stride;
                    if (nv21) {
                        yuv[row + x] = ySample(x, y);
                        yuv[row + x + 1] = ySample(x + 1, y);
                        if (y % 2 == 0) {
                            int chroma = stride * height + y / 2 * chromaStride + x;
                            yuv[chroma] = cr;
                            yuv[chroma + 1] = cb;
                        }
                    } else {
                        int at = row + x * 2;
                        yuv[at] = ySample(x, y);
                        yuv[at + 1] = cb;
                        yuv[at + 2] = ySample(x + 1, y);
                        yuv[at + 3] = cr;
                    }
                }
            }
            int[] strides = nv21 ? new int[] {stride, chromaStride} : new int[] {stride};
            YuvImage image = new YuvImage(yuv, format, width, height, strides);
            Rect crop = new Rect(8, 8, 136, nv21 ? 120 : 121);
            JpegOutput high = new JpegOutput();
            check(image.compressToJpeg(crop, 100, high) && high.writes > 1, "JPEG streams through scratch chunks");
            byte[] bytes = high.toByteArray();
            check((bytes[0] & 255) == 255 && (bytes[1] & 255) == 216
                    && (bytes[bytes.length - 2] & 255) == 255 && (bytes[bytes.length - 1] & 255) == 217,
                    "JPEG start and end markers");
            Bitmap decoded = BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
            check(decoded != null && decoded.getWidth() == crop.width()
                    && decoded.getHeight() == crop.height(), "Decode the cropped JPEG dimensions");
            checkRgb(decoded.getPixel(12, 12), 149, 81, 32, "YUV to RGB in the first chroma block");
            checkRgb(decoded.getPixel(110, 96), 130, 182, 255, "YUV to RGB in the last chroma block");
            JpegOutput low = new JpegOutput();
            check(image.compressToJpeg(crop, 0, low) && low.size() < high.size(), "Quality zero produces a smaller JPEG");
            YuvImage truncated = new YuvImage(new byte[16], format, width, height, strides);
            check(!truncated.compressToJpeg(crop, 100, new JpegOutput()), "Reject cropped rows beyond the YUV buffer");
        }
    }

    private static boolean hasPerturbedPixels(Bitmap target) {
        int count = 0;
        for (int y = 0; y < target.getHeight(); ++y) {
            if (y >= 9 && y <= 10) continue;
            for (int x = 2; x < target.getWidth() - 2; ++x) {
                if (target.getPixel(x, y) != 0) ++count;
            }
        }
        return count > 10;
    }

    public static void stampedPaths() {
        Bitmap target = bitmap(48, 32);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint();
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(2);
        DiscretePathEffect discrete = new DiscretePathEffect(4, 4);
        paint.setPathEffect(discrete);
        canvas.drawLine(2, 10, 46, 10, paint);
        int[] jitter = pixels(target);
        check(hasPerturbedPixels(target), "Discrete effect displaces the line outside the stroke");
        target.eraseColor(0);
        paint.setPathEffect(new ComposePathEffect(discrete, new CornerPathEffect(2)));
        canvas.drawLine(2, 10, 46, 10, paint);
        check(Arrays.equals(jitter, pixels(target)), "Discrete effect is deterministic through composition");
        target.eraseColor(0);
        paint.setPathEffect(new SumPathEffect(discrete, new CornerPathEffect(2)));
        canvas.drawLine(2, 10, 46, 10, paint);
        check(hasPerturbedPixels(target) && target.getPixel(24, 10) != 0, "Sum includes the jittered and original strokes");

        Path stamp = new Path();
        stamp.addRect(0, 0, 6, 2, Path.Direction.CW);
        paint.setStrokeWidth(8);
        paint.setPathEffect(new PathDashPathEffect(stamp, 10, 2, PathDashPathEffect.Style.TRANSLATE));
        stamp.reset();
        target.eraseColor(0);
        canvas.drawLine(10, 2, 10, 30, paint);
        check(target.getPixel(14, 11) != 0 && target.getPixel(9, 14) == 0 && target.getPixel(14, 17) == 0,
                "Translated stamps preserve the copied shape, phase and gaps");

        stamp.addRect(0, 0, 6, 2, Path.Direction.CW);
        target.eraseColor(0);
        paint.setPathEffect(new PathDashPathEffect(stamp, 10, 2, PathDashPathEffect.Style.ROTATE));
        canvas.drawLine(10, 2, 10, 30, paint);
        check(target.getPixel(9, 14) != 0 && target.getPixel(14, 11) == 0,
                "Rotated stamps follow the contour tangent");

        stamp.reset();
        stamp.addRect(0, 0, 10, 2, Path.Direction.CW);
        Path corner = new Path();
        corner.moveTo(2, 6);
        corner.lineTo(12, 6);
        corner.lineTo(12, 26);
        target.eraseColor(0);
        paint.setPathEffect(new PathDashPathEffect(stamp, 30, 22, PathDashPathEffect.Style.MORPH));
        canvas.drawPath(corner, paint);
        check(target.getPixel(11, 11) != 0 && target.getPixel(17, 6) == 0,
                "Morphed stamps bend over a corner instead of extending straight");
    }

    public static void recordStamps(Canvas canvas) {
        Paint paint = new Paint();
        paint.setColor(0xff2e76b5);
        paint.setPathEffect(new SumPathEffect(new DiscretePathEffect(4, 4), new CornerPathEffect(2)));
        paint.setStrokeWidth(2);
        paint.setStyle(Paint.Style.STROKE);
        canvas.drawLine(4, 10, 44, 10, paint);
        Path stamp = new Path();
        stamp.addRect(0, 0, 5, 3, Path.Direction.CW);
        paint.setColor(0xff7a2cb5);
        paint.setPathEffect(new PathDashPathEffect(stamp, 10, 0, PathDashPathEffect.Style.TRANSLATE));
        canvas.drawLine(4, 20, 34, 20, paint);
    }

    public static void tableMask() {
        Bitmap target = bitmap(12, 8);
        Canvas canvas = new Canvas(target);
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        paint.setColor(0xff295980);
        paint.setMaskFilter(TableMaskFilter.CreateClipTable(150, 220));
        canvas.drawRect(2.5f, 1, 8, 4, paint);
        check(target.getPixel(2, 2) == 0 && target.getPixel(3, 2) == 0xff295980,
                "The clip table removes low antialias coverage and keeps the interior");
        paint.setMaskFilter(TableMaskFilter.CreateGammaTable(2));
        canvas.drawRect(2.5f, 4, 8, 7, paint);
        int gamma = target.getPixel(2, 5) >>> 24;
        check(gamma >= 63 && gamma <= 65, "The gamma table remaps half coverage to a quarter");

        byte[] table = new byte[256];
        table[255] = (byte) 192;
        table[128] = (byte) 80;
        paint.setMaskFilter(new TableMaskFilter(table));
        table[255] = 0;
        canvas.drawRect(9, 1, 11, 4, new Paint(paint));
        check(target.getPixel(9, 2) == 0xc0295980, "The paint retains the copied mask table");
        Bitmap source = bitmap(2, 1);
        source.setPixel(0, 0, 0x80339944);
        source.setPixel(1, 0, 0xff339944);
        Bitmap alpha = source.extractAlpha(paint, null);
        check(alpha.getPixel(0, 0) >>> 24 == 80 && alpha.getPixel(1, 0) >>> 24 == 192,
                "Alpha extraction runs source coverage through the table");
    }

    public static void gaussianBlur() {
        Bitmap input = bitmap(48, 30);
        input.eraseColor(0xff000000);
        Paint white = new Paint();
        white.setColor(0xffffffff);
        new Canvas(input).drawRect(24, 15, 48, 30, white);
        Bitmap output = bitmap(48, 30);
        RenderScript rs = RenderScript.createMultiContext(null, RenderScript.ContextType.NORMAL, 0, 36);
        Allocation in = Allocation.createFromBitmap(rs, input);
        Allocation out = Allocation.createTyped(rs, in.getType());
        ScriptIntrinsicBlur blur = ScriptIntrinsicBlur.create(rs, Element.U8_4(rs));
        try {
            blur.setRadius(Float.NaN);
            throw new AssertionError("Reject a non-finite blur radius");
        } catch (RSIllegalArgumentException expected) {
            // Only positive, finite radii up to 25 are valid.
        }
        blur.setRadius(5);
        blur.setInput(in);
        blur.forEach(out);
        out.copyTo(output);
        int horizontal = output.getPixel(23, 25) & 255;
        int vertical = output.getPixel(36, 14) & 255;
        int corner = output.getPixel(23, 14) & 255;
        check(horizontal > 85 && horizontal < 128 && vertical == horizontal
                && corner > 28 && corner < 65
                && output.getPixel(7, 20) == 0xff000000 && output.getPixel(42, 25) == 0xffffffff,
                "Gaussian radius smooths both edges and preserves uniform regions");
        check(input.getPixel(23, 25) == 0xff000000, "Blur preserves the input allocation");
        int[] expected = pixels(output);
        Allocation clipped = Allocation.createTyped(rs, in.getType());
        blur.forEach(clipped, new Script.LaunchOptions().setX(22, 27).setY(17, 23));
        clipped.copyTo(output);
        check(output.getPixel(23, 20) >>> 24 == 255 && output.getPixel(27, 20) == 0,
                "Launch options restrict output writes");
        blur.forEach(in);
        check(Arrays.equals(expected, pixels(input)), "In-place blur preserves each source row until it is consumed");
        clipped.destroy();
        blur.destroy();
        out.destroy();
        in.destroy();

        Bitmap opacity = bitmap(24, 8);
        new Canvas(opacity).drawRect(12, 0, 24, 8, white);
        Bitmap alpha = opacity.extractAlpha();
        Allocation mask = Allocation.createFromBitmap(rs, alpha);
        ScriptIntrinsicBlur alphaBlur = ScriptIntrinsicBlur.create(rs, Element.U8(rs));
        alphaBlur.setRadius(5);
        alphaBlur.setInput(mask);
        alphaBlur.forEach(mask);
        check(alpha.getPixel(11, 4) >>> 24 == horizontal && alpha.getPixel(22, 4) >>> 24 == 255,
                "The single-channel Gaussian blurs an alpha allocation");
        alphaBlur.destroy();
        mask.destroy();
        rs.destroy();
    }
}
