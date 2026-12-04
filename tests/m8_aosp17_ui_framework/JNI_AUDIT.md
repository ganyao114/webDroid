# Upstream framework JNI audit

The UI smoke test reads native declarations from every shard of the upstream framework
archive and checks the linked VM methods. It appends a probe DEX that calls methods
on its framework superclass from a different shard. The audit covers
`android.graphics` and its subpackages, `AndroidCharacter`, `Hyphenator`,
`MotionEvent`, `KeyEvent`, and `com.android.internal.util`.

The audit also checks asset management, local media and compositor APIs, decimal
formatting, and Adler-32. Audio capture, sound-pool playback, DSP discovery, and
platform buffer queues report their API error or empty states when the platform
service is unavailable. The audit includes the software RenderScript intrinsic.

The SDK probes exercise the DEX loaders against a separately compiled payload and
check parcelable data, file options, ICU formatting and text boundaries, and media API states.
The graphics probes cover region pixels and metadata, camera projection,
path iteration, lighting, path effects, alpha lookup tables, emboss shading, GIF playback,
YUV JPEG and JPEG/R base image encoding,
and bitmap allocation blur. The Release smoke test checks 1,008
JNI declarations with 52 documented unavailable methods, zero unexpected unbound
methods, and zero duplicate DEX classes.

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

### `android.graphics.BitmapRegionDecoder`

The region decoder shares the PNG, JPEG, and WebP software codec with
`BitmapFactory`. It owns its encoded bytes and preserves the position of file
descriptors and assets. The asset overload validates the live `AssetInputStream`
handle before reading it. The raster backend limits the decoded image to 16 Mi
pixels.

```text
nativeNewInstance([BII)Landroid/graphics/BitmapRegionDecoder;
nativeNewInstance(Ljava/io/InputStream;[B)Landroid/graphics/BitmapRegionDecoder;
nativeNewInstance(Ljava/io/FileDescriptor;)Landroid/graphics/BitmapRegionDecoder;
nativeNewInstance(J)Landroid/graphics/BitmapRegionDecoder;
nativeDecodeRegion(JIIIILandroid/graphics/BitmapFactory$Options;JJ)Landroid/graphics/Bitmap;
nativeGetWidth(J)I
nativeGetHeight(J)I
nativeClean(J)V
```

### `android.graphics.Camera`

The camera saves and restores the 3D transform and projects it into the 3×3
matrix used by `Matrix` and `Canvas.concat`. The camera location uses inches at
72 points per inch, with a default Z location of −8 inches. Bitmap canvases use
the full projective matrix. Recorded display lists carry affine transforms.

```text
nativeConstructor()V
nativeDestructor()V
save()V
restore()V
translate(FFF)V
rotateX(F)V
rotateY(F)V
rotateZ(F)V
rotate(FFF)V
setLocation(FFF)V
getLocationX()F
getLocationY()F
getLocationZ()F
dotWithNormal(FFF)F
nativeGetMatrix(J)V
nativeApplyToCanvas(J)V
```

### `android.graphics.PathIterator`

The iterator visits native path verbs in order and writes their coordinates into
the host array or the VM's nonmovable float buffer. It preserves conic weights
until the path is rasterized.

```text
nCreate(J)J
nGetFinalizer()J
nNext(JJ)I
nNextHost(J[F)I
nPeek(J)I
```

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

### `android.graphics.DiscretePathEffect` and `android.graphics.PathDashPathEffect`

The raster and recording canvases use the same contour geometry. Discrete
effects perturb positions along each contour using a deterministic seed. Path
dashes use a copy of the stamp path with translation, tangent rotation, or
point-by-point deformation.

```text
DiscretePathEffect.nativeCreate(FF)J
PathDashPathEffect.nativeCreate(JFFI)J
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

### `android.graphics.TableMaskFilter`

Clip, gamma and caller-provided tables remap 8-bit raster coverage. Paint copies
retain the table, and bitmap alpha extraction uses the same mapping.

```text
nativeNewClip(II)J
nativeNewGamma(F)J
nativeNewTable([B)J
```

### `android.graphics.YuvImage`

NV21 and YUY2 crops use their declared row strides and plane offsets. The JPEG
writer sends encoded bytes through the scratch array to the Java stream.
The JPEG/R entry point also accepts planar YUV_420_888. It encodes the SDR base
as JPEG with optional EXIF metadata. HDR gainmap encoding is unavailable.

```text
nativeCompressToJpeg([BIII[I[IILjava/io/OutputStream;[B)Z
nativeCompressToJpegR([BI[BIIIILjava/io/OutputStream;[B[B[I[I)Z
```

### `android.graphics.Movie`

The GIF decoder composites subframes with local and global palettes,
transparency, interlacing, and disposal rules. Frame delays determine seeking.
Still PNG, JPEG, and WebP use the bitmap decoders. Display lists retain the
pixels that were active at draw time.

```text
decodeByteArray([BII)Landroid/graphics/Movie;
nativeDecodeStream(Ljava/io/InputStream;)Landroid/graphics/Movie;
nativeDecodeAsset(J)Landroid/graphics/Movie;
width()I
height()I
isOpaque()Z
duration()I
setTime(I)Z
nDraw(JFFJ)V
nativeDestructor(J)V
```

### `android.graphics.EmbossMaskFilter`

The rasterizer derives surface normals from a blurred coverage mask and shades
the covered pixels with normalized directional light, ambient light, and specular highlights.

```text
nativeConstructor([FFFF)J
```

### `android.renderscript.ScriptIntrinsicBlur`

The separable Gaussian operates on two-dimensional bitmap allocations with
clamped edges and optional launch bounds. The renderer supports 8-bit alpha and
four-channel RGBA allocations.

```text
nBlur(Landroid/graphics/Bitmap;Landroid/graphics/Bitmap;FIIII)V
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

The same audit compared the `9b04b09` Release Host profile with the expanded
graphics and SDK profile.

| APK | Missing APK type IDs | Missing public SDK type IDs | Missing standard Android layout classes |
| --- | ---: | ---: | ---: |
| `douyin_arm64.apk` | 303 → 260 | 262 → 219 | 0 → 0 |
| `weixin8080_arm64.apk` | 300 → 256 | 286 → 242 | 0 → 0 |

The database queries and date picker run in the guest. Shared memory mappings
share a guest buffer within the process. Screen capture, DNS-SD discovery,
speech synthesis, and camera buffer production expose their unavailable-service
results.

`DexClassLoader` and `DexFile` register guest DEX files with the VM's shared
class namespace. JAR readers support unsigned archives and reject signed JAR
verification requests with `SecurityException`. The embedded socket channel
uses blocking I/O. Date and time rules and locale data come from the build JDK.
