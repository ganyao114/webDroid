# Upstream framework JNI audit

The UI smoke test reads native declarations from every shard of the upstream framework
archive and checks the linked VM methods. It appends a probe DEX that calls methods
on its framework superclass from a different shard. The audit covers
`android.graphics` and its subpackages, `AndroidCharacter`, `Hyphenator`,
`MotionEvent`, `KeyEvent`, and `com.android.internal.util`.

The audit also checks the local media and compositor APIs, decimal formatting,
and Adler-32. These Java implementations reuse the registered bitmap, audio,
and ZIP backends. Capture and platform buffer queues are unavailable and report
their existing API error states. They introduce no JNI exceptions to the audit.

The SDK probes exercise the registered DEX loader and bidi analysis against a
separately compiled DEX payload and mixed-direction text. The graphics probes
check lighting and path effects on bitmaps and inspect their display-list draws.
The Release smoke test checked 948 native declarations and reported 99 documented
unavailable methods, zero unexpected unbound methods, and zero duplicate DEX classes.

The expanded graphics sources retain their AOSP native declarations for hardware
recording canvases, meshes, and additional image decoders, filters, and effects.
[`unavailable_graphics_natives.inc`](unavailable_graphics_natives.inc) lists the
individual signatures that require an unavailable native backend. Any other
unbound signature in the audit fails the test.

| Original DEX declarations | Unbound at `9980580` | Unbound after JNI registration |
| --- | --- | --- |
| 578 | 139 | 0 |

`Region.nativeSetRegion` returns `void` and the DEX declares a single
`Region.nativeConstructor()` overload. `BaseCanvas.nDrawLines`,
`BaseCanvas.nDrawPoints`, `MotionEvent.nativeInitialize`, both key-code string
methods, and the bitmap finalizer, noop, ashmem query, and alpha extraction had
matching bindings before this change.

The boot runtime also supplies `RegionIterator` when the framework DEX omits it.
It binds the iterator's three native methods when the Java class is present.
The NinePatch finalizer registration likewise accepts framework variants that
declare it.

## Declarations newly bound

### `android.graphics.BaseCanvas`

```text
nDrawBitmapMesh(JJII[FI[IIJ)V
nDrawDoubleRoundRect(JFFFFFFFFFFFFJ)V
nDrawDoubleRoundRect(JFFFF[FFFFF[FJ)V
nDrawGlyphs(J[I[FIIIJJ)V
nDrawMesh(JJIJ)V
nDrawRegion(JJJ)V
nDrawTextOnPath(JLjava/lang/String;JFFIJ)V
nDrawTextOnPath(J[CIIJFFIJ)V
nDrawVertices(JII[FI[FI[II[SIIJ)V
nPunchHole(JFFFFFFF)V
```

### `android.graphics.Bitmap`

```text
nativeComputeColorSpace(J)Landroid/graphics/ColorSpace;
nativeCopyAshmem(J)Landroid/graphics/Bitmap;
nativeCopyAshmemConfig(JI)Landroid/graphics/Bitmap;
nativeCopyPixelsFromBuffer(JLjava/nio/Buffer;)V
nativeCopyPixelsToBuffer(JLjava/nio/Buffer;)V
nativeCreateEmptyAshmemBitmap(IIIJ)Landroid/graphics/Bitmap;
nativeCreateFromParcel(Landroid/os/Parcel;)Landroid/graphics/Bitmap;
nativeExtractGainmap(J)Landroid/graphics/Gainmap;
nativeGetAshmemFD(J)I
nativeGetHardwareBuffer(J)Landroid/hardware/HardwareBuffer;
nativeSetColorSpace(JJ)V
nativeWrapHardwareBufferBitmap(Landroid/hardware/HardwareBuffer;J)Landroid/graphics/Bitmap;
nativeWriteToParcel(JILandroid/os/Parcel;)Z
```

### `android.graphics.Shader`

```text
nativeGetFinalizer()J
```

### `android.graphics.BitmapShader`

```text
nativeCreate(JJIIIZZJ)J
```

### `android.graphics.Canvas`

```text
nClipShader(JJI)V
nRestoreUnclippedLayer(JIJ)V
nSaveUnclippedLayer(JIIII)I
nSetDrawFilter(JJ)V
```

### `android.graphics.CanvasProperty`

```text
nCreateFloat(F)J
nCreatePaint(J)J
```

### `android.graphics.ColorSpace$Rgb$Native`

```text
nativeCreate(FFFFFFF[F)J
nativeGetNativeFinalizer()J
```

### `android.graphics.ComposeShader`

```text
nativeCreate(JJJI)J
```

### `android.graphics.ComposePathEffect` and `android.graphics.SumPathEffect`

```text
nativeCreate(JJ)J
```

### `android.graphics.CornerPathEffect`

```text
nativeCreate(F)J
```

### `android.graphics.DrawFilter`

```text
nativeDestructor(J)V
```

### `android.graphics.FontFamily`

```text
nAddAxisValue(JIF)V
nAddFont(JLjava/nio/ByteBuffer;III)Z
nAddFontWeightStyle(JLjava/nio/ByteBuffer;III)Z
nCreateFamily(J)J
nGetBuilderReleaseFunc()J
nGetFamilyReleaseFunc()J
nInitBuilder(Ljava/lang/String;I)J
```

### `android.graphics.Interpolator`

```text
nativeConstructor(II)J
nativeDestructor(J)V
nativeReset(JII)V
nativeSetKeyFrame(JII[F[F)V
nativeSetRepeatMirror(JFZ)V
nativeTimeToValues(JI[F)I
```

### `android.graphics.LightingColorFilter`

```text
native_CreateLightingFilter(II)J
native_SetLightingFilterAdd(JI)V
native_SetLightingFilterMul(JI)V
```

### `android.graphics.Paint`

```text
nGetTextPath(JILjava/lang/String;IIFFJ)V
nGetTextPath(JI[CIIFFJ)V
nSetXfermode(JJ)V
```

### `android.graphics.PathEffect`

```text
nativeDestructor(J)V
```

### `android.graphics.Region`

```text
nativeConstructor()J
nativeCreateFromParcel(Landroid/os/Parcel;)J
nativeDestructor(J)V
nativeEquals(JJ)Z
nativeGetBoundaryPath(JJ)Z
nativeGetBounds(JLandroid/graphics/Rect;)Z
nativeOp(JIIIII)Z
nativeOp(JJJI)Z
nativeOp(JLandroid/graphics/Rect;JI)Z
nativeSetPath(JJJ)Z
nativeSetRect(JIIII)Z
nativeSetRegion(JJ)V
nativeToString(J)Ljava/lang/String;
nativeWriteToParcel(JLandroid/os/Parcel;)Z
contains(II)Z
isComplex()Z
isEmpty()Z
isRect()Z
quickContains(IIII)Z
quickReject(IIII)Z
quickReject(Landroid/graphics/Region;)Z
scale(FLandroid/graphics/Region;)V
translate(IILandroid/graphics/Region;)V
```

### `android.graphics.Typeface`

```text
nativeAddFontCollections(J)V
nativeForceSetStaticFinalField(Ljava/lang/String;Landroid/graphics/Typeface;)V
nativeReadTypefaces(Ljava/nio/ByteBuffer;I)[J
nativeRegisterLocaleList(Ljava/lang/String;)V
nativeSetFontRenderingBackend(I)Z
nativeWarmUpCache(Ljava/lang/String;)V
nativeWriteTypefaces(Ljava/nio/ByteBuffer;I[J)I
```

### `android.graphics.animation.NativeInterpolatorFactory`

```text
createAccelerateDecelerateInterpolator()J
createAccelerateInterpolator(F)J
createAnticipateInterpolator(F)J
createAnticipateOvershootInterpolator(F)J
createBounceInterpolator()J
createCycleInterpolator(F)J
createDecelerateInterpolator(F)J
createLinearInterpolator()J
createLutInterpolator([F)J
createOvershootInterpolator(F)J
createPathInterpolator([F[F)J
```

### `android.graphics.drawable.AnimatedImageDrawable`

```text
nCreate(JLandroid/graphics/ImageDecoder;IIJZLandroid/graphics/Rect;)J
nDraw(JJ)J
nGetAlpha(J)I
nGetFilterBitmap(J)Z
nGetNativeFinalizer()J
nGetRepeatCount(J)I
nIsRunning(J)Z
nNativeByteSize(J)J
nSetAlpha(JI)V
nSetBounds(JLandroid/graphics/Rect;)V
nSetColorFilter(JJ)V
nSetFilterBitmap(JZ)Z
nSetMirrored(JZ)V
nSetOnAnimationEndListener(JLjava/lang/ref/WeakReference;)V
nSetOnFrameRateHintListener(JLjava/lang/ref/WeakReference;)V
nSetRepeatCount(JI)V
nStart(J)Z
nStop(J)Z
```

### `android.graphics.text.PositionedGlyphs`

```text
nGetAscent(J)F
nGetDescent(J)F
nGetFakeBold(JI)Z
nGetFakeItalic(JI)Z
nGetFont(JI)J
nGetFontCount(J)I
nGetFontId(JI)I
nGetFontRef(JI)J
nGetGlyphCount(J)I
nGetGlyphId(JI)I
nGetItalicOverride(JI)F
nGetTotalAdvance(J)F
nGetWeightOverride(JI)F
nGetX(JI)F
nGetY(JI)F
nReleaseFunc()J
```

### `android.graphics.text.TextRunShaper`

```text
nativeShapeTextRun(Ljava/lang/String;IIIIZJ)J
nativeShapeTextRun([CIIIIZJ)J
```

### `android.text.AndroidCharacter`

```text
getDirectionalities([C[BI)V
getEastAsianWidth(C)I
getEastAsianWidths([CII[B)V
getMirror(C)C
mirror([CII)Z
```

### `android.text.Hyphenator`

```text
nInit()V
```

### `com.android.internal.util.ArrayUtils`

```text
zeroize([B)V
zeroize([C)V
```

### `com.android.internal.util.VirtualRefBasePtr`

```text
nDecStrong(J)V
nIncStrong(J)V
```

### `dalvik.system.DexFile`

```text
openEmbeddedDex(Ljava/lang/String;[B)[Ljava/lang/String;
```

### `java.text.Bidi`

```text
resolveLevels(I[C[B)I
```

## APK class coverage

`tools/aosp/audit_apk_classes.py` compared the `a0ed542` Release Host profile
with the expanded profile using the SDK 36 API JAR. Both runs examined the
same APKs and counted APK type references with Dalvik annotations excluded.
The unresolved totals also include framework references, reflection strings,
manifest components, and inflater candidates.

| APK | DEX classes | Layouts | Unresolved groups | Missing APK type IDs | Missing public SDK type IDs | Missing standard Android layout classes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `douyin_arm64.apk` | 570,034 | 15,761 | 1,532 → 1,484 | 373 → 338 | 332 → 297 | 0 → 0 |
| `weixin8080_arm64.apk` | 255,001 | 7,139 | 1,414 → 1,361 | 368 → 333 | 354 → 319 | 0 → 0 |

`DexClassLoader` and `DexFile` register guest DEX files with the VM's shared
class namespace. JAR readers support unsigned archives and reject signed JAR
verification requests with `SecurityException`. The embedded socket channel
uses blocking I/O. Date and time rules and locale data come from the build JDK.
